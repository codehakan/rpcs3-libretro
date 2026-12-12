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
#include <algorithm>
#include <string>
#include <vector>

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
		long long submit_qpc;         // when ExecuteCommandLists took it (QPC ticks), 0 if not seen
		unsigned long long cal_gpu, cal_cpu; // clock calibration taken at that submit (GPU ticks, QPC ticks)
		void* queue;                         // the queue it was executed on
		bool reported;
	};

	slot g_slots[k_slots];
	unsigned g_next_slot = 0;

	// list pointer -> slot it records into; open addressing, lists are few and live long
	constexpr unsigned k_lists = 1024;
	std::atomic<void*> g_list_keys[k_lists];
	std::atomic<int> g_list_slot[k_lists];
	std::atomic<int> g_list_closed[k_lists]; // the slot the list last closed, for ExecuteCommandLists

	std::mutex g_lock;
	bool g_enabled = false, g_patched = false, g_ready = false;
	std::string g_csv_path;
	std::FILE* g_csv = nullptr;

	ID3D12QueryHeap* g_heap = nullptr;
	ID3D12Resource* g_readback = nullptr;
	const unsigned long long* g_stamps = nullptr; // mapped readback, 2 per slot
	double g_ticks_per_us = 0;

	ID3D12GraphicsCommandListVtbl g_orig; // copy of the original entries
	ID3D12CommandQueue* g_queue = nullptr; // Dozen's direct queue, for clock calibration
	decltype(ID3D12CommandQueueVtbl::ExecuteCommandLists) g_orig_execute = nullptr;
	double g_qpc_per_us = 0;

	std::atomic<int>* closed_entry(void* list);

	// Queue-level traffic per window: lists executed, waits enqueued and how many of them had to block (the fence
	// was behind at enqueue), and for those, how long until some queue enqueued the matching Signal on the CPU.
	struct queue_stat
	{
		void* queue;
		std::atomic<unsigned> lists, waits, blocking, signals;
	};
	queue_stat g_qstats[8];
	std::atomic<unsigned> g_qstat_count{0};
	decltype(ID3D12CommandQueueVtbl::Wait) g_orig_wait = nullptr;
	decltype(ID3D12CommandQueueVtbl::Signal) g_orig_signal = nullptr;

	queue_stat* qstat(void* q)
	{
		const unsigned n = g_qstat_count.load();
		for (unsigned i = 0; i < n; i++)
			if (g_qstats[i].queue == q)
				return &g_qstats[i];
		std::lock_guard lock(g_lock);
		for (unsigned i = 0; i < g_qstat_count.load(); i++)
			if (g_qstats[i].queue == q)
				return &g_qstats[i];
		if (g_qstat_count.load() >= 8)
			return nullptr;
		queue_stat& s = g_qstats[g_qstat_count.load()];
		s.queue = q;
		g_qstat_count++;
		return &s;
	}

	// Blocking waits: fence and value, enqueue time; matched by a later Signal of that fence to >= value
	struct pending_wait
	{
		void* fence;
		UINT64 value;
		long long at;
		void* queue;
	};
	std::mutex g_wait_lock;
	std::vector<pending_wait> g_pending;
	std::vector<double> g_wait_lags;      // us from a blocking wait's enqueue to its signal's enqueue
	std::atomic<unsigned> g_unmatched{0}; // blocking waits whose signal never came through a hooked queue

	long long qpc_now()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	HRESULT STDMETHODCALLTYPE h_wait(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v)
	{
		if (queue_stat* st = qstat(q))
		{
			st->waits++;
			if (f && f->lpVtbl->GetCompletedValue(f) < v)
			{
				st->blocking++;
				std::lock_guard lock(g_wait_lock);
				if (g_pending.size() < 4096)
					g_pending.push_back({f, v, qpc_now(), q});
			}
		}
		return g_orig_wait(q, f, v);
	}

	HRESULT STDMETHODCALLTYPE h_signal(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v)
	{
		if (queue_stat* st = qstat(q))
			st->signals++;
		{
			std::lock_guard lock(g_wait_lock);
			if (!g_pending.empty())
			{
				const long long now = qpc_now();
				for (std::size_t i = 0; i < g_pending.size();)
					if (g_pending[i].fence == f && v >= g_pending[i].value)
					{
						if (g_qpc_per_us > 0 && g_wait_lags.size() < 65536)
							g_wait_lags.push_back((now - g_pending[i].at) / g_qpc_per_us);
						g_pending[i] = g_pending.back();
						g_pending.pop_back();
					}
					else
						i++;
			}
		}
		return g_orig_signal(q, f, v);
	}

	void STDMETHODCALLTYPE h_execute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
	{
		if (queue_stat* st = qstat(q))
			st->lists += n;
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		// Calibrated at every submit: the GPU clock and QPC drift apart by tens of microseconds a second here
		UINT64 cg = 0, cc = 0;
		if (g_ready && g_queue)
			g_queue->lpVtbl->GetClockCalibration(g_queue, &cg, &cc);
		if (g_ready)
			for (UINT k = 0; k < n; k++)
				if (auto* c = closed_entry(lists[k]); c)
					if (const int i = c->load(); i >= 0)
						g_slots[i].submit_qpc = t.QuadPart, g_slots[i].cal_gpu = cg, g_slots[i].cal_cpu = cc, g_slots[i].queue = q;
		g_orig_execute(q, n, lists);
	}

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
				g_list_closed[i].store(-1);
				g_list_keys[i].store(list, std::memory_order_release);
				return reinterpret_cast<int*>(&g_list_slot[i]);
			}
		}
		return nullptr;
	}

	std::atomic<int>* closed_entry(void* list)
	{
		if (int* s = find(list, false))
			return &g_list_closed[reinterpret_cast<std::atomic<int>*>(s) - g_list_slot];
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
				if (auto* c = closed_entry(list))
					c->store(static_cast<int>(i));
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
		if (g_queue) // Dozen's, taken when the device made it; otherwise a short-lived one of our own
			g_queue->lpVtbl->GetTimestampFrequency(g_queue, &freq);
		void* mapped = nullptr;
		const bool ok =
			SUCCEEDED(dev->lpVtbl->CreateQueryHeap(dev, &qd, IID_ID3D12QueryHeap, reinterpret_cast<void**>(&g_heap))) &&
			SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
				IID_ID3D12Resource, reinterpret_cast<void**>(&g_readback))) &&
			SUCCEEDED(g_readback->lpVtbl->Map(g_readback, 0, nullptr, &mapped)) &&
			(freq || (SUCCEEDED(dev->lpVtbl->CreateCommandQueue(dev, &cq, IID_ID3D12CommandQueue, reinterpret_cast<void**>(&queue))) &&
				SUCCEEDED(queue->lpVtbl->GetTimestampFrequency(queue, &freq)))) && freq;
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

// From uwp_d3d12_watch.cpp for every command queue the device creates: the first direct one is Dozen's
extern "C" void uwp_gpu_profile_queue_created(void* obj)
{
	// No g_lock here: make_resources() creates a queue of its own while holding it, and that lands here too.
	auto* q = static_cast<ID3D12CommandQueue*>(obj);
	static std::atomic<bool> taken{false};
	if (!g_enabled || taken.load())
		return;
	D3D12_COMMAND_QUEUE_DESC d;
	q->lpVtbl->GetDesc(q, &d);
	if (d.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || taken.exchange(true))
		return;
	// Kept alive: the first direct queue can be a short-lived one (the calibration and the timestamp rate are
	// the same on every direct queue of the device; ExecuteCommandLists is hooked for all of them).
	q->lpVtbl->AddRef(q);
	g_queue = q;
	g_orig_execute = q->lpVtbl->ExecuteCommandLists;
	patch(reinterpret_cast<void**>(&q->lpVtbl->ExecuteCommandLists), reinterpret_cast<void*>(&h_execute));
	g_orig_wait = q->lpVtbl->Wait;
	g_orig_signal = q->lpVtbl->Signal;
	patch(reinterpret_cast<void**>(&q->lpVtbl->Wait), reinterpret_cast<void*>(&h_wait));
	patch(reinterpret_cast<void**>(&q->lpVtbl->Signal), reinterpret_cast<void*>(&h_signal));
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	g_qpc_per_us = f.QuadPart / 1e6;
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
	// GPU clock -> QPC: queue delay = when the GPU started the list minus when ExecuteCommandLists took it
	UINT64 cal_gpu = 0, cal_cpu = 0;
	const bool calibrated = g_queue && g_qpc_per_us > 0 && SUCCEEDED(g_queue->lpVtbl->GetClockCalibration(g_queue, &cal_gpu, &cal_cpu));
	std::vector<double> delays, execs;
	struct per_queue { void* q; std::vector<double> delays; double gpu_us; unsigned lists; };
	std::vector<per_queue> pq;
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
		execs.push_back(us);
		if (s.submit_qpc && s.cal_cpu)
		{
			const double start_qpc = static_cast<double>(s.cal_cpu) + (static_cast<double>(t0) - static_cast<double>(s.cal_gpu)) / g_ticks_per_us * g_qpc_per_us;
			const double d = (start_qpc - static_cast<double>(s.submit_qpc)) / g_qpc_per_us;
			delays.push_back(d);
			auto it = std::find_if(pq.begin(), pq.end(), [&](const per_queue& e) { return e.q == s.queue; });
			if (it == pq.end())
				it = pq.insert(pq.end(), per_queue{s.queue, {}, 0, 0});
			it->delays.push_back(d), it->gpu_us += us, it->lists++;
		}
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
	const auto pct = [](std::vector<double>& v, double p) { return v.empty() ? 0. : v[std::min(v.size() - 1, static_cast<std::size_t>(v.size() * p))]; };
	std::sort(delays.begin(), delays.end());
	std::sort(execs.begin(), execs.end());
	double delay_sum = 0;
	for (double d : delays)
		delay_sum += d;
	if (n > 0 && static_cast<std::size_t>(n) < size)
		n += std::snprintf(out + n, size - n, " | per list: GPU start after submit median %.0f us, p90 %.0f us, mean %.0f us (%zu lists%s); GPU run median %.0f us, p90 %.0f us",
			pct(delays, .5), pct(delays, .9), delays.empty() ? 0. : delay_sum / delays.size(), delays.size(), calibrated ? "" : ", no clock calibration",
			pct(execs, .5), pct(execs, .9));
	for (per_queue& e : pq)
	{
		std::sort(e.delays.begin(), e.delays.end());
		int qi = -1;
		for (unsigned i = 0; i < g_qstat_count.load(); i++)
			if (g_qstats[i].queue == e.q)
				qi = static_cast<int>(i);
		if (n > 0 && static_cast<std::size_t>(n) < size)
			n += std::snprintf(out + n, size - n, " | queue %d timed: %.1f lists/frame, GPU %.2f ms/frame, start after submit median %.0f us, p90 %.0f us, max %.0f us",
				qi, e.lists / fr, e.gpu_us / fr / 1000., pct(e.delays, .5), pct(e.delays, .9), e.delays.empty() ? 0. : e.delays.back());
	}
	// Queues: lists, waits (blocking), signals per frame each; then the blocking waits' lag to their signal
	for (unsigned i = 0; i < g_qstat_count.load() && n > 0 && static_cast<std::size_t>(n) < size; i++)
	{
		queue_stat& q = g_qstats[i];
		n += std::snprintf(out + n, size - n, " | queue %u: %.1f lists, %.1f waits (%.1f blocking), %.1f signals per frame", i,
			q.lists.exchange(0) / fr, q.waits.exchange(0) / fr, q.blocking.exchange(0) / fr, q.signals.exchange(0) / fr);
	}
	{
		std::lock_guard wl(g_wait_lock);
		std::sort(g_wait_lags.begin(), g_wait_lags.end());
		if (n > 0 && static_cast<std::size_t>(n) < size)
			n += std::snprintf(out + n, size - n, " | blocking waits signalled after: median %.0f us, p90 %.0f us, max %.0f us (%zu), still pending %zu",
				pct(g_wait_lags, .5), pct(g_wait_lags, .9), g_wait_lags.empty() ? 0. : g_wait_lags.back(), g_wait_lags.size(), g_pending.size());
		g_wait_lags.clear();
	}
}
