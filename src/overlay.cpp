#include "overlay.h"
#include "overlay_internal.h"
#include "resources.h"
#include "beacon.h"
#include "surfacemap.h"
#include "camera.h"
#include "depthcap.h"
#include "resolution.h"
#include "log.h"
#include "keybinds.h"
#include "gamepad.h"
#include "menuui.h"
#include "addr.h"
#include "inflight.h"
#include "gpudiag.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <mutex>
#include <wrl/client.h>
#include <dxgi1_4.h>
#include <atomic>
#include <array>
#include <fstream>
#include <iomanip>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <cctype>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

namespace rs
{
	namespace ov
	{
		bool  g_panelOn = false;
		bool  g_miniVisible = false;
		float g_zoomMini = -1.f;
		std::atomic<bool> g_smEnabled{ true };
		bool  g_mapCoordinates = false, g_coordinateDMS = false;
		float g_miniInner = 0.f, g_miniOuter = -1.f, g_overlayInner = 0.f, g_overlayOuter = -1.f;
		unsigned g_ringRGB = 0xFFFFFF, g_otherRingRGB = 0xFFDC3C;   // settings.ini ringColor / otherRingColor (white / the old yellow by default)
	}
	using namespace ov;

	namespace
	{
		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
		using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
		using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
		using CreateScFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
		using CreateScHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

		const char* ResolutionProbeLabel(UINT w, UINT h)
		{
			for (const auto& preset : kResolutionPresets)
				if (w == preset.width && h == preset.height) return preset.name;
			return "nonstandard output";
		}

		PresentFn      oPresent = nullptr;
		ExecFn         oExec = nullptr;
		ResizeFn       oResize = nullptr;
		CreateScFn     oCreateSc = nullptr;
		CreateScHwndFn oCreateScHwnd = nullptr;
		// The same two functions of the system dxgi.dll, hooked as well when the dxgi.dll the plugin is linked against is a wrapper (see InstallOverlay).
		CreateScFn     oCreateScSystem = nullptr;
		CreateScHwndFn oCreateScHwndSystem = nullptr;

		// The direct queue ImGui frames are submitted on, chosen by SelectPresentQueue before InitImGui and kept until the next reset, so hot reload
		// drains the same queue that submitted them.
		std::atomic<ID3D12CommandQueue*> g_queue{ nullptr };
		// Fallback for a swapchain whose creation the factory hooks did not record (see SelectPresentQueue): the device Present was last called for
		// (identity only, never dereferenced) and the first direct queue HookExec then saw execute on that device (owned).
		std::atomic<ID3D12Device*>       g_presentDev{ nullptr };
		std::atomic<ID3D12CommandQueue*> g_fallbackQueue{ nullptr };
		std::atomic<unsigned>            g_swapChainsSeen{ 0 };     // D3D12 swapchains whose creation the factory hooks recorded
		// Diagnostics (Present thread only): the current Present's arguments, and how many more frames get a trace line (VerboseLogs).
		UINT g_presentSync = 0, g_presentFlags = 0;
		int  g_traceFrames = 0;
		// Scene-rendering direct queue when distinct from g_queue (e.g. FSR 3 presents on a separate high-priority queue).
		// All mutations of g_depthQueue / g_activeDev / g_needDepthQueue are serialized by g_depthQueueMu so stale HookExec
		// threads cannot publish an old-device queue or roll back a newer capture; HookExec fast-paths on g_needDepthQueue.
		std::mutex                       g_depthQueueMu;
		std::atomic<ID3D12CommandQueue*> g_depthQueue{ nullptr };
		ID3D12Device*                    g_activeDev = nullptr;    // non-owning device identity, guarded by g_depthQueueMu
		std::atomic<bool>                g_needDepthQueue{ false };
		// Queues HookExec already inspected and ruled out for this device (wrong type, priority or device), so the hot ExecuteCommandLists
		// path does not repeat GetDesc/GetDevice for them on every call. Non-owning; cleared whenever capture is armed or disarmed, because a
		// destroyed queue's address can be reused. Racy reads and writes are benign: the worst case is one repeated inspection.
		std::atomic<ID3D12CommandQueue*> g_rejectedQueues[8]{};
		std::atomic<unsigned>            g_rejectedNext{ 0 };
		std::atomic<unsigned>            g_captureGeneration{ 0 };   // bumped (under g_depthQueueMu) by every arm/disarm; read without the lock

		bool IsRejectedQueue(ID3D12CommandQueue* q)
		{
			for (const auto& r : g_rejectedQueues) if (r.load(std::memory_order_relaxed) == q) return true;
			return false;
		}

		// Remember that `q` is not the scene queue, unless capture was armed or disarmed since `generation` was read (the inspection that led here
		// then belongs to an earlier device: the queue may be gone and its address reused by the valid scene queue, which must not be blacklisted).
		void RejectQueue(ID3D12CommandQueue* q, unsigned generation)
		{
			std::lock_guard lk(g_depthQueueMu);
			if (generation != g_captureGeneration.load(std::memory_order_relaxed)) return;
			g_rejectedQueues[g_rejectedNext.fetch_add(1, std::memory_order_relaxed) % 8].store(q, std::memory_order_relaxed);
		}

		// Start (dev != nullptr) or stop looking for the scene queue. Both reset the rejected-queue cache. Callers must not hold g_depthQueueMu.
		void ArmDepthCapture(ID3D12Device* dev)
		{
			std::lock_guard lk(g_depthQueueMu);
			for (auto& r : g_rejectedQueues) r.store(nullptr, std::memory_order_relaxed);
			g_captureGeneration.fetch_add(1, std::memory_order_release);
			g_activeDev = dev;
			g_needDepthQueue.store(dev != nullptr, std::memory_order_release);
		}

		void DisarmDepthCapture() { ArmDepthCapture(nullptr); }

		// Drop our references to the swapchain queue, the fallback queue and the scene queue.
		void ReleaseQueues()
		{
			if (auto* queue = g_queue.exchange(nullptr)) queue->Release();
			g_presentDev.store(nullptr, std::memory_order_release);
			if (auto* fallback = g_fallbackQueue.exchange(nullptr)) fallback->Release();
			ID3D12CommandQueue* depthQueue = nullptr;
			{
				std::lock_guard lk(g_depthQueueMu);
				depthQueue = g_depthQueue.exchange(nullptr, std::memory_order_acq_rel);
			}
			if (depthQueue) depthQueue->Release();
		}

		ID3D12CommandQueue* CopyDepthQueueRef()
		{
			if (!g_depthQueue.load(std::memory_order_acquire)) return nullptr;   // the common case (one queue): no lock per frame
			std::lock_guard lk(g_depthQueueMu);
			ID3D12CommandQueue* const dq = g_depthQueue.load(std::memory_order_relaxed);
			if (dq) dq->AddRef();
			return dq;
		}

		// Heuristic: the scene queue is the first other direct, normal-priority queue that executes on the overlay's device. A second queue
		// of that kind (for example a streaming queue) would be taken for it; nothing here confirms that it really submits the scene.
		void TryCaptureDepthQueue(ID3D12CommandQueue* q)
		{
			const unsigned generation = g_captureGeneration.load(std::memory_order_acquire);   // before inspecting the queue: see RejectQueue
			if (IsRejectedQueue(q)) return;
			const D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
			if (d.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || d.Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) { RejectQueue(q, generation); return; }
			ID3D12Device* qDev = nullptr;
			if (FAILED(q->GetDevice(IID_PPV_ARGS(&qDev))) || !qDev) return;
			bool captured = false, wrongDevice = false;
			{
				std::lock_guard lk(g_depthQueueMu);
				ID3D12CommandQueue* const pq = g_queue.load(std::memory_order_acquire);
				// A reset or re-arm since the inspection began makes it stale (the queue may be gone, or no longer the scene queue): publish nothing, the next call looks again.
				if (generation == g_captureGeneration.load(std::memory_order_relaxed)
					&& g_needDepthQueue.load(std::memory_order_relaxed) && !g_depthQueue.load(std::memory_order_relaxed) && g_activeDev && pq && q != pq) {
					if (qDev == g_activeDev) {
						q->AddRef();
						g_depthQueue.store(q, std::memory_order_release);
						g_needDepthQueue.store(false, std::memory_order_release);
						captured = true;
					} else {
						wrongDevice = true;
					}
				}
			}
			qDev->Release();
			if (wrongDevice) RejectQueue(q, generation);
			if (captured) Log("overlay: captured scene direct queue %p for depth capture", static_cast<void*>(q));
		}

		// (swapchain -> creation direct queue, depth serial) for the most recent swapchains. The swapchain pointers are only keys and are never
		// dereferenced. The entry owns a reference to its queue: a destroyed swapchain leaves its entry behind, and a non-owning pointer would
		// dangle. The table is bounded (16 slots, oldest replaced), purged on every device or swapchain replacement except for the new
		// swapchain, and emptied on stop, so retained queues cannot outlive the next replacement.
		// A wrapper (OptiScaler, ReShade, a frame generation layer) can stand between the swapchain the factory hook sees and the one Present is
		// called on. Both hand out the same back buffers, so the entry also keeps the identity of back buffer 0 (never a reference: a held back
		// buffer makes ResizeBuffers fail) and, once Present matched it that way, the presented pointer as `alias`.
		struct ScQueueEntry { IDXGISwapChain* sc = nullptr; IDXGISwapChain* alias = nullptr; ComPtr<ID3D12CommandQueue> queue; UINT64 depthSerial = 0; ID3D12Resource* buffer0 = nullptr; };
		ScQueueEntry g_scQueues[16];
		unsigned     g_scQueueNext = 0;
		std::mutex   g_scQueueMu;

		// Identity of a swapchain's first back buffer (the pointer only; the reference is dropped at once). Null when it has none.
		ID3D12Resource* BackBufferIdentity(IDXGISwapChain* sc)
		{
			ComPtr<ID3D12Resource> b;
			if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&b)))) return nullptr;
			return b.Get();
		}

		void ThreadName(char* out, size_t size);   // below

		void RecordSwapChainQueue(IDXGISwapChain* sc, IUnknown* pDevice)
		{
			if (!sc || !pDevice) return;
			ComPtr<ID3D12CommandQueue> q;
			if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&q))) || !q) return;
			const D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
			if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
			const UINT64 depthSerial = DepthCurrentSerial();
			ID3D12Resource* const buffer0 = BackBufferIdentity(sc);
			ComPtr<ID3D12CommandQueue> replaced;   // released after the lock
			{
				std::lock_guard lk(g_scQueueMu);
				ScQueueEntry* slot = nullptr;
				for (auto& e : g_scQueues) if (e.sc == sc || e.alias == sc) { slot = &e; break; }
				if (!slot) for (auto& e : g_scQueues) if (!e.sc) { slot = &e; break; }
				if (!slot) slot = &g_scQueues[g_scQueueNext++ % 16];
				replaced = std::move(slot->queue);
				*slot = ScQueueEntry{ sc, nullptr, q, depthSerial, buffer0 };
			}
			g_swapChainsSeen.fetch_add(1, std::memory_order_release);
			// Rare (a few times per session) and needed to tell which queue presents: logged even without VerboseLogs.
			Log("overlay: swapchain %p created on direct queue %p (priority %d, back buffer %p, depthSerial %llu)",
				static_cast<void*>(sc), static_cast<void*>(q.Get()), qd.Priority, static_cast<void*>(buffer0), static_cast<unsigned long long>(depthSerial));
			// How it was made, and by which thread (the game's, a frame generation layer's): frame generation creates swapchains of its own.
			ComPtr<IDXGISwapChain1> sc1;
			DXGI_SWAP_CHAIN_DESC1 d{};
			if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) sc1->GetDesc1(&d);
			ComPtr<ID3D12Device> dev;
			LUID luid{};
			if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&dev)))) luid = dev->GetAdapterLuid();
			char thread[64];
			ThreadName(thread, sizeof(thread));
			Log("overlay: swapchain %p: %ux%u format %d, %u buffers, swap effect %d, scaling %d, alpha %d, flags 0x%X; device %p adapter %08lX:%08lX; created on thread %lu '%s'",
				static_cast<void*>(sc), d.Width, d.Height, static_cast<int>(d.Format), d.BufferCount, static_cast<int>(d.SwapEffect), static_cast<int>(d.Scaling),
				static_cast<int>(d.AlphaMode), d.Flags, static_cast<void*>(dev.Get()), static_cast<unsigned long>(luid.HighPart), luid.LowPart, GetCurrentThreadId(), thread);
		}

		// Diagnostics, when a presented swapchain cannot be matched: everything the table knows, to see why.
		void LogSwapChainTable(IDXGISwapChain* presented)
		{
			Log("overlay: swapchain table (presented swapchain %p, its back buffer 0 is %p):", static_cast<void*>(presented), static_cast<void*>(BackBufferIdentity(presented)));
			std::lock_guard lk(g_scQueueMu);
			for (const auto& e : g_scQueues)
				if (e.sc) Log("overlay:   swapchain %p alias %p queue %p back buffer 0 %p", static_cast<void*>(e.sc), static_cast<void*>(e.alias), static_cast<void*>(e.queue.Get()), static_cast<void*>(e.buffer0));
		}

		// Diagnostics (VerboseLogs): every command queue that executes work, the first time it does, with its type, priority, GPU and thread.
		// Bounded: the first 32 queues.
		void NoteQueue(ID3D12CommandQueue* q)
		{
			static std::atomic<ID3D12CommandQueue*> seen[32];
			for (auto& s : seen) {
				ID3D12CommandQueue* cur = s.load(std::memory_order_relaxed);
				if (cur == q) return;
				if (cur) continue;
				if (!s.compare_exchange_strong(cur, q)) { if (cur == q) return; continue; }
				const D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
				ComPtr<ID3D12Device> dev;
				LUID luid{};
				if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&dev)))) luid = dev->GetAdapterLuid();
				char thread[64];
				ThreadName(thread, sizeof(thread));
				Log("overlay: queue %p first executes: type %d priority %d flags 0x%X node mask %u; device %p adapter %08lX:%08lX; thread %lu '%s'%s", static_cast<void*>(q),
					static_cast<int>(d.Type), d.Priority, static_cast<unsigned>(d.Flags), d.NodeMask, static_cast<void*>(dev.Get()), static_cast<unsigned long>(luid.HighPart), luid.LowPart,
					GetCurrentThreadId(), thread, q == g_queue.load() ? " (the overlay's queue)" : "");
				return;
			}
		}

		bool LookupSwapChain(IDXGISwapChain* sc, ComPtr<ID3D12CommandQueue>* outQueue, UINT64* outSerial)
		{
			std::lock_guard lk(g_scQueueMu);
			for (const auto& e : g_scQueues) {
				if (!e.sc || (e.sc != sc && e.alias != sc)) continue;
				if (outQueue) *outQueue = e.queue;
				if (outSerial) *outSerial = e.depthSerial;
				return true;
			}
			return false;
		}

		// The entry whose back buffer 0 is `buffer0` (see ScQueueEntry): remember `sc` as its alias and return its queue.
		bool AdoptSwapChainByBuffer(IDXGISwapChain* sc, ID3D12Resource* buffer0, ComPtr<ID3D12CommandQueue>* outQueue)
		{
			if (!buffer0) return false;
			std::lock_guard lk(g_scQueueMu);
			for (auto& e : g_scQueues) {
				if (!e.sc || e.buffer0 != buffer0) continue;
				e.alias = sc;
				*outQueue = e.queue;
				return true;
			}
			return false;
		}

		// ResizeBuffers replaced the back buffers of `sc` (`before` was its back buffer 0): keep the entry findable by its new back buffer.
		void RefreshSwapChainBuffer(IDXGISwapChain* sc, ID3D12Resource* before, ID3D12Resource* after)
		{
			std::lock_guard lk(g_scQueueMu);
			for (auto& e : g_scQueues) {
				if (!e.sc || (e.sc != sc && e.alias != sc && (!before || e.buffer0 != before))) continue;
				if (e.sc != sc) e.alias = sc;
				e.buffer0 = after;
				return;
			}
		}

		// Forget every swapchain except `keep` (nullptr: all of them). The queues are released after the lock.
		void PurgeSwapChainQueues(IDXGISwapChain* keep)
		{
			ComPtr<ID3D12CommandQueue> dropped[16];
			std::lock_guard lk(g_scQueueMu);
			for (int i = 0; i < 16; ++i) {
				if (keep && (g_scQueues[i].sc == keep || g_scQueues[i].alias == keep)) continue;
				dropped[i] = std::move(g_scQueues[i].queue);
				g_scQueues[i] = ScQueueEntry{};
			}
			g_scQueueNext = 0;
		}

		// ---- which queue the overlay may draw on (SelectPresentQueue) and the diagnostics for it

		// The name a thread was given (SetThreadDescription), ASCII only (anything else becomes '?'); empty when it has none.
		void ThreadName(char* out, size_t size)
		{
			out[0] = 0;
			using GetDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
			static const auto getDescription = reinterpret_cast<GetDescriptionFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
			PWSTR text = nullptr;
			if (!getDescription || FAILED(getDescription(GetCurrentThread(), &text)) || !text) return;
			size_t i = 0;
			for (; text[i] && i + 1 < size; ++i) out[i] = text[i] < 0x80 ? static_cast<char>(text[i]) : '?';
			out[i] = 0;
			LocalFree(text);
		}

		// Signs that frames are presented by frame generation rather than by the game: a frame generation library is loaded, or Present is
		// called from a thread other than the game's own presenting thread ("SubmitAndPresentThread"; DLSS Frame Generation presents from
		// "sl.pacer"). Only used to refuse guessing the presentation queue. Null when there is none.
		const char* FrameGenerationSign(const char* presentThread)
		{
			if (GetModuleHandleW(L"nvngx_dlssg.dll")) return "DLSS Frame Generation is loaded";
			if (GetModuleHandleW(L"libxess_fg.dll")) return "XeSS Frame Generation is loaded";
			if (presentThread[0] && std::strcmp(presentThread, "SubmitAndPresentThread") != 0) return "Present is called from a thread other than the game's";
			return nullptr;
		}

		// Which module a function lives in, as "name (system)" or "name (not the system copy)", without the folder (no local paths in the log).
		void DescribeModule(const void* address, char* out, size_t size)
		{
			HMODULE module = nullptr;
			wchar_t path[MAX_PATH]{}, system[MAX_PATH]{};
			if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module)
				|| !GetModuleFileNameW(module, path, MAX_PATH)) { snprintf(out, size, "unknown module"); return; }
			const UINT systemLength = GetSystemDirectoryW(system, MAX_PATH);
			const bool inSystem = systemLength && systemLength < MAX_PATH && _wcsnicmp(path, system, systemLength) == 0 && path[systemLength] == L'\\';
			const wchar_t* name = std::wcsrchr(path, L'\\');
			name = name ? name + 1 : path;
			char ascii[64];
			size_t i = 0;
			for (; name[i] && i + 1 < sizeof(ascii); ++i) ascii[i] = name[i] < 0x80 ? static_cast<char>(name[i]) : '?';
			ascii[i] = 0;
			snprintf(out, size, "%s (%s)", ascii, inSystem ? "system" : "not the system copy");
		}

		// Graphics layers in the process, once, for reports of crashes with frame generation or wrappers.
		void LogGraphicsModules()
		{
			static bool logged = false;
			if (logged) return;
			logged = true;
			static const wchar_t* const kNames[] = { L"dxgi.dll", L"sl.interposer.dll", L"sl.dlss_g.dll", L"nvngx_dlssg.dll", L"amd_fidelityfx_dx12.dll", L"libxess_fg.dll" };
			std::string line;
			for (const wchar_t* n : kNames) {
				const HMODULE m = GetModuleHandleW(n);
				if (!m) continue;
				char described[96];
				DescribeModule(reinterpret_cast<const void*>(m), described, sizeof(described));
				if (!line.empty()) line += ", ";
				line += described;
			}
			Log("overlay: graphics modules loaded: %s", line.empty() ? "none of the known ones" : line.c_str());
		}

		// The first direct queue that executes on the device of the presented swapchain: SelectPresentQueue's fallback.
		void CaptureFallbackQueue(ID3D12CommandQueue* q, ID3D12Device* presentDev)
		{
			const D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
			if (d.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
			ID3D12Device* qDev = nullptr;
			if (FAILED(q->GetDevice(IID_PPV_ARGS(&qDev))) || !qDev) return;
			const bool sameDevice = qDev == presentDev;
			qDev->Release();
			if (!sameDevice) return;
			ID3D12CommandQueue* expected = nullptr;
			q->AddRef();
			if (g_fallbackQueue.compare_exchange_strong(expected, q)) Log("overlay: first direct queue seen on the presenting device: %p (priority %d)", static_cast<void*>(q), d.Priority);
			else q->Release();
		}

		struct Frame
		{
			ID3D12CommandAllocator* alloc{};
			ID3D12Resource*         backbuf{};
			D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
			UINT64                  fenceVal{};
		};

		bool                         g_init = false;
		bool                         g_failed = false;
		ID3D12Device*                g_dev = nullptr;
		ID3D12DescriptorHeap*        g_srvHeap = nullptr;
		ID3D12DescriptorHeap*        g_rtvHeap = nullptr;
		ID3D12GraphicsCommandList*   g_cl = nullptr;
		ID3D12Fence*                 g_fence = nullptr;
		HANDLE                       g_fenceEvent = nullptr;
		UINT64                       g_fenceCounter = 0;
		std::vector<Frame>           g_frames;
		UINT                         g_rtvInc = 0;
		ComPtr<IDXGISwapChain3>      g_sc3;          // cached interface of the swapchain Present is called on
		IDXGISwapChain*              g_scOwner = nullptr;   // identity of that swapchain (the pointer, not a reference)
		IDXGISwapChain*              g_initSc = nullptr;    // identity of the swapchain InitImGui built everything for (the pointer, not a reference)
		HWND                         g_hwnd = nullptr;
		DXGI_FORMAT                  g_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

		bool     g_smActive = false;          // surface map open (and the overlay on) this frame
		Snapshot g_snap;

		BeaconRadius g_beaconRadius;
		float RingRadius(float configured)
		{
			return configured == -1.f ? g_beaconRadius.metres : configured;
		}
		RingRange ResolveRings(float a, float b)
		{
			a = RingRadius(a); b = RingRadius(b);
			if (b < a) std::swap(a, b);
			if (a == 0 || a == b) return { b, 0 };
			return { a, b };
		}
		float MiniMapHalfWidth()
		{
			const float r = ResolveRings(g_miniInner, g_miniOuter).Extent();
			return g_zoomMini == -1.f ? std::clamp((r > 0 ? r : g_beaconRadius.metres) + 100.f, 50.f, 600.f) : g_zoomMini;
		}
		bool MatchesBeacon(float radius)
		{
			return g_beaconRadius.live && std::fabs(radius - g_beaconRadius.metres) < 0.01f;
		}
		ImU32 RingColor(float radius, int alpha)
		{
			const unsigned rgb = MatchesBeacon(radius) ? g_ringRGB : g_otherRingRGB;
			return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, alpha);
		}
		// Once per frame, from DrawUI: re-resolves the rings when the beacon radius or a configured ring changes (and logs them).
		void RefreshRingState()
		{
			const BeaconRadius current = GetBeaconRadius();
			static bool logged = false;
			static float previous[4];
			const float configured[4] = { g_miniInner, g_miniOuter, g_overlayInner, g_overlayOuter };
			if (logged && current.live == g_beaconRadius.live && current.metres == g_beaconRadius.metres
				&& std::equal(configured, configured + 4, previous)) return;
			g_beaconRadius = current;
			SetPanelRings(ResolveRings(g_miniInner, g_miniOuter));
			static const char* const names[4] = { "miniMapInnerRing", "miniMapOuterRing", "overlayInnerRing", "overlayOuterRing" };
			for (int i = 0; i < 4; ++i) {
				const float radius = RingRadius(configured[i]);
				const char* source = configured[i] == 0 ? "disabled" : configured[i] != -1.f ? "configured"
					: current.live ? "live-beacon-base-record" : "fallback-read-unavailable";
				Log("rings: %s configured=%g resolved=%gm source=%s color=%06X", names[i], configured[i], radius, source,
					MatchesBeacon(radius) ? g_ringRGB : g_otherRingRGB);
			}
			std::copy(configured, configured + 4, previous);
			logged = true;
		}

		void FormatGeoAngle(char* out, size_t size, double radians, bool latitude)
		{
			if (!g_coordinateDMS) { snprintf(out, size, "%.6f", radians); return; }
			constexpr double pi = 3.1415926535897932384626433832795;
			const long long ticks = std::llround(std::fabs(radians) * (180.0/pi) * 360000.0);
			const long long degrees = ticks / 360000, minutes = (ticks / 6000) % 60;
			const double seconds = (ticks % 6000) / 100.0;
			const char hemisphere = latitude ? (std::signbit(radians) ? 'S' : 'N') : (std::signbit(radians) ? 'W' : 'E');
			snprintf(out, size, "%lldd %02lld' %05.2f\" %c", degrees, minutes, seconds, hemisphere);
		}

		// The ImGui descriptor heap: a small allocator over its fixed slots (ImGui needs about one; it frees on shutdown).
		constexpr UINT kSrvDescriptors = 64;
		bool g_srvUsed[kSrvDescriptors] = {};
		void SrvAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
		{
			UINT slot = 0;
			while (slot < kSrvDescriptors && g_srvUsed[slot]) ++slot;
			if (slot == kSrvDescriptors) { slot = kSrvDescriptors - 1; Log("overlay: ImGui descriptor heap exhausted, sharing the last slot"); }
			g_srvUsed[slot] = true;
			const UINT inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto c = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
			auto g = info->SrvDescriptorHeap->GetGPUDescriptorHandleForHeapStart();
			c.ptr += SIZE_T(slot) * inc;
			g.ptr += UINT64(slot) * inc;
			*cpu = c;
			*gpu = g;
		}
		void SrvFree(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
		{
			const UINT inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const auto start = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
			if (!inc || cpu.ptr < start.ptr) return;
			const SIZE_T slot = (cpu.ptr - start.ptr) / inc;
			if (slot < kSrvDescriptors) g_srvUsed[slot] = false;
		}

		void ReleaseFrames()
		{
			for (auto& f : g_frames) {
				if (f.alloc) f.alloc->Release();
				if (f.backbuf) f.backbuf->Release();
			}
			g_frames.clear();
		}

		// release everything InitImGui created (used when initialisation fails part-way)
		void CleanupInit()
		{
			gpudiag::Unwatch();   // first: it holds a device reference, and a running removal report finishes before this returns
			ReleaseFrames();
			if (g_cl) { g_cl->Release(); g_cl = nullptr; }
			if (g_fence) { g_fence->Release(); g_fence = nullptr; }
			if (g_fenceEvent) { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
			if (g_rtvHeap) { g_rtvHeap->Release(); g_rtvHeap = nullptr; }
			if (g_srvHeap) { g_srvHeap->Release(); g_srvHeap = nullptr; }
			g_sc3.Reset(); g_scOwner = nullptr; g_initSc = nullptr;
			if (g_dev) { g_dev->Release(); g_dev = nullptr; }
		}

		bool WaitFence(ID3D12Fence* fence, UINT64 value)
		{
			auto done = fence->GetCompletedValue();
			if (done < value) {
				if (FAILED(fence->SetEventOnCompletion(value, g_fenceEvent))) return false;
				if (WaitForSingleObject(g_fenceEvent, 2000) != WAIT_OBJECT_0) return false;
				done = fence->GetCompletedValue();
			}
			return done != UINT64_MAX && done >= value;
		}

		bool WaitQueueIdle(ID3D12CommandQueue* q)
		{
			if (!g_fence || !g_fenceEvent || !q) return false;
			const UINT64 v = ++g_fenceCounter;
			return SUCCEEDED(q->Signal(g_fence, v)) && WaitFence(g_fence, v);
		}

		bool WaitIdle()
		{
			ID3D12CommandQueue* const q = g_queue.load(std::memory_order_acquire);
			if (!WaitQueueIdle(q)) return false;
			ID3D12CommandQueue* const dq = CopyDepthQueueRef();
			if (!dq) return true;
			const bool ok = (dq == q) || WaitQueueIdle(dq);
			dq->Release();
			return ok;
		}

		bool CreateFrames(IDXGISwapChain3* sc, UINT count)
		{
			ReleaseFrames();
			g_frames.resize(count);
			auto h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
			for (UINT i = 0; i < count; ++i) {
				auto& f = g_frames[i];
				if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc)))) return false;
				f.alloc->SetName(L"OutpostResourceMap overlay allocator");   // names show in DRED reports (bEnableDRED) and graphics debuggers
				if (FAILED(sc->GetBuffer(i, IID_PPV_ARGS(&f.backbuf)))) return false;
				f.rtv = h;
				g_dev->CreateRenderTargetView(f.backbuf, nullptr, f.rtv);
				h.ptr += g_rtvInc;
			}
			return true;
		}

		IDXGIFactory2* SystemDxgiFactory();   // below, with the hooks

		// Once per InitImGui (rare), for reports of lost devices: which GPU, which swapchain setup, which back buffers and queue the overlay uses.
		void LogInitDetails(IDXGISwapChain* sc, const DXGI_SWAP_CHAIN_DESC& desc)
		{
			const LUID luid = g_dev->GetAdapterLuid();
			char adapter[128] = "unknown";
			if (IDXGIFactory2* factory = SystemDxgiFactory()) {   // the system factory: no wrapper dxgi.dll is asked to do anything here
				ComPtr<IDXGIFactory4> f4;
				ComPtr<IDXGIAdapter1> a;
				DXGI_ADAPTER_DESC1 ad{};
				if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f4))) && SUCCEEDED(f4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a))) && SUCCEEDED(a->GetDesc1(&ad))) {
					char name[96];
					size_t i = 0;
					for (; ad.Description[i] && i + 1 < sizeof(name); ++i) name[i] = ad.Description[i] < 0x80 ? static_cast<char>(ad.Description[i]) : '?';
					name[i] = 0;
					snprintf(adapter, sizeof(adapter), "%s (vendor %04X device %04X, %llu MB dedicated)", name, ad.VendorId, ad.DeviceId,
						static_cast<unsigned long long>(ad.DedicatedVideoMemory >> 20));
				}
				factory->Release();
			}
			ComPtr<IDXGISwapChain1> sc1;
			DXGI_SWAP_CHAIN_DESC1 d1{};
			if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) sc1->GetDesc1(&d1);
			ID3D12CommandQueue* const q = g_queue.load();
			const D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
			Log("overlay: init details: adapter %s, LUID %08lX:%08lX, %u GPU node(s); swapchain %p %ux%u format %d, %u buffers, swap effect %d, flags 0x%X, windowed %d; queue %p priority %d flags 0x%X node mask %u",
				adapter, static_cast<unsigned long>(luid.HighPart), luid.LowPart, g_dev->GetNodeCount(), static_cast<void*>(sc), d1.Width, d1.Height, static_cast<int>(d1.Format),
				desc.BufferCount, static_cast<int>(desc.SwapEffect), desc.Flags, desc.Windowed, static_cast<void*>(q), qd.Priority, static_cast<unsigned>(qd.Flags), qd.NodeMask);
			for (size_t i = 0; i < g_frames.size(); ++i)
				Log("overlay: init details: back buffer %zu = %p", i, static_cast<void*>(g_frames[i].backbuf));
		}

		bool InitImGui(IDXGISwapChain* sc)
		{
			IDXGISwapChain3* sc3 = nullptr;
			if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) { Log("overlay: swapchain is not IDXGISwapChain3"); return false; }
			DXGI_SWAP_CHAIN_DESC desc{};
			sc3->GetDesc(&desc);
			g_hwnd = desc.OutputWindow;
			g_initSc = sc;
			g_fmt = desc.BufferDesc.Format;
			if (FAILED(sc3->GetDevice(IID_PPV_ARGS(&g_dev)))) { Log("overlay: GetDevice failed (not a D3D12 swapchain?)"); sc3->Release(); return false; }

			const UINT n = desc.BufferCount;
			D3D12_DESCRIPTOR_HEAP_DESC sd{};
			sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			sd.NumDescriptors = kSrvDescriptors;
			sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			D3D12_DESCRIPTOR_HEAP_DESC rd{};
			rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			rd.NumDescriptors = n;
			if (FAILED(g_dev->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g_srvHeap))) ||
				FAILED(g_dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_rtvHeap)))) { sc3->Release(); CleanupInit(); return false; }
			g_srvHeap->SetName(L"OutpostResourceMap ImGui SRV heap");
			g_rtvHeap->SetName(L"OutpostResourceMap overlay RTV heap");
			g_rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
			if (!CreateFrames(sc3, n)) { sc3->Release(); CleanupInit(); return false; }
			RECT client{};
			if (g_hwnd) GetClientRect(g_hwnd, &client);
			{
				const D3D12_RESOURCE_DESC bb = g_frames[0].backbuf->GetDesc();
				CheckOutput(bb);
				Log("overlay: startup probe %s; swapchain %ux%u, backbuffer %llux%u, client %ldx%ld", ResolutionProbeLabel(desc.BufferDesc.Width, desc.BufferDesc.Height), desc.BufferDesc.Width, desc.BufferDesc.Height,
					static_cast<unsigned long long>(bb.Width), bb.Height, client.right - client.left, client.bottom - client.top);
			}
			if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_frames[0].alloc, nullptr, IID_PPV_ARGS(&g_cl)))) { sc3->Release(); CleanupInit(); return false; }
			g_cl->SetName(L"OutpostResourceMap overlay");
			g_cl->Close();
			if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) || !(g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr))) { sc3->Release(); CleanupInit(); return false; }
			g_fence->SetName(L"OutpostResourceMap overlay fence");

			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
			ImGui::StyleColorsDark();
			ImGui_ImplWin32_Init(g_hwnd);

			std::fill(std::begin(g_srvUsed), std::end(g_srvUsed), false);   // a fresh heap on every (re)init
			ImGui_ImplDX12_InitInfo ii;
			ii.Device = g_dev;
			ii.CommandQueue = g_queue;
			ii.NumFramesInFlight = static_cast<int>(n);
			ii.RTVFormat = g_fmt;
			ii.SrvDescriptorHeap = g_srvHeap;
			ii.SrvDescriptorAllocFn = SrvAlloc;
			ii.SrvDescriptorFreeFn = SrvFree;
			if (!ImGui_ImplDX12_Init(&ii)) { sc3->Release(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext(); CleanupInit(); return false; }
			sc3->Release();
			// A normal-priority presentation queue is taken to be the scene queue too (the depth copy runs on it, as up to 1.2.2): looking for "another
			// normal-priority direct queue" there could pick up a queue that belongs to an upscaler or frame generation layer. Only a high-priority
			// presentation queue (FSR 3 frame generation) means the scene is rendered on a queue of its own, which HookExec then looks for.
			if (g_queue.load()->GetDesc().Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) ArmDepthCapture(g_dev);
			DepthSetDevice(g_dev);
			Log("overlay: ImGui initialised (%u buffers, fmt %d)", n, int(g_fmt));
			LogInitDetails(sc, desc);
			gpudiag::Watch(g_dev);
			gpudiag::Note(gpudiag::Op::Init, g_queue.load(), sc, 0, 0, n);
			g_traceFrames = 30;
			return true;
		}

		// Key presses are latched by a 4 ms polling thread so a tap is never lost between two (possibly slow) frames. The controller is polled on the same thread.
		std::atomic<int> g_actKey[kPadActionCount];   // keyboard presses per action (the controller counts its own: gamepad.h)
		std::atomic<bool> g_inputThreadStarted{ false };
		std::atomic<bool> g_inputStop{ false };
		std::thread*      g_inputThread = nullptr;   // heap pointer: a joinable global std::thread would terminate the process at exit. Joined in OverlayStop

		std::atomic<int> g_featurePress[3]{};

#ifdef RS_DEV_BUILD
		// Developer build: F10 toggles a window with the newest log lines (see LogTail in log.h).
		std::atomic<int> g_logKeyPress{ 0 };
		bool             g_logWindowOn = false;

		void DrawLogWindow()
		{
			if (g_logKeyPress.exchange(0) & 1) g_logWindowOn = !g_logWindowOn;   // an odd number of taps since the last frame flips it
			if (!g_logWindowOn) return;
			constexpr int kLines = 28;
			static char               s_lines[kLines][kLogTailLine];
			static int                s_count = 0;
			static unsigned long long s_seq = ~0ull;
			if (const unsigned long long seq = LogSeq(); seq != s_seq) { s_count = LogTail(s_lines, kLines); s_seq = seq; }   // copy only when a line was added
			const ImVec2 screen = ImGui::GetIO().DisplaySize;
			ImGui::SetNextWindowPos(ImVec2(8.f, screen.y - 8.f), ImGuiCond_Always, ImVec2(0.f, 1.f));
			ImGui::SetNextWindowSize(ImVec2(screen.x * 0.55f, 0.f), ImGuiCond_Always);
			ImGui::SetNextWindowBgAlpha(0.7f);
			ImGui::Begin("Log (dev, F10)", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNav);
			for (int i = 0; i < s_count; ++i) ImGui::TextUnformatted(s_lines[i]);
			ImGui::End();
		}
#endif

		void InputThread()
		{
			const Keys& k = GetKeys();
			const int keys[kPadActionCount] = { k.panel, k.miniMap, k.zoomIn, k.zoomOut, k.cycle };
			bool prev[kPadActionCount] = {};
			const int featureKeys[] = { k.coordinates, k.palette, k.biome };
			bool featurePrev[3] = {};
#ifdef RS_DEV_BUILD
			bool logPrev = false;
#endif
			while (!g_inputStop.load()) {
				Sleep(4);
				const bool focused = g_hwnd && GetForegroundWindow() == g_hwnd;
#ifdef RS_DEV_BUILD
				const bool logDown = focused && (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
				if (logDown && !logPrev) g_logKeyPress.fetch_add(1);
				logPrev = logDown;
#endif
				for (int i = 0; i < kPadActionCount; ++i) {
					const int vk = keys[i];
					const bool d = vk > 0 && vk <= 255 && focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
					if (d && !prev[i]) { g_actKey[i].fetch_add(1); }
					prev[i] = d;
				}
				for (int i = 0; i < 3; ++i) {
					const int vk = featureKeys[i];
					const bool down = vk > 0 && vk <= 255 && focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
					if (down && !featurePrev[i]) g_featurePress[i].fetch_add(1);
					featurePrev[i] = down;
				}
				PadPoll(k.pad, focused);
				SurfaceHoldPoll(k.pad, k.panel > 0 && k.panel <= 255 && (GetAsyncKeyState(k.panel) & 0x8000) != 0, focused);
			}
		}

		void EnsureInputThread() { if (!g_inputThreadStarted.exchange(true)) g_inputThread = new std::thread(InputThread); }

		void DrawMiniMap();

		void DrawSurfaceMapOverlay(const SMCamera& cam);


		// ---- the game's open menus
		// The UI object keeps an array of the menus that are currently up. In plain gameplay it holds only the HUD; every full menu (pause, Tab, map,
		// dialogs, loading) adds the cursor menu and its own entry. We read the class name of each entry from its RTTI.
		std::atomic<bool> g_menuBlocksGame{ false };   // a menu other than the HUD (and the scanner view) is open
		std::atomic<bool> g_menuBlocksMap{ false };    // a menu other than the Surface Map itself (for example its fast-travel prompt) is open
		std::atomic<bool> g_scannerActive{ false };    // the scanner view (MonocleMenu) is open

		bool NameIn(const char* n, std::initializer_list<const char*> list)
		{
			for (const char* s : list) if (std::strcmp(n, s) == 0) return true;
			return false;
		}

		void UpdateMenus()
		{
			static std::uintptr_t s_ui = 0; static bool s_init = false; static DWORD s_t = 0;
			if (!s_init) { s_init = true; const std::uintptr_t g = addr::Resolve(addr::UiGlobal); std::uintptr_t p = 0; if (g && addr::ReadPtr(g, p)) s_ui = p; if (!s_ui) Log("menus: UI object not found - panels stay visible over menus"); }
			if (!s_ui || GetTickCount() - s_t < 50) return;
			s_t = GetTickCount();
			std::uintptr_t cnt = 0, data = 0;
			if (!addr::ReadPtr(s_ui + 0x430, cnt) || !addr::ReadPtr(s_ui + 0x438, data)) return;   // menuArray: element count, then the element pointer
			const unsigned n = static_cast<unsigned>(cnt & 0xFFFFFFFFu);
			if (n > 32 || !data) return;
			// Signature of the open menus: the entry pointers and their vtables. While it is unchanged the class names (an RTTI walk and
			// string compares per menu) and everything derived from them are unchanged too.
			std::uintptr_t menus[32]{}, signature = 0xcbf29ce484222325ull ^ n;
			for (unsigned i = 0; i < n; ++i) {
				std::uintptr_t m = 0, vt = 0;
				if (addr::ReadPtr(data + 8ull * i, m) && m) { addr::ReadPtr(m, vt); menus[i] = m; }
				signature = (signature ^ m ^ (vt << 1)) * 0x100000001b3ull;
			}
			static std::uintptr_t s_signature = 0; static bool s_haveSignature = false;
			if (s_haveSignature && signature == s_signature) return;
			bool game = false, map = false, scanner = false, allNamed = true;
			std::uintptr_t scannerMenu = 0;
			std::string blockers;   // the menus that count as a prompt over the map (logged when they change, for bug reports)
			for (unsigned i = 0; i < n; ++i) {
				const std::uintptr_t m = menus[i]; char nm[96];
				if (!m) continue;
				if (!addr::RttiNameOf(m, nm, sizeof(nm))) allNamed = false;
				if (std::strcmp(nm, ".?AVMonocleMenu@@") == 0) { scanner = true; scannerMenu = m; }
				if (NameIn(nm, { ".?AVHUDMenu@@", ".?AVHUDMessagesMenu@@", ".?AVMonocleMenu@@" })) continue;
				game = true;
				if (!NameIn(nm, { ".?AVStarMapMenu@StarMap@@", ".?AVCursorMenu@@" })) { map = true; blockers += nm; blockers += ' '; }
			}
			if (allNamed) { s_signature = signature; s_haveSignature = true; }   // an unreadable class name is retried on the next poll, not cached
			static bool scannerSeen = false, lastScanner = false;
			if (!scannerSeen || scanner != lastScanner) {
				ObserveHandscanner(scanner);
				RS_VERBOSE_LOG("handscanner menu: observed=%s menu=%p via validated menu-array poll (50ms), not native scan event", scanner ? "open" : "closed", reinterpret_cast<void*>(scannerMenu));
				scannerSeen = true; lastScanner = scanner;
			}
			static std::string s_lastBlockers;
			if (blockers != s_lastBlockers) { s_lastBlockers = blockers; RS_VERBOSE_LOG("menus: over the map: %s", blockers.empty() ? "(none)" : blockers.c_str()); }
			g_menuBlocksGame = game; g_menuBlocksMap = map; g_scannerActive = scanner;
		}

		// The Surface Map's GPU objects (depth readback buffer, copy list, terrain upload buffers) must not outlive the map: with them still alive when
		// the game quit, the game's device teardown crashed inside the AMD driver (amdxc64, fast fail). From the first frame after the map closes they are
		// released as soon as the GPU is done with them (checked every frame, never waited for) and rebuilt when the map opens again.
		void ReleaseIdleMapGpu(bool mapActive)
		{
			static bool held = true;      // Present thread only
			if (mapActive) { held = true; return; }
			if (!held) return;
			const bool depthDone = DepthReleaseGpu();
			const bool terrainDone = ReleaseTerrainGpu();
			if (depthDone && terrainDone) { held = false; Log("surface map: closed, its GPU objects were released"); }
		}

		void DrawUI()
		{
			RefreshRingState();
			{
				const bool smOpen = SurfaceMapOpen();
				SMCamera cam;
				const bool cameraOK = smOpen && g_smEnabled && GetSurfaceMapCamera(cam);
				g_smActive = g_smEnabled && smOpen && cameraOK;
				if (!g_smActive) DepthClose();
				static int lastState = -1;
				const int state = (smOpen ? 1 : 0) | (cameraOK ? 2 : 0) | (g_smEnabled ? 4 : 0) | (g_menuBlocksMap ? 8 : 0);
				if (state != lastState) { RS_VERBOSE_LOG("surface visibility: open=%d camera=%d enabled=%d menuBlocked=%d", smOpen, cameraOK, g_smEnabled.load() ? 1 : 0, g_menuBlocksMap.load() ? 1 : 0); lastState = state; }
				if (g_smActive) { SetViewsActive(false, true); DrawSurfaceMapOverlay(cam); return; }
				if (smOpen) { SetViewsActive(false, false); return; }   // surface map open with the overlay off: show nothing at all
			}
			if (g_menuBlocksGame) { SetViewsActive(false, false); return; }   // pause, Tab, inventory, loading...: nothing of ours on top of a game menu
			SetViewsActive(g_panelOn, g_miniVisible);
			// no panels at the main menu or on loading screens: the game world is not running, or no planet surface is loaded
			const bool worldOk = WorldActive();
			const bool snapShown = g_snap.valid || g_snap.status.rfind("Unsupported", 0) == 0 || g_snap.status.rfind("Engine", 0) == 0;
			if (g_panelOn && worldOk && snapShown) {
				ImGui::SetNextWindowPos(ImVec2(24.f, 140.f), ImGuiCond_FirstUseEver);
				ImGui::SetNextWindowBgAlpha(0.55f);
				// ImGui paints the title bar of the focused window blue and of every other window black; opening the mini map moves the focus, so the panel's title bar
				// used to change color. Both states use the same color.
				ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImGui::GetStyleColorVec4(ImGuiCol_TitleBg));
				ImGui::Begin("Outpost Resources", nullptr,
					ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings);
				const auto panel = ResolveRings(g_miniInner, g_miniOuter);
				if (!panel.primary) ImGui::TextUnformatted("Area rings disabled");
				else if (g_snap.valid && g_snap.rings != panel) ImGui::TextUnformatted("Scanning...");
				else if (!g_snap.valid) {
					ImGui::TextUnformatted(g_snap.status.c_str());
				} else {
					if (g_snap.lines.empty()) ImGui::TextUnformatted("No resources within this radius");
					bool outer = false;
					for (const auto& l : g_snap.lines) {
						if (l.outerOnly && !outer) { ImGui::TextDisabled("----- Outer Radius -----"); outer = true; }
						ImGui::Text("%-20s %-20s %3.0f%%", l.name.c_str(), l.rarity.c_str(), l.richness * 100.f);
					}
				}
				ImGui::End();
				ImGui::PopStyleColor();
			}
			MapSetInterest(false, 0, 0, 0);
			if (g_miniVisible && worldOk) DrawMiniMap();
		}

		const char* Compass(float deg)
		{
			static const char* n[] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
			int i = static_cast<int>(std::floor((deg + 22.5f) / 45.f)) & 7;
			return n[i];
		}

		void FmtDist(char* buf, size_t n, float m)
		{
			if (m >= 1000.f) snprintf(buf, n, "%.1f km", m / 1000.f); else snprintf(buf, n, "%.0f m", m);
		}

		// Heading-up mini map: the map rotates so the direction the player faces is always up.
		void DrawMiniMap()
		{
			ImGuiIO& io = ImGui::GetIO();
			const float half = MiniMapHalfWidth();
			const float S = 300.f;
			static MapView mv;
			GetMapView(mv, half * 1.45f, 0.f, 0.f, S * 1.45f, nullptr, true, false, true);   // request the corners too: the rotated square needs a larger area
			if (!mv.valid) return;   // no planet surface loaded (main menu, space, loading): draw nothing
			ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 24.f, 140.f), ImGuiCond_Always, ImVec2(1.f, 0.f));
			ImGui::SetNextWindowBgAlpha(0.65f);
			ImGui::Begin("Resource Mini Map", nullptr,
				ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar);
			ImGui::BeginGroup();
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p0, ImVec2(p0.x + S, p0.y + S), IM_COL32(12, 14, 18, 255));
			dl->PushClipRect(p0, ImVec2(p0.x + S, p0.y + S), true);
			const float ppm = S / (2.f * half);
			const ImVec2 c(p0.x + S * 0.5f, p0.y + S * 0.5f);   // the player is always at the centre
			static float s_heading = 0.f;   // follows the game's camera; when that cannot be read for a while, the player's body heading
			{
				static DWORD s_camTick = 0;
				float cy;
				if (GetCameraYaw(&cy)) { s_heading = cy; s_camTick = GetTickCount(); }
				else if (GetTickCount() - s_camTick > 500 || !std::isfinite(s_heading)) s_heading = mv.heading;   // a one-frame miss keeps the last camera heading
			}
			const float sn = std::sin(s_heading), cs = std::cos(s_heading);
			// world offset (east dx, north dy) -> screen, with the facing direction up
			auto toScreen = [&](float dx, float dy) { return ImVec2(c.x + (dx * cs - dy * sn) * ppm, c.y - (dx * sn + dy * cs) * ppm); };
			// Cache both membership and rotation. Keep ImGui's original anti-aliased fill.
			static std::vector<SmQuad> projected;
			static unsigned long long version = 0;
			static float heading = NAN;
			static ImVec2 center;
			const bool changed = version != mv.cellVersion || heading != s_heading || center.x != c.x || center.y != c.y;
			if (changed) {
				projected.clear();
				projected.reserve(mv.biomeCells.size() + mv.cells.size());
				auto project = [&](const MapCellOut& cell, float size) {
					projected.push_back({ { toScreen(cell.x, cell.y), toScreen(cell.x + size, cell.y),
						toScreen(cell.x + size, cell.y + size), toScreen(cell.x, cell.y + size) },
						cell.color == 1 ? IM_COL32(34, 38, 46, 255) : cell.color });
				};
				for (const auto& cell : mv.biomeCells) project(cell, cell.size);
				for (const auto& cell : mv.cells) project(cell, cell.size + 0.6f / ppm);
				version = mv.cellVersion; heading = s_heading; center = c;
			}
			// Reuse ImGui's actual anti-aliased mesh for a stationary mini map. Its indices
			// are relative to the current command, which can start at a new vertex offset.
			static std::vector<ImDrawVert> vertices;
			static std::vector<ImDrawIdx> indices;
			static ImDrawListFlags flags{};
			// While the map turns or pans the mesh changes every frame: copying it then is wasted work. Capture it only once the view has held still.
			static int stableFrames = 0;
			stableFrames = changed ? 0 : std::min(stableFrames + 1, 1000);
			if (changed || flags != dl->Flags) {
				vertices.clear(); indices.clear(); flags = dl->Flags;
			}
			if (!vertices.empty() && (sizeof(ImDrawIdx) > 2 || dl->_VtxCurrentIdx + vertices.size() < 65536 ||
				(dl->Flags & ImDrawListFlags_AllowVtxOffset))) {
				dl->PrimReserve(static_cast<int>(indices.size()), static_cast<int>(vertices.size()));
				const unsigned base = dl->_VtxCurrentIdx;
				for (auto i : indices) dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + i));
				for (const auto& v : vertices) dl->PrimWriteVtx(v.pos, v.uv, v.col);
			} else {
				const int v0 = dl->VtxBuffer.Size, i0 = dl->IdxBuffer.Size;
				const unsigned base = dl->_VtxCurrentIdx;
				for (const auto& q : projected) dl->AddQuadFilled(q.p[0], q.p[1], q.p[2], q.p[3], q.col);
				const unsigned count = dl->VtxBuffer.Size - v0;
				// A split command has multiple index bases. Leave that case to ImGui.
				if (stableFrames >= 3 && count && count < 65536 && dl->_VtxCurrentIdx == base + count && vertices.empty()) {
					vertices.assign(dl->VtxBuffer.Data + v0, dl->VtxBuffer.Data + dl->VtxBuffer.Size);
					indices.reserve(dl->IdxBuffer.Size - i0);
					for (int i = i0; i < dl->IdxBuffer.Size; ++i)
						indices.push_back(static_cast<ImDrawIdx>(dl->IdxBuffer[i] - base));
				}
			}
			// Configured display radii, centred on the player.
			{
				const auto range = ResolveRings(g_miniInner, g_miniOuter);
				const float rings[] = { range.primary, range.outer };
				for (int pass = 0; pass < 2; ++pass) {
					const int i = MatchesBeacon(rings[0]) ? 1 - pass : pass; // green last when coincident
					const float r = rings[i], rp = r * ppm;
					if (r <= 0 || !std::isfinite(rp) || rp > S * 1.5f) continue; // wholly outside the clipped mini map
					const ImU32 color = RingColor(r, 220);
					dl->AddCircle(c, rp, color, 64, i == 0 ? 2.f : 1.5f);
					char t[24]; FmtDist(t, sizeof(t), r);
					dl->AddText(ImVec2(c.x + rp * 0.7071f + 2.f, c.y - rp * 0.7071f - 12.f), color, t);
				}
			}
			// player arrow: fixed, pointing up (the map turns instead)
			const float L = 10.f;
			dl->AddTriangleFilled(ImVec2(c.x, c.y - L), ImVec2(c.x - L * 0.55f, c.y + L * 0.6f), ImVec2(c.x + L * 0.55f, c.y + L * 0.6f), IM_COL32(255, 255, 255, 255));
			// north marker on the rim, moving as the map turns
			{
				const ImVec2 n = toScreen(0.f, half * 0.88f);
				dl->AddText(ImVec2(n.x - 4.f, n.y - 7.f), IM_COL32(255, 120, 120, 230), "N");
			}
			dl->PopClipRect();
			dl->AddRect(p0, ImVec2(p0.x + S, p0.y + S), IM_COL32(255, 255, 255, 60));
			ImGui::Dummy(ImVec2(S, S));
			char vd[24]; FmtDist(vd, sizeof(vd), half);
			ImGui::TextDisabled("%s   view +/-%s%s", mv.filter >= 0 ? mv.filterName.c_str() : "all resources", vd, mv.scanning ? "   scanning..." : "");
			static float playerXYZ[3]{};
			static bool playerXYZValid = false, playerXYZSampled = false;
			static DWORD playerXYZTick = 0;
			static int playerXYZGeneration = -1;
			const DWORD coordinateNow = GetTickCount();
			const int coordinateGeneration = MapGeneration();
			if (!playerXYZSampled || coordinateGeneration != playerXYZGeneration || coordinateNow - playerXYZTick >= 1000) {
				playerXYZTick = coordinateNow; playerXYZGeneration = coordinateGeneration; playerXYZSampled = true;
				playerXYZValid = GetPlayerPos(playerXYZ);
			}
			if (playerXYZValid) ImGui::TextDisabled("Player Cell XYZ: %.1f, %.1f, %.1f m", playerXYZ[0], playerXYZ[1], playerXYZ[2]);
			else ImGui::TextDisabled("Player Cell XYZ: unavailable");
			ImGui::TextDisabled("Biome: %s", mv.playerBiome.empty() ? "unavailable" : mv.playerBiome.c_str());
			ImGui::EndGroup();
			ImGui::SameLine();
			ImGui::BeginGroup();
			for (const auto& e : mv.legend) {
				const ImVec2 q = ImGui::GetCursorScreenPos();
				dl->AddRectFilled(q, ImVec2(q.x + 10, q.y + 12), e.color);
				ImGui::Dummy(ImVec2(14, 0));
				ImGui::SameLine();
				if (e.nearest >= 0) { char d[24]; FmtDist(d, sizeof(d), e.nearest); ImGui::Text("%-16s %8s %-2s", e.name.c_str(), d, Compass(e.bearing)); }
				else ImGui::TextDisabled("%-16s  not found yet", e.name.c_str());
			}
			ImGui::EndGroup();
			ImGui::End();
		}

		// ---------------- in-game Surface Map overlay ----------------
		// Projects world points with the game's own view-projection rows (read from its live camera).
		struct Proj
		{
			float M[16];
			float sw, sh;
			inline bool Project(float x, float y, float z, ImVec2& out) const
			{
				const float wc = M[12] * x + M[13] * y + M[14] * z + M[15];
				if (wc < 1.f) return false;
				const float inv = 1.f / wc;
				const float xc = M[0] * x + M[1] * y + M[2] * z + M[3];
				const float yc = M[4] * x + M[5] * y + M[6] * z + M[7];
				out = ImVec2((xc * inv + 1.f) * 0.5f * sw, (1.f - yc * inv) * 0.5f * sh);
				return true;
			}
			// Inverse of Project for points on the horizontal plane z = planeZ: where the ray through screen pixel (sx, sy) meets it. False when the ray
			// is parallel to the plane or leaves it behind the camera (a pixel at or above the horizon).
			inline bool OnPlane(float sx, float sy, float planeZ, float& x, float& y) const
			{
				const float nx = 2.f * sx / sw - 1.f, ny = 1.f - 2.f * sy / sh;
				const float a1 = M[0] - nx * M[12], b1 = M[1] - nx * M[13], c1 = -((M[2] - nx * M[14]) * planeZ + M[3] - nx * M[15]);
				const float a2 = M[4] - ny * M[12], b2 = M[5] - ny * M[13], c2 = -((M[6] - ny * M[14]) * planeZ + M[7] - ny * M[15]);
				const float det = a1 * b2 - a2 * b1;
				if (std::fabs(det) < 1e-9f) return false;
				x = (c1 * b2 - c2 * b1) / det;
				y = (a1 * c2 - a2 * c1) / det;
				return std::isfinite(x) && std::isfinite(y) && M[12] * x + M[13] * y + M[14] * planeZ + M[15] >= 1.f;
			}
		};

		// Sample a closed horizontal circle. Only height can change during repair.
		struct SurfaceRing
		{
			static constexpr int limit = 512;
			float radius = 0, spacing = 0;
			int count = 0, supported = 0, spikes = 0, filled = 0;
			ImVec2 offsets[limit], points[limit + 1];
			bool valid[limit + 1]{};
			float z[limit];
			bool terrain = false;

			void SetRadius(float r)
			{
				if (radius == r) return;
				radius = r;
				if (r <= 0) { count = 0; terrain = false; return; }
				// Round up to a multiple of eight, with roughly one vertex per grid cell.
				constexpr float tau = 6.283185307f;
				count = 8 * static_cast<int>(std::clamp(std::ceil(tau * r / 64.f), 9.f, limit / 8.f));
				spacing = tau * r / count;
				for (int i = 0; i < count; ++i) {
					const float angle = tau * i / count;
					offsets[i] = { r * std::cos(angle), r * std::sin(angle) };
				}
			}

			bool Repair()
			{
				supported = spikes = filled = 0;
				// Reject isolated excursions with agreeing shoulders, including across the seam.
				// A sustained step or slope has no matching pair of shoulders.
				bool reject[limit]{};
				for (int i = 0; i < count; ++i) {
					if (!std::isfinite(z[i])) continue;
					const float left = z[(i + count - 1) % count];
					if (!std::isfinite(left)) continue;
					for (int width = 1; width <= 2; ++width) {
						const float right = z[(i + width) % count];
						if (!std::isfinite(right) || std::fabs(right - left) > 12.f) continue;
						const float low = std::min(left, right) - 12.f, high = std::max(left, right) + 12.f;
						const float last = z[(i + width - 1) % count];
						if ((z[i] > high && last > high) || (z[i] < low && last < low)) {
							reject[i] = reject[(i + width - 1) % count] = true;
							break;
						}
					}
				}
				int start = -1;
				for (int i = 0; i < count; ++i) {
					if (reject[i]) { z[i] = NAN; ++spikes; }
					if (std::isfinite(z[i])) { ++supported; start = i; }
				}
				if (supported * 10 < count * 9) return false;
				int prev = start;
				for (int i = start + 1; i <= start + count; ++i) {
					const float end = z[i % count];
					if (!std::isfinite(end)) continue;
					const int missing = i - prev - 1;
					const float begin = z[prev % count];
					if (missing) {
						if (missing * spacing > 24.f || std::fabs(end - begin) > 12.f + missing * spacing) return false;
						for (int k = 1; k <= missing; ++k)
							z[(prev + k) % count] = begin + (end - begin) * k / (missing + 1);
						filled += missing;
					} else if (std::fabs(end - begin) > std::max(32.f, 4.f * spacing)) {
						return false; // unresolved discontinuity: avoid a vertical streak
					}
					prev = i;
				}
				return true;
			}

			void Sample(float x, float y)
			{
				for (int i = 0; i < count; ++i) {
					const auto& d = offsets[i];
					if (!TerrainHeightRobust(x + d.x, y + d.y, &z[i], true)) z[i] = NAN;
				}
				terrain = Repair();
			}

			void Project(const Proj& pr, float x, float y, float plane)
			{
				for (int i = 0; i < count; ++i) {
					const auto& d = offsets[i];
					auto& p = points[i];
					valid[i] = pr.Project(x + d.x, y + d.y, terrain ? z[i] : plane, p)
						&& std::isfinite(p.x) && std::isfinite(p.y);
				}
				points[count] = points[0];
				valid[count] = valid[0];
			}
		};

		// Where the mouse cursor points on the terrain: casts a ray through the cursor pixel using the game's own projection and
		// walks it down until it meets the terrain height grid. Returns false if the cursor is outside the window or over unseen terrain.
		bool CursorGround(const SMCamera& cam, float W, float H, float* gx, float* gy, bool reuseView, const std::shared_ptr<const DepthView>& depth)
		{
			// A stationary pointer need not march through hundreds of height samples.
			// Cache hits and misses until either the ray or the depth publication changes.
			static struct {
				float sx{}, sy{}, x{}, y{};
				bool valid = false, hit = false;
				std::weak_ptr<const DepthView> depth;
			} ray;
			if (!reuseView) ray.valid = false;
			POINT pt;
			RECT rc;
			if (!g_hwnd || !GetCursorPos(&pt) || !ScreenToClient(g_hwnd, &pt) || !GetClientRect(g_hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) return false;
			const float sx = pt.x * W / rc.right, sy = pt.y * H / rc.bottom;
			if (sx < 0 || sy < 0 || sx > W || sy > H) return false;
			if (ray.valid && sx == ray.sx && sy == ray.sy
				&& !depth.owner_before(ray.depth) && !ray.depth.owner_before(depth)) {
				*gx = ray.x; *gy = ray.y;
				return ray.hit;
			}
			ray.valid = true; ray.hit = false; ray.sx = sx; ray.sy = sy; ray.depth = depth;
			const float a = 2.f * sx / W - 1.f, b = 1.f - 2.f * sy / H;
			const float* M = cam.proj;
			const float A[9] = { M[0], M[1], M[2], M[4], M[5], M[6], M[12], M[13], M[14] };
			const float det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
			if (std::fabs(det) < 1e-9f) return false;
			const float id = 1.f / det;
			const float inv[9] = {
				(A[4] * A[8] - A[5] * A[7]) * id, (A[2] * A[7] - A[1] * A[8]) * id, (A[1] * A[5] - A[2] * A[4]) * id,
				(A[5] * A[6] - A[3] * A[8]) * id, (A[0] * A[8] - A[2] * A[6]) * id, (A[2] * A[3] - A[0] * A[5]) * id,
				(A[3] * A[7] - A[4] * A[6]) * id, (A[1] * A[6] - A[0] * A[7]) * id, (A[0] * A[4] - A[1] * A[3]) * id };
			auto pointAt = [&](float zv, float& x, float& y, float& z) {   // world point on the cursor ray at view depth zv
				const float rx = a * zv - M[3], ry = b * zv - M[7], rz = zv - M[15];
				x = inv[0] * rx + inv[1] * ry + inv[2] * rz;
				y = inv[3] * rx + inv[4] * ry + inv[5] * rz;
				z = inv[6] * rx + inv[7] * ry + inv[8] * rz;
			};
			const float z0 = cam.dist * 0.2f, z1 = cam.dist * 3.f, step = std::clamp(cam.dist * 0.004f, 2.f, 20.f);
			float prevZ = z0, x, y, z, th;
			bool prevAbove = false, havePrev = false;
			const float maxStep = step * 8.f;
			float advance = step;
			for (float zv = z0; zv <= z1; zv += advance) {
				advance = step;
				pointAt(zv, x, y, z);
				if (!TerrainHeightKnown(x, y, &th)) { havePrev = false; continue; }
				const bool above = z > th;
				// Far above the terrain the ray cannot reach it for a while: walk coarsely there (the bisection below still finds the crossing).
				if (above && z - th > step * 4.f) advance = std::clamp((z - th) * 0.25f, step, maxStep);
				if (havePrev && prevAbove && !above) {            // crossed the surface between prevZ and zv: refine
					float lo = prevZ, hi = zv;
					for (int i = 0; i < 14; ++i) {
						const float mid = 0.5f * (lo + hi);
						pointAt(mid, x, y, z);
						if (TerrainHeightKnown(x, y, &th) && z > th) lo = mid; else hi = mid;
					}
					pointAt(0.5f * (lo + hi), x, y, z);
					ray.hit = true; *gx = ray.x = x; *gy = ray.y = y;
					return true;
				}
				prevAbove = above; prevZ = zv; havePrev = true;
			}
			return false;
		}

		// ---- Surface Map overlay, one frame:
		//   PlanSurfaceFrame        what moved or changed since the quads were built
		//   BuildSurfaceQuads       (only when something changed) squares -> projected quads
		//   SubmitSurfaceQuads      terrain batch (pre-UI or at Present) or the ImGui fallback
		//   ResolveBuildPoint       where the "build here" point is (cursor on the terrain, else the map centre)
		//   DrawBuildRings          rings and cross-hair around that point
		//   DrawNearestLegend / DrawBuildPanel / DrawScaleBar   the text panels
		// The squares only change when the camera moves, the map data changes, or the terrain heights / depth capture are refreshed. While none of
		// that happens the finished quads are drawn again as they are; that is what keeps a still Surface Map cheap.

		// Everything the finished quads were built from.
		struct SurfaceKey
		{
			bool valid = false, bounded = false, coarse = false, hadDepth = false;
			int generation = -1;
			float tx = 0, ty = 0, tz = 0, dist = 0, W = 0, H = 0, proj[16] = {}, bounds[4] = {};
			long long rev = 0;
			unsigned gridRevision = 0;
			std::weak_ptr<const DepthView> depth;
			DWORD built = 0;
		};

		struct SurfaceFrame
		{
			const SMCamera* cam = nullptr;
			Proj pr{};
			float W = 0, H = 0;
			float half = 0;            // world area to request: about one camera distance around the target
			float ppm = 0;             // pixels per metre at the target
			float requestedHalf = 0;
			float player[3]{};
			float bounds[4]{};
			bool haveBounds = false;   // only draw inside the terrain the game has loaded
			std::shared_ptr<const DepthView> depth;   // the newest depth capture: squares under the ground or behind a ridge are not drawn
			int generation = 0;
			long long rev = 0;
			unsigned gridRevision = 0;
			DWORD tickNow = 0;
			bool camSame = false, refreshCells = false, depthChanged = false, heightsChanged = false, rebuild = false;
			const float* Bounds() const { return haveBounds ? bounds : nullptr; }
		};

		// Verbose-only accounting of why the squares were rebuilt. Aggregated: never one log line per redraw.
		struct RedrawStats
		{
			DWORD reportAt = 0;
			unsigned frames = 0, builds = 0, cameras = 0, revisions = 0, depths = 0, sizes = 0;
			unsigned cellRefreshes = 0, targetChanges = 0, distanceChanges = 0, matrixChanges = 0, initial = 0, completedBuilds = 0;
			float maxTargetDelta = 0, maxDistanceDelta = 0, maxMatrixDelta = 0;
			int maxMatrixIndex = -1;

			void Observe(const SurfaceFrame& f, const SurfaceKey& key, size_t quads)
			{
				const SMCamera& cam = *f.cam;
				if (f.rebuild) {
					initial += !key.valid;
					targetChanges += key.tx != cam.tx || key.ty != cam.ty;
					distanceChanges += key.dist != cam.dist;
					matrixChanges += std::memcmp(key.proj, cam.proj, sizeof(key.proj)) != 0;
					if (key.valid) {
						maxTargetDelta = std::max(maxTargetDelta, std::hypot(cam.tx - key.tx, cam.ty - key.ty));
						maxDistanceDelta = std::max(maxDistanceDelta, std::fabs(cam.dist - key.dist));
						for (int i = 0; i < 16; ++i) { const float delta = std::fabs(cam.proj[i] - key.proj[i]); if (delta > maxMatrixDelta) { maxMatrixDelta = delta; maxMatrixIndex = i; } }
					}
				}
				++frames;
				cellRefreshes += f.refreshCells;
				if (f.rebuild) { ++builds; cameras += !f.camSame; revisions += f.rev != key.rev; depths += f.depthChanged || f.heightsChanged; sizes += f.W != key.W || f.H != key.H; }
				if (!reportAt) reportAt = f.tickNow;
				if (f.tickNow - reportAt >= 5000) Report(f, quads);
			}

			void Report(const SurfaceFrame& f, size_t quads)
			{
				const SMCamera& cam = *f.cam;
				RS_VERBOSE_LOG("surface redraw summary: interval=%lums frames=%u rebuilds=%u cameraOrProjection=%u resourceRevision=%u depthUpdate=%u outputSize=%u actual=%.0fx%.0f rev=%lld quads=%zu cellRefreshes=%u", f.tickNow - reportAt, frames, builds, cameras, revisions, depths, sizes, f.W, f.H, f.rev, quads, cellRefreshes);
				RS_VERBOSE_LOG("surface rebuild detail: completed=%u initial=%u targetXY=%u distance=%u projection=%u maxDeltaTarget=%.9g maxDeltaDistance=%.9g maxDeltaMatrix=%.9g matrixIndex=%d target=(%.3f,%.3f,%.3f) camera=(%.3f,%.3f,%.3f) distance=%.3f; counts overlap; requests can exceed completed builds", completedBuilds, initial, targetChanges, distanceChanges, matrixChanges, maxTargetDelta, maxDistanceDelta, maxMatrixDelta, maxMatrixIndex, cam.tx, cam.ty, cam.tz, cam.px, cam.py, cam.pz, cam.dist);
				const DWORD now = f.tickNow;
				*this = RedrawStats{};
				reportAt = now;
			}
		};

		std::vector<SmQuad> g_surfQuads;     // all squares, projected
		std::vector<SmQuad> g_surfVisible;   // the same without the planet card and a prompt's box (Present path)
		bool g_surfVisibleValid = false;
		SurfaceKey g_surfKey;
		MapView g_surfView;
		bool g_surfCoarse = false;
		RedrawStats g_redraw;

		// Level of detail follows the zoom, with some hysteresis so it does not flicker at the boundary: coarse (32 m) squares once the scale bar reaches 250 m,
		// fine (8 m) squares when zoomed in closer. The two are never mixed in one view.
		SurfaceFrame PlanSurfaceFrame(const SMCamera& cam, float W, float H, const float* player)
		{
			SurfaceFrame f;
			f.cam = &cam;
			std::memcpy(f.pr.M, cam.proj, sizeof(f.pr.M));
			f.pr.sw = W; f.pr.sh = H;
			f.W = W; f.H = H;
			std::memcpy(f.player, player, sizeof(f.player));
			const float focal = W * 0.5f * std::sqrt(cam.proj[0] * cam.proj[0] + cam.proj[1] * cam.proj[1] + cam.proj[2] * cam.proj[2]);   // pixel focal length (the row's length: its sign and direction follow the map's rotation)
			f.half = std::min(6000.f, cam.dist * 1.15f);
			// The camera looks over the ground at a slant, so the far side of the screen (and its corners) shows ground well beyond one camera distance from
			// the target. Widen the requested square until it holds everything the screen can see: the ground points under the corners and edge midpoints.
			{
				float reach = 0.f;
				const float sxs[8] = { 0.f, W * 0.5f, W, 0.f, W, 0.f, W * 0.5f, W }, sys[8] = { 0.f, 0.f, 0.f, H * 0.5f, H * 0.5f, H, H, H };
				for (int i = 0; i < 8; ++i) {
					float gx, gy;
					if (f.pr.OnPlane(sxs[i], sys[i], cam.tz, gx, gy)) reach = std::max(reach, std::max(std::fabs(gx - cam.tx), std::fabs(gy - cam.ty)));
					else reach = 6000.f;   // the horizon is in view: ask for as much as the cap allows
				}
				const float wide = std::min(6000.f, reach * 1.05f);
				static float s_lastLogged = -1.f;
				if (VerboseLogsEnabled() && std::fabs(wide - s_lastLogged) > 64.f && (s_lastLogged = wide, true)) Log("surface footprint: screen reaches %.0f m from the target; requesting half=%.0f (camera distance %.0f -> %.0f)", reach, std::max(f.half, wide), cam.dist, f.half);
				f.half = std::max(f.half, wide);
			}
			f.ppm = focal / cam.dist;
			f.haveBounds = GetSurfaceMapBounds(f.bounds);
			f.depth = DepthViewLatest(cam);
			f.generation = MapGeneration();
			f.rev = MapRevision();
			f.tickNow = GetTickCount();
			if (g_surfCoarse ? f.ppm > 1.25f : f.ppm < 1.05f) g_surfCoarse = !g_surfCoarse;
			MapSetCoarseOnly(g_surfCoarse);

			const SurfaceKey& key = g_surfKey;
			f.camSame = key.valid && key.generation == f.generation && key.tx == cam.tx && key.ty == cam.ty && key.tz == cam.tz && key.dist == cam.dist && key.W == W && key.H == H
				&& std::memcmp(key.proj, cam.proj, sizeof(key.proj)) == 0;
			// a new depth capture only matters while something moves; for a still map it is applied at most once a second (late-loading terrain)
			f.gridRevision = TerrainRevision();
			const bool differentDepth = f.depth.owner_before(key.depth) || key.depth.owner_before(f.depth);
			f.depthChanged = differentDepth && (!f.depth || !key.hadDepth || f.tickNow - key.built > 1000);
			const MapView& mv = g_surfView;
			f.requestedHalf = std::ceil(f.half / 128.f) * 128.f + 128.f;
			auto stride = [](float scale, float size) { return std::max(1.f, std::ceil(2.2f / (scale * size))); };
			const float cachedScale = mv.half ? mv.pixels / (2.f * mv.half) : f.ppm;
			f.refreshCells = !key.valid || key.generation != f.generation || f.rev != key.rev || key.coarse != g_surfCoarse
				|| std::max(std::fabs(cam.tx - mv.centerX), std::fabs(cam.ty - mv.centerY)) + f.half > mv.half
				|| mv.half > f.requestedHalf + 256.f || stride(f.ppm, 32.f) != stride(cachedScale, 32.f)
				|| (!g_surfCoarse && stride(f.ppm, 8.f) != stride(cachedScale, 8.f))
				|| f.haveBounds != key.bounded || (f.haveBounds && std::memcmp(f.bounds, key.bounds, sizeof(f.bounds)) != 0);
			f.heightsChanged = !(f.gridRevision & 1u) && f.gridRevision != key.gridRevision
				&& (!key.gridRevision || f.tickNow - key.built >= 1000);
			f.rebuild = !f.camSame || f.refreshCells || f.depthChanged || f.heightsChanged;
			return f;
		}

		constexpr ImU32 QuadColor(unsigned c) { return (c & 0x00FFFFFF) | ((c >> 24) == 0x40 ? 0x40000000 : 0xAA000000); }

		// The quad over the world rectangle x0..x1, y0..y1; the west edge sits at height zA, the east edge at zB.
		bool ProjectQuad(const Proj& pr, float x0, float y0, float x1, float y1, float zA, float zB, unsigned color, SmQuad& q)
		{
			if (!pr.Project(x0, y0, zA, q.p[0]) || !pr.Project(x1, y0, zB, q.p[1]) || !pr.Project(x1, y1, zB, q.p[2]) || !pr.Project(x0, y1, zA, q.p[3])) return false;
			q.col = QuadColor(color);
			return true;
		}

		bool FarOffScreen(const ImVec2& p, float W, float H) { return p.x < -60.f || p.x > W + 60.f || p.y < -60.f || p.y > H + 60.f; }

		// Rebuilds g_surfQuads from the cached cells (biome coverage first, underneath the resource squares; same terrain/visibility path).
		void BuildSurfaceQuads(const SurfaceFrame& f, MapView& mv)
		{
			const SMCamera& cam = *f.cam;
			const Proj& pr = f.pr;
			const float W = f.W, H = f.H;
			const DepthView* depth = f.depth.get();
			for (auto& swatch : mv.swatches) swatch.visible = false;
			g_surfQuads.clear();
			struct Run { bool on = false; float x0 = 0, y = 0, s = 0, z0 = 0, z1 = 0; int n = 0; unsigned color = 0; int band = 0; } run;
			// Verbose diagnostics: squares considered / without terrain height / judged hidden by the depth test, by screen third (top, middle, bottom).
			int st[3][3] = {};
			// the terrain height for a square: from the stored height grid, or - where that has nothing yet - straight from the newest depth capture
			// Index heights by the retained cell list. Panning or rotating changes projection,
			// while a new list or changed terrain invalidates the corresponding samples.
			struct Heights { float z[4]{}; unsigned sampled = 0; };
			static std::vector<Heights> heights;
			const size_t biomeCount = mv.biomeCells.size(), total = biomeCount + mv.cells.size();
			if (f.refreshCells || f.gridRevision != g_surfKey.gridRevision || (f.gridRevision & 1u) || heights.size() != total) heights.assign(total, Heights{});
			auto groundZ = [&](Heights& cache, unsigned part, float x, float y, float* z) {
				if (!(cache.sampled & (1u << part))) {
					if (!TerrainHeightRobust(x, y, &cache.z[part])) cache.z[part] = NAN;
					cache.sampled |= 1u << part;
				}
				// A height far from the target's plane is a bad sample (it would draw the square edge-on, as a thin dark line), so it counts as unknown.
				const float limit = std::max(150.f, cam.dist * 0.25f);
				if (std::isfinite(cache.z[part]) && std::fabs(cache.z[part] - cam.tz) <= limit) { *z = cache.z[part]; return true; }
				if (!depth) return false;
				float zz;
				if (DepthSurfaceZ(*depth, x, y, cam.tz, 400.f, &zz) && std::fabs(zz - cam.tz) <= limit) { *z = zz; return true; }
				// Beyond what the depth capture covers (the far side of the screen has no terrain depth) the height is unknown. At that distance a few metres
				// of error move a square by a pixel or two, so it is placed on the target's ground plane rather than left out.
				*z = cam.tz;
				return true;
			};
			auto flush = [&]() {
				if (!run.on) return;
				run.on = false;
				const float wx0 = mv.centerX + run.x0, wy = mv.centerY + run.y, wx1 = wx0 + run.s * run.n;
				// under the ground / behind a ridge: test the first and the last square of the run (both must be hidden)
				if (depth && DepthHidden(*depth, wx0 + run.s * 0.5f, wy + run.s * 0.5f, run.z0) && DepthHidden(*depth, wx1 - run.s * 0.5f, wy + run.s * 0.5f, run.z1)) { st[run.band][2] += run.n; return; }
				ImVec2 mid;
				if (!pr.Project(0.5f * (wx0 + wx1), wy + run.s * 0.5f, 0.5f * (run.z0 + run.z1), mid) || FarOffScreen(mid, W, H)) return;
				SmQuad q;
				if (ProjectQuad(pr, wx0, wy, wx1, wy + run.s, run.z0, run.z1, run.color, q)) g_surfQuads.push_back(q);
			};
			const float margin = 0.45f * std::max(W, H);
			for (size_t index = 0; index < total; ++index) {
				const MapCellOut& c = index < biomeCount ? mv.biomeCells[index] : mv.cells[index - biomeCount];
				const float wx = mv.centerX + c.x, wy = mv.centerY + c.y, hs = c.size * 0.5f;
				if (wx > cam.tx + f.half || wx + c.size < cam.tx - f.half || wy > cam.ty + f.half || wy + c.size < cam.ty - f.half) continue;
				ImVec2 approx;
				if (pr.Project(wx + hs, wy + hs, cam.tz, approx) &&
					(approx.x < -margin || approx.x > W + margin || approx.y < -margin || approx.y > H + margin)) continue;
				const int band = std::clamp(static_cast<int>(approx.y / (H / 3.f)), 0, 2);
				++st[band][0];
				if (c.size >= 24.f) {   // big (coarse) squares are drawn as 2 x 2 pieces, each with its own height and its own visibility test, so they hug the terrain like the fine ones
					flush();
					const float s = c.size * 0.5f;
					for (int py = 0; py < 2; ++py) for (int px = 0; px < 2; ++px) {
						const float qx = wx + px * s, qy = wy + py * s, cx = qx + s * 0.5f, cy = qy + s * 0.5f;
						float qz;
						if (!groundZ(heights[index], py * 2 + px, cx, cy, &qz)) { ++st[band][1]; continue; }
						ImVec2 mid;
						if (!pr.Project(cx, cy, qz, mid)) continue;
						if (depth && DepthHidden(*depth, cx, cy, qz)) { ++st[band][2]; continue; }
						if (FarOffScreen(mid, W, H)) continue;
						if (c.biomeId && mid.x >= 0 && mid.x < W && mid.y >= 0 && mid.y < H)
							for (auto& b : mv.swatches) if (b.id == c.biomeId) { b.visible = true; break; }
						SmQuad q;
						if (ProjectQuad(pr, qx, qy, qx + s, qy + s, qz, qz, c.color, q)) g_surfQuads.push_back(q);
					}
					continue;
				}
				const int maxRun = c.size * f.ppm < 7.f ? 8 : 1;   // squares narrower than 7 pixels are joined, wider ones are not
				float z;
				if (!groundZ(heights[index], 0, wx + hs, wy + hs, &z)) { ++st[band][1]; flush(); continue; }   // no terrain seen here yet
				if (run.on && run.s == c.size && run.y == c.y && run.color == c.color && run.n < maxRun && std::fabs(c.x - (run.x0 + run.s * run.n)) < 0.01f && std::fabs(z - run.z1) < 1.5f) {
					++run.n; run.z1 = z;
				} else {
					flush();
					run = { true, c.x, c.y, c.size, z, z, 1, c.color, band };
				}
			}
			flush();
			if (VerboseLogsEnabled()) {
				++g_redraw.completedBuilds;
				static DWORD s_lastStats = 0;
				if (f.tickNow - s_lastStats >= 3000) {
					s_lastStats = f.tickNow;
					static const char* const kBand[3] = { "top", "middle", "bottom" };
					for (int b = 0; b < 3; ++b) Log("surface squares %-6s third: %d on screen, %d without terrain height, %d hidden by depth (cells %s, quads total %zu)", kBand[b], st[b][0], st[b][1], st[b][2], g_surfCoarse ? "coarse" : "fine", g_surfQuads.size());
				}
			}
			g_surfVisibleValid = false;
			SurfaceKey& key = g_surfKey;
			key.generation = f.generation;
			key.gridRevision = f.gridRevision;
			key.tz = cam.tz; key.coarse = g_surfCoarse; key.bounded = f.haveBounds;
			std::memcpy(key.bounds, f.bounds, sizeof(key.bounds));
			key.valid = true; key.tx = cam.tx; key.ty = cam.ty; key.dist = cam.dist; key.W = W; key.H = H; key.rev = f.rev; key.depth = f.depth; key.hadDepth = bool(f.depth); key.built = f.tickNow;
			std::memcpy(key.proj, cam.proj, sizeof(key.proj));
		}

		// The Present path keeps the card/prompt exclusions: a prompt over the map (fast travel...) is a centred box, and the planet card sits at the left.
		void FilterVisibleQuads(float W, float H, bool blocked)
		{
			// The planet card is positioned within the centered UI canvas on ultrawide.
			const float canvasWidth = std::min(W, H * (16.f / 9.f));
			const float canvasLeft = (W - canvasWidth) * 0.5f;
			const float cardLeft = canvasLeft + canvasWidth * 0.02f;
			const float cardRight = canvasLeft + canvasWidth * 0.26f;
			auto overlaps = [](const SmQuad& q, float left, float top, float right, float bottom) {
				const auto [x0, x1] = std::minmax({q.p[0].x, q.p[1].x, q.p[2].x, q.p[3].x});
				const auto [y0, y1] = std::minmax({q.p[0].y, q.p[1].y, q.p[2].y, q.p[3].y});
				return x1 >= left && x0 <= right && y1 >= top && y0 <= bottom;
			};
			g_surfVisible.clear();
			for (const SmQuad& q : g_surfQuads) {
				if ((q.p[0].y + q.p[1].y + q.p[2].y + q.p[3].y) * 0.25f > H * 0.90f) continue;
				if (overlaps(q, cardLeft, H * 0.04f, cardRight, H * 0.76f)) continue;
				if (blocked && overlaps(q, W * 0.29f, H * 0.27f, W * 0.71f, H * 0.62f)) continue;
				g_surfVisible.push_back(q);
			}
		}

		// Chooses the route for the squares (batch recorded before the native UI, batch drawn at Present, or ImGui) and uploads / draws them.
		void SubmitSurfaceQuads(const SurfaceFrame& f, ImDrawList* dl)
		{
			const float W = f.W, H = f.H;
			const auto frame = terrainFrame.fetch_add(1);
			const bool recorded = terrainDrawn.load() == frame;
			static unsigned missed = 0;
			static bool lastPreUI = false;
			static UINT lastW = 0, lastH = 0;
			if (!terrainPublished.load() || lastW != outputWidth || lastH != outputHeight || recorded) missed = 0;
			else if (lastPreUI && missed < 4) ++missed;
			lastW = outputWidth; lastH = outputHeight;
			const bool canBatch = g_fmt == DXGI_FORMAT_R8G8B8A8_UNORM && !terrainFailed.load()
				&& !g_surfQuads.empty() && f.generation == MapGeneration();
			const bool preUI = canBatch && compatibleOutput && W == outputWidth && H == outputHeight
				&& originalComposite && missed < 4;
			const bool routeChanged = lastPreUI != preUI;
			lastPreUI = preUI;
			if (routeChanged) RS_VERBOSE_LOG("surface terrain route: preUI=%d output=%ux%u missed=%u", preUI, outputWidth, outputHeight, missed);
			auto publish = [&](const std::vector<SmQuad>& quads, bool changed) {
				// A rebuild that produced identical quads is not uploaded again.
				if (changed && !routeChanged && TerrainUnchanged(quads, f.generation, preUI)) changed = false;
				if (changed || routeChanged || !terrainPublished.load()) {
					if (!PublishTerrain(g_dev, quads, f.generation, preUI)) {
						if (!terrainFailed.exchange(true)) Log("surface map: terrain upload failed, using ImGui");
						return false;
					}
					if (terrainPublished.load()) RememberPublished(quads, f.generation, preUI);
				}
				terrainWanted = terrainPublished.load();
				return terrainWanted;
			};
			// On a first frame or isolated missed composite, wait for the next native pass.
			// Painting at Present here would briefly cover the native POIs.
			if (preUI) publish(g_surfQuads, f.rebuild);
			if (preUI || recorded) return;
			const bool blocked = g_menuBlocksMap.load();
			static bool lastBlocked = false;
			const bool changed = !g_surfVisibleValid || blocked != lastBlocked;
			if (changed) {
				FilterVisibleQuads(W, H, blocked);
				lastBlocked = blocked;
				g_surfVisibleValid = true;
			}
			// Upload the filtered batch once rather than expanding every square
			// to four ImGui vertices and six indices on every stationary frame.
			drawPresentBatch = canBatch && !g_surfVisible.empty() && publish(g_surfVisible, changed);
			if (drawPresentBatch) return;
			// ImGui fallback for other formats or an unavailable batch.
			const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
			for (size_t base = 0; base < g_surfVisible.size(); base += 8000) {   // batches keep the vertex count of one reserve small
				const size_t n = std::min<size_t>(8000, g_surfVisible.size() - base);
				dl->PrimReserve(static_cast<int>(n) * 6, static_cast<int>(n) * 4);
				for (size_t k = 0; k < n; ++k) {
					const SmQuad& q = g_surfVisible[base + k];
					const ImDrawIdx vi = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
					dl->PrimWriteVtx(q.p[0], uv, q.col); dl->PrimWriteVtx(q.p[1], uv, q.col); dl->PrimWriteVtx(q.p[2], uv, q.col); dl->PrimWriteVtx(q.p[3], uv, q.col);
					dl->PrimWriteIdx(vi); dl->PrimWriteIdx(vi + 1); dl->PrimWriteIdx(vi + 2); dl->PrimWriteIdx(vi); dl->PrimWriteIdx(vi + 2); dl->PrimWriteIdx(vi + 3);
				}
			}
		}

		// "if I build here": the point under the mouse cursor (the map centre when the cursor is not over terrain).
		// Returns true when this frame continues a recent view of the same map generation.
		bool ResolveBuildPoint(const SurfaceFrame& f, float& bx, float& by)
		{
			const SMCamera& cam = *f.cam;
			const float W = f.W, H = f.H;
			bx = cam.tx; by = cam.ty;
			// with a prompt open the mouse belongs to the prompt: keep the last point so the "Build at the +" numbers do not change under it
			static float s_curX = 0, s_curY = 0; static bool s_curOk = false;
			static SMCamera pointCamera{};
			static int pointGeneration = -1;
			static float pointW = 0, pointH = 0;
			static DWORD pointFrame = 0;
			static int lastFrameGeneration = -1;
			const int generation = f.generation;
			const bool continuousView = f.tickNow - pointFrame < 500 && generation == lastFrameGeneration;
			lastFrameGeneration = generation;
			const bool samePointView = s_curOk && continuousView && W == pointW && H == pointH && generation == pointGeneration && pointCamera.tx == cam.tx && pointCamera.ty == cam.ty && pointCamera.tz == cam.tz && pointCamera.dist == cam.dist && std::memcmp(pointCamera.proj, cam.proj, sizeof(cam.proj)) == 0;
			pointFrame = f.tickNow;
			float gx, gy;
			int pointSource = 0; // 0=map center, 1=cursor ground, 2=held during a transient miss, 3=prompt
			if (g_menuBlocksMap && samePointView) { bx = s_curX; by = s_curY; pointSource = 3; }
			else {
				if (CursorGround(cam, W, H, &gx, &gy, f.camSame && continuousView, f.depth) && (!f.haveBounds || (gx >= f.bounds[0] && gx <= f.bounds[2] && gy >= f.bounds[1] && gy <= f.bounds[3]))) {
					bx = gx; by = gy; pointSource = 1;
					s_curX = bx; s_curY = by; s_curOk = true; pointCamera = cam; pointGeneration = generation; pointW = W; pointH = H;
				} else if (samePointView) { bx = s_curX; by = s_curY; pointSource = 2; }
				else s_curOk = false;
			}
			static int lastPointSource = -1;
			if (pointSource != lastPointSource) { RS_VERBOSE_LOG("surface rings: pointSource=%s center=(%.1f,%.1f) planeZ=%.1f", pointSource == 1 ? "cursor-ground" : pointSource == 2 ? "held-same-view" : pointSource == 3 ? "prompt-held" : "map-center", bx, by, cam.tz); lastPointSource = pointSource; }
			return continuousView;
		}

		// Smooths the build point, re-samples the ring heights when needed and draws the rings and the cross-hair. The point is updated in place.
		void DrawBuildRings(const SurfaceFrame& f, RingRange range, bool continuousView, float& bx, float& by, ImDrawList* dl)
		{
			const SMCamera& cam = *f.cam;
			// Keep the existing smoothed XY center for rings, coordinates and area queries.
			static bool s_have = false;
			static float s_bx = 0, s_by = 0;
			if (s_have && continuousView) {
				const float delta = std::hypot(bx - s_bx, by - s_by);
				if (delta > 0.01f && delta < 60.f) {
					bx = s_bx + (bx - s_bx) * 0.5f;
					by = s_by + (by - s_by) * 0.5f;
				}
			}
			const float radii[] = { range.primary, range.outer };
			const float ringZ = cam.tz;
			static SurfaceRing cached[2];
			static unsigned sampledRevision = 0;
			static DWORD sampledAt = 0, lastReport = 0;
			static float sampledX = 0, sampledY = 0;   // where the ring heights were last sampled
			static float centerZ = NAN;
			static bool retry = false;
			const bool blocked = g_menuBlocksMap.load();
			const bool continuous = s_have && continuousView;
			const bool sameCenter = continuous && bx == s_bx && by == s_by;
			const bool sameRadii = cached[0].radius == radii[0] && cached[1].radius == radii[1];
			const unsigned revision = TerrainRevision();
			// A moving cursor would otherwise re-sample up to ~1000 heights every frame. Sample after the point has moved 8 m, or 100 ms after
			// it moved at all (so the rings settle once the mouse stops); in between the rings are only re-projected at the new point.
			const float moved = std::hypot(bx - sampledX, by - sampledY);
			const bool centerStale = !continuous || moved >= 8.f || (moved > 0.f && f.tickNow - sampledAt >= 100);
			const bool refresh = centerStale || !sameRadii || retry ||
				(revision != sampledRevision && (!sampledRevision || !f.camSame || f.tickNow - sampledAt >= 1000));
			if (!blocked && refresh) {
				// Never wait on the worker or join samples from two different grid updates.
				centerZ = NAN;
				for (int i = 0; i < 2; ++i) {
					auto& ring = cached[i];
					ring.SetRadius(radii[i]);
					if (ring.count && !(revision & 1u)) ring.Sample(bx, by);
				}
				if (!(revision & 1u)) TerrainHeightRobust(bx, by, &centerZ, true);
				retry = (revision & 1u) || TerrainRevision() != revision || MapGeneration() != f.generation;
				if (retry) {
					for (auto& ring : cached) ring.terrain = false;
					centerZ = NAN;
				} else {
					sampledRevision = revision;
					sampledAt = f.tickNow;
					sampledX = bx; sampledY = by;
					if (VerboseLogsEnabled() && (!lastReport || f.tickNow - lastReport >= 5000)) {
						lastReport = f.tickNow;
						for (const auto& ring : cached) if (ring.count)
							RS_VERBOSE_LOG("surface ring terrain: radius=%.2f mode=%s supported=%d/%d spikes=%d filled=%d revision=%u",
								ring.radius, ring.terrain ? "terrain" : "flat", ring.supported, ring.count, ring.spikes, ring.terrain ? ring.filled : 0, revision);
					}
				}
			} else if (!blocked && !sameCenter && !(revision & 1u)) {
				// Not re-sampled, but the point moved: keep the cross-hair on the ground.
				float z = NAN;
				if (TerrainHeightRobust(bx, by, &z, true)) centerZ = z;
			}
			unsigned drawnMask = 0;
			for (int pass = 0; !blocked && pass < 2; ++pass) {
				const int ri = MatchesBeacon(radii[0]) ? 1 - pass : pass;
				auto& ring = cached[ri];
				const float R = radii[ri];
				if (!ring.count) continue;
				if (refresh || !f.camSame || !sameCenter) ring.Project(f.pr, bx, by, ringZ);
				for (int first = 0; first <= ring.count;) {
					int end = first;
					while (end <= ring.count && ring.valid[end]) ++end;
					if (end - first > 1) {
						dl->AddPolyline(ring.points + first, end - first, RingColor(R, 230), ImDrawFlags_None, ri == 0 ? 2.f : 1.5f);
						drawnMask |= 1u << ri;
					}
					first = end + 1;
				}
			}
			static unsigned lastMask = ~0u;
			if (drawnMask != lastMask) { RS_VERBOSE_LOG("surface rings: projectedDrawMask=%u menuBlocked=%d planeZ=%.1f cameraDistance=%.1f", drawnMask, g_menuBlocksMap.load() ? 1 : 0, ringZ, cam.dist); lastMask = drawnMask; }
			// Project the existing center onto supported ground when available.
			s_bx = bx; s_by = by; s_have = !blocked;
			ImVec2 ctr;
			if (!g_menuBlocksMap && f.pr.Project(bx, by, std::isfinite(centerZ) ? centerZ : ringZ, ctr)) {
				dl->AddLine(ImVec2(ctr.x - 9, ctr.y), ImVec2(ctr.x + 9, ctr.y), IM_COL32(255, 255, 255, 230), 2.f);
				dl->AddLine(ImVec2(ctr.x, ctr.y - 9), ImVec2(ctr.x, ctr.y + 9), IM_COL32(255, 255, 255, 230), 2.f);
			}
		}

		// One legend line: a colour swatch and its text.
		void DrawLegendRow(ImDrawList* dl, float x, float y, ImU32 swatch, const char* text)
		{
			dl->AddRectFilled(ImVec2(x, y + 2), ImVec2(x + 12, y + 14), swatch);
			dl->AddText(ImVec2(x + 20, y), IM_COL32(235, 235, 235, 235), text);
		}

		// Top right: the nearest deposit of every resource, the player's biome and the biome swatches in view. Returns the y below it.
		float DrawNearestLegend(const MapView& mv, float W, float lx, float ly, ImDrawList* dl)
		{
			const auto extraRows = int(!mv.playerBiome.empty()) + std::count_if(mv.swatches.begin(), mv.swatches.end(), [](const auto& b) { return b.visible; });
			dl->AddRectFilled(ImVec2(lx - 10, ly - 8), ImVec2(W - 20, ly + 26.f + (mv.legend.size() + extraRows) * 20.f), IM_COL32(10, 12, 16, 200), 4.f);
			dl->AddText(ImVec2(lx, ly), IM_COL32(255, 255, 255, 230), "Nearest to you");
			float yy = ly + 22.f;
			for (const auto& e : mv.legend) {
				char line[96];
				if (e.nearest >= 0) snprintf(line, sizeof(line), "%-14s %6.0f m %s", e.name.c_str(), e.nearest, Compass(e.bearing)); else snprintf(line, sizeof(line), "%-14s not found yet", e.name.c_str());
				DrawLegendRow(dl, lx, yy, e.color, line);
				yy += 20.f;
			}
			if (!mv.playerBiome.empty()) {
				char label[256];
				snprintf(label, sizeof(label), "Player biome: %s", mv.playerBiome.c_str());
				dl->AddText(ImVec2(lx, yy), IM_COL32(235, 235, 235, 235), label);
				yy += 20.f;
			}
			for (const auto& biome : mv.swatches) if (biome.visible) {
				DrawLegendRow(dl, lx, yy, biome.color, biome.name.c_str());
				yy += 20.f;
			}
			return yy;
		}

		// "Build at the +": the selected point's coordinates and the resources inside the configured rings.
		void DrawBuildPanel(const SurfaceFrame& f, RingRange range, bool continuousView, float bx, float by, float W, float lx, float yy, ImDrawList* dl)
		{
			const auto& summary = GetAreaSummary(bx, by, range);
			const auto& area = summary.rows;
			static const std::string paletteHint = GetKeys().palette > 0 ? KeyName(GetKeys().palette) + " - Toggle Color Palette" : "";
			float y2 = yy + 10.f;
			dl->AddRectFilled(ImVec2(lx - 10, y2 - 6.f), ImVec2(W - 20, y2 + 68.f + (g_mapCoordinates ? 100.f : 0.f) + (std::max<size_t>(1, area.size()) + summary.hasOuter + !paletteHint.empty()) * 20.f), IM_COL32(10, 12, 16, 200), 4.f);
			char hd[96];
			snprintf(hd, sizeof(hd), "Build at the +%s", range.primary && summary.partial ? "  partial scan" : "");
			dl->AddText(ImVec2(lx, y2), IM_COL32(255, 255, 255, 230), hd);
			y2 += 22.f;
			static DWORD coordinateTick = 0;
			static int coordinateGeneration = -1;
			static float pointX = NAN, pointY = NAN, pointZ = NAN;
			static bool wasEnabled = false;
			const bool fresh = !continuousView || f.generation != coordinateGeneration || g_mapCoordinates != wasEnabled;
			const bool heartbeat = f.tickNow - coordinateTick >= 1000;
			if (fresh || pointX != bx || pointY != by || f.depthChanged || f.heightsChanged || heartbeat) {
				coordinateGeneration = f.generation;
				if (fresh || heartbeat) coordinateTick = f.tickNow;
				pointX = bx; pointY = by;
				if (!TerrainHeightRobust(bx, by, &pointZ)) pointZ = NAN;
				if (g_mapCoordinates)
					RequestMapCoordinates(bx, by, pointZ, fresh);
			}
			wasEnabled = g_mapCoordinates;
			CoordinateEstimate playerEstimate, pointEstimate;
			if (g_mapCoordinates) GetCoordinateEstimates(playerEstimate, pointEstimate);
			const float* xyz = pointEstimate.valid ? pointEstimate.xyz : nullptr;
			char selectedXY[112], selectedZ[112];
			snprintf(selectedXY, sizeof(selectedXY), "Cell XY: %.1f, %.1f m", xyz ? xyz[0] : bx, xyz ? xyz[1] : by);
			const float z = xyz ? xyz[2] : pointZ;
			if (std::isfinite(z)) snprintf(selectedZ, sizeof(selectedZ), "Cell Ground Z: %.1f m", z);
			else snprintf(selectedZ, sizeof(selectedZ), "Cell Ground Z: unavailable");
			dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), selectedXY);
			y2 += 20.f;
			dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), selectedZ);
			y2 += 20.f;
			if (g_mapCoordinates) {
				auto drawEstimate = [&](const char* role, const CoordinateEstimate& value) {
					char lat[64] = "unavailable", lon[64] = "unavailable", line[112];
					if (value.valid) { FormatGeoAngle(lat, sizeof(lat), value.latitude, true); FormatGeoAngle(lon, sizeof(lon), value.longitude, false); }
					snprintf(line, sizeof(line), "%s Lat(Y): %s", role, lat);
					dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), line); y2 += 20.f;
					snprintf(line, sizeof(line), "       Lon(X): %s", lon);
					dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), line); y2 += 20.f;
				};
				drawEstimate("Player", playerEstimate); drawEstimate("Point", pointEstimate);
				dl->AddText(ImVec2(lx, y2), IM_COL32(175, 175, 175, 230), g_coordinateDMS ? "Estimated DMS" : "Estimated radians"); y2 += 20.f;
			}
			if (area.empty()) dl->AddText(ImVec2(lx, y2), IM_COL32(200, 200, 200, 220), !range.primary ? "Area rings disabled" : summary.partial ? "No resources found yet" : "No resources found");
			bool outer = false;
			for (const auto& e : area) {
				if (e.outerOnly && !outer) {
					dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), "----- Outer Radius -----");
					outer = true; y2 += 20.f;
				}
				char line[96];
				snprintf(line, sizeof(line), "%-14s %3.0f%%", e.name.c_str(), e.coverage * 100.f);
				DrawLegendRow(dl, lx, y2, e.color, line);
				y2 += 20.f;
			}
			if (area.empty()) y2 += 20.f;
			if (!paletteHint.empty()) dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), paletteHint.c_str());
		}

		// Scale bar: how far the map is zoomed (pixels per metre at the point the camera looks at).
		void DrawScaleBar(float W, float ppm, ImDrawList* dl)
		{
			static const float steps[] = { 10, 25, 50, 100, 250, 500, 1000, 2000, 5000, 10000 };
			float len = steps[0];
			for (float s : steps) { len = s; if (s * ppm >= 110.f) break; }
			const float px = len * ppm;
			char lab[48];
			if (len >= 1000.f) snprintf(lab, sizeof(lab), "%.0f km", len / 1000.f); else snprintf(lab, sizeof(lab), "%.0f m", len);
			const ImVec2 ts = ImGui::CalcTextSize(lab);
			const float cx = W * 0.5f, y0 = 12.f;
			dl->AddRectFilled(ImVec2(cx - px * 0.5f - 12.f, y0 - 4.f), ImVec2(cx + px * 0.5f + 12.f, y0 + 12.f + ts.y), IM_COL32(10, 12, 16, 200), 4.f);
			const ImU32 white = IM_COL32(255, 255, 255, 235);
			dl->AddLine(ImVec2(cx - px * 0.5f, y0 + 4.f), ImVec2(cx + px * 0.5f, y0 + 4.f), white, 2.f);
			dl->AddLine(ImVec2(cx - px * 0.5f, y0), ImVec2(cx - px * 0.5f, y0 + 8.f), white, 2.f);
			dl->AddLine(ImVec2(cx + px * 0.5f, y0), ImVec2(cx + px * 0.5f, y0 + 8.f), white, 2.f);
			dl->AddText(ImVec2(cx - ts.x * 0.5f, y0 + 10.f), white, lab);
		}

		void DrawSurfaceMapOverlay(const SMCamera& cam)
		{
			if (!cam.hasProj) return;
			ImGuiIO& io = ImGui::GetIO();
			const float W = io.DisplaySize.x, H = io.DisplaySize.y;
			if (!(W >= 1 && H >= 1)) return;

			// Depth copies run on the queue that renders the scene. With a separate scene queue that is g_depthQueue. Without one, the presentation queue
			// does it only when it is a normal-priority queue (the single-queue case); a high-priority presentation queue (FSR 3 frame generation) means the
			// scene is rendered elsewhere, so DepthTick waits (it returns on a null queue) until HookExec has captured that queue.
			ID3D12CommandQueue* const depthQueue = CopyDepthQueueRef();
			ID3D12CommandQueue* submitQueue = depthQueue;
			if (!submitQueue) {
				ID3D12CommandQueue* const presentQueue = g_queue.load(std::memory_order_acquire);
				if (presentQueue && presentQueue->GetDesc().Priority == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) submitQueue = presentQueue;
			}
			DepthTick(g_dev, submitQueue, cam, W, H);
			if (depthQueue) depthQueue->Release();
			float pp[3]{};
			const bool playerOK = GetPlayerPos(pp);
			static int lastPlayerOK = -1;
			if (lastPlayerOK != static_cast<int>(playerOK)) { RS_VERBOSE_LOG("surface visibility: playerAvailable=%d", playerOK); lastPlayerOK = playerOK; }
			if (!playerOK) return;

			const SurfaceFrame f = PlanSurfaceFrame(cam, W, H, pp);
			if (VerboseLogsEnabled()) g_redraw.Observe(f, g_surfKey, g_surfQuads.size());

			MapView& mv = g_surfView;
			GetMapView(mv, f.requestedHalf, cam.tx - pp[0], cam.ty - pp[1], f.ppm * 2.f * f.requestedHalf, f.Bounds(), f.refreshCells, g_surfCoarse);
			if (f.generation != MapGeneration()) { g_surfKey.valid = false; return; }
			if (!mv.valid) {
				g_surfKey.valid = false;
				mv.legend.clear();
				mv.playerBiome.clear();
			}
			MapSetInterest(true, cam.tx, cam.ty, std::min(std::max(cam.dist, f.half / 1.15f), 5000.f));   // the fine scan must reach what the screen shows, not just one camera distance
			static int lastValid = -1;
			if (lastValid != static_cast<int>(mv.valid)) { RS_VERBOSE_LOG("surface visibility: resourceMapValid=%d scanning=%d; rings independent of resource scan", mv.valid, mv.scanning); lastValid = mv.valid; }

			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			if (mv.valid) { // Only resource quads depend on scan availability.
				if (f.rebuild) BuildSurfaceQuads(f, mv);
				SubmitSurfaceQuads(f, dl);
			}

			float bx, by;
			const bool continuousView = ResolveBuildPoint(f, bx, by);
			const auto range = ResolveRings(g_overlayInner, g_overlayOuter);
			DrawBuildRings(f, range, continuousView, bx, by, dl);

			if (!mv.valid) return; // Resource legend/panel await a valid scan; rings above remain visible.
			const float lx = W - 330.f;
			const float below = DrawNearestLegend(mv, W, lx, 70.f, dl);
			DrawBuildPanel(f, range, continuousView, bx, by, W, lx, below, dl);
			DrawScaleBar(W, f.ppm, dl);
		}

		void Render(IDXGISwapChain* sc)
		{
			// The swapchain interface is looked up once and kept (released on a different swapchain and in CleanupInit), not queried every frame.
			if (!g_sc3 || g_scOwner != sc) {
				g_sc3.Reset();
				g_scOwner = nullptr;
				if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&g_sc3)))) return;
				g_scOwner = sc;
			}
			const UINT idx = g_sc3->GetCurrentBackBufferIndex();
			if (idx >= g_frames.size()) return;
			auto& f = g_frames[idx];

			const bool trace = VerboseLogsEnabled();
			LARGE_INTEGER start{}, ready{}, drawn{};
			if (trace) QueryPerformanceCounter(&start);
			if (!WaitFence(g_fence, f.fenceVal)) {
				g_failed = true;
				Log("overlay: frame completion unconfirmed, disabled");
				return;
			}

			if (trace) QueryPerformanceCounter(&ready);
			ImGui_ImplDX12_NewFrame();
			ImGui_ImplWin32_NewFrame();
			ImGui::NewFrame();
			DrawUI();
#ifdef RS_DEV_BUILD
			DrawLogWindow();
#endif
			ImGui::Render();
			if (trace) QueryPerformanceCounter(&drawn);

			f.alloc->Reset();
			g_cl->Reset(f.alloc, nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = f.backbuf;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
			g_cl->ResourceBarrier(1, &b);
			g_cl->OMSetRenderTargets(1, &f.rtv, FALSE, nullptr);
			if (drawPresentBatch) {
				if (const auto* batch = ReserveTerrain(g_cl, false)) {
					const auto size = ImGui::GetIO().DisplaySize;
					RecordTerrain(g_cl, *batch, static_cast<UINT>(size.x), static_cast<UINT>(size.y));
					static bool logged = false;
					if (!logged) {
						RS_VERBOSE_LOG("surface map: recorded cached Present terrain (%u quads, 1 draw)", batch->count);
						logged = true;
					}
				}
			}
			g_cl->SetDescriptorHeaps(1, &g_srvHeap);
			ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_cl);
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			g_cl->ResourceBarrier(1, &b);
			g_cl->Close();
			ID3D12CommandList* lists[] = { g_cl };
			const UINT64 completedBefore = g_fence->GetCompletedValue();
			g_queue.load()->ExecuteCommandLists(1, lists);
			f.fenceVal = ++g_fenceCounter;
			if (FAILED(g_queue.load()->Signal(g_fence, f.fenceVal))) {
				g_failed = true;
				Log("overlay: frame signal failed, disabled");
			}
			gpudiag::Note(gpudiag::Op::OverlayFrame, g_queue.load(), sc, f.fenceVal, completedBefore, idx | (drawPresentBatch ? 0x100u : 0u));
			if (g_traceFrames > 0) {   // the first frames after init and after each Surface Map open (VerboseLogs): where every frame went
				--g_traceFrames;
				RS_VERBOSE_LOG("overlay frame trace: thread %lu swapchain %p back buffer %u (%p) queue %p fence %llu (completed %llu) present-terrain %d sync %u flags 0x%X surface %d",
					GetCurrentThreadId(), static_cast<void*>(sc), idx, static_cast<void*>(f.backbuf), static_cast<void*>(g_queue.load()), static_cast<unsigned long long>(f.fenceVal),
					static_cast<unsigned long long>(g_fence->GetCompletedValue()), drawPresentBatch ? 1 : 0, g_presentSync, g_presentFlags, g_smActive ? 1 : 0);
			}
			if (trace) {
				// CPU submission and waits only. No extra GPU operations or per-frame log I/O.
				static struct Timing {
					DWORD since = 0;
					unsigned frames = 0;
					long long wait = 0, ui = 0, submit = 0, peak = 0;
				} timings[3];
				const int view = g_smActive ? 2 : g_miniVisible ? 1 : 0;
				auto& t = timings[view];
				LARGE_INTEGER done{};
				QueryPerformanceCounter(&done);
				const DWORD now = GetTickCount();
				if (!t.frames) t.since = now;
				++t.frames;
				t.wait += ready.QuadPart - start.QuadPart;
				t.ui += drawn.QuadPart - ready.QuadPart;
				t.submit += done.QuadPart - drawn.QuadPart;
				t.peak = std::max(t.peak, done.QuadPart - start.QuadPart);
				if (now - t.since >= 5000) {
					LARGE_INTEGER freq{};
					QueryPerformanceFrequency(&freq);
					const double ms = 1000. / freq.QuadPart;
					RS_VERBOSE_LOG("overlay CPU: view=%s frames=%u meanMs(wait=%.3f ui=%.3f submit=%.3f) peakTotalMs=%.3f",
						view == 2 ? "surface" : view == 1 ? "mini" : "panel", t.frames,
						ms*t.wait/t.frames, ms*t.ui/t.frames, ms*t.submit/t.frames, ms*t.peak);
					t = {};
				}
			}
		}

		// The game replaced its D3D12 device / swapchain (a display-mode change rebuilds the renderer: "D3D12: Removing Device"). Everything built for the
		// old one (queue, device reference, frames, heaps, the ImGui backend, terrain batches) is dead weight that must not outlive it: let it all go and
		// start again on the new swapchain (the next ExecuteCommandLists captures the new direct queue, the next Present runs InitImGui).
		void ResetForNewDevice(IDXGISwapChain* sc, bool removed)
		{
			Log("overlay: device or swapchain replaced (swapchain %p -> %p, device removed: %d, reason 0x%08lX), releasing the old GPU objects and starting over", static_cast<void*>(g_initSc),
				static_cast<void*>(sc), static_cast<int>(removed), g_dev ? static_cast<unsigned long>(g_dev->GetDeviceRemovedReason()) : 0ul);
			gpudiag::Note(gpudiag::Op::Reset, nullptr, sc, 0, 0, removed ? 1u : 0u);
			InvalidateTerrain();
			DisarmDepthCapture();
			DepthSetDevice(nullptr);   // the next InitImGui names the new device; until then textures of any device are tracked
			if (!removed && !WaitIdle()) Log("overlay: old queue completion unconfirmed, releasing anyway");   // the game stopped using it: nothing new is being recorded
			ImGui_ImplDX12_Shutdown();
			ImGui_ImplWin32_Shutdown();
			ImGui::DestroyContext();
			for (auto& slot : terrainPool) slot = {};
			terrainPipeline.Reset();
			terrainRoot.Reset();
			bool sameDevice = false;
			if (!removed && g_dev && sc) {
				ID3D12Device* scDev = nullptr;
				if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&scDev))) && scDev) {
					sameDevice = (scDev == g_dev);
					scDev->Release();
				}
			}
			DepthClose();
			UINT64 scDepthSerial = 0;
			if (sameDevice && LookupSwapChain(sc, nullptr, &scDepthSerial)) {
				// Retire depth textures created before the replacement swapchain (covering swaps without ResizeBuffers)
				// while preserving new depth textures already created after it.
				DepthRetireBefore(scDepthSerial + 1);
			} else {
				DepthBeginResize();
			}
			CleanupInit();   // frames, command list, fence, heaps, device reference, cached swapchain interface
			g_init = false;
			g_failed = false;
			ReleaseQueues();
			PurgeSwapChainQueues(sc);   // keep the replacement swapchain's entry, forget (and release the queues of) the rest
		}

		// Chooses the direct queue ImGui draws on for this swapchain, before InitImGui. Drawing on a back buffer is ordered with its presentation only
		// on the queue the swapchain was created on. On any other queue the drawing can run after the buffer was handed to the display, or before the
		// frame generation layer has written it. That is a likely cause of the "device lost" crashes reported with DLSS Frame Generation. So the
		// queue recorded when the swapchain was created is used, found by the swapchain or, when a wrapper stands between, by its first back buffer.
		// The first direct queue seen on the device (how every version up to 1.2.2 chose) is only used when the swapchain's creation was not seen at
		// all (a hot reload) and nothing points to frame generation. Otherwise nothing is drawn: no overlay is better than a lost device.
		// Runs apart from HookPresentImpl because that function uses __try, which cannot share a function with objects that need unwinding.
		// Returns false while no queue may be used (retried at most twice a second).
		bool SelectPresentQueue(IDXGISwapChain* sc)
		{
			static DWORD lastFailure = 0;               // Present thread only
			static IDXGISwapChain* loggedRefusal = nullptr;
			const DWORD now = GetTickCount();
			if (lastFailure && now - lastFailure < 500) return false;
			lastFailure = now;
			LogGraphicsModules();
			ComPtr<ID3D12Device> scDev;
			if (FAILED(sc->GetDevice(IID_PPV_ARGS(&scDev))) || !scDev) {
				if (loggedRefusal != sc) { loggedRefusal = sc; Log("overlay: swapchain %p has no D3D12 device; not drawing over it", static_cast<void*>(sc)); }
				return false;
			}
			g_presentDev.store(scDev.Get(), std::memory_order_release);   // from here HookExec looks for the fallback queue on this device

			ComPtr<ID3D12CommandQueue> q;
			const char* how = nullptr;
			if (LookupSwapChain(sc, &q, nullptr) && q) how = "the queue the swapchain was created on";
			else if (AdoptSwapChainByBuffer(sc, BackBufferIdentity(sc), &q) && q) how = "the queue the swapchain was created on (found by its back buffer)";
			if (q) {
				// Entries are keyed by addresses, which a destroyed swapchain's successor can reuse: the queue must run on this swapchain's device.
				ComPtr<ID3D12Device> qDev;
				if (FAILED(q->GetDevice(IID_PPV_ARGS(&qDev))) || qDev.Get() != scDev.Get()) {
					Log("overlay: the queue recorded for swapchain %p runs on another device; ignored", static_cast<void*>(sc));
					q.Reset();
					how = nullptr;
				}
			}
			char thread[64];
			ThreadName(thread, sizeof(thread));
			if (!q) {
				const char* const sign = FrameGenerationSign(thread);
				const unsigned seen = g_swapChainsSeen.load(std::memory_order_acquire);
				if (sign || seen) {
					if (loggedRefusal != sc) {
						loggedRefusal = sc;
						Log("overlay: swapchain %p: the queue it was created on is unknown (%s; %u swapchain creation(s) seen); nothing is drawn over it until it is known",
							static_cast<void*>(sc), sign ? sign : "a wrapper hides it", seen);
						LogSwapChainTable(sc);
					}
					gpudiag::Note(gpudiag::Op::Refused, nullptr, sc);
					return false;
				}
				ID3D12CommandQueue* const fallback = g_fallbackQueue.load(std::memory_order_acquire);   // released only on this thread (ReleaseQueues)
				if (!fallback) return false;   // HookExec takes the first direct queue that executes on scDev, normally within a frame
				ComPtr<ID3D12Device> fbDev;
				if (FAILED(fallback->GetDevice(IID_PPV_ARGS(&fbDev))) || fbDev.Get() != scDev.Get()) {
					if (auto* stale = g_fallbackQueue.exchange(nullptr)) stale->Release();   // captured for an earlier device: look again
					return false;
				}
				q = fallback;
				how = "the first direct queue seen on its device (not confirmed: the swapchain's creation was not seen)";
			}
			if (g_queue.load(std::memory_order_acquire) != q.Get()) {
				q->AddRef();
				if (auto* old = g_queue.exchange(q.Get())) old->Release();
			}
			const LUID adapter = scDev->GetAdapterLuid();
			Log("overlay: swapchain %p: drawing on direct queue %p, %s (priority %d); device %p, adapter %08lX:%08lX; Present on thread %lu '%s'",
				static_cast<void*>(sc), static_cast<void*>(q.Get()), how, q->GetDesc().Priority, static_cast<void*>(scDev.Get()),
				static_cast<unsigned long>(adapter.HighPart), adapter.LowPart, GetCurrentThreadId(), thread);
			lastFailure = 0;
			loggedRefusal = nullptr;
			return true;
		}

		// Diagnostics: the presenting thread changes when frame generation is switched on or off. Logged a few times per session at most.
		void NotePresentThread()
		{
			static DWORD lastThread = 0;   // Present thread only (HookPresent admits one thread at a time)
			static int changes = 0;
			const DWORD self = GetCurrentThreadId();
			if (self == lastThread) return;
			if (lastThread && changes < 8) {
				++changes;
				char name[64];
				ThreadName(name, sizeof(name));
				Log("overlay: Present now called from thread %lu '%s' (was %lu)", self, name, lastThread);
			}
			lastThread = self;
		}

		// Diagnostics: Present's arguments (frame generation and frame pacing change them), logged when they change, a few times per session.
		void NotePresentArguments(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			static IDXGISwapChain* lastSc = nullptr;
			static UINT lastSync = ~0u, lastFlags = ~0u;
			static int changes = 0;
			g_presentSync = sync; g_presentFlags = flags;
			if (sc == lastSc && sync == lastSync && flags == lastFlags) return;
			if (changes < 16) {
				++changes;
				Log("overlay: Present arguments: swapchain %p sync interval %u flags 0x%X (thread %lu)", static_cast<void*>(sc), sync, flags, GetCurrentThreadId());
			}
			lastSc = sc; lastSync = sync; lastFlags = flags;
		}

		// Diagnostics: Surface Map open and close (the reported crashes happen at the first open). Rare, so logged always; VerboseLogs adds a trace
		// line for each of the next frames.
		void NoteSurfaceMap(bool open)
		{
			static int last = -1;
			static unsigned long long frame = 0;
			++frame;
			if (last == static_cast<int>(open)) return;
			last = open;
			Log("overlay: Surface Map %s (overlay frame #%llu, thread %lu, overlay %s, surfaceMap=%d)", open ? "opened" : "closed", frame, GetCurrentThreadId(),
				g_init ? "initialised" : "not initialised", g_smEnabled.load() ? 1 : 0);
			if (open) g_traceFrames = 30;
		}

		HRESULT STDMETHODCALLTYPE HookPresentImpl(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			terrainWanted = drawPresentBatch = false;
			AgeTerrainReservations();
			NotePresentThread();
			NotePresentArguments(sc, sync, flags);
			gpudiag::Tick();
			if (g_init) {
				const bool removed = g_dev && FAILED(g_dev->GetDeviceRemovedReason());
				if (removed) gpudiag::ReportRemoval(g_dev, "Present");   // once per device (the removal watch may have reported it first)
				if (sc != g_initSc || removed) ResetForNewDevice(sc, removed);
			}
			if (g_failed) SetViewsActive(false, false);   // overlay unusable: do no background work either
			// Before the first frame on a swapchain: the queue that owns it (FSR 3 and other frame generation layers present on queues of their own).
			// Without one nothing is drawn; depth capture stays on the scene queue.
			const bool queueReady = g_init || (!g_failed && SelectPresentQueue(sc));
			if (!g_failed && queueReady && g_queue) {
				if (!g_init) {
					g_init = InitImGui(sc);
					if (!g_init) { g_failed = true; Log("overlay: init failed, overlay disabled"); }
				}
				if (g_init) {
					EnsureInputThread();
					// Observe scanner events even when every view is hidden.
					__try { UpdateMenus(); }
					__except (EXCEPTION_EXECUTE_HANDLER) {
						g_failed = true;
						InvalidateTerrain();
						Log("overlay: exception while polling menus, disabled");
						return oPresent(sc, sync, flags);
					}
					const Keys& k = GetKeys();
					int act[kPadActionCount];   // presses since the last frame (keyboard and, where it is allowed, controller)
					const bool smOpenNow = SurfaceMapOpen();
					NoteSurfaceMap(smOpenNow);
					if (!smOpenNow || !g_smEnabled) DepthClose(); // DrawUI can be skipped when all views are hidden
					ReleaseIdleMapGpu(smOpenNow);   // not smOpenNow && g_smEnabled: the overlay can be switched on later this frame and allocate
					const bool padGameplay = k.pad.enabled && !smOpenNow && !g_menuBlocksGame && (g_scannerActive || !k.pad.requireScanner);   // LT / RT also fire weapons: only while scanning
					for (int i = 0; i < kPadActionCount; ++i) {
						act[i] = g_actKey[i].exchange(0);
						const int p = PadTake(static_cast<PadAction>(i));
						if (padGameplay) act[i] += p;
					}
					PadSurfaceActive(smOpenNow && !g_menuBlocksMap);   // the Surface Map button only works with the map open and no prompt over it
					for (int taps = PadSurfaceTakeTaps(); taps > 0; --taps) MapCycleFilter();   // a tap of the button cycles the resource
					if (smOpenNow) { if (!MenuUiMapButtonLive()) for (int n = PadSurfaceTakeDone(); n > 0; --n) g_smEnabled = !g_smEnabled; }   // the panel key held switches the squares on the Surface Map (through the game button; without it, here)
					else if (act[kPadPanel] & 1) g_panelOn = !g_panelOn;
					if (act[kPadMiniMap] & 1) g_miniVisible = !g_miniVisible;
					if (g_featurePress[0].exchange(0) & 1) {
						if (smOpenNow) { g_mapCoordinates = !g_mapCoordinates; SetCoordinateDisplayEnabled(g_mapCoordinates); }
					}
					if (g_featurePress[1].exchange(0) & 1) SetUseGameResourceColors(!UseGameResourceColors());
					if (g_featurePress[2].exchange(0) & 1) SetBiomeOverlay(!BiomeOverlayEnabled());
					const bool needRender = g_panelOn || g_miniVisible || (g_smEnabled && smOpenNow);
					if (!needRender || (!g_smEnabled && smOpenNow)) {
						// nothing to show (also: Surface Map open with its overlay toggled off): no drawing, no scanning, no depth readback
						SetViewsActive(false, false);
						MapSetInterest(false, 0, 0, 0);
					} else {
						const bool zoomOk = g_miniVisible && !g_smActive;   // +/- only act on the mini map
						for (int i = act[kPadZoomIn]; i > 0; --i) if (zoomOk) g_zoomMini = std::max(50.f, std::ceil(MiniMapHalfWidth() / 50.f - 0.001f) * 50.f - 50.f);        // zoom in: the next 50 m step below
						for (int i = act[kPadZoomOut]; i > 0; --i) if (zoomOk) g_zoomMini = std::min(600.f, std::floor(MiniMapHalfWidth() / 50.f + 0.001f) * 50.f + 50.f);   // zoom out: the next 50 m step above
						for (int i = act[kPadCycle]; i > 0; --i) MapCycleFilter();
						if (!g_smActive && g_panelOn) Update(g_snap);   // only the outpost panel needs the snapshot
						__try { Render(sc); } __except (EXCEPTION_EXECUTE_HANDLER) { g_failed = true; Log("overlay: exception while rendering, disabled"); }
					}
					SaveSettingsIfChanged();   // remember the open views for the next start / hot reload
				}
			}
			if ((!terrainWanted || g_failed) && terrainPublished.load()) InvalidateTerrain();
			return oPresent(sc, sync, flags);
		}

		// The thread inside HookPresentImpl (0: none). ImGui, the frames and the terrain pool belong to one presenting thread at a time.
		std::atomic<DWORD> g_presentOwner{ 0 };

		// (kept separate from HookPresentImpl: a function with __try cannot also hold an object with a destructor)
		HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			InFlight inflight;
			if (g_stopping) return oPresent(sc, sync, flags);
			// A second thread presenting at the same time (frame generation can present from its own thread while the game's still does), or a
			// nested Present through a wrapper, passes straight through instead of drawing concurrently with the first.
			const DWORD self = GetCurrentThreadId();
			DWORD owner = 0;
			if (!g_presentOwner.compare_exchange_strong(owner, self, std::memory_order_acq_rel)) {
				static std::atomic<unsigned long> lastLog{ 0 };
				if (LogThrottleOpen(lastLog, 10000)) Log("overlay: Present on thread %lu while thread %lu is drawing; passed through without drawing", self, owner);
				gpudiag::Note(gpudiag::Op::PassThrough, nullptr, sc, 0, 0, owner);
				return oPresent(sc, sync, flags);
			}
			struct Leave { ~Leave() { g_presentOwner.store(0, std::memory_order_release); } } leave;
			return HookPresentImpl(sc, sync, flags);
		}

		void STDMETHODCALLTYPE HookExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l)
		{
			InFlight inflight;
			if (g_stopping) { oExec(q, n, l); return; }
			// Until a fallback queue is known: the first direct queue executing on the presenting device (cheap once captured: one atomic load).
			if (!g_fallbackQueue.load(std::memory_order_acquire))
				if (ID3D12Device* const presentDev = g_presentDev.load(std::memory_order_acquire)) CaptureFallbackQueue(q, presentDev);
			if (VerboseLogsEnabled()) NoteQueue(q);
			ID3D12CommandQueue* const pq = g_queue.load(std::memory_order_acquire);
			if (pq && q != pq && g_needDepthQueue.load(std::memory_order_acquire)) {
				TryCaptureDepthQueue(q);
			}
			const bool composite = DepthMatchComposite(n, l);   // match before forwarding: the game may reuse its lists as soon as the call returns
			if (!terrainPending.load()) {
				oExec(q, n, l);
			} else {
				TerrainSubmissions submitted{};
				MatchTerrainLists(submitted, n, l);
				oExec(q, n, l);
				TerrainSubmitted(q, submitted);
			}
			if (composite) DepthAfterCompositeSubmit(q);
		}

		HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* sc, UINT bc, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl)
		{
			InFlight inflight;
			if (g_stopping) return oResize(sc, bc, w, h, fmt, fl);
			InvalidateTerrain();
			if (g_init) {
				if (!WaitIdle()) {
					Log("overlay: resize deferred, direct queue completion unconfirmed");
					return DXGI_ERROR_INVALID_CALL;
				}
				ReleaseFrames();
			}
			DepthBeginResize();
			ID3D12Resource* const bufferBefore = BackBufferIdentity(sc);   // identity only: no reference is held across the resize
			HRESULT hr = oResize(sc, bc, w, h, fmt, fl);
			if (SUCCEEDED(hr)) RefreshSwapChainBuffer(sc, bufferBefore, BackBufferIdentity(sc));
			if (g_init && SUCCEEDED(hr)) {
				IDXGISwapChain3* sc3 = nullptr;
				if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
					DXGI_SWAP_CHAIN_DESC d{};
					sc3->GetDesc(&d);
					RECT client{};
					if (g_hwnd) GetClientRect(g_hwnd, &client);
					Log("overlay: resize probe %s; swapchain %ux%u, client %ldx%ld", ResolutionProbeLabel(d.BufferDesc.Width, d.BufferDesc.Height), d.BufferDesc.Width, d.BufferDesc.Height, client.right - client.left, client.bottom - client.top);
					if (d.BufferDesc.Format != g_fmt) { g_failed = true; Log("overlay: output format changed, disabled"); }
					else if (d.BufferCount != g_rtvHeap->GetDesc().NumDescriptors) { g_failed = true; Log("overlay: buffer count changed, disabled"); }
					else if (!CreateFrames(sc3, d.BufferCount)) { g_failed = true; Log("overlay: recreate frames failed, disabled"); ReleaseFrames(); }
					else CheckOutput(g_frames[0].backbuf->GetDesc());
					sc3->Release();
				}
			}
			return hr;
		}

		// One detour per hooked function (Original names its trampoline): the factory of the linked dxgi.dll, and the system one when that differs.
		template <CreateScFn& Original>
		HRESULT STDMETHODCALLTYPE HookCreateSc(IDXGIFactory* fac, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** ppSc)
		{
			InFlight inflight;
			if (g_stopping) return Original(fac, pDevice, desc, ppSc);
			const HRESULT hr = Original(fac, pDevice, desc, ppSc);
			if (SUCCEEDED(hr) && ppSc && *ppSc && desc) {
				RecordSwapChainQueue(*ppSc, pDevice);
			}
			return hr;
		}

		template <CreateScHwndFn& Original>
		HRESULT STDMETHODCALLTYPE HookCreateScHwnd(IDXGIFactory2* fac, IUnknown* pDevice, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fsDesc, IDXGIOutput* restrictOutput, IDXGISwapChain1** ppSc)
		{
			InFlight inflight;
			if (g_stopping) return Original(fac, pDevice, hwnd, desc, fsDesc, restrictOutput, ppSc);
			const HRESULT hr = Original(fac, pDevice, hwnd, desc, fsDesc, restrictOutput, ppSc);
			if (SUCCEEDED(hr) && ppSc && *ppSc && desc) {
				RecordSwapChainQueue(*ppSc, pDevice);
			}
			return hr;
		}

		// A factory made by the system dxgi.dll's own export, past any dxgi.dll in the game folder (a wrapper such as OptiScaler or ReShade, which the
		// plugin's import resolves to). Null when the system copy is not loaded (it is never loaded here). The caller releases it.
		IDXGIFactory2* SystemDxgiFactory()
		{
			wchar_t path[MAX_PATH + 16];
			const UINT length = GetSystemDirectoryW(path, MAX_PATH);
			if (!length || length >= MAX_PATH) return nullptr;
			std::memcpy(path + length, L"\\dxgi.dll", sizeof(L"\\dxgi.dll"));   // fits: at most MAX_PATH - 1 + 10 characters
			HMODULE system = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, path, &system) || !system) return nullptr;
			using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
			const auto create = reinterpret_cast<CreateFactoryFn>(GetProcAddress(system, "CreateDXGIFactory1"));
			IDXGIFactory2* factory = nullptr;
			if (!create || FAILED(create(IID_PPV_ARGS(&factory)))) return nullptr;
			return factory;
		}

		// Pins the module that holds `code` (it is then never unloaded): a hook may only be placed in code that cannot go away under it.
		bool PinModuleOf(void* code)
		{
			HMODULE module = nullptr;
			return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, static_cast<LPCWSTR>(code), &module) && module;
		}

		// With a dxgi.dll in the game folder, the factory hooks of InstallOverlay can land in the wrapper's code, while the swapchain that is really
		// presented is created by the system factory (the wrapper or a frame generation layer calls it): its queue is the one Present must draw on.
		// So the system factory's two functions are hooked as well when they are other code. Optional: a failure here only loses that coverage.
		// Runs after the required hooks are enabled; unload removes these hooks with all the others (MH_ALL_HOOKS).
		void HookSystemSwapChainCreation(void* createScAddr, void* createScHwndAddr)
		{
			IDXGIFactory2* const factory = SystemDxgiFactory();
			if (!factory) return;
			void** const vt = *reinterpret_cast<void***>(factory);
			void* const sysCreateSc = vt[10];
			void* const sysCreateScHwnd = vt[15];
			const bool otherSc = sysCreateSc != createScAddr, otherHwnd = sysCreateScHwnd != createScHwndAddr;
			auto hook = [](void* target, void* detour, void** original) {
				if (!PinModuleOf(target) || MH_CreateHook(target, detour, original) != MH_OK) return false;
				if (MH_EnableHook(target) == MH_OK) return true;
				MH_RemoveHook(target);   // never enabled, so no thread can be inside it
				return false;
			};
			const bool hookedSc = otherSc && hook(sysCreateSc, reinterpret_cast<void*>(&HookCreateSc<oCreateScSystem>), reinterpret_cast<void**>(&oCreateScSystem));
			const bool hookedHwnd = otherHwnd && hook(sysCreateScHwnd, reinterpret_cast<void*>(&HookCreateScHwnd<oCreateScHwndSystem>), reinterpret_cast<void**>(&oCreateScHwndSystem));
			if (!hookedSc) oCreateScSystem = nullptr;
			if (!hookedHwnd) oCreateScHwndSystem = nullptr;
			if (otherSc || otherHwnd) {
				char where[96];
				DescribeModule(otherHwnd ? sysCreateScHwnd : sysCreateSc, where, sizeof(where));
				Log("overlay: the system factory creates swapchains in other code (%s); hooked as well: CreateSwapChain %s, CreateSwapChainForHwnd %s", where,
					!otherSc ? "same" : hookedSc ? "yes" : "failed", !otherHwnd ? "same" : hookedHwnd ? "yes" : "failed");
			}
			factory->Release();   // after the hooks: the modules are pinned, and the factory kept its code loaded until here
		}

		LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
	}

	void QueueMapFeature(MapFeature feature) { ++g_featurePress[static_cast<int>(feature)]; }
	bool OverlaySurfaceOn() { return g_smEnabled.load(); }
	void OverlayToggleSurface() { g_smEnabled = !g_smEnabled.load(); }
	bool OverlayMapPromptOpen() { return g_menuBlocksMap.load(); }

	bool OverlayStop()
	{
		// The input poller touches no GPU resource, so stop it first: when the drain below fails this module stays loaded, and the next core
		// must not leave a poller waking every 4 ms in it (one more per failed stop).
		g_inputStop = true;
		if (g_inputThread) { if (g_inputThread->joinable()) g_inputThread->join(); delete g_inputThread; g_inputThread = nullptr; }
		PadStop();   // after the input thread, which polls the pad
		if (g_init) {
			// Drain the GPU before releasing anything else: when that cannot be confirmed we return false with every GPU resource still alive.
			// WaitIdle covers the ImGui queue and the scene queue the depth copy runs on. A new, confirmed signal covers even a copy whose own Signal failed after submission.
			if (!WaitIdle()) return false;
			for (const auto& slot : terrainPool)
				if (slot.busy || (slot.value && !WaitFence(slot.fence.Get(), slot.value))) return false;
		}
		// Only after the drain: when it fails this module stays loaded and must keep looking for the scene queue.
		DisarmDepthCapture();
		DepthSetDevice(nullptr);
		if (g_init) {
			ImGui_ImplDX12_Shutdown();
			ImGui_ImplWin32_Shutdown();
			ImGui::DestroyContext();
		}
		InvalidateTerrain();
		for (auto& slot : terrainPool) slot = {};
		terrainPipeline.Reset();
		terrainRoot.Reset();
		std::vector<SmQuad>().swap(lastPublishedQuads);
		std::vector<SmQuad>().swap(g_surfQuads);
		std::vector<SmQuad>().swap(g_surfVisible);
		CleanupInit();   // frames, command list, fence, heaps, device reference, cached swapchain interface
		g_init = false;
		ReleaseQueues();
		PurgeSwapChainQueues(nullptr);
		return true;
	}

	bool InstallOverlay()
	{
		LoadKeys();
		LoadSettings();
		gpudiag::EnableDred();   // before any device is created, the game's included (test build: always on)
		// Build a throw-away device/queue/swapchain just to read the vtables.
		WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, DummyProc, 0, 0, GetModuleHandleW(nullptr), nullptr, nullptr, nullptr, nullptr, L"RS_Dummy", nullptr };
		RegisterClassExW(&wc);
		HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);

		ID3D12Device* dev = nullptr;
		ID3D12CommandQueue* q = nullptr;
		IDXGIFactory4* fac = nullptr;
		IDXGISwapChain1* sc1 = nullptr;
		bool ok = false;
		// Every hook this function creates, so a failure part-way can take back exactly those (MinHook itself stays initialised:
		// other modules share it, and the caller owns its lifetime).
		void* created[6]{};
		int createdCount = 0;
		auto createHook = [&](void* target, void* detour, void** original) {
			if (MH_CreateHook(target, detour, original) != MH_OK) return false;
			created[createdCount++] = target;
			return true;
		};
		do {
			if (!hwnd) break;
			if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) break;
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) break;
			if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) break;
			DXGI_SWAP_CHAIN_DESC1 sd{};
			sd.BufferCount = 2;
			sd.Width = 100; sd.Height = 100;
			sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			sd.SampleDesc.Count = 1;
			if (FAILED(fac->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &sc1))) break;

			void** scvt = *reinterpret_cast<void***>(sc1);
			void** qvt = *reinterpret_cast<void***>(q);
			void** facvt = *reinterpret_cast<void***>(fac);
			void* presentAddr = scvt[8];
			void* resizeAddr = scvt[13];
			void* execAddr = qvt[10];
			void* createScAddr = facvt[10];
			void* createScHwndAddr = facvt[15];
			{   // a wrapper dxgi.dll (ReShade, OptiScaler) or a frame generation layer changes which code these hooks land in
				char presentModule[96], createModule[96], execModule[96];
				DescribeModule(presentAddr, presentModule, sizeof(presentModule));
				DescribeModule(createScHwndAddr, createModule, sizeof(createModule));
				DescribeModule(execAddr, execModule, sizeof(execModule));
				Log("overlay: hook targets: Present in %s, CreateSwapChainForHwnd in %s, ExecuteCommandLists in %s", presentModule, createModule, execModule);
			}

			const MH_STATUS init = MH_Initialize();
			if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) break;
			if (!createHook(presentAddr, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&oPresent))) break;
			if (!createHook(resizeAddr, reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&oResize))) break;
			if (!createHook(execAddr, reinterpret_cast<void*>(&HookExec), reinterpret_cast<void**>(&oExec))) break;
			if (!createHook(createScAddr, reinterpret_cast<void*>(&HookCreateSc<oCreateSc>), reinterpret_cast<void**>(&oCreateSc))) { oCreateSc = nullptr; Log("overlay: CreateSwapChain hook unavailable"); }
			if (!createHook(createScHwndAddr, reinterpret_cast<void*>(&HookCreateScHwnd<oCreateScHwnd>), reinterpret_cast<void**>(&oCreateScHwnd))) { oCreateScHwnd = nullptr; Log("overlay: CreateSwapChainForHwnd hook unavailable"); }
			{
				auto pass = reinterpret_cast<void*>(addr::Resolve(addr::ScaleformComposite));
				findPassResource = reinterpret_cast<FindPassResourceFn>(addr::Resolve(addr::FindPassResource));
				const bool hooked = pass && findPassResource && addr::Resolve(addr::RenderGraphContext)
					&& createHook(pass, reinterpret_cast<void*>(&HookComposite), reinterpret_cast<void**>(&originalComposite));
				if (!hooked) originalComposite = nullptr;
				Log("surface composite: native pass hook %s", hooked ? "installed" : "unavailable");
			}
			// Enable only our own hooks (MH_ALL_HOOKS would also switch on hooks other modules created but have not finished setting up).
			bool enabled = true;
			for (int i = 0; i < createdCount && enabled; ++i) {
				enabled = MH_EnableHook(created[i]) == MH_OK;
			}
			if (!enabled) break;
			HookSystemSwapChainCreation(createScAddr, createScHwndAddr);   // optional; never fails the installation
			ok = true;
		} while (false);

		if (!ok) {
			// Unwind in this order, because removing a hook frees its trampoline and a thread that is still inside a detour returns through it:
			// (1) disable every hook this function created, so no new call enters a detour; (2) wait until no thread is inside one (three quiet checks
			// in a row, up to about half a second); (3) only then remove the hooks and clear the original-function pointers. If a detour is still
			// running after the wait, the hooks stay (disabled) and the pointers stay valid: a leaked trampoline is harmless, a freed one is a crash.
			for (int i = 0; i < createdCount; ++i) MH_DisableHook(created[i]);
			bool quiet = false;
			for (int waited = 0, quietChecks = 0; waited < 250 && !quiet; ++waited) {
				if (g_inFlight.load(std::memory_order_acquire) == 0) { if (++quietChecks >= 3) { quiet = true; break; } } else quietChecks = 0;
				Sleep(2);
			}
			if (quiet) {
				for (int i = 0; i < createdCount; ++i) MH_RemoveHook(created[i]);
				oPresent = nullptr; oResize = nullptr; oExec = nullptr; oCreateSc = nullptr; oCreateScHwnd = nullptr; originalComposite = nullptr;
			} else {
				Log("overlay: hook cleanup incomplete: a detour is still running, so the disabled hooks and their trampolines are kept");
			}
		}

		if (sc1) sc1->Release();
		if (fac) fac->Release();
		if (q) q->Release();
		if (dev) dev->Release();
		if (hwnd) DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
		Log("overlay: hooks %s", ok ? "installed" : "FAILED");
		return ok;
	}
}
