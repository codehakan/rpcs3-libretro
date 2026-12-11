// Phase 0 of uwp/d3d12/PLAN.md: measures, on the console itself, what the synchronisation patterns RSX
// depends on cost with Direct3D 12 called directly and with the same work going through Mesa's Dozen
// (the Vulkan driver the Xbox build draws with today). Run once at load when the core option
// rpcs3_xbox_probe is enabled; the report goes to the log. Temporary: it leaves with phase 0.
//
// Each pattern runs on an idle GPU, so what it measures is the fixed cost of one CPU<->GPU round trip on
// that path, not the wait for work already queued (which is the same on both paths).

#include <windows.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name);

namespace
{
	constexpr int k_warmup = 10;
	constexpr int k_runs = 100;
	constexpr unsigned k_width = 1280, k_height = 720; // the frame size games use most
	constexpr unsigned k_tile = 64;                    // a small region, like a flush of a few surface blocks
	constexpr unsigned k_pitch = 256 * ((k_width * 4 + 255) / 256); // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
	constexpr unsigned long long k_frame_bytes = static_cast<unsigned long long>(k_pitch) * k_height;

	std::string g_report;
	std::vector<unsigned char> g_cpu_frame(k_frame_bytes); // where a frame read back ends up, as in present

	void line(const char* fmt, ...)
	{
		char buf[512];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		g_report += buf;
		g_report += '\n';
	}

	long long now()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	// Runs fn k_warmup + k_runs times; reports median and 90th percentile in microseconds.
	template <typename F>
	void measure(const char* path, const char* name, F&& fn)
	{
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		const double tpu = static_cast<double>(f.QuadPart) / 1e6;
		std::vector<double> us;
		for (int i = 0; i < k_warmup + k_runs; i++)
		{
			const long long t0 = now();
			if (!fn())
			{
				line("  %-6s %-36s failed", path, name);
				return;
			}
			if (i >= k_warmup)
				us.push_back((now() - t0) / tpu);
		}
		std::sort(us.begin(), us.end());
		line("  %-6s %-36s median %9.1f us   p90 %9.1f us", path, name, us[us.size() / 2], us[us.size() * 9 / 10]);
	}

	// ------------------------------------------------------------------ Direct3D 12, called directly

	template <typename T>
	void rel(T*& p)
	{
		if (p)
		{
			p->Release();
			p = nullptr;
		}
	}

	D3D12_RESOURCE_BARRIER transition(ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
	{
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = res;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = from;
		b.Transition.StateAfter = to;
		return b;
	}

	struct d3d
	{
		ID3D12Device* dev = nullptr;
		ID3D12CommandQueue* queue = nullptr;
		ID3D12CommandAllocator* alloc = nullptr;
		ID3D12GraphicsCommandList* list = nullptr;
		ID3D12Fence* fence = nullptr;
		HANDLE event = nullptr;
		UINT64 value = 0;

		ID3D12Resource* rt = nullptr; // render target, k_width x k_height RGBA8
		ID3D12DescriptorHeap* rtv = nullptr;
		ID3D12Resource* readback = nullptr; // a whole frame
		ID3D12Resource* src_buf = nullptr;  // default heap, 256 bytes
		ID3D12QueryHeap* queries = nullptr;

		~d3d()
		{
			rel(queries); rel(src_buf); rel(readback); rel(rtv); rel(rt);
			rel(fence); rel(list); rel(alloc); rel(queue); rel(dev);
			if (event)
				CloseHandle(event);
		}

		bool wait()
		{
			value++;
			if (FAILED(queue->Signal(fence, value)))
				return false;
			if (fence->GetCompletedValue() < value)
			{
				if (FAILED(fence->SetEventOnCompletion(value, event)))
					return false;
				if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0)
					return false;
			}
			return true;
		}

		template <typename F>
		bool submit(F&& record)
		{
			if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, nullptr)))
				return false;
			record();
			if (FAILED(list->Close()))
				return false;
			ID3D12CommandList* lists[] = {list};
			queue->ExecuteCommandLists(1, lists);
			return wait();
		}

		// Maps the readback buffer and reads it the way RSX does: a few bytes, or the whole frame copied out.
		bool read(unsigned long long bytes, bool copy_out)
		{
			D3D12_RANGE r{0, static_cast<SIZE_T>(bytes)};
			void* p = nullptr;
			if (FAILED(readback->Map(0, &r, &p)))
				return false;
			if (copy_out)
				std::memcpy(g_cpu_frame.data(), p, bytes);
			else
			{
				volatile unsigned char sink = static_cast<const unsigned char*>(p)[0];
				(void)sink;
			}
			D3D12_RANGE none{0, 0};
			readback->Unmap(0, &none);
			return true;
		}

		void clear_and_copy(unsigned w, unsigned h)
		{
			const float color[4] = {0.25f, 0.5f, 0.75f, 1.f};
			list->ClearRenderTargetView(rtv->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
			const auto to_copy = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &to_copy);
			D3D12_TEXTURE_COPY_LOCATION dst{};
			dst.pResource = readback;
			dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			dst.PlacedFootprint.Footprint.Width = w;
			dst.PlacedFootprint.Footprint.Height = h;
			dst.PlacedFootprint.Footprint.Depth = 1;
			dst.PlacedFootprint.Footprint.RowPitch = k_pitch;
			D3D12_TEXTURE_COPY_LOCATION src{};
			src.pResource = rt;
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			const D3D12_BOX box{0, 0, 0, w, h, 1};
			list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
			const auto back = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
			list->ResourceBarrier(1, &back);
		}
	};

	ID3D12Resource* make_buffer(ID3D12Device* dev, D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state)
	{
		D3D12_HEAP_PROPERTIES hp{};
		hp.Type = type;
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = size;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ID3D12Resource* res = nullptr;
		if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&res))))
			return nullptr;
		return res;
	}

	void log_features(ID3D12Device* dev)
	{
		D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_7};
		while (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) && sm.HighestShaderModel > D3D_SHADER_MODEL_5_1)
			sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(sm.HighestShaderModel - 1);
		line("  shader model %x.%x", sm.HighestShaderModel >> 4, sm.HighestShaderModel & 0xf);

		static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
			D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		D3D12_FEATURE_DATA_FEATURE_LEVELS fl{static_cast<UINT>(std::size(levels)), levels, D3D_FEATURE_LEVEL_11_0};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
			line("  feature level %x.%x", fl.MaxSupportedFeatureLevel >> 12, (fl.MaxSupportedFeatureLevel >> 8) & 0xf);

		D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch))))
			line("  UMA %d, cache-coherent UMA %d, tile-based %d, isolated MMU %d", arch.UMA, arch.CacheCoherentUMA,
				arch.TileBasedRenderer, arch.IsolatedMMU);

		D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))))
			line("  binding tier %d, tiled resources tier %d, typed UAV loads (extra formats) %d, ROVs %d, "
				 "conservative raster tier %d, logic op %d, RT array index from any shader %d",
				o.ResourceBindingTier, o.TiledResourcesTier, o.TypedUAVLoadAdditionalFormats, o.ROVsSupported,
				o.ConservativeRasterizationTier, o.OutputMergerLogicOp,
				o.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation);

		D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))))
			line("  wave ops %d, lanes %u-%u, int64 shader ops %d", o1.WaveOps, o1.WaveLaneCountMin, o1.WaveLaneCountMax,
				o1.Int64ShaderOps);

		D3D12_FEATURE_DATA_D3D12_OPTIONS2 o2{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o2, sizeof(o2))))
			line("  depth bounds test %d", o2.DepthBoundsTestSupported);

		D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3))))
			line("  copy queue timestamps %d, barycentrics %d, write buffer immediate modes 0x%x",
				o3.CopyQueueTimestampQueriesSupported, o3.BarycentricsSupported, o3.WriteBufferImmediateSupportFlags);

		D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4))))
			line("  native 16-bit shader ops %d", o4.Native16BitShaderOpsSupported);

		D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))))
			line("  render passes tier %d, raytracing tier %d", o5.RenderPassesTier, o5.RaytracingTier);

		D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7))))
			line("  mesh shader tier %d, sampler feedback tier %d", o7.MeshShaderTier, o7.SamplerFeedbackTier);
		else
			line("  options7 not reported");

		D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))))
			line("  enhanced barriers %d", o12.EnhancedBarriersSupported);
		else
			line("  options12 not reported (no enhanced barriers)");
	}

	void run_d3d12()
	{
		using create_fn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
		const auto create = reinterpret_cast<create_fn>(uwp_lazy_lookup(L"d3d12.dll", "D3D12CreateDevice"));
		d3d d;
		if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d.dev))))
		{
			line("Direct3D 12: no device");
			return;
		}

		line("Direct3D 12 device:");
		log_features(d.dev);

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (FAILED(d.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&d.queue))) ||
			FAILED(d.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&d.alloc))) ||
			FAILED(d.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d.alloc, nullptr, IID_PPV_ARGS(&d.list))) ||
			FAILED(d.list->Close()) ||
			FAILED(d.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.fence))) ||
			!(d.event = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS)))
		{
			line("Direct3D 12: queue, list or fence creation failed");
			return;
		}

		D3D12_HEAP_PROPERTIES hp{};
		hp.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = k_width;
		rd.Height = k_height;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rd.SampleDesc.Count = 1;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_CLEAR_VALUE cv{};
		cv.Format = rd.Format;
		D3D12_DESCRIPTOR_HEAP_DESC hd{};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		hd.NumDescriptors = 1;
		D3D12_QUERY_HEAP_DESC qhd{};
		qhd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
		qhd.Count = 1;
		if (FAILED(d.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&d.rt))) ||
			FAILED(d.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&d.rtv))) ||
			!(d.readback = make_buffer(d.dev, D3D12_HEAP_TYPE_READBACK, k_frame_bytes, D3D12_RESOURCE_STATE_COPY_DEST)) ||
			!(d.src_buf = make_buffer(d.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_SOURCE)) ||
			FAILED(d.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&d.queries))))
		{
			line("Direct3D 12: resource creation failed");
			return;
		}
		d.dev->CreateRenderTargetView(d.rt, nullptr, d.rtv->GetCPUDescriptorHandleForHeapStart());

		line("Round trips (%d runs each, idle GPU):", k_runs);
		measure("d3d12", "fence signal + wait", [&] { return d.wait(); });
		measure("d3d12", "256 B buffer copy, wait, map", [&] {
			return d.submit([&] { d.list->CopyBufferRegion(d.readback, 0, d.src_buf, 0, 256); }) && d.read(256, false);
		});
		measure("d3d12", "occlusion query resolve, wait, map", [&] {
			return d.submit([&] {
				d.list->BeginQuery(d.queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
				d.list->EndQuery(d.queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
				d.list->ResolveQueryData(d.queries, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, d.readback, 0);
			}) && d.read(8, false);
		});
		measure("d3d12", "64x64 target region, wait, map", [&] {
			return d.submit([&] { d.clear_and_copy(k_tile, k_tile); }) && d.read(k_pitch * k_tile, false);
		});
		measure("d3d12", "1280x720 frame, wait, copy out", [&] {
			return d.submit([&] { d.clear_and_copy(k_width, k_height); }) && d.read(k_frame_bytes, true);
		});
	}

	// ------------------------------------------------------------------ the same through Dozen (Vulkan)

	struct vk
	{
		VkInstance inst = VK_NULL_HANDLE;
		VkDevice dev = VK_NULL_HANDLE;
		VkQueue queue = VK_NULL_HANDLE;
		VkCommandPool pool = VK_NULL_HANDLE;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkFence fence = VK_NULL_HANDLE;
		VkImage image = VK_NULL_HANDLE;
		VkBuffer src = VK_NULL_HANDLE, dst = VK_NULL_HANDLE;
		VkDeviceMemory image_mem = VK_NULL_HANDLE, src_mem = VK_NULL_HANDLE, dst_mem = VK_NULL_HANDLE;
		VkQueryPool queries = VK_NULL_HANDLE;
		void* mapped = nullptr;
		bool image_ready = false; // first use moves the image out of UNDEFINED

		~vk()
		{
			if (dev)
			{
				vkDeviceWaitIdle(dev);
				if (mapped)
					vkUnmapMemory(dev, dst_mem);
				if (queries) vkDestroyQueryPool(dev, queries, nullptr);
				if (image) vkDestroyImage(dev, image, nullptr);
				if (src) vkDestroyBuffer(dev, src, nullptr);
				if (dst) vkDestroyBuffer(dev, dst, nullptr);
				if (image_mem) vkFreeMemory(dev, image_mem, nullptr);
				if (src_mem) vkFreeMemory(dev, src_mem, nullptr);
				if (dst_mem) vkFreeMemory(dev, dst_mem, nullptr);
				if (fence) vkDestroyFence(dev, fence, nullptr);
				if (pool) vkDestroyCommandPool(dev, pool, nullptr);
				vkDestroyDevice(dev, nullptr);
			}
			if (inst)
				vkDestroyInstance(inst, nullptr);
		}

		bool run(VkCommandBuffer cb)
		{
			VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
			si.commandBufferCount = cb ? 1 : 0;
			si.pCommandBuffers = &cb;
			if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS)
				return false;
			if (vkWaitForFences(dev, 1, &fence, VK_TRUE, 5'000'000'000ull) != VK_SUCCESS)
				return false;
			return vkResetFences(dev, 1, &fence) == VK_SUCCESS;
		}

		template <typename F>
		bool submit(F&& record)
		{
			if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS)
				return false;
			VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
			bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
				return false;
			record();
			if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
				return false;
			return run(cmd);
		}

		bool read(unsigned long long bytes, bool copy_out)
		{
			// The memory is HOST_COHERENT and stays mapped, as RSX keeps its readback heaps.
			if (copy_out)
				std::memcpy(g_cpu_frame.data(), mapped, bytes);
			else
			{
				volatile unsigned char sink = static_cast<const unsigned char*>(mapped)[0];
				(void)sink;
			}
			return true;
		}

		void clear_and_copy(unsigned w, unsigned h)
		{
			VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = image;
			b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			b.oldLayout = image_ready ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
			image_ready = true;
			const VkClearColorValue color{{0.25f, 0.5f, 0.75f, 1.f}};
			vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &b.subresourceRange);
			b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
			VkBufferImageCopy c{};
			c.bufferRowLength = k_pitch / 4;
			c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			c.imageExtent = {w, h, 1};
			vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &c);
		}
	};

	bool find_memory(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want, uint32_t* index)
	{
		VkPhysicalDeviceMemoryProperties mp;
		vkGetPhysicalDeviceMemoryProperties(pd, &mp);
		for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
			if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
			{
				*index = i;
				return true;
			}
		return false;
	}

	bool bind_buffer(VkPhysicalDevice pd, VkDevice dev, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want,
		VkBuffer* buf, VkDeviceMemory* mem)
	{
		VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bi.size = size;
		bi.usage = usage;
		if (vkCreateBuffer(dev, &bi, nullptr, buf) != VK_SUCCESS)
			return false;
		VkMemoryRequirements req;
		vkGetBufferMemoryRequirements(dev, *buf, &req);
		VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		ai.allocationSize = req.size;
		return find_memory(pd, req.memoryTypeBits, want, &ai.memoryTypeIndex) &&
			vkAllocateMemory(dev, &ai, nullptr, mem) == VK_SUCCESS && vkBindBufferMemory(dev, *buf, *mem, 0) == VK_SUCCESS;
	}

	void run_dozen()
	{
		vk v;
		VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
		app.pApplicationName = "rpcs3 probe";
		app.apiVersion = VK_API_VERSION_1_1;
		VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
		ici.pApplicationInfo = &app;
		if (vkCreateInstance(&ici, nullptr, &v.inst) != VK_SUCCESS)
		{
			line("Dozen: no Vulkan instance");
			return;
		}
		uint32_t count = 1;
		VkPhysicalDevice pd = VK_NULL_HANDLE;
		if (vkEnumeratePhysicalDevices(v.inst, &count, &pd) < 0 || !count)
		{
			line("Dozen: no Vulkan device");
			return;
		}
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(pd, &props);
		line("Dozen device: %s, Vulkan %u.%u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));

		uint32_t families = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(pd, &families, nullptr);
		std::vector<VkQueueFamilyProperties> fp(families);
		vkGetPhysicalDeviceQueueFamilyProperties(pd, &families, fp.data());
		uint32_t family = 0;
		while (family < families && !(fp[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
			family++;
		if (family == families)
		{
			line("Dozen: no graphics queue");
			return;
		}

		const float prio = 1.f;
		VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
		qci.queueFamilyIndex = family;
		qci.queueCount = 1;
		qci.pQueuePriorities = &prio;
		VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		dci.queueCreateInfoCount = 1;
		dci.pQueueCreateInfos = &qci;
		if (vkCreateDevice(pd, &dci, nullptr, &v.dev) != VK_SUCCESS)
		{
			line("Dozen: vkCreateDevice failed");
			return;
		}
		vkGetDeviceQueue(v.dev, family, 0, &v.queue);

		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		pci.queueFamilyIndex = family;
		VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandBufferCount = 1;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qpi.queryType = VK_QUERY_TYPE_OCCLUSION;
		qpi.queryCount = 1;
		if (vkCreateCommandPool(v.dev, &pci, nullptr, &v.pool) != VK_SUCCESS ||
			(cai.commandPool = v.pool, vkAllocateCommandBuffers(v.dev, &cai, &v.cmd) != VK_SUCCESS) ||
			vkCreateFence(v.dev, &fci, nullptr, &v.fence) != VK_SUCCESS ||
			vkCreateQueryPool(v.dev, &qpi, nullptr, &v.queries) != VK_SUCCESS ||
			!bind_buffer(pd, v.dev, 256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v.src, &v.src_mem) ||
			!bind_buffer(pd, v.dev, k_frame_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &v.dst, &v.dst_mem) ||
			vkMapMemory(v.dev, v.dst_mem, 0, VK_WHOLE_SIZE, 0, &v.mapped) != VK_SUCCESS)
		{
			line("Dozen: command, query or buffer setup failed");
			return;
		}

		VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		ii.imageType = VK_IMAGE_TYPE_2D;
		ii.format = VK_FORMAT_R8G8B8A8_UNORM;
		ii.extent = {k_width, k_height, 1};
		ii.mipLevels = 1;
		ii.arrayLayers = 1;
		ii.samples = VK_SAMPLE_COUNT_1_BIT;
		ii.tiling = VK_IMAGE_TILING_OPTIMAL;
		ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		VkMemoryRequirements req;
		VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		if (vkCreateImage(v.dev, &ii, nullptr, &v.image) != VK_SUCCESS ||
			(vkGetImageMemoryRequirements(v.dev, v.image, &req), ai.allocationSize = req.size,
				!find_memory(pd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &ai.memoryTypeIndex)) ||
			vkAllocateMemory(v.dev, &ai, nullptr, &v.image_mem) != VK_SUCCESS ||
			vkBindImageMemory(v.dev, v.image, v.image_mem, 0) != VK_SUCCESS)
		{
			line("Dozen: image setup failed");
			return;
		}

		measure("dozen", "fence signal + wait", [&] { return v.run(VK_NULL_HANDLE); });
		measure("dozen", "256 B buffer copy, wait, map", [&] {
			return v.submit([&] {
				const VkBufferCopy c{0, 0, 256};
				vkCmdCopyBuffer(v.cmd, v.src, v.dst, 1, &c);
			}) && v.read(256, false);
		});
		// RSX's way (VKQueryPool.cpp): the query in a submission, then vkGetQueryPoolResults after the fence.
		measure("dozen", "occlusion query, wait, get results", [&] {
			uint64_t result[2] = {};
			return v.submit([&] {
				vkCmdResetQueryPool(v.cmd, v.queries, 0, 1);
				vkCmdBeginQuery(v.cmd, v.queries, 0, 0);
				vkCmdEndQuery(v.cmd, v.queries, 0);
			}) && vkGetQueryPoolResults(v.dev, v.queries, 0, 1, sizeof(result), result, 8,
				VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS;
		});
		measure("dozen", "64x64 target region, wait, map", [&] {
			return v.submit([&] { v.clear_and_copy(k_tile, k_tile); }) && v.read(k_pitch * k_tile, false);
		});
		measure("dozen", "1280x720 frame, wait, copy out", [&] {
			return v.submit([&] { v.clear_and_copy(k_width, k_height); }) && v.read(k_frame_bytes, true);
		});
	}
}

// Runs the whole probe and returns the report (one line per result). Takes a second or two.
extern "C" const char* uwp_d3d12_probe_run()
{
	g_report.clear();
	line("D3D12 probe (uwp/d3d12/PLAN.md phase 0)");
	run_d3d12();
	run_dozen();
	return g_report.c_str();
}
