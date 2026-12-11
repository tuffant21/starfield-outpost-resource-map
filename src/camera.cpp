// Viewport camera heading for the mini map.
//
// The game tells us which view is active: PlayerCharacter has a method (reached through its second vtable, 0x60 into the object) that
// pushes the "IsFirstPerson" animation variable whenever the view changes. We hook it and keep the flag. When the flag changes, the matching
// NiCamera is picked once and then simply followed:
//   first person : a camera at the player's head (< ~0.7 m)
//   third person : a camera 1.2 m or more away that looks toward the player
// The NiCamera instances themselves are found by a one-off heap scan for the class vtable (RTTI name); it is only repeated when the
// cached camera stops being valid (for example after loading a save).
#include "camera.h"
#include "addr.h"
#include "offsets.h"
#include "log.h"
#include "inflight.h"
#include "resources.h"
#include "MinHook.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rs
{
	namespace
	{
		struct Xf { float r0[3], r1[3], r2[3], t[3]; };

		// ---- view mode flag (set by the hook)
		std::atomic<int> g_mode{ -1 };           // -1 unknown, 0 third person, 1 first person
		bool             g_modeFromGame = false; // true once the hook has reported (otherwise the mode is a geometric guess)

		using SetFn = std::uint64_t(__fastcall*)(void* self, void* graph, std::int32_t flag);
		SetFn g_origSet = nullptr;

		std::uint64_t __fastcall HookSet(void* self, void* graph, std::int32_t flag)
		{
			InFlight inflight;
			if (g_stopping) return g_origSet(self, graph, flag);
			const int m = flag != 0 ? 1 : 0;
			if (m != g_mode.load(std::memory_order_relaxed)) { g_mode.store(m, std::memory_order_relaxed); g_modeFromGame = true; }
			return g_origSet(self, graph, flag);
		}

		// ---- camera objects
		std::mutex                      g_mu;
		std::vector<std::uintptr_t>     g_all;       // every NiCamera instance found by the last scan
		std::vector<Xf>                 g_prev;      // previous pick-attempt snapshot, parallel to g_all
		std::vector<unsigned char>      g_prevOk;
		std::atomic<bool>               g_busy{ false };
		std::atomic<DWORD>              g_lastScan{ 0 };
		std::thread*                    g_scanThread = nullptr;   // heap pointer (see overlay.cpp g_inputThread); joined in CameraStop
		std::uintptr_t                  g_vt = 0;
		std::uintptr_t                  g_chosen = 0;
		int                             g_chosenMode = -2;
		int                             g_attempts = 0;

		bool ReadXf(std::uintptr_t cam, Xf& x)
		{
			__try {
				float b[16];
				std::memcpy(b, reinterpret_cast<const void*>(cam + off::kNiWorldTransform), sizeof(b));   // world transform: 3 rotation rows then translation, 16 bytes each
				std::memcpy(x.r0, b + 0, 12); std::memcpy(x.r1, b + 4, 12); std::memcpy(x.r2, b + 8, 12); std::memcpy(x.t, b + 12, 12);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}
		bool VtOk(std::uintptr_t cam)
		{
			__try { return g_vt && *reinterpret_cast<const std::uintptr_t*>(cam) == g_vt; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}
		inline float Len(const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
		bool Sane(const Xf& x)
		{
			for (const float* v : { x.r0, x.r1, x.r2, x.t }) for (int i = 0; i < 3; ++i) if (!std::isfinite(v[i])) return false;
			return std::fabs(Len(x.r0) - 1.f) <= 0.03f && std::fabs(Len(x.r1) - 1.f) <= 0.03f && std::fabs(Len(x.r2) - 1.f) <= 0.03f;
		}
		bool Moved(const Xf& a, const Xf& b)
		{
			for (int i = 0; i < 3; ++i)
				if (std::fabs(a.r0[i] - b.r0[i]) > 1e-4f || std::fabs(a.r1[i] - b.r1[i]) > 1e-4f || std::fabs(a.t[i] - b.t[i]) > 1e-3f) return true;
			return false;
		}

		int ScanRegion(const std::uint8_t* base, std::size_t size, std::uintptr_t vt, std::uintptr_t* out, int& n, int cap)
		{
			__try {
				for (std::size_t i = 0; i + 8 <= size; i += 8)
					if (*reinterpret_cast<const std::uintptr_t*>(base + i) == vt) { if (n < cap) out[n] = reinterpret_cast<std::uintptr_t>(base + i); ++n; }
				return 1;
			} __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		void Scan()
		{
			if (!g_vt) { g_vt = addr::FindVtableByRtti(".?AVNiCamera@@"); if (!g_vt) { Log("camera: NiCamera class not found"); g_busy = false; return; } }
			std::vector<std::uintptr_t> cands(8192);
			int n = 0;
			std::uintptr_t a = 0x10000;
			MEMORY_BASIC_INFORMATION mbi{};
			while (a < 0x00007FFFFFFE0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
				const auto rb = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
				if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE && mbi.RegionSize >= 4096)
					ScanRegion(reinterpret_cast<const std::uint8_t*>(rb), mbi.RegionSize, g_vt, cands.data(), n, static_cast<int>(cands.size()));
				a = rb + mbi.RegionSize;
			}
			cands.resize(static_cast<size_t>(std::min(n, 8192)));
			const size_t count = cands.size();
			{
				std::lock_guard g(g_mu);
				g_all = std::move(cands);
				g_prev.assign(g_all.size(), Xf{});
				g_prevOk.assign(g_all.size(), 0);
				g_chosen = 0; g_chosenMode = -2; g_attempts = 0;
			}
			Log("camera: %zu NiCamera objects found", count);
			g_busy = false;
		}

		void RequestScan()
		{
			const DWORD now = GetTickCount();
			if (now - g_lastScan.load() < 3000 || g_busy.exchange(true)) return;
			g_lastScan = now;
			if (g_scanThread) { if (g_scanThread->joinable()) g_scanThread->join(); delete g_scanThread; }   // the previous scan has finished (g_busy was false)
			g_scanThread = new std::thread(Scan);
		}

		// One pick attempt for the given mode (mode -1: unknown, accept either). Needs g_mu held.
		bool TryPick(const float* pp, int mode, bool requireMotion, int* modeOut)
		{
			const float hx = pp[0], hy = pp[1], hz = pp[2] + 1.5f;   // roughly the player's head
			size_t bestTp = SIZE_MAX, bestFp = SIZE_MAX; float sTp = -1e30f, sFp = -1e30f;
			for (size_t i = 0; i < g_all.size(); ++i) {
				Xf x;
				if (!ReadXf(g_all[i], x) || !Sane(x)) { g_prevOk[i] = 0; continue; }
				const bool moved = g_prevOk[i] && Moved(x, g_prev[i]);
				g_prev[i] = x; g_prevOk[i] = 1;
				if (requireMotion && !moved) continue;
				const float dx = hx - x.t[0], dy = hy - x.t[1], dz = hz - x.t[2];
				const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (dist > 25.f) continue;
				const float inv = dist > 1e-3f ? 1.f / dist : 0.f;
				const float dot = (dx * x.r0[0] + dy * x.r0[1] + dz * x.r0[2]) * inv;   // does the camera look toward the player's head?
				if (dist >= 1.2f && dot >= 0.8f) { const float s = dot - 0.01f * dist; if (s > sTp) { sTp = s; bestTp = i; } }
				else if (dist < 0.7f) { if (-dist > sFp) { sFp = -dist; bestFp = i; } }
			}
			size_t use = SIZE_MAX; int m = mode;
			if (mode == 0) use = bestTp;
			else if (mode == 1) use = bestFp;
			else if (bestTp != SIZE_MAX) { use = bestTp; m = 0; }
			else if (bestFp != SIZE_MAX) { use = bestFp; m = 1; }
			if (use == SIZE_MAX) return false;
			g_chosen = g_all[use]; g_chosenMode = m; *modeOut = m;
			return true;
		}
	}

	bool InstallViewModeHook()
	{
		const std::uintptr_t* vt = reinterpret_cast<const std::uintptr_t*>(addr::FindVtableByRtti(".?AVPlayerCharacter@@", 96));
		const std::uintptr_t byId = addr::Resolve(addr::PlayerViewMode);
		std::uintptr_t target = 0;
		const char* how = "";
		if (vt) {
			bool member = false;
			for (int i = 0; i < 32 && !member; ++i) { std::uintptr_t f = 0; __try { f = vt[i]; } __except (EXCEPTION_EXECUTE_HANDLER) {} if (byId && f == byId) member = true; }
			if (member) { target = byId; how = "address library id, confirmed in the player's method table"; }
			else { __try { target = vt[10]; } __except (EXCEPTION_EXECUTE_HANDLER) {} how = byId ? "method table slot 10 (id did not match the class)" : "method table slot 10 (no library entry)"; }
		} else if (byId) { target = byId; how = "address library id only (class table not found)"; }
		if (!target) { Log("view mode: hook target not found - the mini map will use a geometric guess"); return false; }
		const MH_STATUS a = MH_CreateHook(reinterpret_cast<void*>(target), reinterpret_cast<void*>(&HookSet), reinterpret_cast<void**>(&g_origSet));
		const MH_STATUS b = a == MH_OK ? MH_EnableHook(reinterpret_cast<void*>(target)) : a;
		Log("self-test: first/third person hook %s (%s)", b == MH_OK ? "installed" : MH_StatusToString(b), how);
		return b == MH_OK;
	}

	int GetViewMode() { return g_mode.load(std::memory_order_relaxed); }

	void SetViewMode(int mode)
	{
		if (mode < 0) return;
		g_mode.store(mode, std::memory_order_relaxed);
		g_modeFromGame = true;
	}

	void CameraStop()
	{
		if (g_scanThread) { if (g_scanThread->joinable()) g_scanThread->join(); delete g_scanThread; g_scanThread = nullptr; }
	}

	bool GetCameraYaw(float* yawRad)
	{
		float pp[3]{};
		if (!GetPlayerPos(pp)) return false;
		std::lock_guard g(g_mu);
		if (g_all.empty()) { RequestScan(); return false; }
		int mode = g_mode.load(std::memory_order_relaxed);

		// the chosen camera must still be a live NiCamera near the player and picked for the current view
		Xf x;
		bool have = false;
		if (g_chosen && g_chosenMode == (mode < 0 ? g_chosenMode : mode) && VtOk(g_chosen) && ReadXf(g_chosen, x) && Sane(x)
			&& std::hypot(x.t[0] - pp[0], x.t[1] - pp[1]) <= 30.f) have = true;
		// The setter hook only fires on some transitions (load, not every toggle or vehicle change), so also watch the chosen camera's
		// distance from the head: close = first person, far = third person. A change re-picks the camera for the new view.
		if (have) {
			const float dx = pp[0] - x.t[0], dy = pp[1] - x.t[1], dz = pp[2] + 1.5f - x.t[2];
			const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
			const int geo = dist < 0.7f ? 1 : (dist >= 1.2f ? 0 : -1);
			if (geo >= 0 && geo != g_chosenMode) {
				g_mode.store(geo, std::memory_order_relaxed); g_modeFromGame = true;
				have = false; mode = geo;
			}
		}
		if (!have) {
			g_chosen = 0;
			int m = mode;
			// a few frames of motion-based picking, then relax to geometry only; if nothing fits for a while the object list is stale
			const bool ok = TryPick(pp, mode, g_attempts < 30, &m);
			++g_attempts;
			if (!ok) { if (g_attempts > 240) { g_attempts = 0; RequestScan(); } return false; }
			if (mode < 0 && !g_modeFromGame) g_mode.store(m, std::memory_order_relaxed);   // guess until the game reports
			g_attempts = 0;
			if (!ReadXf(g_chosen, x) || !Sane(x)) return false;
		}
		const float h = std::hypot(x.r0[0], x.r0[1]);
		if (h < 0.05f) return false;   // looking straight up or down: heading undefined
		*yawRad = std::atan2(x.r0[0], x.r0[1]);
		return true;
	}
}
