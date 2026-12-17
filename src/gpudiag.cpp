// Diagnostics for lost GPU devices: see gpudiag.h.
#include "gpudiag.h"
#include "log.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace rs::gpudiag
{
	namespace
	{
		struct Entry
		{
			DWORD tick = 0, thread = 0;
			Op op = Op::Count;
			const void* queue = nullptr;
			const void* object = nullptr;
			std::uint64_t value = 0, completed = 0;
			unsigned extra = 0;
		};
		constexpr unsigned kRing = 256;   // a few seconds of submissions
		Entry g_ring[kRing];
		unsigned g_ringNext = 0;          // total entries written (index = next % kRing)
		SRWLOCK g_ringLock = SRWLOCK_INIT;
		std::atomic<unsigned> g_counts[static_cast<int>(Op::Count)];

		const char* OpName(Op op)
		{
			switch (op) {
			case Op::OverlayFrame: return "overlay frame";
			case Op::DepthCopy: return "depth copy";
			case Op::NativeTerrain: return "native terrain";
			case Op::PassThrough: return "present passed through";
			case Op::Refused: return "queue refused";
			case Op::Init: return "overlay init";
			case Op::Reset: return "overlay reset";
			default: return "?";
			}
		}

		// D3D12_AUTO_BREADCRUMB_OP names (the number is logged as well, so a newer SDK value is still readable).
		const char* BreadcrumbName(unsigned op)
		{
			static const char* const kNames[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect", "Dispatch",
				"CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView", "ClearUnorderedAccessView",
				"ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission", "EndSubmission", "DecodeFrame",
				"ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64", "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1",
				"SetProtectedResourceSession", "DecodeFrame2", "ProcessFrames1", "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
				"CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion", "ResolveMotionVectorHeap",
				"SetPipelineState1", "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh", "EncodeFrame", "ResolveEncoderOutputMetadata" };
			return op < sizeof(kNames) / sizeof(kNames[0]) ? kNames[op] : "?";
		}

		// A debug name as ASCII (anything else becomes '?'), "(unnamed)" when there is none.
		void Ascii(const wchar_t* w, const char* a, char* out, size_t size)
		{
			size_t i = 0;
			if (w) for (; w[i] && i + 1 < size; ++i) out[i] = w[i] < 0x80 ? static_cast<char>(w[i]) : '?';
			else if (a) for (; a[i] && i + 1 < size; ++i) out[i] = a[i];
			out[i] = 0;
			if (!i) snprintf(out, size, "(unnamed)");
		}
		bool Ours(const char* name) { return std::strncmp(name, "OutpostResourceMap", 18) == 0; }

		void LogRing()
		{
			Entry copy[kRing];
			unsigned total;
			AcquireSRWLockShared(&g_ringLock);
			total = g_ringNext;
			for (unsigned i = 0; i < kRing; ++i) copy[i] = g_ring[i];
			ReleaseSRWLockShared(&g_ringLock);
			const unsigned n = total < kRing ? total : kRing;
			const DWORD now = GetTickCount();
			Log("gpu diag: the mod's last %u GPU events (of %u), oldest first; age in ms before this report:", n, total);
			for (unsigned k = 0; k < n; ++k) {
				const Entry& e = copy[(total - n + k) % kRing];
				Log("gpu diag:   -%5lu ms thread %5lu %-24s queue %p object %p value %llu completed %llu extra %u", now - e.tick, e.thread, OpName(e.op),
					e.queue, e.object, static_cast<unsigned long long>(e.value), static_cast<unsigned long long>(e.completed), e.extra);
			}
		}

		void LogDred(ID3D12Device* dev)
		{
			ID3D12DeviceRemovedExtendedData* dred = nullptr;
			if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dred))) || !dred) { Log("gpu diag: DRED interface unavailable"); return; }
			D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
			HRESULT hr = dred->GetAutoBreadcrumbsOutput(&crumbs);
			if (FAILED(hr)) Log("gpu diag: DRED breadcrumbs unavailable (0x%08lX): DRED is off for this device (it was created before the plugin loaded?)", static_cast<unsigned long>(hr));
			else {
				int nodes = 0, done = 0, notStarted = 0, running = 0, logged = 0;
				for (const D3D12_AUTO_BREADCRUMB_NODE* n = crumbs.pHeadAutoBreadcrumbNode; n && nodes < 100000; n = n->pNext, ++nodes) {
					const UINT count = n->BreadcrumbCount;
					const UINT last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
					char list[96], queue[96];
					Ascii(n->pCommandListDebugNameW, n->pCommandListDebugNameA, list, sizeof(list));
					Ascii(n->pCommandQueueDebugNameW, n->pCommandQueueDebugNameA, queue, sizeof(queue));
					const bool ours = Ours(list);
					if (last >= count) ++done; else if (last == 0) ++notStarted; else ++running;
					const bool interesting = (last > 0 && last < count) || ours;
					if (!interesting || logged >= 40) continue;
					++logged;
					Log("gpu diag: DRED list '%s' %p on queue '%s' %p: %u of %u operations done%s%s", list, static_cast<void*>(n->pCommandList), queue,
						static_cast<void*>(n->pCommandQueue), last, count, last > 0 && last < count ? " <- RUNNING when the device was lost" : last >= count ? " (finished)" : " (not started)",
						ours ? " <- the mod's" : "");
					if (n->pCommandHistory && count) {
						const UINT from = last >= 3 ? last - 3 : 0, to = last + 3 < count ? last + 3 : count - 1;
						for (UINT i = from; i <= to; ++i)
							Log("gpu diag:     op %u: %s (%u)%s", i, BreadcrumbName(static_cast<unsigned>(n->pCommandHistory[i])), static_cast<unsigned>(n->pCommandHistory[i]),
								i == last ? " <- next to run" : "");
					}
				}
				Log("gpu diag: DRED breadcrumbs: %d command lists (%d finished, %d running, %d not started)", nodes, done, running, notStarted);
			}
			D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
			hr = dred->GetPageFaultAllocationOutput(&fault);
			if (FAILED(hr)) Log("gpu diag: DRED page-fault data unavailable (0x%08lX)", static_cast<unsigned long>(hr));
			else {
				Log("gpu diag: DRED page fault at GPU address 0x%016llX%s", static_cast<unsigned long long>(fault.PageFaultVA), fault.PageFaultVA ? "" : " (none: not a page fault)");
				auto list = [](const D3D12_DRED_ALLOCATION_NODE* n, const char* what) {
					for (int i = 0; n && i < 24; n = n->pNext, ++i) {
						char name[96];
						Ascii(n->ObjectNameW, n->ObjectNameA, name, sizeof(name));
						Log("gpu diag:   %s allocation at the address: '%s' (type %d)%s", what, name, static_cast<int>(n->AllocationType), Ours(name) ? " <- the mod's" : "");
					}
				};
				list(fault.pHeadExistingAllocationNode, "existing");
				list(fault.pHeadRecentFreedAllocationNode, "recently freed");
			}
			dred->Release();
		}

		// The watch: our own fence, which completes (at UINT64_MAX) only when the device is removed.
		HANDLE g_wait = nullptr, g_event = nullptr;
		ID3D12Device* g_watchDev = nullptr;
		ID3D12Fence* g_watchFence = nullptr;
		std::atomic<ID3D12Device*> g_reported{ nullptr };   // identity of the device already reported

		VOID CALLBACK OnRemoved(PVOID context, BOOLEAN)
		{
			ReportRemoval(static_cast<ID3D12Device*>(context), "removal watch");
		}
	}

	void Note(Op op, const void* queue, const void* object, std::uint64_t value, std::uint64_t completed, unsigned extra)
	{
		if (op >= Op::Count) return;
		g_counts[static_cast<int>(op)].fetch_add(1, std::memory_order_relaxed);
		const DWORD tick = GetTickCount(), thread = GetCurrentThreadId();
		AcquireSRWLockExclusive(&g_ringLock);
		g_ring[g_ringNext++ % kRing] = Entry{ tick, thread, op, queue, object, value, completed, extra };
		ReleaseSRWLockExclusive(&g_ringLock);
	}

	void EnableDred()
	{
		ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
		const HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&settings));
		if (FAILED(hr) || !settings) { Log("gpu diag: DRED could not be switched on (0x%08lX)", static_cast<unsigned long>(hr)); return; }
		settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
		settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
		settings->Release();
		Log("gpu diag: DRED breadcrumbs and page-fault reporting switched on; applies to devices created from now on");
	}

	void Watch(ID3D12Device* dev)
	{
		Unwatch();
		if (!dev) return;
		ID3D12Fence* fence = nullptr;
		if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) { Log("gpu diag: removal watch unavailable (fence)"); return; }
		fence->SetName(L"OutpostResourceMap removal watch fence");
		HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		HANDLE wait = nullptr;
		if (!event || FAILED(fence->SetEventOnCompletion(UINT64_MAX, event))
			|| !RegisterWaitForSingleObject(&wait, event, OnRemoved, dev, INFINITE, WT_EXECUTEONLYONCE | WT_EXECUTELONGFUNCTION)) {
			Log("gpu diag: removal watch unavailable");
			fence->Release();   // before the event is closed, so the runtime can no longer signal it
			if (event) CloseHandle(event);
			return;
		}
		dev->AddRef();
		g_watchDev = dev; g_watchFence = fence; g_event = event; g_wait = wait;
		g_reported.store(nullptr);
		Log("gpu diag: watching device %p for removal", static_cast<void*>(dev));
	}

	void Unwatch()
	{
		if (g_wait) { UnregisterWaitEx(g_wait, INVALID_HANDLE_VALUE); g_wait = nullptr; }   // waits for a running report
		if (g_watchFence) { g_watchFence->Release(); g_watchFence = nullptr; }
		if (g_event) { CloseHandle(g_event); g_event = nullptr; }
		if (g_watchDev) { g_watchDev->Release(); g_watchDev = nullptr; }
	}

	void ReportRemoval(ID3D12Device* dev, const char* foundBy)
	{
		if (!dev) return;
		ID3D12Device* expected = nullptr;
		if (!g_reported.compare_exchange_strong(expected, dev) && expected == dev) return;   // this device was reported already
		g_reported.store(dev);
		const HRESULT reason = dev->GetDeviceRemovedReason();
		const char* name = reason == DXGI_ERROR_DEVICE_HUNG ? "DEVICE_HUNG" : reason == DXGI_ERROR_DEVICE_REMOVED ? "DEVICE_REMOVED" : reason == DXGI_ERROR_DEVICE_RESET ? "DEVICE_RESET"
			: reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "DRIVER_INTERNAL_ERROR" : reason == DXGI_ERROR_INVALID_CALL ? "INVALID_CALL" : reason == static_cast<HRESULT>(0x887A002B) ? "ACCESS_DENIED"
			: reason == S_OK ? "not removed" : "other";
		Log("gpu diag: GPU DEVICE %p REMOVED, reason 0x%08lX (%s); found by %s on thread %lu", static_cast<void*>(dev), static_cast<unsigned long>(reason), name, foundBy, GetCurrentThreadId());
		LogRing();
		LogDred(dev);
		Log("gpu diag: end of the removal report");
	}

	void Tick()
	{
		if (!VerboseLogsEnabled()) return;
		static DWORD last = 0;
		static unsigned prev[static_cast<int>(Op::Count)]{};
		const DWORD now = GetTickCount();
		if (last && now - last < 10000) return;
		last = now;
		unsigned cur[static_cast<int>(Op::Count)];
		for (int i = 0; i < static_cast<int>(Op::Count); ++i) cur[i] = g_counts[i].load(std::memory_order_relaxed);
		auto d = [&](Op op) { const int i = static_cast<int>(op); return cur[i] - prev[i]; };
		Log("gpu diag: last 10 s: %u overlay frames drawn, %u depth copies, %u native terrain draws, %u presents passed through, %u refusals",
			d(Op::OverlayFrame), d(Op::DepthCopy), d(Op::NativeTerrain), d(Op::PassThrough), d(Op::Refused));
		for (int i = 0; i < static_cast<int>(Op::Count); ++i) prev[i] = cur[i];
	}
}
