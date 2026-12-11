// GPU time of the Direct3D 12 command lists Dozen records, for uwp/d3d12/PLAN.md (whether the GPU work Dozen
// generates is what makes heavy games slow). Enabled with rpcs3_xbox_perf_log; temporary like that option.
//
// uwp_d3d12_watch.cpp hands over every command list created on the device. The first one gets its vtable
// patched (all lists of the class share it): Reset writes a GPU timestamp at the start of the list, Close one at
// the end and resolves both into a readback buffer; the commands in between are counted by kind. Every 10 s the
// RSX thread's performance window asks for a report: the lists the GPU has finished are summed up, and each
// one is written as a CSV row (GPU microseconds, then the counts) to fit a cost per kind of command offline.

#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace
{
	enum op : unsigned
	{
		op_draw, op_draw_indexed, op_dispatch, op_indirect, op_copy_buffer, op_copy_texture, op_copy_resource, op_resolve,
		op_clear_rtv, op_clear_dsv, op_clear_uav, op_barriers, op_query_begin, op_query_resolve, op_pso, op_rt_set,
		op_count
	};

	const char* const op_names[op_count] = {
		"draws", "indexed draws", "dispatches", "indirect", "buffer copies", "texture copies", "resource copies", "MSAA resolves",
		"RT clears", "depth clears", "UAV clears", "barriers", "queries", "query resolves", "PSO binds", "RT binds",
	};

	constexpr unsigned k_slots = 16384;

	struct slot
	{
		unsigned counts[op_count];
		unsigned long long closed_us; // 0 while recording
		bool reported;
	};

	slot g_slots[k_slots];
	unsigned g_next_slot = 0;

	// list pointer -> slot it records into; open addressing, lists are few and live long
	constexpr unsigned k_lists = 1024;
	std::atomic<void*> g_list_keys[k_lists];
	std::atomic<int> g_list_slot[k_lists];

	std::mutex g_lock;
	bool g_enabled = false, g_patched = false, g_ready = false;
	std::string g_csv_path;
	std::FILE* g_csv = nullptr;

	ID3D12QueryHeap* g_heap = nullptr;
	ID3D12Resource* g_readback = nullptr;
	const unsigned long long* g_stamps = nullptr; // mapped readback, 2 per slot
	double g_ticks_per_us = 0;

	ID3D12GraphicsCommandListVtbl g_orig; // copy of the original entries

	unsigned long long now_us()
	{
		LARGE_INTEGER t, f;
		QueryPerformanceCounter(&t);
		QueryPerformanceFrequency(&f);
		return static_cast<unsigned long long>(t.QuadPart * 1e6 / f.QuadPart);
	}

	unsigned hash(void* p) { return static_cast<unsigned>((reinterpret_cast<std::uintptr_t>(p) >> 4) * 2654435761u) % k_lists; }

	int* find(void* list, bool insert)
	{
		for (unsigned i = hash(list), n = 0; n < k_lists; i = (i + 1) % k_lists, n++)
		{
			void* k = g_list_keys[i].load(std::memory_order_acquire);
			if (k == list)
				return reinterpret_cast<int*>(&g_list_slot[i]);
			if (!k)
			{
				if (!insert)
					return nullptr;
				g_list_slot[i].store(-1);
				g_list_keys[i].store(list, std::memory_order_release);
				return reinterpret_cast<int*>(&g_list_slot[i]);
			}
		}
		return nullptr;
	}

	void count(ID3D12GraphicsCommandList* list, op o, unsigned n = 1)
	{
		if (int* s = find(list, false); s && *s >= 0)
			g_slots[*s].counts[o] += n;
	}

	// Starts a slot for a list that begins recording (direct lists only: copy queues have no timestamps here)
	void begin(ID3D12GraphicsCommandList* list)
	{
		if (!g_ready || g_orig.GetType(list) != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return;
		std::lock_guard lock(g_lock);
		int* s = find(list, true);
		if (!s)
			return;
		const unsigned i = g_next_slot++ % k_slots;
		std::memset(&g_slots[i], 0, sizeof(slot));
		*s = static_cast<int>(i);
		g_orig.EndQuery(list, g_heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * i);
	}

	HRESULT STDMETHODCALLTYPE h_reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso)
	{
		const HRESULT hr = g_orig.Reset(list, alloc, pso);
		if (SUCCEEDED(hr))
			begin(list);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_close(ID3D12GraphicsCommandList* list)
	{
		if (g_ready)
		{
			std::lock_guard lock(g_lock);
			if (int* s = find(list, false); s && *s >= 0)
			{
				const unsigned i = static_cast<unsigned>(*s);
				g_orig.EndQuery(list, g_heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * i + 1);
				g_orig.ResolveQueryData(list, g_heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * i, 2, g_readback, 16ull * i);
				g_slots[i].closed_us = now_us();
				*s = -1;
			}
		}
		return g_orig.Close(list);
	}

	void STDMETHODCALLTYPE h_draw(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, UINT d) { count(l, op_draw); g_orig.DrawInstanced(l, a, b, c, d); }
	void STDMETHODCALLTYPE h_draw_indexed(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, INT d, UINT e) { count(l, op_draw_indexed); g_orig.DrawIndexedInstanced(l, a, b, c, d, e); }
	void STDMETHODCALLTYPE h_dispatch(ID3D12GraphicsCommandList* l, UINT x, UINT y, UINT z) { count(l, op_dispatch); g_orig.Dispatch(l, x, y, z); }
	void STDMETHODCALLTYPE h_copy_buffer(ID3D12GraphicsCommandList* l, ID3D12Resource* d, UINT64 doff, ID3D12Resource* s, UINT64 soff, UINT64 n)
	{
		count(l, op_copy_buffer);
		g_orig.CopyBufferRegion(l, d, doff, s, soff, n);
	}
	void STDMETHODCALLTYPE h_copy_texture(ID3D12GraphicsCommandList* l, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* box)
	{
		count(l, op_copy_texture);
		g_orig.CopyTextureRegion(l, d, x, y, z, s, box);
	}
	void STDMETHODCALLTYPE h_copy_resource(ID3D12GraphicsCommandList* l, ID3D12Resource* d, ID3D12Resource* s) { count(l, op_copy_resource); g_orig.CopyResource(l, d, s); }
	void STDMETHODCALLTYPE h_resolve(ID3D12GraphicsCommandList* l, ID3D12Resource* d, UINT ds, ID3D12Resource* s, UINT ss, DXGI_FORMAT f)
	{
		count(l, op_resolve);
		g_orig.ResolveSubresource(l, d, ds, s, ss, f);
	}
	void STDMETHODCALLTYPE h_barrier(ID3D12GraphicsCommandList* l, UINT n, const D3D12_RESOURCE_BARRIER* b) { count(l, op_barriers, n); g_orig.ResourceBarrier(l, n, b); }
	void STDMETHODCALLTYPE h_clear_dsv(ID3D12GraphicsCommandList* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT n, const D3D12_RECT* r)
	{
		count(l, op_clear_dsv);
		g_orig.ClearDepthStencilView(l, h, f, d, s, n, r);
	}
	void STDMETHODCALLTYPE h_clear_rtv(ID3D12GraphicsCommandList* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n, const D3D12_RECT* r)
	{
		count(l, op_clear_rtv);
		g_orig.ClearRenderTargetView(l, h, c, n, r);
	}
	void STDMETHODCALLTYPE h_clear_uav_u(ID3D12GraphicsCommandList* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const UINT v[4], UINT n, const D3D12_RECT* rc)
	{
		count(l, op_clear_uav);
		g_orig.ClearUnorderedAccessViewUint(l, g, c, r, v, n, rc);
	}
	void STDMETHODCALLTYPE h_clear_uav_f(ID3D12GraphicsCommandList* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const FLOAT v[4], UINT n, const D3D12_RECT* rc)
	{
		count(l, op_clear_uav);
		g_orig.ClearUnorderedAccessViewFloat(l, g, c, r, v, n, rc);
	}
	void STDMETHODCALLTYPE h_begin_query(ID3D12GraphicsCommandList* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) { count(l, op_query_begin); g_orig.BeginQuery(l, h, t, i); }
	void STDMETHODCALLTYPE h_resolve_query(ID3D12GraphicsCommandList* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i, UINT n, ID3D12Resource* d, UINT64 off)
	{
		count(l, op_query_resolve);
		g_orig.ResolveQueryData(l, h, t, i, n, d, off);
	}
	void STDMETHODCALLTYPE h_pso(ID3D12GraphicsCommandList* l, ID3D12PipelineState* p) { count(l, op_pso); g_orig.SetPipelineState(l, p); }
	void STDMETHODCALLTYPE h_rt(ID3D12GraphicsCommandList* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* r, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* d)
	{
		count(l, op_rt_set);
		g_orig.OMSetRenderTargets(l, n, r, single, d);
	}
	void STDMETHODCALLTYPE h_indirect(ID3D12GraphicsCommandList* l, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co)
	{
		count(l, op_indirect);
		g_orig.ExecuteIndirect(l, s, n, a, ao, c, co);
	}

	bool patch(void** entry, void* fn)
	{
		DWORD old;
		if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old))
			return false;
		*entry = fn;
		VirtualProtect(entry, sizeof(void*), old, &old);
		return true;
	}

	// Query heap, readback buffer and the GPU timestamp rate, on the device the lists belong to
	bool make_resources(ID3D12GraphicsCommandList* list)
	{
		ID3D12Device* dev = nullptr;
		if (FAILED(list->lpVtbl->GetDevice(list, IID_ID3D12Device, reinterpret_cast<void**>(&dev))) || !dev)
			return false;
		D3D12_QUERY_HEAP_DESC qd{};
		qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qd.Count = 2 * k_slots;
		D3D12_HEAP_PROPERTIES hp{};
		hp.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = 16ull * k_slots;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		D3D12_COMMAND_QUEUE_DESC cq{};
		cq.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		ID3D12CommandQueue* queue = nullptr;
		UINT64 freq = 0;
		void* mapped = nullptr;
		const bool ok =
			SUCCEEDED(dev->lpVtbl->CreateQueryHeap(dev, &qd, IID_ID3D12QueryHeap, reinterpret_cast<void**>(&g_heap))) &&
			SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
				IID_ID3D12Resource, reinterpret_cast<void**>(&g_readback))) &&
			SUCCEEDED(g_readback->lpVtbl->Map(g_readback, 0, nullptr, &mapped)) &&
			SUCCEEDED(dev->lpVtbl->CreateCommandQueue(dev, &cq, IID_ID3D12CommandQueue, reinterpret_cast<void**>(&queue))) &&
			SUCCEEDED(queue->lpVtbl->GetTimestampFrequency(queue, &freq)) && freq;
		if (queue)
			queue->lpVtbl->Release(queue);
		dev->lpVtbl->Release(dev);
		if (!ok)
			return false;
		g_stamps = static_cast<const unsigned long long*>(mapped);
		g_ticks_per_us = freq / 1e6;
		return true;
	}
}

extern "C" void uwp_gpu_profile_enable(const char* csv_path)
{
	std::lock_guard lock(g_lock);
	g_enabled = true;
	g_csv_path = csv_path ? csv_path : "";
}

// From uwp_d3d12_watch.cpp for every command list the device creates; open = created recording (CreateCommandList)
extern "C" void uwp_gpu_profile_list_created(void* obj, int open)
{
	auto* list = static_cast<ID3D12GraphicsCommandList*>(obj);
	{
		std::lock_guard lock(g_lock);
		if (!g_enabled)
			return;
		if (!g_patched)
		{
			g_patched = true;
			ID3D12GraphicsCommandListVtbl* vt = list->lpVtbl;
			g_orig = *vt;
			if (!make_resources(list))
				return;
			auto hook = [&](auto& member, auto fn) { patch(reinterpret_cast<void**>(&member), reinterpret_cast<void*>(fn)); };
			hook(vt->Reset, &h_reset);
			hook(vt->Close, &h_close);
			hook(vt->DrawInstanced, &h_draw);
			hook(vt->DrawIndexedInstanced, &h_draw_indexed);
			hook(vt->Dispatch, &h_dispatch);
			hook(vt->CopyBufferRegion, &h_copy_buffer);
			hook(vt->CopyTextureRegion, &h_copy_texture);
			hook(vt->CopyResource, &h_copy_resource);
			hook(vt->ResolveSubresource, &h_resolve);
			hook(vt->ResourceBarrier, &h_barrier);
			hook(vt->ClearDepthStencilView, &h_clear_dsv);
			hook(vt->ClearRenderTargetView, &h_clear_rtv);
			hook(vt->ClearUnorderedAccessViewUint, &h_clear_uav_u);
			hook(vt->ClearUnorderedAccessViewFloat, &h_clear_uav_f);
			hook(vt->BeginQuery, &h_begin_query);
			hook(vt->ResolveQueryData, &h_resolve_query);
			hook(vt->SetPipelineState, &h_pso);
			hook(vt->OMSetRenderTargets, &h_rt);
			hook(vt->ExecuteIndirect, &h_indirect);
			g_ready = true;
			if (!g_csv_path.empty())
				g_csv = std::fopen(g_csv_path.c_str(), "w");
			if (g_csv)
			{
				std::fputs("gpu_us", g_csv);
				for (const char* n : op_names)
					std::fprintf(g_csv, ",%s", n);
				std::fputc('\n', g_csv);
			}
		}
	}
	if (open)
		begin(list);
}

// Every 10 s (the RSX performance window): sums the lists the GPU has finished. secs is the window's length.
extern "C" void uwp_gpu_profile_report(char* out, std::size_t size, double secs, unsigned frames)
{
	std::lock_guard lock(g_lock);
	if (!g_ready)
	{
		std::snprintf(out, size, "GPU profile: not active (no command list seen)");
		return;
	}
	const unsigned long long done_before = now_us() - 500'000; // closed half a second ago: executed by now
	unsigned long long counts[op_count] = {};
	double gpu_us = 0, gpu_us_no_draw = 0, longest = 0;
	unsigned lists = 0, lists_no_draw = 0;
	for (unsigned i = 0; i < k_slots; i++)
	{
		slot& s = g_slots[i];
		if (!s.closed_us || s.reported || s.closed_us > done_before)
			continue;
		s.reported = true;
		const unsigned long long t0 = g_stamps[2 * i], t1 = g_stamps[2 * i + 1];
		if (t1 <= t0)
			continue;
		const double us = (t1 - t0) / g_ticks_per_us;
		if (us > 1e6) // not a timestamp pair of this run
			continue;
		lists++;
		gpu_us += us;
		longest = us > longest ? us : longest;
		const bool draws = s.counts[op_draw] + s.counts[op_draw_indexed] + s.counts[op_indirect];
		if (!draws)
			lists_no_draw++, gpu_us_no_draw += us;
		for (unsigned k = 0; k < op_count; k++)
			counts[k] += s.counts[k];
		if (g_csv)
		{
			std::fprintf(g_csv, "%.1f", us);
			for (unsigned k = 0; k < op_count; k++)
				std::fprintf(g_csv, ",%u", s.counts[k]);
			std::fputc('\n', g_csv);
		}
	}
	if (g_csv)
		std::fflush(g_csv);
	const double fr = frames ? frames : 1;
	int n = std::snprintf(out, size, "GPU busy %.0f%% of %.1f s, %.2f ms/frame in %.1f lists/frame (longest list %.2f ms); lists without draws %.2f ms/frame (%.1f lists); per frame:",
		secs > 0 ? 100. * gpu_us / (secs * 1e6) : 0., secs, gpu_us / fr / 1000., lists / fr, longest / 1000., gpu_us_no_draw / fr / 1000., lists_no_draw / fr);
	for (unsigned k = 0; k < op_count && n > 0 && static_cast<std::size_t>(n) < size; k++)
		if (counts[k])
			n += std::snprintf(out + n, size - n, " %s %.1f,", op_names[k], counts[k] / fr);
}
