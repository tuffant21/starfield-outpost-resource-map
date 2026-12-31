// Terrain heights for the Surface Map overlay, read back from the game's scene depth buffer.
//
//  * D3D12 resource creation is hooked so the large depth+stencil textures are known (a few are kept alive).
//  * While the overlay is shown, the depth plane of the chosen texture is copied to a readback buffer on the game's queue
//    (asynchronously: the fence is polled on a later frame, so the render thread never waits).
//  * A worker thread inverts the depth exactly with the game's own view-projection rows and stores the visible terrain in an
//    8 m height grid. The grid is a lock-free table so the render thread can look heights up without contention.
#include "depthcap.h"
#include "resolution.h"
#include "log.h"
#include "planetfilter.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <condition_variable>
#include <unordered_map>
#include <vector>

#include "MinHook.h"
#include "resources.h"
#include "inflight.h"

extern "C" {
	int slot_Device_CreateCommittedResource(void);
	int slot_Device_CreatePlacedResource(void);
	int slot_Device4_CreateCommittedResource1(void);
	int slot_Device8_CreateCommittedResource2(void);
	int slot_Device8_CreatePlacedResource1(void);
}

namespace rs
{
	// The latest scene depth buffer together with the camera it was rendered with; used to tell whether a point is hidden behind the terrain.
	struct DepthView
	{
		std::vector<float> d;   // stored depth per pixel (0 / 1 = nothing)
		int   w = 0, h = 0;
		int generation{};
		unsigned epoch{};
		float M[16]{};         // the game's view-projection rows at capture time
		float lam = 0, mu = 0; // depth decoding constants (see ProcessJob)
	};

	namespace
	{
		// ======================= tracking of depth textures =======================
		struct DInfo { UINT64 w{}; UINT h{}; DXGI_FORMAT fmt{}; UINT64 serial{}; DWORD created{}; std::uintptr_t heap{}; UINT64 heapOffset{}; bool placed{}; };   // heap/offset/placed: how the game created it (diagnostics)
		UINT64 g_resourceSerial = 0, g_minResourceSerial = 0; // guarded by g_mu
		DWORD g_lastNearCreation = 0;
		std::atomic<float> g_actualW{ 0 }, g_actualH{ 0 };

		void LogResolutionProbe(UINT64 w, UINT h)
		{
			if (!LogEnabled(LogLevel::Debug)) return; // Skip diagnostic matching loops when disabled.
			// Report observed dimensions, including nonstandard/windowed depth textures.
			RS_LOG_DEBUG("depth texture: observed %llux%u", static_cast<unsigned long long>(w), h);
			for (const auto& preset : kResolutionPresets) {
				for (UINT scale : { 1u, 2u, 4u }) {
					if (w == preset.width / scale && h == preset.height / scale)
						RS_LOG_DEBUG("depth preset match: %s %ux%u at 1/%u (dimension match only)", preset.name, preset.width, preset.height, scale);
				}
			}
		}

		// Rank actual textures, never create or resize one. Snap the desired half-size to the
		// nearest core preset; retain broad probing when that texture is absent or invalid.
		double CandidateScore(const DInfo& info, const ResolutionPreset& preset, float W, float H)
		{
			const auto error = [&](double width, double height) {
				return RelErr2(static_cast<double>(info.w), static_cast<double>(info.h), width, height);
			};
			const double full = error(W, H);
			const double snapped = error(preset.width * 0.5, preset.height * 0.5);
			// The standard half-size buffer comes first: in the Surface Map it holds terrain depth for the whole screen, while the full-size one can miss the far
			// terrain (about 74% of it in the log). If the half-size buffer is unusable the full-size one is still tried (see the hold in DepthTick).
			if (snapped < 1e-12) return -1;
			if (full < 0.005) return 0; // observed full-size/padded source next; still requires validation
			const double actual = error(W * 0.5, H * 0.5);
			if (actual < 0.005) return 1;                 // near actual half-size: newest first, including padded/windowed textures
			return 2 + std::min(snapped, actual);         // remaining candidates still get tried
		}
		// Serialize only lifecycle boundaries with the worker's final grid writes.
		std::mutex g_publishMu;
		std::atomic<unsigned> g_session{ 0 };
		std::atomic<unsigned> g_outputEpoch{ 0 };

		std::mutex                                   g_mu;          // guards g_info / g_held
		std::unordered_map<ID3D12Resource*, DInfo>   g_info;
		std::deque<ID3D12Resource*>                  g_held;        // AddRef'd, newest at the back
		constexpr size_t                             kMaxHeld = 64;   // one planet load creates about 40
		constexpr UINT64                             kMaxHeldBytes = 256ull << 20;

		using CCR_t  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
		using CPR_t  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
		using CCR1_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
		using CCR2_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const void*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
		using CPR1_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const void*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
		CCR_t oCCR = nullptr; CPR_t oCPR = nullptr; CCR1_t oCCR1 = nullptr; CCR2_t oCCR2 = nullptr; CPR1_t oCPR1 = nullptr;

		// Only the scene depth buffer matters: depth+stencil, at least 640 wide, single sampled.
		inline bool DepthLike(const D3D12_RESOURCE_DESC* d)
		{
			constexpr UINT64 kMaxDepthPixels = 16ull * 1024ull * 1024ull;
			if (d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d->Width < 640 || d->Height < 360 || d->Width > 8192 || d->Height > 4320 || d->SampleDesc.Count > 1) return false;
			if (d->Width * d->Height > kMaxDepthPixels) return false;
			if (d->Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) return true;
			return d->Format == DXGI_FORMAT_R32G8X24_TYPELESS && (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
		}


		// Video memory a held texture costs on its own. Depth + stencil: 8 bytes per pixel. A placed texture counts as nothing: it lives in a heap of
		// the game's, which the game still uses for as long as it holds the texture (those it has released are dropped, see DropReleasedByGame).
		inline UINT64 HeldBytes(const DInfo& info) { return info.placed ? 0 : info.w * info.h * 8; }

		inline bool SameMemory(const DInfo& a, const DInfo& b)
		{
			return a.placed && b.placed && a.heap == b.heap && a.heapOffset == b.heapOffset && a.w == b.w && a.h == b.h;
		}

		// References taken out of g_held, released when this goes out of scope. Declare it before locking g_mu: no Release may run under that lock.
		// g_held never exceeds kMaxHeld + 1 entries, so one lock section cannot drop more than that.
		struct DroppedTextures
		{
			ID3D12Resource* items[kMaxHeld + 1];
			size_t count = 0;
			DroppedTextures() = default;
			DroppedTextures(const DroppedTextures&) = delete;
			DroppedTextures& operator=(const DroppedTextures&) = delete;
			~DroppedTextures() { for (size_t i = 0; i < count; ++i) items[i]->Release(); }
		};

		// g_mu held. Stops tracking *it; its reference moves to `dropped`.
		std::deque<ID3D12Resource*>::iterator Drop(std::deque<ID3D12Resource*>::iterator it, DroppedTextures& dropped)
		{
			g_info.erase(*it);
			dropped.items[dropped.count++] = *it;
			return g_held.erase(it);
		}

		// g_mu held. A texture whose only reference is ours has been released by the game: nothing renders into it any more, and holding a placed one
		// would keep the game's whole heap allocated (a resource keeps its heap alive).
		void DropReleasedByGame(DroppedTextures& dropped)
		{
			for (auto it = g_held.begin(); it != g_held.end();) {
				(*it)->AddRef();
				if ((*it)->Release() == 1) it = Drop(it, dropped);
				else ++it;
			}
		}

		// g_mu held. Textures created before g_minResourceSerial are never copied again (g_held is in creation order).
		void DropRetired(DroppedTextures& dropped)
		{
			while (!g_held.empty() && g_info[g_held.front()].serial < g_minResourceSerial) Drop(g_held.begin(), dropped);
		}

		inline void Record(void* out, const D3D12_RESOURCE_DESC* d, std::uintptr_t heap = 0, UINT64 heapOffset = 0, bool placed = false)
		{
			if (out && d) pf::NoteTexture(out, d);   // the planet map's resource textures (see planetfilter.h)
			if (!out || !d || !DepthLike(d)) return;   // the common case (almost every texture) returns right here
			auto* r = static_cast<ID3D12Resource*>(out);
			LogResolutionProbe(d->Width, d->Height);
			// Evicted textures are released (when `dropped` goes out of scope) and the cohort is logged after g_mu is dropped.
			DroppedTextures dropped;
			bool newCohort = false; UINT64 cohortSerial = 0;
			{
				std::lock_guard g(g_mu);
				if (g_info.count(r)) return;   // one create call implemented through another reaches two hooks: track each texture once
				const UINT64 serial = ++g_resourceSerial;
				const double W = g_actualW.load(), H = g_actualH.load();
				const double err = W > 0 && H > 0 ? RelErr2(static_cast<double>(d->Width), static_cast<double>(d->Height), W * 0.5, H * 0.5) : 200.0;
				if (err < 0.005) {
					const DWORD now = GetTickCount();
					// Choose again when a new batch appears. Older textures stay eligible: the newest is not always the one with the terrain in it.
					if (!g_lastNearCreation || now - g_lastNearCreation > 250) {
						{ std::lock_guard publish(g_publishMu); ++g_outputEpoch; }
						newCohort = true; cohortSerial = serial;
					}
					g_lastNearCreation = now;
				}
				const DInfo info{ d->Width, d->Height, d->Format, serial, GetTickCount(), heap, heapOffset, placed };
				DropReleasedByGame(dropped);
				// One per memory location: an older texture at the same place reads the same bytes as the new one.
				for (auto it = g_held.begin(); it != g_held.end(); ++it)
					if (SameMemory(g_info[*it], info)) { Drop(it, dropped); break; }
				g_info[r] = info;
				r->AddRef();
				g_held.push_back(r);
				// Keep at most kMaxHeld textures, and kMaxHeldBytes of committed ones: our references stop the game from freeing them.
				if (g_held.size() > kMaxHeld) Drop(g_held.begin(), dropped);
				UINT64 total = 0; size_t committed = 0;
				for (auto* x : g_held) { const UINT64 bytes = HeldBytes(g_info[x]); total += bytes; committed += bytes != 0; }
				for (auto it = g_held.begin(); it != g_held.end() && total > kMaxHeldBytes && committed > 2;) {
					const UINT64 bytes = HeldBytes(g_info[*it]);
					if (!bytes) { ++it; continue; }   // dropping a placed texture would free nothing
					total -= bytes; --committed;
					it = Drop(it, dropped);
				}
			}
			if (dropped.count) RS_LOG_DEBUG("depth tracking: letting go of %zu older texture(s)", dropped.count);
			if (newCohort) RS_LOG_DEBUG("depth retirement: new near-half creation cohort starts at serial=%llu actual=%llux%u; choosing again, older textures stay eligible", static_cast<unsigned long long>(cohortSerial), static_cast<unsigned long long>(d->Width), d->Height);
		}

		// One detour body for all five CreateXxxResource hooks. The resource description is the third argument after the device in every one of
		// them; riid and the output pointer are always the last two.
		template <auto& Orig, class Fn> struct CreateHook;
		template <auto& Orig, class... A>
		struct CreateHook<Orig, HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, A...)>
		{
			static HRESULT STDMETHODCALLTYPE Detour(ID3D12Device* dev, A... a)
			{
				InFlight inflight;
				HRESULT hr = Orig(dev, a...);
				const auto args = std::forward_as_tuple(a...);
				constexpr size_t n = sizeof...(A);
				void** pp = std::get<n - 1>(args);
				if (!g_stopping && SUCCEEDED(hr) && pp && std::get<n - 2>(args) == __uuidof(ID3D12Resource)) {
					std::uintptr_t heap = 0; UINT64 heapOffset = 0; bool placed = false;
					if constexpr (std::is_same_v<std::tuple_element_t<0, std::tuple<A...>>, ID3D12Heap*>) {   // CreatePlacedResource(1): the texture lives in a heap the game shares between resources
						heap = reinterpret_cast<std::uintptr_t>(std::get<0>(args)); heapOffset = std::get<1>(args); placed = true;
					}
					Record(*pp, static_cast<const D3D12_RESOURCE_DESC*>(std::get<2>(args)), heap, heapOffset, placed);
				}
				return hr;
			}
		};

		// ======================= terrain height grid (lock-free table of 64x64-cell chunks) =======================
		constexpr float kHCell = 8.f;
		constexpr int   kTab = 256;                    // chunks per axis; a chunk is 512 m, so the table spans +/-65 km
		constexpr int   kMaxChunks = 2048;             // 32 MB ceiling for all height chunks (live + recycled)
		constexpr int   kChunkHeadroom = 300;          // one splat window touches at most 17 x 17 chunks
		std::atomic<unsigned> g_terrainRevision{ 0 };
		std::atomic<int> g_gridGeneration{ -1 };
		struct HChunk {
			std::atomic<float> h[4096];
			std::atomic<int> owner{ -1 };   // table slot this chunk holds heights for; -1 while it is being recycled. A reader checks it again after reading (see HGet)
			void Clear() { for (auto& z : h) z.store(NAN, std::memory_order_relaxed); }
			HChunk() { Clear(); }
		};
		std::atomic<HChunk*> g_htab[kTab * kTab];      // zero-initialised (static storage)
		// Chunk ownership. Only the worker thread (the single writer) links, unlinks and recycles chunks; DepthStop touches them after the worker is
		// joined. A chunk that leaves the table goes to the free list and is reused, never deleted before DepthStop, so a render-thread reader that
		// already loaded the pointer never reads freed memory, and HGet drops a value read while the chunk was recycled for other coordinates (the owner tag).
		std::vector<HChunk*> g_freeChunks;
		int g_chunkTotal = 0;                          // chunks allocated (linked + free)

		inline HChunk* HChunkAt(int ix, int iy, bool create)
		{
			const int cx = (ix >> 6) + kTab / 2, cy = (iy >> 6) + kTab / 2;
			if (static_cast<unsigned>(cx) >= static_cast<unsigned>(kTab) || static_cast<unsigned>(cy) >= static_cast<unsigned>(kTab)) return nullptr;
			auto& slot = g_htab[cy * kTab + cx];
			HChunk* p = slot.load(std::memory_order_acquire);
			if (!p && create) {   // worker thread only
				HChunk* n = nullptr;
				if (!g_freeChunks.empty()) { n = g_freeChunks.back(); g_freeChunks.pop_back(); n->owner.store(-1, std::memory_order_seq_cst); n->Clear(); }
				else if (g_chunkTotal < kMaxChunks) { n = new (std::nothrow) HChunk; if (n) ++g_chunkTotal; }
				if (!n) return nullptr;   // at the ceiling: the cell is skipped
				n->owner.store(static_cast<int>(&slot - g_htab), std::memory_order_seq_cst);
				slot.store(n, std::memory_order_release);
				p = n;
			}
			return p;
		}
		inline float HGet(int ix, int iy)
		{
			const HChunk* p = HChunkAt(ix, iy, false);
			if (!p) return NAN;
			// The worker may recycle this chunk for other coordinates while we read it: the owner tag is -1 (or another slot) from before it clears until it is relinked,
			// so a value is only trusted when the tag still names this cell's slot after the read.
			const int slot = ((iy >> 6) + kTab / 2) * kTab + (ix >> 6) + kTab / 2;
			if (p->owner.load(std::memory_order_seq_cst) != slot) return NAN;
			const float v = p->h[(ix & 63) + ((iy & 63) << 6)].load(std::memory_order_seq_cst);
			return p->owner.load(std::memory_order_seq_cst) == slot ? v : NAN;
		}

		// Make room for the next splat window: when few chunks are free, unlink those farthest from the target (never inside the window) and recycle them.
		void EvictFarChunks(int tcx, int tcy)
		{
			const auto available = [] { return static_cast<int>(g_freeChunks.size()) + (kMaxChunks - g_chunkTotal); };
			if (available() >= kChunkHeadroom) return;
			for (int keep : { 96, 64, 48, 32, 24, 16, 12 }) {
				for (int i = 0; i < kTab * kTab && available() < kChunkHeadroom * 2; ++i) {
					const int cx = i % kTab, cy = i / kTab;
					if (std::max(std::abs(cx - tcx), std::abs(cy - tcy)) <= keep) continue;
					if (HChunk* p = g_htab[i].exchange(nullptr, std::memory_order_acq_rel)) g_freeChunks.push_back(p);
				}
				if (available() >= kChunkHeadroom * 2) break;
			}
		}

		// ======================= async readback (render thread) =======================
		ID3D12Resource*            g_rb = nullptr;
		UINT64                     g_rbSize = 0;
		ID3D12CommandAllocator*    g_al = nullptr;
		ID3D12GraphicsCommandList* g_cl = nullptr;
		ID3D12Fence*               g_fence = nullptr;
		UINT64                     g_fenceVal = 0;
		bool                       g_pending = false;
		bool                       g_captureStopped = false; // failed signal/device: never reuse resources possibly still in flight
		bool                       g_traceCapture = false;
		DWORD                      g_lastCaptureTrace = 0, g_lastPendingLog = 0;
		unsigned                   g_pendingEpoch = 0, g_pendingSession = 0;
		int                        g_pendingGeneration = -1;
		bool                       g_playerValid = false, g_open = false;
		DWORD                      g_lastSubmit = 0;
		DWORD                      g_lastSetupFailure = 0;
		bool                       g_setupFailed = false;
		std::atomic<DWORD>         g_sinceOpen{ 0 };            // ms since the Surface Map was opened (see DepthTick); written by the render thread, read by the depth worker too
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_pfp{};
		UINT                       g_prows = 0;
		UINT64                     g_pw = 0; UINT g_ph = 0;
		ID3D12Resource*            g_pcand = nullptr;           // identity only (never dereferenced)
		ID3D12Resource*            g_pendingRes = nullptr;      // owns a reference to the texture while the GPU copy is in flight
		SMCamera                   g_pcam{};
		float                      g_pW = 0, g_pH = 0, g_pplayer[3]{};

		// ---- copies deferred to the game's own submission (frame generation)
		// With DLSS Frame Generation, Present runs on the frame pacer's thread, a frame or more behind the game. By then the depth texture (a placed,
		// aliased render-graph resource) can hold other data, so a copy queued at Present reads nothing. When the composite pass's command list is
		// submitted from a thread other than the present thread, DepthTick records the copy but only arms it. ExecuteCommandLists then submits
		// the copy on the same queue, right after the game submits that list, so it reads the frame's depth.
		// g_defer guards the copy list and fence: whoever moves it from armed to submitting may use them; the render thread frees them only
		// in the idle or armed state, after moving armed to idle itself.
		enum : int { kDeferIdle = 0, kDeferArmed = 1, kDeferSubmitting = 2 };
		std::atomic<int>           g_defer{ kDeferIdle };
		UINT64                     g_deferValue = 0;            // fence value of the armed copy (written before arming)
		ID3D12Device*              g_deferDev = nullptr;        // identity only: the device the copy was recorded with
		DWORD                      g_deferArmedAt = 0;          // render thread only
		std::atomic<bool>          g_deferFailed{ false };      // the submitter's Signal failed: the render thread stops capture
		std::atomic<ID3D12CommandList*> g_compositeLists[4]{};  // the composite pass's latest command lists (identity only, no references)
		std::atomic<unsigned>      g_compositeNext{ 0 };
		std::atomic<DWORD>         g_compositeThread{ 0 }, g_compositeTick{ 0 };   // thread and time of the latest composite submission

		// Submits the recorded copy on q and signals its fence. The caller has moved g_defer to kDeferSubmitting.
		bool SubmitCopy(ID3D12CommandQueue* q, UINT64 value)
		{
			ID3D12CommandList* lists[] = { g_cl };
			q->ExecuteCommandLists(1, lists);
			return SUCCEEDED(q->Signal(g_fence, value));
		}

		// Render thread: drop an armed copy that was never submitted. False while another thread is submitting it (try again later).
		bool CancelDeferred()
		{
			int s = kDeferArmed;
			if (g_defer.compare_exchange_strong(s, kDeferIdle, std::memory_order_acq_rel)) {
				g_pending = false;   // nothing reached the GPU: the copy's fence value is never signalled
				if (g_pendingRes) { g_pendingRes->Release(); g_pendingRes = nullptr; }
				return true;
			}
			return s == kDeferIdle;
		}
		SMCamera                   g_lastCam{};
		bool                       g_haveLastCam = false;

		ID3D12Resource*                      g_sel = nullptr;     // guarded by g_selMu
		ID3D12Resource*                      g_preferred = nullptr; // last validated candidate
		std::unordered_map<ID3D12Resource*, DWORD> g_retryAt;      // transiently empty buffers are retried after a short cooldown
		ID3D12Resource*                      g_newestSeen = nullptr;
		std::mutex                           g_selMu;
		std::atomic<bool>                    g_haveSel{ false };   // mirrors g_sel != nullptr for the render thread's lock-free check
		inline void SetSel(ID3D12Resource* r) { g_sel = r; g_haveSel.store(r != nullptr, std::memory_order_relaxed); }   // g_selMu held

		struct Job { std::vector<float> d; int w{}, h{}; SMCamera cam; float W{}, H{}, player[3]{}; ID3D12Resource* cand{}; unsigned outputEpoch{}, session{}; int generation{}; DWORD submitted{}; bool playerValid{}; };
		bool Current(const Job& j)
		{
			return j.generation == MapGeneration() && j.session == g_session.load() && j.outputEpoch == g_outputEpoch.load();
		}
		std::mutex           g_jmu;
		Job                  g_job;
		std::condition_variable g_jcv;                 // wakes the worker (waits on g_jmu): a job arrived or the worker must stop
		std::vector<std::vector<float>> g_pool;        // recycled depth pixel buffers (guarded by g_jmu): the render thread reuses them instead of allocating 8 MB per capture
		std::atomic<bool>    g_hasJob{ false };
		std::atomic<bool>    g_workerStarted{ false };
		std::atomic<bool>    g_workerStop{ false };
		std::thread*         g_worker = nullptr;   // heap pointer (see overlay.cpp g_inputThread); joined in DepthStop
		std::atomic<int>     g_jobsDone{ 0 };

		std::mutex                         g_viewMu;
		std::shared_ptr<const DepthView>  g_view;   // newest validated capture; replaced whole, never edited

		void RecycleBuffer(std::vector<float>&& v)
		{
			if (v.capacity() == 0) return;
			std::lock_guard g(g_jmu);
			if (g_pool.size() < 2) g_pool.push_back(std::move(v));
		}
		// A retired view is destroyed by the caller outside g_viewMu; when nothing else holds it, its pixel buffer goes back to the pool.
		void RecycleView(std::shared_ptr<const DepthView>&& v)
		{
			if (v && v.use_count() == 1) RecycleBuffer(std::move(const_cast<DepthView&>(*v).d));   // the view was created non-const (make_shared<DepthView>)
			v.reset();
		}

		// Worker-owned scratch for one splat window; lives only as long as the worker thread.
		struct Scratch
		{
			static constexpr int N = 1024;
			struct Update { std::atomic<float>* cell; float z; };
			std::vector<float> sum;
			std::vector<unsigned> cnt;
			std::vector<int> touched;
			std::vector<Update> updates;   // bounded by the scratch window
			Scratch() : sum(static_cast<size_t>(N) * N, 0.f), cnt(static_cast<size_t>(N) * N, 0) {}
		};

		void ClearHeights()   // worker thread only (the single writer): chunks leave the table (heights unknown) and are kept for reuse
		{
			for (auto& slot : g_htab) {
				if (HChunk* p = slot.exchange(nullptr, std::memory_order_acq_rel)) g_freeChunks.push_back(p);
			}
		}

		// A projected player can be occluded or airborne. This is diagnostic only.
		void TracePlayer(const Job& j, const float* inv, float lam, float mu, float cell)
		{
			const float* M = j.cam.proj;
			auto project = [&](int r) { return M[r]*j.player[0] + M[r+1]*j.player[1] + M[r+2]*j.player[2] + M[r+3]; };
			const float wc = project(12);
			if (!(wc > 0)) return;
			const float px = (1.f + project(0) / wc) * 0.5f * j.w, py = (1.f - project(4) / wc) * 0.5f * j.h;
			if (!(px >= 1 && px < j.w-1 && py >= 1 && py < j.h-1)) return;
			const int x = static_cast<int>(px), y = static_cast<int>(py);
			float raw = NAN, xyz[3]{ NAN, NAN, NAN }, lo = INFINITY, hi = -INFINITY;
			int count = 0;
			for (int b = y-1; b <= y+1; ++b) for (int a = x-1; a <= x+1; ++a) {
				const float d = j.d[static_cast<size_t>(b)*j.w+a];
				if (a == x && b == y) raw = d;
				if (!(d > 1e-7f && d < 1.f && d - (1.f-lam) > 1e-9f)) continue;
				const float zv = -mu / (d - (1.f-lam));
				const float rx = (2.f*(a+0.5f)/j.w-1.f)*zv-M[3], ry = (1.f-2.f*(b+0.5f)/j.h)*zv-M[7];
				auto decode = [&](int r) { return inv[r]*rx + inv[r+1]*ry + inv[r+2]*(zv-M[15]); };
				const float z = decode(6);
				if (a == x && b == y) { xyz[0] = decode(0); xyz[1] = decode(3); xyz[2] = z; }
				lo = std::min(lo,z); hi = std::max(hi,z); ++count;
			}
			float interp = NAN, robust = NAN;
			TerrainHeightKnown(j.player[0], j.player[1], &interp);
			TerrainHeightRobust(j.player[0], j.player[1], &robust);
			RS_LOG_TRACE("depth player: generation=%d session=%u epoch=%u age=%lums camera=(%.3f,%.3f,%.3f) player=(%.3f,%.3f,%.3f) pixel=(%d,%d) raw=%.9g decoded=(%.3f,%.3f,%.3f) cell=%.3f interpolated=%.3f robust=%.3f neighbors=%d spread=%.3f",
				j.generation, j.session, j.outputEpoch, GetTickCount()-j.submitted, j.cam.px, j.cam.py, j.cam.pz, j.player[0], j.player[1], j.player[2], x, y, raw, xyz[0], xyz[1], xyz[2], cell, interp, robust, count, count ? hi-lo : NAN);
		}

		DInfo CandidateInfo(ID3D12Resource* candidate)
		{
			std::lock_guard g(g_mu);
			const auto it = g_info.find(candidate);
			return it != g_info.end() ? it->second : DInfo{};
		}

		void ProcessJob(Job& j, Scratch& scratch)
		{
			if (!Current(j)) return;
			if (g_gridGeneration.load() != j.generation) {
				ClearHeights();
				g_gridGeneration.store(j.generation);
			}
			const int w = j.w, h = j.h;
			if (!j.cam.hasProj) return;

			// how much of the buffer holds depth, and the depth at the screen centre (= the map target)
			long long nz = 0, ns = 0;
			for (size_t i = 0, n = j.d.size(); i < n; i += 7) { ++ns; const float v = j.d[i]; if (v > 1e-7f && v < 1.f) ++nz; }
			const double nzfrac = ns ? static_cast<double>(nz) / static_cast<double>(ns) : 0.0;
			if (LogEnabled(LogLevel::Debug)) {   // where the buffer holds terrain depth: 8 x 6 blocks of the screen, top row first, percent of valid pixels
				static std::unordered_map<unsigned long long, DWORD> s_lastGridLog;   // worker thread only; one entry per buffer size
				DWORD& last = s_lastGridLog[(static_cast<unsigned long long>(w) << 32) | static_cast<unsigned>(h)];
				const DWORD tnow = GetTickCount();
				if (!last || tnow - last >= 4000) {
					last = tnow;
					char line[600]; int n = snprintf(line, sizeof(line), "depth coverage grid %dx%d (overall %.0f%%), rows top to bottom:", w, h, nzfrac * 100.0);
					for (int gy = 0; gy < 6; ++gy) {
						n += snprintf(line + n, sizeof(line) - n, " |");
						for (int gx = 0; gx < 8; ++gx) {
							int valid = 0, total = 0;
							for (int y = gy * h / 6; y < (gy + 1) * h / 6; y += 8) for (int x = gx * w / 8; x < (gx + 1) * w / 8; x += 8) { ++total; const float v = j.d[static_cast<size_t>(y) * w + x]; if (v > 1e-7f && v < 1.f) ++valid; }
							n += snprintf(line + n, sizeof(line) - n, " %3d", total ? 100 * valid / total : 0);
						}
					}
					RS_LOG_DEBUG("%s", line);
					DInfo di{}; bool known = false;
					{ std::lock_guard g(g_mu); const auto it = g_info.find(j.cand); if (it != g_info.end()) { di = it->second; known = true; } }
					if (known) RS_LOG_DEBUG("depth buffer origin %dx%d: serial=%llu %s heap=%p offset=%llu bytes~%llu createdAgo=%lums", w, h, static_cast<unsigned long long>(di.serial), di.placed ? "placed" : "committed", reinterpret_cast<void*>(di.heap), static_cast<unsigned long long>(di.heapOffset), static_cast<unsigned long long>(di.w * di.h * 8), static_cast<unsigned long>(tnow - di.created));
				}
			}
			bool already;
			{ std::lock_guard g(g_selMu); already = (g_sel == j.cand); }
			float centerD = 0;
			{
				float c[25]; int nc = 0;
				for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) { const float v = j.d[static_cast<size_t>(h / 2 + dy) * w + (w / 2 + dx)]; if (v > 1e-7f && v < 1.f) c[nc++] = v; }
				if (nc >= 8) { std::sort(c, c + nc); centerD = c[nc / 2]; }
			}
			float matchRatio = NAN, predictedDepth = 0;
			auto defer = [&](const char* why) {
				{
					std::lock_guard g(g_selMu);
					if (!Current(j)) return;
					// Give a previously working texture one early retry, then let alternatives compete.
					const bool firstMiss = j.cand == g_preferred && !g_retryAt.count(j.cand);
					g_retryAt[j.cand] = GetTickCount() + (firstMiss || g_sinceOpen < 2500 ? 150 : 1000);   // just after opening the map the terrain pass is still filling the buffer: look again soon
					if (g_sel == j.cand) SetSel(nullptr);
				}
				if (LogEnabled(LogLevel::Debug)) {
					const DInfo info = CandidateInfo(j.cand);
					RS_LOG_DEBUG("depth height: candidate %dx%d deferred: %s ground=%.2f%% ratio=%.6g selected=%d serial=%llu offset=%llu", w, h, why, nzfrac * 100., matchRatio, already,
						static_cast<unsigned long long>(info.serial), static_cast<unsigned long long>(info.heapOffset));
				}
			};
			if (nzfrac < 0.03) { defer("almost no depth data yet"); return; }
			if (centerD <= 0) { defer("map center has no terrain depth yet"); return; }

			// ---- exact inversion with the game's own view-projection rows
			//   x_c = r0.W, y_c = r1.W, z_c = r2.W, w_c = r3.W (= view-space depth), r2 = lambda*r3 + mu
			//   stored depth d = 1 - z_c/w_c  =>  w_c = -mu / (d - (1 - lambda))
			const float* M = j.cam.proj;
			const float n3 = M[12] * M[12] + M[13] * M[13] + M[14] * M[14];
			const float lam = (M[8] * M[12] + M[9] * M[13] + M[10] * M[14]) / n3;
			const float mu = M[11] - lam * M[15];
			const float A[9] = { M[0], M[1], M[2], M[4], M[5], M[6], M[12], M[13], M[14] };   // inverse of [r0; r1; r3] (xyz parts)
			const float det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
			if (!std::isfinite(det) || std::fabs(det) < 1e-9f) { defer("camera projection is singular or invalid"); return; }
			const float id = 1.f / det;
			float inv[9];
			inv[0] = (A[4] * A[8] - A[5] * A[7]) * id; inv[1] = (A[2] * A[7] - A[1] * A[8]) * id; inv[2] = (A[1] * A[5] - A[2] * A[4]) * id;
			inv[3] = (A[5] * A[6] - A[3] * A[8]) * id; inv[4] = (A[0] * A[8] - A[2] * A[6]) * id; inv[5] = (A[2] * A[3] - A[0] * A[5]) * id;
			inv[6] = (A[3] * A[7] - A[4] * A[6]) * id; inv[7] = (A[1] * A[6] - A[0] * A[7]) * id; inv[8] = (A[0] * A[4] - A[1] * A[3]) * id;

			// Sparse edge views need stronger agreement. These are capture heuristics, not terrain limits.
			const bool sparse = nzfrac < 0.5;
			const float zT = M[12] * j.cam.tx + M[13] * j.cam.ty + M[14] * j.cam.tz + M[15];
			predictedDepth = (1.f - lam) - mu / zT;
			matchRatio = centerD / predictedDepth;
			if (!(zT > 0 && mu < 0 && predictedDepth > 0 && predictedDepth < 1 &&
				std::fabs(matchRatio - 1.f) <= (sparse ? 0.06f : 0.15f))) {
				defer("center disagrees with camera"); return;
			}
			// Compare a small central patch with the target plane using each ray's own incidence.
			// A matching center alone cannot establish that this is the terrain pass.
			int samples = 0, consistent = 0;
			for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) {
				const int x = w / 2 + dx * (h / 32), y = h / 2 + dy * (h / 32);
				const float d = j.d[static_cast<size_t>(y) * w + x];
				if (!(d > 1e-7f && d < 1.f)) continue;
				++samples;
				const float zv = -mu / (d - (1.f - lam));
				const float rx = (2.f * (x + 0.5f) / w - 1.f) * zv - M[3];
				const float ry = (1.f - 2.f * (y + 0.5f) / h) * zv - M[7];
				const float z = inv[6] * rx + inv[7] * ry + inv[8] * (zv - M[15]);
				if (zv > 0 && std::fabs(z - j.cam.tz) <= std::max(40.f, j.cam.dist * (sparse ? 0.10f : 0.20f))) ++consistent;
			}
			if (samples < 6 || consistent * 4 < samples * 3) { defer("inconsistent central heights"); return; }

			// splat the visible terrain into a temporary window of 8 m cells around the target (every 2nd pixel: pixels are smaller than cells)
			constexpr int N = Scratch::N;
			const int ox = static_cast<int>(std::floor(j.cam.tx / kHCell)) - N / 2, oy = static_cast<int>(std::floor(j.cam.ty / kHCell)) - N / 2;
			auto& sum = scratch.sum; auto& cnt = scratch.cnt; auto& touched = scratch.touched;
			// Also recover scratch entries left by a worker SEH fault on the preceding job.
			for (int idx : touched) { sum[idx] = 0; cnt[idx] = 0; }
			touched.clear();
			struct ClearAccumulators {
				std::vector<float>& sum; std::vector<unsigned>& cnt; std::vector<int>& touched;
				~ClearAccumulators() { for (int idx : touched) { sum[idx] = 0; cnt[idx] = 0; } touched.clear(); }
			} clearAccumulators{ sum, cnt, touched };
			unsigned decoded = 0, implausible = 0;
			const float heightLimit = std::max(1000.f, j.cam.dist * 2.f); // conservative capture heuristic, not a game terrain limit
			for (int y = 0; y < h; y += 2) {
				const float b = 1.f - 2.f * (y + 0.5f) / h;
				const float* row = &j.d[static_cast<size_t>(y) * w];
				for (int x = 0; x < w; x += 2) {
					const float dv = row[x];
					if (!(dv > 1e-7f) || dv >= 1.f) continue;
					const float den = dv - (1.f - lam);
					if (den <= 1e-9f) continue;
					const float zv = -mu / den;                                   // view-space depth
					const float a = 2.f * (x + 0.5f) / w - 1.f;
					const float rx = a * zv - M[3], ry = b * zv - M[7], rz = zv - M[15];
					const float wx = inv[0] * rx + inv[1] * ry + inv[2] * rz;
					const float wy = inv[3] * rx + inv[4] * ry + inv[5] * rz;
					const float wz = inv[6] * rx + inv[7] * ry + inv[8] * rz;
					++decoded;
					if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz) || std::fabs(wz - j.cam.tz) > heightLimit) { ++implausible; continue; }
					const int cx = static_cast<int>(std::floor(wx / kHCell)) - ox, cy = static_cast<int>(std::floor(wy / kHCell)) - oy;
					if (static_cast<unsigned>(cx) >= static_cast<unsigned>(N) || static_cast<unsigned>(cy) >= static_cast<unsigned>(N)) continue;
					const int idx = cy * N + cx;
					if (cnt[idx]++ == 0) touched.push_back(idx);
					sum[idx] += wz;
				}
			}
			if (!decoded || touched.empty() || static_cast<double>(implausible) / decoded > 0.01) {
				RS_LOG_DEBUG("depth validation: reject actual=%dx%d implausible=%u decoded=%u targetZ=%.3f verticalEnvelope=+/-%.1fm (heuristic)", w, h, implausible, decoded, j.cam.tz, heightLimit);
				defer("multi-point reconstructed heights outside conservative capture envelope");
				return;
			}
			if (!Current(j)) return;
			auto& updates = scratch.updates;
			updates.clear();
			EvictFarChunks((static_cast<int>(std::floor(j.cam.tx / kHCell)) >> 6) + kTab / 2, (static_cast<int>(std::floor(j.cam.ty / kHCell)) >> 6) + kTab / 2);
			unsigned jumps = 0;
			const bool verbose = LogEnabled(LogLevel::Debug);
			float minZ = INFINITY, maxZ = -INFINITY, maxHeightChange = 0;
			unsigned newCells = 0, changedCells = 0, comparableCells = 0;
			for (int idx : touched) {
				const float nextZ = sum[idx] / cnt[idx];
				if (verbose) { minZ = std::min(minZ, nextZ); maxZ = std::max(maxZ, nextZ); }
				const int x = idx % N + ox, y = idx / N + oy;
				HChunk* chunk = HChunkAt(x, y, true);
				if (!chunk) continue;
				auto& cell = chunk->h[(x & 63) + ((y & 63) << 6)];
				const float old = cell.load(std::memory_order_relaxed);
				if (std::isfinite(old)) {
					++comparableCells;
					const float delta = std::fabs(nextZ - old);
					maxHeightChange = std::max(maxHeightChange, delta);
					if (delta > 64.f) ++jumps;
					if (delta <= 0.05f) continue;
					++changedCells;
				} else ++newCells;
				updates.push_back({ &cell, nextZ });
			}
			// Allow isolated cliffs and streaming changes, but reject widespread discontinuities.
			if (comparableCells >= 32 && jumps * 10 > comparableCells) {
				defer("overlapping terrain changed by >64m in >10% of cells"); return;
			}
			{
				std::lock_guard publish(g_publishMu);
				if (!Current(j)) return;
				if (!updates.empty()) {
					++g_terrainRevision;
					for (const auto& update : updates) update.cell->store(update.z, std::memory_order_relaxed);
					++g_terrainRevision;
				}
			}
			{
				std::lock_guard g(g_selMu);
				if (!Current(j)) return;
				g_retryAt.erase(j.cand);
				SetSel(j.cand); g_preferred = j.cand;
			}
			if (!already) {
				const DInfo info = CandidateInfo(j.cand);
				RS_LOG_INFO("depth height: using the %dx%d depth buffer (ground %.0f%% of it), serial=%llu offset=%llu", w, h, nzfrac * 100.0,
					static_cast<unsigned long long>(info.serial), static_cast<unsigned long long>(info.heapOffset));
			}

			if (verbose) {
				static DWORD lastHeightReport = 0;
				if (!lastHeightReport || GetTickCount() - lastHeightReport >= 5000) {
					lastHeightReport = GetTickCount();
					const float targetZ = HGet(static_cast<int>(std::floor(j.cam.tx / kHCell)), static_cast<int>(std::floor(j.cam.ty / kHCell)));
					const float playerZ = j.playerValid ? HGet(static_cast<int>(std::floor(j.player[0] / kHCell)), static_cast<int>(std::floor(j.player[1] / kHCell))) : NAN;
					if (j.playerValid) TracePlayer(j, inv, lam, mu, playerZ);
					RS_LOG_DEBUG("depth measurements: epoch=%u actual=%dx%d newlySelected=%d ground=%.2f%% centerDepth=%.9g predicted=%.9g ratio=%.9g lambda=%.9g mu=%.9g", j.outputEpoch, w, h, !already, nzfrac * 100.0, centerD, predictedDepth, matchRatio, lam, mu);
					RS_LOG_DEBUG("depth heights: updated=%zu new=%u comparable=%u changedOver5cm=%u maxChange=%.3f range=[%.3f,%.3f] targetGridZ=%.3f cameraTargetZ=%.3f playerGridZ=%.3f playerZ=%.3f", touched.size(), newCells, comparableCells, changedCells, maxHeightChange, touched.empty() ? 0.f : minZ, touched.empty() ? 0.f : maxZ, targetZ, j.cam.tz, playerZ, j.player[2]);
				}
			}

			{   // keep this capture for visibility tests (hidden behind the terrain or not); the pixel data is handed over, not copied
				std::shared_ptr<const DepthView> previousView;
				{ std::lock_guard g(g_viewMu); previousView = g_view; }
				// Compare immutable pixels on the worker without holding the render thread's view lock.
				if (already && !newCells && !changedCells && previousView && previousView->w == w && previousView->h == h
					&& std::memcmp(previousView->M, M, sizeof(previousView->M)) == 0 && previousView->d.size() == j.d.size()
					&& std::memcmp(previousView->d.data(), j.d.data(), j.d.size() * sizeof(float)) == 0) {
					RS_LOG_TRACE("depth publication: unchanged camera, terrain (<=5cm) and depth pixels; retain view, no depth-driven rebuild");
					return;
				}
				auto v = std::make_shared<DepthView>();
				v->generation = j.generation; v->epoch = j.outputEpoch;
				v->d = std::move(j.d); v->w = w; v->h = h; std::memcpy(v->M, M, sizeof(v->M)); v->lam = lam; v->mu = mu;
				{
					std::lock_guard g(g_viewMu);
					if (!Current(j)) return;
					g_view = std::move(v);
				}
				RecycleView(std::move(previousView));   // the old capture is released here, outside g_viewMu
			}

			const int n = ++g_jobsDone;
			if (n == 1 && j.playerValid && LogEnabled(LogLevel::Debug)) {
				const float chk = HGet(static_cast<int>(std::floor(j.player[0] / kHCell)), static_cast<int>(std::floor(j.player[1] / kHCell)));
				RS_LOG_DEBUG("depth height #%d: %zu cells updated; at the player (%.0f,%.0f) depth says z=%.2f, player z=%.2f", n, touched.size(), j.player[0], j.player[1], chk, j.player[2]);
			}
		}

		void SafeProcess(Job* j, Scratch* s)
		{
			__try { ProcessJob(*j, *s); } __except (EXCEPTION_EXECUTE_HANDLER) { RS_LOG_ERROR("depth height: worker fault"); }
		}

		void WorkerMain()
		{
			Scratch scratch;   // about 8 MB, released when the worker exits
			for (;;) {
				Job job;
				{
					std::unique_lock lk(g_jmu);
					g_jcv.wait(lk, [] { return g_hasJob.load() || g_workerStop.load(); });
					if (g_workerStop.load()) break;
					job = std::move(g_job); g_hasJob = false;
				}
				SafeProcess(&job, &scratch);
				RecycleBuffer(std::move(job.d));   // empty when the view took the pixels
			}
		}

		bool CaptureOK(ID3D12Device* dev, HRESULT hr, const char* stage)
		{
			if (SUCCEEDED(hr)) return true;
			RS_LOG_ERROR("depth capture: %s failed hr=0x%08X deviceReason=0x%08X", stage, static_cast<unsigned>(hr), static_cast<unsigned>(dev->GetDeviceRemovedReason()));
			return false;
		}

		bool EnsureObjects(ID3D12Device* dev, UINT64 need)
		{
			if (!g_al && !CaptureOK(dev, dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_al)), "CreateCommandAllocator")) return false;
			if (!g_cl) { if (!CaptureOK(dev, dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_al, nullptr, IID_PPV_ARGS(&g_cl)), "CreateCommandList")) return false; if (!CaptureOK(dev, g_cl->Close(), "initial Close")) { g_cl->Release(); g_cl = nullptr; return false; } }
			if (!g_fence && !CaptureOK(dev, dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)), "CreateFence")) return false;
			if (!g_rb || g_rbSize < need) {
				if (g_rb) { g_rb->Release(); g_rb = nullptr; }
				D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
				D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = need; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (!CaptureOK(dev, dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_rb)), "CreateReadbackBuffer")) return false;
				g_rbSize = need;
			}
			return true;
		}
	}

	std::shared_ptr<const DepthView> DepthViewLatest(const SMCamera& cam)
	{
		std::lock_guard g(g_viewMu);
		if (!g_view || g_view->generation != MapGeneration() || g_view->epoch != g_outputEpoch.load()
			|| !cam.hasProj || std::memcmp(g_view->M, cam.proj, sizeof(g_view->M)) != 0) return {};
		return g_view;
	}

	// True when the terrain in front of the point, as the game's camera saw it, is clearly nearer than the point itself: the point is under the ground
	// or behind a ridge. Unknown depth (sky, no data) never hides anything. A 3 x 3 pixel neighbourhood must all agree, so a ridge edge is not cut off.
	bool DepthHidden(const DepthView& v, float x, float y, float z)
	{
		const float* M = v.M;
		const float wc = M[12] * x + M[13] * y + M[14] * z + M[15];   // the point's view-space depth
		if (wc < 1.f) return false;
		const float inv = 1.f / wc;
		const float xc = M[0] * x + M[1] * y + M[2] * z + M[3], yc = M[4] * x + M[5] * y + M[6] * z + M[7];
		const int px = static_cast<int>(std::floor((xc * inv + 1.f) * 0.5f * v.w)), py = static_cast<int>(std::floor((1.f - yc * inv) * 0.5f * v.h));
		if (px < 1 || py < 1 || px >= v.w - 1 || py >= v.h - 1) return false;
		const float tol = std::max(6.f, 0.012f * wc);   // flat squares on a slope, depth quantisation
		float farthest = -1.f;
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx) {
				const float dv = v.d[static_cast<size_t>(py + dy) * v.w + (px + dx)];
				if (!(dv > 1e-7f && dv < 1.f)) return false;
				const float den = dv - (1.f - v.lam);
				if (den <= 1e-9f) return false;
				farthest = std::max(farthest, -v.mu / den);   // the surface's view-space depth at that pixel
			}
		return farthest < wc - tol;
	}

	// The terrain height at x,y as the depth capture sees it: the z where the vertical line through (x,y) meets the visible surface. Found by bisection
	// around zGuess (within +/- range metres). More exact than the height grid where that is sparse (far, steeply foreshortened ground). False when the
	// capture does not cover the spot or the surface is not inside the bracket.
	bool DepthSurfaceZ(const DepthView& v, float x, float y, float zGuess, float range, float* z)
	{
		const float* M = v.M;
		auto side = [&](float zz) -> int {   // 1: the point is behind the surface (under the ground), 0: in front of it, -1: no depth there
			const float wc = M[12] * x + M[13] * y + M[14] * zz + M[15];
			if (wc < 1.f) return -1;
			const float inv = 1.f / wc;
			const float xc = M[0] * x + M[1] * y + M[2] * zz + M[3], yc = M[4] * x + M[5] * y + M[6] * zz + M[7];
			const int px = static_cast<int>(std::floor((xc * inv + 1.f) * 0.5f * v.w)), py = static_cast<int>(std::floor((1.f - yc * inv) * 0.5f * v.h));
			if (px < 0 || px >= v.w) return -1;
			// The vertical line through (x, y) climbs up the screen as z grows. A point that projects above the top edge is above the visible ground
			// and one below the bottom edge is under it. Without this, the bracket's ends fall off the screen for the far (top) and near (bottom) rows
			// and no height was found there at all, so no resource squares were drawn in them.
			if (py < 0) return 0;
			if (py >= v.h) return 1;
			const float dv = v.d[static_cast<size_t>(py) * v.w + px];
			if (!(dv > 1e-7f && dv < 1.f)) return -1;
			const float den = dv - (1.f - v.lam);
			if (den <= 1e-9f) return -1;
			return (-v.mu / den) < wc ? 1 : 0;
		};
		float lo = zGuess - range, hi = zGuess + range;
		if (side(lo) != 1 || side(hi) != 0) return false;
		for (int i = 0; i < 14; ++i) { const float mid = 0.5f * (lo + hi); if (side(mid) == 1) lo = mid; else hi = mid; }
		*z = 0.5f * (lo + hi);
		return true;
	}

	bool TerrainHeightKnown(float x, float y, float* z)
	{
		if (g_gridGeneration.load() != MapGeneration()) return false;
		const float fx = x / kHCell - 0.5f, fy = y / kHCell - 0.5f;
		const int ix = static_cast<int>(std::floor(fx)), iy = static_cast<int>(std::floor(fy));
		const float tx = fx - ix, ty = fy - iy;
		const float v[4] = { HGet(ix, iy), HGet(ix + 1, iy), HGet(ix, iy + 1), HGet(ix + 1, iy + 1) };
		const float wgt[4] = { (1 - tx) * (1 - ty), tx * (1 - ty), (1 - tx) * ty, tx * ty };
		float s = 0, ws = 0;
		for (int i = 0; i < 4; ++i) if (std::isfinite(v[i])) { s += v[i] * wgt[i]; ws += wgt[i]; }
		if (ws > 0.0001f) { *z = s / ws; return true; }
		float s2 = 0; int n2 = 0;                       // fill tiny holes inside the terrain, but not the empty space beyond its edge
		for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) { const float q = HGet(ix + dx, iy + dy); if (std::isfinite(q)) { s2 += q; ++n2; } }
		if (n2 >= 6) { *z = s2 / n2; return true; }
		return false;
	}

	unsigned TerrainRevision() { return g_terrainRevision.load(); }

	// Like TerrainHeightKnown, but a height that is far from the median of its neighbours (a bad depth sample, e.g. across a ridge edge) is replaced
	// by that median, so a map square or the base circle is never drawn far from where it belongs.
	bool TerrainHeightRobust(float x, float y, float* z, bool requireSupport)
	{
		float c;
		if (!TerrainHeightKnown(x, y, &c)) return false;
		const int ix = static_cast<int>(std::floor(x / kHCell)), iy = static_cast<int>(std::floor(y / kHCell));
		float v[8]; int n = 0;
		for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
			if (!dx && !dy) continue;
			float h;
			h = HGet(ix + dx * 2, iy + dy * 2);   // the grid cell 2 cells away (16 m): one lookup instead of an interpolated height
			if (std::isfinite(h)) v[n++] = h;
		}
		if (requireSupport && n < 4) return false;
		if (n >= 4) {
			std::sort(v, v + n);
			const float med = 0.5f * (v[(n - 1) / 2] + v[n / 2]);
			if (std::fabs(c - med) > 12.f) c = med;
		}
		*z = c;
		return true;
	}

	float TerrainHeightAt(float x, float y, float fallback)
	{
		float z;
		return TerrainHeightKnown(x, y, &z) ? z : fallback;
	}

	void DepthPruneReleased()
	{
		static DWORD last = 0;   // Present thread only
		const DWORD now = GetTickCount();
		if (now - last < 2000) return;
		last = now;
		DroppedTextures dropped;
		{
			std::lock_guard g(g_mu);
			DropReleasedByGame(dropped);
		}
		if (dropped.count) RS_LOG_DEBUG("depth tracking: released %zu texture(s) the game no longer holds", dropped.count);
	}

	void DepthBeginResize()
	{
		DroppedTextures dropped;
		std::lock_guard g(g_mu);
		g_minResourceSerial = g_resourceSerial + 1;
		g_lastNearCreation = 0;
		{ std::lock_guard publish(g_publishMu); ++g_outputEpoch; }
		RS_LOG_DEBUG("depth retirement: ResizeBuffers boundary; exclude serials below %llu (in-flight references retained until completion)", static_cast<unsigned long long>(g_minResourceSerial));
		DropRetired(dropped);   // released after the lock: `dropped` is declared before it
	}

	UINT64 DepthCurrentSerial()
	{
		std::lock_guard g(g_mu);
		return g_resourceSerial;
	}

	void DepthRetireBefore(UINT64 minSerial)
	{
		DroppedTextures dropped;
		std::lock_guard g(g_mu);
		if (minSerial <= g_minResourceSerial) return;
		g_minResourceSerial = minSerial;
		g_lastNearCreation = 0;
		{ std::lock_guard publish(g_publishMu); ++g_outputEpoch; }
		RS_LOG_DEBUG("depth retirement: swapchain boundary; exclude serials below %llu (in-flight references retained until completion)", static_cast<unsigned long long>(g_minResourceSerial));
		DropRetired(dropped);
	}

	void DepthNoteCompositeList(ID3D12CommandList* list)
	{
		if (!list) return;
		for (auto& slot : g_compositeLists) if (slot.load(std::memory_order_relaxed) == list) return;
		g_compositeLists[g_compositeNext.fetch_add(1, std::memory_order_relaxed) % 4].store(list, std::memory_order_release);
	}

	bool DepthMatchComposite(UINT count, ID3D12CommandList* const* lists)
	{
		bool matched = false;
		for (auto& slot : g_compositeLists) {
			ID3D12CommandList* const c = slot.load(std::memory_order_acquire);
			if (!c || std::find(lists, lists + count, c) == lists + count) continue;
			ID3D12CommandList* expected = c;
			slot.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
			matched = true;
		}
		if (matched) {
			g_compositeThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
			g_compositeTick.store(GetTickCount(), std::memory_order_release);
		}
		return matched;
	}

	void DepthAfterCompositeSubmit(ID3D12CommandQueue* q)
	{
		int s = kDeferArmed;
		if (!q || !g_defer.compare_exchange_strong(s, kDeferSubmitting, std::memory_order_acq_rel)) return;
		bool usable = q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (usable) {
			ID3D12Device* qDev = nullptr;
			usable = SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&qDev))) && qDev == g_deferDev;
			if (qDev) qDev->Release();
		}
		if (!usable) { g_defer.store(kDeferArmed, std::memory_order_release); return; }   // DepthTick submits it at Present after a while
		if (!SubmitCopy(q, g_deferValue)) g_deferFailed.store(true, std::memory_order_relaxed);
		static std::atomic<bool> logged{ false };
		if (!logged.exchange(true))
			RS_LOG_INFO("depth capture: Present runs on another thread (frame generation): depth copies follow the Surface Map composite pass");
		g_defer.store(kDeferIdle, std::memory_order_release);
	}

	void DepthClose()
	{
		for (auto& slot : g_compositeLists) slot.store(nullptr, std::memory_order_relaxed);
		if (!g_open) return;
		g_open = false;
		std::scoped_lock boundary(g_publishMu, g_viewMu);
		++g_session;
	}

	bool DepthReleaseGpu()
	{
		if (!CancelDeferred()) return false;   // being submitted right now: retry next frame
		if (g_pending) {
			const UINT64 completed = g_fence ? g_fence->GetCompletedValue() : 0;
			if (completed == ~UINT64(0)) { g_captureStopped = true; g_pending = false; }   // device removed: nothing is running any more, release below
			else if (completed < g_fenceVal) return g_captureStopped;   // still running: retry next frame. A stopped capture (its Signal failed) never completes: keep its resources, stop retrying
			else g_pending = false;                                         // finished, but the result is of no use now that the map is closed
		}
		if (g_pendingRes) { g_pendingRes->Release(); g_pendingRes = nullptr; }
		if (g_rb) { g_rb->Release(); g_rb = nullptr; }
		if (g_cl) { g_cl->Release(); g_cl = nullptr; }
		if (g_al) { g_al->Release(); g_al = nullptr; }
		if (g_fence) { g_fence->Release(); g_fence = nullptr; }
		g_rbSize = 0; g_fenceVal = 0;
		return true;
	}

	void DepthTick(ID3D12Device* dev, ID3D12CommandQueue* q, const SMCamera& cam, float W, float H)
	{
		if (!dev || !q || !cam.hasProj || !std::isfinite(W) || !std::isfinite(H) || W <= 0 || H <= 0) return;
		static float outputW = 0, outputH = 0;
		static const ResolutionPreset* presetPtr = &kResolutionPresets[0];
		if (W != outputW || H != outputH) {
			presetPtr = &NearestResolution(W, H);   // only when the size changed
			const ResolutionPreset& preset = *presetPtr;
			std::lock_guard g(g_selMu);
			{ std::lock_guard publish(g_publishMu); ++g_outputEpoch; }
			SetSel(nullptr); g_preferred = nullptr; g_retryAt.clear();
			outputW = W; outputH = H;
			g_actualW = W; g_actualH = H;
			RS_LOG_DEBUG("depth preference: actual output %.0fx%.0f; actual half %.1fx%.1f -> nearest core %s %ux%u, preferred depth %ux%u; actual dimensions retained for capture/projection", W, H, W * 0.5f, H * 0.5f, preset.name, preset.width, preset.height, preset.width / 2, preset.height / 2);
		}
		const ResolutionPreset& preset = *presetPtr;
		static unsigned seenEpoch = ~0u;
		const unsigned epoch = g_outputEpoch.load();
		if (epoch != seenEpoch) {
			{ std::lock_guard g(g_selMu); SetSel(nullptr); g_preferred = nullptr; g_retryAt.clear(); g_newestSeen = nullptr; }
			{
				std::shared_ptr<const DepthView> retired;
				{ std::lock_guard g(g_viewMu); retired = std::move(g_view); g_view.reset(); }
				RecycleView(std::move(retired));   // freed outside g_viewMu
			}
			g_haveLastCam = false;
			seenEpoch = epoch;
			g_setupFailed = false; // A new output generation may make allocation possible again.
			RS_LOG_DEBUG("depth retirement: selection and depth view reset for epoch=%u", epoch);
		}
		if (!g_workerStarted.exchange(true)) g_worker = new std::thread(WorkerMain);
		static DWORD lastCall = 0, opened = 0;
		static int lastGeneration = -1;
		const int generation = MapGeneration();
		const DWORD t = GetTickCount();
		if (!g_open || t - lastCall > 1500 || generation != lastGeneration) {
			DepthClose();
			g_open = true;
			opened = t;
			g_haveLastCam = false;
			lastGeneration = generation;
			std::lock_guard g(g_selMu);
			SetSel(nullptr);
			g_retryAt.clear();
		}
		lastCall = t;
		g_sinceOpen.store(t - opened, std::memory_order_relaxed);
		const unsigned session = g_session.load();

		// 1. finished readback? hand it to the worker. A timeout only reports; it never resets in-flight resources.
		if (g_captureStopped) return;
		if (g_deferFailed.exchange(false)) {
			RS_LOG_ERROR("depth capture: deferred copy Signal failed, deviceReason=0x%08X; capture stopped", static_cast<unsigned>(dev->GetDeviceRemovedReason()));
			g_captureStopped = true;
			return;
		}
		// An armed copy the composite submission never picked up (the pass did not run, or ran on another device): submit it here, as without
		// frame generation.
		if (g_defer.load(std::memory_order_acquire) == kDeferArmed && GetTickCount() - g_deferArmedAt >= 250) {
			if (dev != g_deferDev) { CancelDeferred(); return; }   // recorded with another device: never submit it on this one
			int s = kDeferArmed;
			if (g_defer.compare_exchange_strong(s, kDeferSubmitting, std::memory_order_acq_rel)) {
				const bool ok = SubmitCopy(q, g_deferValue);
				g_defer.store(kDeferIdle, std::memory_order_release);
				static bool logged = false;
				if (!logged) { logged = true; RS_LOG_WARN("depth capture: the composite pass was not submitted within 250 ms of a depth copy; submitted it at Present"); }
				if (!CaptureOK(dev, ok ? S_OK : E_FAIL, "queue Signal")) { g_captureStopped = true; return; }
			}
		}
		const UINT64 completed = g_fence ? g_fence->GetCompletedValue() : 0;
		if (g_pending && completed == ~UINT64(0)) {
			RS_LOG_ERROR("depth capture: device removed while pending, deviceReason=0x%08X; capture stopped", static_cast<unsigned>(dev->GetDeviceRemovedReason()));
			g_captureStopped = true;
			return;
		}
		if (g_pending && completed < g_fenceVal && GetTickCount() - g_lastSubmit >= 2000 && GetTickCount() - g_lastPendingLog >= 5000) {
			g_lastPendingLog = GetTickCount();
			RS_LOG_WARN("depth capture: pending %lums fence=%llu completed=%llu texture=%llux%u deviceReason=0x%08X; retaining in-flight resources", GetTickCount() - g_lastSubmit, static_cast<unsigned long long>(g_fenceVal), static_cast<unsigned long long>(completed), static_cast<unsigned long long>(g_pw), g_ph, static_cast<unsigned>(dev->GetDeviceRemovedReason()));
		}
		if (g_pending && g_fence && completed >= g_fenceVal) {
			if (g_traceCapture) RS_LOG_TRACE("depth capture: fence completed value=%llu", static_cast<unsigned long long>(completed));
			g_pending = false;
			void* mapped = nullptr;
			// GetCopyableFootprints excludes trailing padding after the final row.
			// Map's exclusive end must describe the bytes we read, not rows * padded pitch.
			const UINT64 readEnd = g_pfp.Offset + (g_ph - 1ull) * g_pfp.Footprint.RowPitch + g_pw * sizeof(float);
			if (readEnd > g_rbSize) {
				RS_LOG_ERROR("depth capture: invalid read range end=%llu allocation=%llu; capture stopped", static_cast<unsigned long long>(readEnd), static_cast<unsigned long long>(g_rbSize));
				g_captureStopped = true;
				if (g_pendingRes) { g_pendingRes->Release(); g_pendingRes = nullptr; }
				return;
			}
			D3D12_RANGE rr{ static_cast<SIZE_T>(g_pfp.Offset), static_cast<SIZE_T>(readEnd) };
			if (g_traceCapture) RS_LOG_TRACE("depth capture: mapping range=[%llu,%llu) allocation=%llu", static_cast<unsigned long long>(g_pfp.Offset), static_cast<unsigned long long>(readEnd), static_cast<unsigned long long>(g_rbSize));
			const HRESULT mapHR = g_rb->Map(0, &rr, &mapped);
			static DWORD lastMapError = 0;
			if (FAILED(mapHR) && (!lastMapError || GetTickCount() - lastMapError >= 5000)) { lastMapError = GetTickCount(); CaptureOK(dev, mapHR, "Map readback"); }
			if (SUCCEEDED(mapHR) && !g_hasJob.load() && g_pendingEpoch == epoch
				&& g_pendingSession == session && g_pendingGeneration == generation) {
				Job j;
				j.w = static_cast<int>(g_pw); j.h = static_cast<int>(g_ph);
				{ std::lock_guard g(g_jmu); if (!g_pool.empty()) { j.d = std::move(g_pool.back()); g_pool.pop_back(); } }   // reuse a pixel buffer: no 8 MB allocation and zero-fill
				j.d.resize(static_cast<size_t>(j.w) * j.h);
				const auto* base = static_cast<const char*>(mapped) + g_pfp.Offset;
				for (int y = 0; y < j.h; ++y) std::memcpy(&j.d[static_cast<size_t>(y) * j.w], base + static_cast<size_t>(y) * g_pfp.Footprint.RowPitch, static_cast<size_t>(j.w) * 4);
				D3D12_RANGE none{ 0, 0 };
				g_rb->Unmap(0, &none);
				j.outputEpoch = g_pendingEpoch; j.session = g_pendingSession; j.generation = g_pendingGeneration;
				j.submitted = g_lastSubmit; j.playerValid = g_playerValid;
				j.cam = g_pcam; j.W = g_pW; j.H = g_pH; j.cand = g_pcand;
				for (int i = 0; i < 3; ++i) j.player[i] = g_pplayer[i];
				{ std::lock_guard g(g_jmu); g_job = std::move(j); g_hasJob = true; }
				g_jcv.notify_one();
				if (g_traceCapture) RS_LOG_TRACE("depth capture: readback handed to worker %llux%u", static_cast<unsigned long long>(g_pw), g_ph);
			} else if (mapped) { D3D12_RANGE none{ 0, 0 }; g_rb->Unmap(0, &none); }
			if (g_pendingRes) { g_pendingRes->Release(); g_pendingRes = nullptr; }   // the copy has finished: give the texture back
		}

		// 2. submit the next copy - only when the view changed (or every 3 s, to catch late-loading terrain)
		const DWORD now = GetTickCount();
		if (g_pending || (g_setupFailed && now - g_lastSetupFailure < 5000)) return;
		const bool moved = !g_haveLastCam || std::fabs(cam.tx - g_lastCam.tx) > 0.05f || std::fabs(cam.ty - g_lastCam.ty) > 0.05f || std::fabs(cam.dist - g_lastCam.dist) > 0.05f
			|| std::fabs(cam.px - g_lastCam.px) > 0.05f || std::fabs(cam.py - g_lastCam.py) > 0.05f || std::fabs(cam.pz - g_lastCam.pz) > 0.05f;
		// until a depth buffer has been accepted, keep trying candidates quickly: nothing can be drawn before the first heights exist
		const bool haveSel = g_haveSel.load(std::memory_order_relaxed);
		const DWORD idleGap = !haveSel ? 100u : (g_sinceOpen < 15000 ? 400u : 3000u);   // every 400 ms for the first 15 s after opening the map, then every 3 s
		if (!((moved && now - g_lastSubmit >= 66) || now - g_lastSubmit >= idleGap)) return;
		if (LogEnabled(LogLevel::Trace)) {
			static DWORD lastScheduleLog = 0;
			if (!lastScheduleLog || now - lastScheduleLog >= 5000) {
				lastScheduleLog = now;
				RS_LOG_TRACE("depth schedule: reason=%s elapsed=%lums idleGap=%lums mapAge=%lums selected=%d moved=%d targetDelta=(%.6g,%.6g,%.6g) cameraDelta=(%.6g,%.6g,%.6g) distanceDelta=%.6g", !haveSel ? "initialization-or-reacquisition" : moved ? "movement" : "scheduled-stationary-refresh", now - g_lastSubmit, idleGap, g_sinceOpen.load(), haveSel, moved, cam.tx-g_lastCam.tx, cam.ty-g_lastCam.ty, cam.tz-g_lastCam.tz, cam.px-g_lastCam.px, cam.py-g_lastCam.py, cam.pz-g_lastCam.pz, cam.dist-g_lastCam.dist);
			}
		}

		// Fast path: while the selected texture is still tracked and eligible there is nothing to rank. Otherwise rank into a fixed array
		// (at most kMaxHeld + adopted textures are tracked; stable insertion sort keeps newest-first order for equal scores).
		struct Cand { ID3D12Resource* r; DInfo info; double score; };
		constexpr int kMaxCands = static_cast<int>(kMaxHeld);
		Cand cands[kMaxCands]; int nCands = 0;
		ID3D12Resource* cur; { std::lock_guard g(g_selMu); cur = g_sel; }
		bool curValid = false;
		ID3D12Resource* newest = nullptr;
		{
			std::lock_guard g(g_mu);
			if (cur) { auto f = g_info.find(cur); curValid = f != g_info.end() && f->second.serial >= g_minResourceSerial; }
			for (auto it = g_held.rbegin(); it != g_held.rend(); ++it) {
				auto f = g_info.find(*it);
				if (f == g_info.end() || f->second.serial < g_minResourceSerial) continue;
				if (!newest) { newest = *it; if (curValid) break; }
				if (!curValid && nCands < kMaxCands) cands[nCands++] = { *it, f->second, 0.0 };
			}
		}
		if (!newest) {
			static DWORD lastEmptyLog = 0;
			if (now - lastEmptyLog >= 5000) { lastEmptyLog = now; RS_LOG_WARN("depth capture: no eligible tracked textures for actual output %.0fx%.0f", W, H); }
			return;
		}
		for (int i = 0; i < nCands; ++i) cands[i].score = CandidateScore(cands[i].info, preset, W, H);
		for (int i = 1; i < nCands; ++i) {
			const Cand c = cands[i]; int k = i - 1;
			while (k >= 0 && c.score < cands[k].score) { cands[k + 1] = cands[k]; --k; }
			cands[k + 1] = c;
		}
		ID3D12Resource* pick = nullptr;
		{
			std::lock_guard g(g_selMu);
			if (newest != g_newestSeen) { g_newestSeen = newest; g_retryAt.clear(); }   // a new texture appeared: re-evaluate
			if (curValid && g_sel == cur) pick = cur;
			if (!pick && g_preferred && !g_retryAt.count(g_preferred)) {
				for (int i = 0; i < nCands; ++i) if (cands[i].r == g_preferred) pick = cands[i].r;
			}
			if (!pick) {
				// Finish the untried pool before revisiting deferred candidates. Otherwise a
				// short cooldown at low frame rates can starve the bottom of the ranking.
				// Just after the map opens, the standard half-size buffer is often still empty for a moment. Wait for it (up to 1.5 s) instead of settling for a
				// full-size buffer that misses the far terrain and then switching a second later.
				const bool hold = g_sinceOpen < 1500 && nCands > 0 && cands[0].score < -0.5;
				for (int i = 0; i < nCands; ++i) {
					if (g_retryAt.count(cands[i].r)) continue;
					if (hold && cands[i].score > cands[0].score) break;
					pick = cands[i].r; break;
				}
				if (!pick) {
					LONG oldestAge = -1;
					for (int i = 0; i < nCands; ++i) {
						const auto retry = g_retryAt.find(cands[i].r);
						if (retry == g_retryAt.end()) continue;
						const LONG age = static_cast<LONG>(now - retry->second);
						// Strict comparison preserves preset/newest ordering for equal deadlines.
						if (age >= 0 && age > oldestAge) { oldestAge = age; pick = cands[i].r; }
					}
				}
			}
		}
		if (!pick) return;
		static ID3D12Resource* lastPick = nullptr;
		static unsigned lastPickEpoch = 0;
		if (LogEnabled(LogLevel::Debug) && (pick != lastPick || lastPickEpoch != g_outputEpoch.load())) {
			DInfo di{}; bool found = false;
			{ std::lock_guard g(g_mu); const auto it = g_info.find(pick); if (it != g_info.end()) { di = it->second; found = true; } }
			if (found)
				RS_LOG_DEBUG("depth attempt: actual texture %llux%u format=%u; preferred standard half=%ux%u; path=%s", static_cast<unsigned long long>(di.w), di.h, static_cast<unsigned>(di.fmt), preset.width / 2, preset.height / 2,
					di.w == preset.width / 2 && di.h == preset.height / 2 ? "standard-half" : "fallback-probe");
			lastPick = pick; lastPickEpoch = g_outputEpoch.load();
		}
		{   // take our own reference while the texture is still tracked, so the game thread cannot free it under us
			std::lock_guard g(g_mu);
			if (std::find(g_held.begin(), g_held.end(), pick) == g_held.end() || g_info.at(pick).serial < g_minResourceSerial || epoch != g_outputEpoch.load()) return;
			pick->AddRef();
		}
		const D3D12_RESOURCE_DESC d = pick->GetDesc();
		g_traceCapture = LogEnabled(LogLevel::Trace) && (g_lastCaptureTrace == 0 || now - g_lastCaptureTrace >= 5000);
		if (g_traceCapture) { g_lastCaptureTrace = now; RS_LOG_TRACE("depth capture: setup actual=%llux%u", static_cast<unsigned long long>(d.Width), d.Height); }
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT rows = 0; UINT64 rowSize = 0, total = 0;
		dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowSize, &total);
		fp.Footprint.Format = DXGI_FORMAT_R32_FLOAT;   // depth plane of a depth+stencil texture
		if (!EnsureObjects(dev, total)) { g_setupFailed = true; g_lastSetupFailure = now; pick->Release(); return; }
		g_setupFailed = false;
		if (g_traceCapture) RS_LOG_TRACE("depth capture: footprint width=%u height=%u format=%u pitch=%u rows=%u bytes=%llu", fp.Footprint.Width, fp.Footprint.Height, static_cast<unsigned>(fp.Footprint.Format), fp.Footprint.RowPitch, rows, static_cast<unsigned long long>(total));
		if (!CaptureOK(dev, g_al->Reset(), "allocator Reset") || !CaptureOK(dev, g_cl->Reset(g_al, nullptr), "command list Reset")) { pick->Release(); g_captureStopped = true; return; }
		D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = pick; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = g_rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
		g_cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		if (!CaptureOK(dev, g_cl->Close(), "copy Close")) { pick->Release(); g_captureStopped = true; return; }
		// Frame generation: the game submitted the composite pass from another thread recently, so Present lags the game's frame. Arm the copy;
		// the composite submission sends it (see g_defer).
		const DWORD compositeTick = g_compositeTick.load(std::memory_order_acquire);
		if (compositeTick && now - compositeTick < 500 && g_compositeThread.load(std::memory_order_relaxed) != GetCurrentThreadId()) {
			g_deferValue = ++g_fenceVal;
			g_deferDev = dev;
			g_deferArmedAt = GetTickCount();
			g_defer.store(kDeferArmed, std::memory_order_release);
			if (g_traceCapture) RS_LOG_TRACE("depth capture: copy armed for the next composite submission (fence value %llu)", static_cast<unsigned long long>(g_fenceVal));
		} else {
			ID3D12CommandList* lists[] = { g_cl };
			if (g_traceCapture) RS_LOG_TRACE("depth capture: submitting copy");
			q->ExecuteCommandLists(1, lists);
			if (g_traceCapture) RS_LOG_TRACE("depth capture: copy submitted; signaling fence");
			const HRESULT signalHR = q->Signal(g_fence, ++g_fenceVal);
			if (!CaptureOK(dev, signalHR, "queue Signal")) g_captureStopped = true;
			if (g_traceCapture && SUCCEEDED(signalHR)) RS_LOG_TRACE("depth capture: fence signaled value=%llu", static_cast<unsigned long long>(g_fenceVal));
		}
		g_pendingGeneration = generation; g_pendingSession = session;
		g_pendingEpoch = epoch; // epoch used to select this candidate, not a later creation cohort
		g_pending = true;
		g_pendingRes = pick;   // reference released when the readback completes
		g_lastSubmit = now;
		g_lastCam = cam; g_haveLastCam = true;
		g_pfp = fp; g_prows = rows; g_pw = d.Width; g_ph = d.Height; g_pcand = pick; g_pcam = cam; g_pW = W; g_pH = H;
		float pp[3]{}; g_playerValid = GetPlayerPos(pp); for (int i = 0; i < 3; ++i) g_pplayer[i] = pp[i];
	}

	void DepthStop(HandOff* out)
	{
		// Order contract: the caller must have quiesced the render thread (no DepthTick, no TerrainHeight*/DepthViewLatest in flight) before this
		// frees the height chunks below; OverlayStop drains the queue and removes its hooks first. The worker is joined before anything is freed.
		{ std::lock_guard g(g_jmu); g_workerStop = true; }
		g_jcv.notify_all();
		if (g_worker) { if (g_worker->joinable()) g_worker->join(); delete g_worker; g_worker = nullptr; }
		g_workerStarted = false; g_workerStop = false;   // a later DepthTick (after a failed stop) starts a fresh worker
		if (!out) return; // queue drain failed, leave all GPU references in the resident module
		while (!CancelDeferred()) Sleep(0);   // the ExecuteCommandLists hook is removed by now; a submission already under way finishes quickly
		g_pending = false;
		if (g_pendingRes) { g_pendingRes->Release(); g_pendingRes = nullptr; }
		if (g_rb) { g_rb->Release(); g_rb = nullptr; }
		if (g_cl) { g_cl->Release(); g_cl = nullptr; }
		if (g_al) { g_al->Release(); g_al = nullptr; }
		if (g_fence) { g_fence->Release(); g_fence = nullptr; }
		{   // the tracked depth textures were created before the next copy's hooks exist: hand their references over
			ID3D12Resource* preferred;
			{ std::lock_guard g(g_selMu); preferred = g_preferred; }
			std::lock_guard g(g_mu);
			const auto eligible = [](ID3D12Resource* r) {
				const auto info = g_info.find(r);
				return info != g_info.end() && info->second.serial >= g_minResourceSerial;
			};
			// HandOff is shared with the permanent dev stub, so its size stays: pass the preferred texture and, after it, the newest ones.
			size_t others = 0; bool hasPreferred = false;
			for (auto* r : g_held) if (eligible(r)) { if (r == preferred) hasPreferred = true; else ++others; }
			const size_t quota = std::size(out->tex) - (hasPreferred ? 1 : 0);
			size_t skip = others > quota ? others - quota : 0;
			out->texCount = 0;
			for (auto* r : g_held) {
				bool pass = eligible(r);   // retired textures must not acquire fresh serials after reload
				if (pass && r != preferred && skip) { --skip; pass = false; }
				if (pass) out->tex[out->texCount++] = r;
				else r->Release();
			}
			g_held.clear();
			g_info.clear();
		}
		for (auto& slot : g_htab) delete slot.exchange(nullptr);   // the worker is joined: nothing else touches the height grid
		for (HChunk* p : g_freeChunks) delete p;
		g_freeChunks.clear(); g_freeChunks.shrink_to_fit(); g_chunkTotal = 0;
		{ std::lock_guard g(g_jmu); g_job = Job{}; g_hasJob = false; g_pool.clear(); g_pool.shrink_to_fit(); }
		{
			std::shared_ptr<const DepthView> retired;
			{ std::lock_guard g(g_viewMu); retired = std::move(g_view); g_view.reset(); }
		}
	}

	void DepthAdopt(const HandOff* in)
	{
		std::lock_guard g(g_mu);
		for (int i = 0; i < in->texCount && i < 16; ++i) {
			auto* r = static_cast<ID3D12Resource*>(in->tex[i]);
			if (!r) continue;
			const D3D12_RESOURCE_DESC d = r->GetDesc();
			g_info[r] = { d.Width, d.Height, d.Format, ++g_resourceSerial, GetTickCount() };
			g_held.push_back(r);
		}
	}

	bool InstallDepthTracking()
	{
		ID3D12Device* dev = nullptr;
		if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return false;
		void** dvt = *reinterpret_cast<void***>(dev);
		void** dvt4 = nullptr; void** dvt8 = nullptr;
		ID3D12Device4* d4 = nullptr; if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d4)))) { dvt4 = *reinterpret_cast<void***>(d4); d4->Release(); }
#ifdef __ID3D12Device8_INTERFACE_DEFINED__
		ID3D12Device8* d8 = nullptr; if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d8)))) { dvt8 = *reinterpret_cast<void***>(d8); d8->Release(); }
#endif
		auto hook = [&](void** vt, int slot, void* det, void** orig, const char* nm) {
			if (!vt || slot < 0) return;
			const MH_STATUS s = MH_CreateHook(vt[slot], det, orig);
			if (s == MH_OK) MH_EnableHook(vt[slot]); else RS_LOG_ERROR("depth tracking hook %s failed: %s", nm, MH_StatusToString(s));
		};
		hook(dvt, slot_Device_CreateCommittedResource(), reinterpret_cast<void*>(&CreateHook<oCCR, CCR_t>::Detour), reinterpret_cast<void**>(&oCCR), "CreateCommittedResource");
		hook(dvt, slot_Device_CreatePlacedResource(), reinterpret_cast<void*>(&CreateHook<oCPR, CPR_t>::Detour), reinterpret_cast<void**>(&oCPR), "CreatePlacedResource");
		hook(dvt4, slot_Device4_CreateCommittedResource1(), reinterpret_cast<void*>(&CreateHook<oCCR1, CCR1_t>::Detour), reinterpret_cast<void**>(&oCCR1), "CreateCommittedResource1");
		hook(dvt8, slot_Device8_CreateCommittedResource2(), reinterpret_cast<void*>(&CreateHook<oCCR2, CCR2_t>::Detour), reinterpret_cast<void**>(&oCCR2), "CreateCommittedResource2");
		hook(dvt8, slot_Device8_CreatePlacedResource1(), reinterpret_cast<void*>(&CreateHook<oCPR1, CPR1_t>::Detour), reinterpret_cast<void**>(&oCPR1), "CreatePlacedResource1");
		dev->Release();
		return true;
	}
}
