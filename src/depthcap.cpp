// Terrain heights for the Surface Map overlay, read back from the game's scene depth buffer.
//
//  * D3D12 resource creation is hooked so the large depth+stencil textures are known (a few are kept alive).
//  * While the overlay is shown, the depth plane of the chosen texture is copied to a readback buffer on the game's queue
//    (asynchronously: the fence is polled on a later frame, so the render thread never waits).
//  * A worker thread inverts the depth exactly with the game's own view-projection rows and stores the visible terrain in an
//    8 m height grid. The grid is a lock-free table so the render thread can look heights up without contention.
#include "depthcap.h"
#include "log.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "MinHook.h"
#include "resources.h"

extern "C" {
	int slot_Device_CreateCommittedResource(void);
	int slot_Device_CreatePlacedResource(void);
	int slot_Device4_CreateCommittedResource1(void);
	int slot_Device8_CreateCommittedResource2(void);
	int slot_Device8_CreatePlacedResource1(void);
}

namespace rs
{
	namespace
	{
		// ======================= tracking of depth textures =======================
		struct DInfo { UINT64 w{}; UINT h{}; DXGI_FORMAT fmt{}; };

		std::mutex                                   g_mu;          // guards g_info / g_held
		std::unordered_map<ID3D12Resource*, DInfo>   g_info;
		std::deque<ID3D12Resource*>                  g_held;        // AddRef'd, newest at the back
constexpr size_t                             kMaxHeld = 10;

		using CCR_t  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
		using CPR_t  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
		using CCR1_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
		using CCR2_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const void*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
		using CPR1_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const void*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
		CCR_t oCCR = nullptr; CPR_t oCPR = nullptr; CCR1_t oCCR1 = nullptr; CCR2_t oCCR2 = nullptr; CPR1_t oCPR1 = nullptr;

		// Only the scene depth buffer matters: depth+stencil, at least 640 wide, single sampled.
		inline bool DepthLike(const D3D12_RESOURCE_DESC* d)
		{
			if (d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d->Width < 640 || d->Height < 360 || d->Width > 4096 || d->SampleDesc.Count > 1) return false;
			if (d->Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) return true;
			return d->Format == DXGI_FORMAT_R32G8X24_TYPELESS && (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
		}

		inline void Record(ID3D12Device* dev, void* out, const D3D12_RESOURCE_DESC* d)
		{
			if (!out || !d || !DepthLike(d)) return;   // the common case (almost every texture) returns right here
			auto* r = static_cast<ID3D12Resource*>(out);
			std::lock_guard g(g_mu);
g_info[r] = { d->Width, d->Height, d->Format };
			r->AddRef();
			g_held.push_back(r);
			while (g_held.size() > kMaxHeld) { auto* old = g_held.front(); g_held.pop_front(); g_info.erase(old); old->Release(); }   // drop the info entry too
		}

		HRESULT STDMETHODCALLTYPE hkCCR(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
		{ HRESULT hr = oCCR(d, hp, f, desc, s, cv, riid, pp); if (SUCCEEDED(hr) && pp && riid == __uuidof(ID3D12Resource)) Record(d, *pp, desc); return hr; }
		HRESULT STDMETHODCALLTYPE hkCPR(ID3D12Device* d, ID3D12Heap* h, UINT64 o, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
		{ HRESULT hr = oCPR(d, h, o, desc, s, cv, riid, pp); if (SUCCEEDED(hr) && pp && riid == __uuidof(ID3D12Resource)) Record(d, *pp, desc); return hr; }
		HRESULT STDMETHODCALLTYPE hkCCR1(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, void* ses, REFIID riid, void** pp)
		{ HRESULT hr = oCCR1(d, hp, f, desc, s, cv, ses, riid, pp); if (SUCCEEDED(hr) && pp && riid == __uuidof(ID3D12Resource)) Record(d, *pp, desc); return hr; }
		HRESULT STDMETHODCALLTYPE hkCCR2(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS f, const void* desc1, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, void* ses, REFIID riid, void** pp)
		{ HRESULT hr = oCCR2(d, hp, f, desc1, s, cv, ses, riid, pp); if (SUCCEEDED(hr) && pp && riid == __uuidof(ID3D12Resource)) Record(d, *pp, static_cast<const D3D12_RESOURCE_DESC*>(desc1)); return hr; }
		HRESULT STDMETHODCALLTYPE hkCPR1(ID3D12Device* d, ID3D12Heap* h, UINT64 o, const void* desc1, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
		{ HRESULT hr = oCPR1(d, h, o, desc1, s, cv, riid, pp); if (SUCCEEDED(hr) && pp && riid == __uuidof(ID3D12Resource)) Record(d, *pp, static_cast<const D3D12_RESOURCE_DESC*>(desc1)); return hr; }

		// ======================= terrain height grid (lock-free table of 64x64-cell chunks) =======================
		constexpr float kHCell = 8.f;
		constexpr int   kTab = 256;                    // chunks per axis; a chunk is 512 m, so the table spans +/-65 km
		struct HChunk { float h[4096]; HChunk() { std::fill(std::begin(h), std::end(h), NAN); } };
		std::atomic<HChunk*> g_htab[kTab * kTab];      // zero-initialised (static storage)

		inline HChunk* HChunkAt(int ix, int iy, bool create)
		{
			const int cx = (ix >> 6) + kTab / 2, cy = (iy >> 6) + kTab / 2;
			if (static_cast<unsigned>(cx) >= static_cast<unsigned>(kTab) || static_cast<unsigned>(cy) >= static_cast<unsigned>(kTab)) return nullptr;
			auto& slot = g_htab[cy * kTab + cx];
			HChunk* p = slot.load(std::memory_order_acquire);
			if (!p && create) {
				auto* n = new HChunk;
				HChunk* expect = nullptr;
				if (slot.compare_exchange_strong(expect, n, std::memory_order_acq_rel)) p = n; else { delete n; p = expect; }
			}
			return p;
		}
		inline float HGet(int ix, int iy)
		{
			const HChunk* p = HChunkAt(ix, iy, false);
			return p ? p->h[(ix & 63) + ((iy & 63) << 6)] : NAN;
		}
		inline void HSet(int ix, int iy, float v)
		{
			if (HChunk* p = HChunkAt(ix, iy, true)) p->h[(ix & 63) + ((iy & 63) << 6)] = v;   // single writer (worker thread)
		}

		// ======================= async readback (render thread) =======================
		ID3D12Resource*            g_rb = nullptr;
		UINT64                     g_rbSize = 0;
		ID3D12CommandAllocator*    g_al = nullptr;
		ID3D12GraphicsCommandList* g_cl = nullptr;
		ID3D12Fence*               g_fence = nullptr;
		UINT64                     g_fenceVal = 0;
		bool                       g_pending = false;
		DWORD                      g_lastSubmit = 0;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_pfp{};
		UINT                       g_prows = 0;
		UINT64                     g_pw = 0; UINT g_ph = 0;
		ID3D12Resource*            g_pcand = nullptr;           // identity only (never dereferenced)
		ID3D12Resource*            g_pendingRes = nullptr;      // owns a reference to the texture while the GPU copy is in flight
		std::atomic<bool>          g_clearHeights{ false };     // planet changed: the worker wipes the height grid
		SMCamera                   g_pcam{};
		float                      g_pW = 0, g_pH = 0, g_pplayer[3]{};
		SMCamera                   g_lastCam{};
		bool                       g_haveLastCam = false;

		ID3D12Resource*                      g_sel = nullptr;     // guarded by g_selMu
		std::unordered_set<ID3D12Resource*>  g_bad;
		ID3D12Resource*                      g_newestSeen = nullptr;
		std::mutex                           g_selMu;

		struct Job { std::vector<float> d; int w{}, h{}; SMCamera cam; float W{}, H{}, player[3]{}; ID3D12Resource* cand{}; };
		std::mutex           g_jmu;
		Job                  g_job;
		std::atomic<bool>    g_hasJob{ false };
		std::atomic<bool>    g_workerStarted{ false };
		std::atomic<int>     g_jobsDone{ 0 };

		void ClearHeights()   // worker thread only (the single writer): chunks stay allocated, their heights become unknown
		{
			for (auto& slot : g_htab) {
				HChunk* p = slot.load(std::memory_order_acquire);
				if (p) std::fill(std::begin(p->h), std::end(p->h), NAN);
			}
		}

		void ProcessJob(Job& j)
		{
			if (g_clearHeights.exchange(false)) ClearHeights();
			const int w = j.w, h = j.h;
			if (!j.cam.hasProj) return;

			// how much of the buffer holds depth, and the depth at the screen centre (= the map target)
			long long nz = 0, ns = 0;
			for (size_t i = 0, n = j.d.size(); i < n; i += 7) { ++ns; const float v = j.d[i]; if (v > 1e-7f && v < 1.f) ++nz; }
			const double nzfrac = ns ? static_cast<double>(nz) / static_cast<double>(ns) : 0.0;
			bool already;
			{ std::lock_guard g(g_selMu); already = (g_sel == j.cand); }
			float centerD = 0;
			{
				float c[25]; int nc = 0;
				for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) { const float v = j.d[static_cast<size_t>(h / 2 + dy) * w + (w / 2 + dx)]; if (v > 1e-7f && v < 1.f) c[nc++] = v; }
				if (nc >= 8) { std::sort(c, c + nc); centerD = c[nc / 2]; }
			}
			auto reject = [&](const char* why) {
				std::lock_guard g(g_selMu);
				g_bad.insert(j.cand);
				if (g_sel == j.cand) g_sel = nullptr;
				Log("depth height: candidate %dx%d rejected: %s", w, h, why);
			};
			if (nzfrac < 0.03) { if (!already) reject("almost no depth data"); return; }
			if (!already && centerD <= 0) return;   // cannot validate a new candidate while the map centre is over empty space; retry later

			// ---- exact inversion with the game's own view-projection rows
			//   x_c = r0.W, y_c = r1.W, z_c = r2.W, w_c = r3.W (= view-space depth), r2 = lambda*r3 + mu
			//   stored depth d = 1 - z_c/w_c  =>  w_c = -mu / (d - (1 - lambda))
			const float* M = j.cam.proj;
			const float n3 = M[12] * M[12] + M[13] * M[13] + M[14] * M[14];
			const float lam = (M[8] * M[12] + M[9] * M[13] + M[10] * M[14]) / n3;
			const float mu = M[11] - lam * M[15];
			const float A[9] = { M[0], M[1], M[2], M[4], M[5], M[6], M[12], M[13], M[14] };   // inverse of [r0; r1; r3] (xyz parts)
			const float det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
			if (std::fabs(det) < 1e-9f) return;
			const float id = 1.f / det;
			float inv[9];
			inv[0] = (A[4] * A[8] - A[5] * A[7]) * id; inv[1] = (A[2] * A[7] - A[1] * A[8]) * id; inv[2] = (A[1] * A[5] - A[2] * A[4]) * id;
			inv[3] = (A[5] * A[6] - A[3] * A[8]) * id; inv[4] = (A[0] * A[8] - A[2] * A[6]) * id; inv[5] = (A[2] * A[3] - A[0] * A[5]) * id;
			inv[6] = (A[3] * A[7] - A[4] * A[6]) * id; inv[7] = (A[1] * A[6] - A[0] * A[7]) * id; inv[8] = (A[0] * A[4] - A[1] * A[3]) * id;

			if (centerD > 0) {   // the depth predicted at the map target must match what the buffer holds
				const float zT = M[12] * j.cam.tx + M[13] * j.cam.ty + M[14] * j.cam.tz + M[15];
				const float ratio = centerD / ((1.f - lam) - mu / zT);
				if (!(ratio > 0.5f && ratio < 2.0f)) { if (!already) reject("depth does not match the camera model"); return; }
			} else if (!already) return;
			{
				std::lock_guard g(g_selMu);
				if (g_sel != j.cand) { g_sel = j.cand; Log("depth height: using the %dx%d depth buffer (ground %.0f%% of it)", w, h, nzfrac * 100.0); }
			}

			// splat the visible terrain into a temporary window of 8 m cells around the target (every 2nd pixel: pixels are smaller than cells)
			constexpr int N = 1024;
			const int ox = static_cast<int>(std::floor(j.cam.tx / kHCell)) - N / 2, oy = static_cast<int>(std::floor(j.cam.ty / kHCell)) - N / 2;
			static std::vector<float> sum; static std::vector<unsigned short> cnt;
			if (sum.empty()) { sum.assign(static_cast<size_t>(N) * N, 0.f); cnt.assign(static_cast<size_t>(N) * N, 0); }
			static std::vector<int> touched;
			touched.clear();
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
					const int cx = static_cast<int>(std::floor(wx / kHCell)) - ox, cy = static_cast<int>(std::floor(wy / kHCell)) - oy;
					if (static_cast<unsigned>(cx) >= static_cast<unsigned>(N) || static_cast<unsigned>(cy) >= static_cast<unsigned>(N)) continue;
					const int idx = cy * N + cx;
					if (cnt[idx]++ == 0) touched.push_back(idx);
					sum[idx] += wz;
				}
			}
			for (int idx : touched) {
				HSet((idx % N) + ox, (idx / N) + oy, sum[idx] / cnt[idx]);
				sum[idx] = 0.f; cnt[idx] = 0;
			}

			const int n = ++g_jobsDone;
			if (n == 1 || n % 300 == 0) {
				const float chk = HGet(static_cast<int>(std::floor(j.player[0] / kHCell)), static_cast<int>(std::floor(j.player[1] / kHCell)));
				Log("depth height #%d: %zu cells updated; at the player (%.0f,%.0f) depth says z=%.2f, player z=%.2f", n, touched.size(), j.player[0], j.player[1], chk, j.player[2]);
			}
		}

		void SafeProcess(Job* j)
		{
			__try { ProcessJob(*j); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("depth height: worker fault"); }
		}

		void WorkerMain()
		{
			for (;;) {
				if (!g_hasJob.load()) { Sleep(4); continue; }
				Job job;
				{ std::lock_guard g(g_jmu); job = std::move(g_job); g_hasJob = false; }
				SafeProcess(&job);
			}
		}

		bool EnsureObjects(ID3D12Device* dev, UINT64 need)
		{
			if (!g_al && FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_al)))) return false;
			if (!g_cl) { if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_al, nullptr, IID_PPV_ARGS(&g_cl)))) return false; g_cl->Close(); }
			if (!g_fence && FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) return false;
			if (!g_rb || g_rbSize < need) {
				if (g_rb) { g_rb->Release(); g_rb = nullptr; }
				D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
				D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = need; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_rb)))) return false;
				g_rbSize = need;
			}
			return true;
		}
	}

	bool TerrainHeightKnown(float x, float y, float* z)
	{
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

	float TerrainHeightAt(float x, float y, float fallback)
	{
		float z;
		return TerrainHeightKnown(x, y, &z) ? z : fallback;
	}

	void DepthTick(ID3D12Device* dev, ID3D12CommandQueue* q, const SMCamera& cam, float W, float H)
	{
		if (!dev || !q || !cam.hasProj) return;
		if (!g_workerStarted.exchange(true)) std::thread(WorkerMain).detach();
		{   // heights belong to one planet: wipe them when the planet changes
			static int s_planet = 0;
			const int pl = GetPlanetId();
			if (pl && pl != s_planet) { if (s_planet) g_clearHeights = true; s_planet = pl; }
		}

		// 1. finished readback? hand it to the worker
		if (g_pending && g_fence && g_fence->GetCompletedValue() >= g_fenceVal) {
			g_pending = false;
			void* mapped = nullptr;
			D3D12_RANGE rr{ 0, static_cast<SIZE_T>(g_prows) * g_pfp.Footprint.RowPitch + static_cast<SIZE_T>(g_pfp.Offset) };
			if (SUCCEEDED(g_rb->Map(0, &rr, &mapped)) && !g_hasJob.load()) {
				Job j;
				j.w = static_cast<int>(g_pw); j.h = static_cast<int>(g_ph);
				j.d.resize(static_cast<size_t>(j.w) * j.h);
				const auto* base = static_cast<const char*>(mapped) + g_pfp.Offset;
				for (int y = 0; y < j.h; ++y) std::memcpy(&j.d[static_cast<size_t>(y) * j.w], base + static_cast<size_t>(y) * g_pfp.Footprint.RowPitch, static_cast<size_t>(j.w) * 4);
				D3D12_RANGE none{ 0, 0 };
				g_rb->Unmap(0, &none);
				j.cam = g_pcam; j.W = g_pW; j.H = g_pH; j.cand = g_pcand;
				for (int i = 0; i < 3; ++i) j.player[i] = g_pplayer[i];
				{ std::lock_guard g(g_jmu); g_job = std::move(j); g_hasJob = true; }
			} else if (mapped) { D3D12_RANGE none{ 0, 0 }; g_rb->Unmap(0, &none); }
			if (g_pendingRes) { g_pendingRes->Release(); g_pendingRes = nullptr; }   // the copy has finished: give the texture back
		}

		// 2. submit the next copy - only when the view changed (or once a second, to catch late-loading terrain)
		const DWORD now = GetTickCount();
		if (g_pending) return;
		const bool moved = !g_haveLastCam || std::fabs(cam.tx - g_lastCam.tx) > 0.05f || std::fabs(cam.ty - g_lastCam.ty) > 0.05f || std::fabs(cam.dist - g_lastCam.dist) > 0.05f
			|| std::fabs(cam.px - g_lastCam.px) > 0.05f || std::fabs(cam.py - g_lastCam.py) > 0.05f || std::fabs(cam.pz - g_lastCam.pz) > 0.05f;
		if (!((moved && now - g_lastSubmit >= 66) || now - g_lastSubmit >= 1000)) return;

		std::vector<std::pair<ID3D12Resource*, DInfo>> cands;
		{
			std::lock_guard g(g_mu);
			for (auto it = g_held.rbegin(); it != g_held.rend(); ++it) {
				auto f = g_info.find(*it);
				if (f != g_info.end()) cands.push_back({ *it, f->second });
			}
		}
		if (cands.empty()) return;
		ID3D12Resource* pick = nullptr;
		{
			std::lock_guard g(g_selMu);
			if (cands.front().first != g_newestSeen) { g_newestSeen = cands.front().first; g_bad.clear(); }   // a new texture appeared: re-evaluate
			if (g_sel) for (auto& c : cands) if (c.first == g_sel) pick = c.first;
			if (!pick) for (auto& c : cands) if (!g_bad.count(c.first)) { pick = c.first; break; }
		}
		if (!pick) return;
		{   // take our own reference while the texture is still tracked, so the game thread cannot free it under us
			std::lock_guard g(g_mu);
			if (std::find(g_held.begin(), g_held.end(), pick) == g_held.end()) return;
			pick->AddRef();
		}
		const D3D12_RESOURCE_DESC d = pick->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT rows = 0; UINT64 rowSize = 0, total = 0;
		dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowSize, &total);
		fp.Footprint.Format = DXGI_FORMAT_R32_FLOAT;   // depth plane of a depth+stencil texture
		if (!EnsureObjects(dev, total)) { pick->Release(); return; }
		g_al->Reset();
		g_cl->Reset(g_al, nullptr);
		D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = pick; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = g_rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
		g_cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		g_cl->Close();
		ID3D12CommandList* lists[] = { g_cl };
		q->ExecuteCommandLists(1, lists);
		q->Signal(g_fence, ++g_fenceVal);
		g_pending = true;
		g_pendingRes = pick;   // reference released when the readback completes
		g_lastSubmit = now;
		g_lastCam = cam; g_haveLastCam = true;
		g_pfp = fp; g_prows = rows; g_pw = d.Width; g_ph = d.Height; g_pcand = pick; g_pcam = cam; g_pW = W; g_pH = H;
		float pp[3]{}; GetPlayerPos(pp); for (int i = 0; i < 3; ++i) g_pplayer[i] = pp[i];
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
			if (s == MH_OK) MH_EnableHook(vt[slot]); else Log("depth tracking hook %s failed: %s", nm, MH_StatusToString(s));
		};
		hook(dvt, slot_Device_CreateCommittedResource(), reinterpret_cast<void*>(&hkCCR), reinterpret_cast<void**>(&oCCR), "CreateCommittedResource");
		hook(dvt, slot_Device_CreatePlacedResource(), reinterpret_cast<void*>(&hkCPR), reinterpret_cast<void**>(&oCPR), "CreatePlacedResource");
		hook(dvt4, slot_Device4_CreateCommittedResource1(), reinterpret_cast<void*>(&hkCCR1), reinterpret_cast<void**>(&oCCR1), "CreateCommittedResource1");
		hook(dvt8, slot_Device8_CreateCommittedResource2(), reinterpret_cast<void*>(&hkCCR2), reinterpret_cast<void**>(&oCCR2), "CreateCommittedResource2");
		hook(dvt8, slot_Device8_CreatePlacedResource1(), reinterpret_cast<void*>(&hkCPR1), reinterpret_cast<void**>(&oCPR1), "CreatePlacedResource1");
		dev->Release();
		return true;
	}
}
