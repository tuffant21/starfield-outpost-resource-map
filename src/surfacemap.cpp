// Access to the game's Surface Map (StarMap::SurfaceMapState): its camera, projection matrix and terrain bounds.
// Functions and globals are resolved through the Address Library / RTTI (addr.h); only structure offsets are fixed (see .ai/NOTES.md).
#include "surfacemap.h"
#include "resources.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"
#include "saferead.h"
#include "menuui.h"
#include "inflight.h"
#include "MinHook.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rs
{
	namespace
	{
		constexpr int kUpdateSlot = 4;                            // StarMap::SurfaceMapState per-frame update is virtual slot 4 (fallback only)
		std::uintptr_t g_boundsObj = 0, g_boundsK = 0, g_boundsMargin = 0;   // resolved at start-up (0 = unavailable)
		using UpdateFn = void(__fastcall*)(void*, void*, float);
		UpdateFn            g_origUpdate = nullptr;
		std::atomic<void*>  g_state{ nullptr };
		std::atomic<DWORD>  g_stateTick{ 0 };

		void __fastcall HookUpdate(void* self, void* a2, float dt)
		{
			InFlight inflight;
			if (g_stopping) { g_origUpdate(self, a2, dt); return; }
			g_state.store(self, std::memory_order_relaxed);
			g_stateTick.store(GetTickCount(), std::memory_order_relaxed);
			MenuUiMapFrame();
			g_origUpdate(self, a2, dt);
			if (CoordinateSamplingNeeded()) LogSurfaceMapMarkers(self);
		}

		// The Surface Map state object while its update ran within the last ~150 ms, else null (map closed).
		void* LiveState()
		{
			void* self = g_state.load(std::memory_order_relaxed);
			return self && GetTickCount() - g_stateTick.load(std::memory_order_relaxed) <= 150 ? self : nullptr;
		}
	}

	bool InstallSurfaceMapHook()
	{
		g_boundsObj = addr::Resolve(addr::BoundsObject);
		g_boundsK = addr::Resolve(addr::BoundsK);
		g_boundsMargin = addr::Resolve(addr::BoundsMargin);
		if (!g_boundsObj || !g_boundsK || !g_boundsMargin) RS_LOG_WARN("surface map: terrain bounds unavailable for this game version (overlay will not be clipped)");

		// The class is found by its RTTI name; the Address Library gives the exact update function. A hook is only installed when the
		// two agree (the library's function is one of the class's virtual methods), or - failing that - on the expected virtual slot.
		const std::uintptr_t* vt = reinterpret_cast<const std::uintptr_t*>(addr::FindVtableByRtti(".?AVSurfaceMapState@StarMap@@"));
		const std::uintptr_t byId = addr::Resolve(addr::SurfaceMapUpdate);
		std::uintptr_t target = 0;
		const char* how = "";
		if (vt) {
			int slot = -1;
			for (int i = 0; i < 32; ++i) { std::uintptr_t f = 0; if (rs::SafeRead(reinterpret_cast<std::uintptr_t>(vt + i), f) && byId && f == byId) { slot = i; break; } }
			if (slot >= 0) { target = byId; how = "address library id, confirmed as a virtual method of the class"; }
			else { rs::SafeRead(reinterpret_cast<std::uintptr_t>(vt + kUpdateSlot), target); how = byId ? "virtual slot (id did not match the class - game layout changed?)" : "virtual slot (no library entry)"; }
		} else if (byId) {
			target = byId; how = "address library id only (class not found by name)";
		}
		if (!target) { RS_LOG_ERROR("surface map: update function not found - the Surface Map overlay is disabled"); return false; }
		const MH_STATUS a = MH_CreateHook(reinterpret_cast<void*>(target), reinterpret_cast<void*>(&HookUpdate), reinterpret_cast<void**>(&g_origUpdate));
		const MH_STATUS b = (a == MH_OK) ? MH_EnableHook(reinterpret_cast<void*>(target)) : a;
		if (b == MH_OK) RS_LOG_INFO("surface map: SurfaceMapState::Update hook installed (%s)", how); else RS_LOG_ERROR("surface map: SurfaceMapState::Update hook failed: %s (%s)", MH_StatusToString(b), how);
		return b == MH_OK;
	}

	bool GetSurfaceMapBounds(float* b4)
	{
		// from the controller's yaw/clamp routine: bounds = (centreCell -/+ K) * 100 -/+ margin
		if (!g_boundsObj || !g_boundsK || !g_boundsMargin) return false;
		std::uintptr_t g2 = 0;
		if (!rs::SafeRead(g_boundsObj, g2) || g2 < 0x10000) return false;
		int cx = 0, cy = 0, K = 0;
		float margin = 0;
		if (!rs::SafeRead(g2 + off::kSmBoundsCellX, cx) || !rs::SafeRead(g2 + off::kSmBoundsCellY, cy)) return false;
		if (cx == 0x7FFFFFFF || cy == 0x7FFFFFFF) { if (!rs::SafeRead(g2 + off::kSmBoundsCellXAlt, cx) || !rs::SafeRead(g2 + off::kSmBoundsCellYAlt, cy)) return false; }
		if (!rs::SafeRead(g_boundsK, K) || !rs::SafeRead(g_boundsMargin, margin)) return false;
		if (K <= 0 || K > 2000 || !std::isfinite(margin)) return false;
		b4[0] = static_cast<float>((cx - K) * 100) + margin;
		b4[1] = static_cast<float>((cy - K) * 100) + margin;
		b4[2] = static_cast<float>((cx + K) * 100) - margin;
		b4[3] = static_cast<float>((cy + K) * 100) - margin;
		return true;
	}

	bool SurfaceMapOpen()
	{
		return LiveState() != nullptr;
	}

	bool GetSurfaceMapCamera(SMCamera& out)
	{
		void* self = LiveState();
		if (!self) return false;
		std::uintptr_t p = 0;
		if (!rs::SafeRead(reinterpret_cast<std::uintptr_t>(self) + off::kSmParams, p) || p < 0x10000) return false;
		float v[3]{}, c[3]{}, d = 0;
		if (!rs::SafeRead(p + off::kSmTarget, v) || !rs::SafeRead(p + off::kSmCameraPos, c) || !rs::SafeRead(p + off::kSmDistance, d)) return false;
		for (float x : { v[0], v[1], v[2], c[0], c[1], c[2], d }) if (!std::isfinite(x)) return false;
		if (d < 1.f || d > 20000.f) return false;
		out.tx = v[0]; out.ty = v[1]; out.tz = v[2];
		out.px = c[0]; out.py = c[1]; out.pz = c[2];
		out.dist = d;
		out.hasProj = false;
		std::uintptr_t camObj = 0;
		float m[16]{};
		if (rs::SafeRead(p + off::kSmNiCamera, camObj) && camObj > 0x10000 && rs::SafeRead(camObj + off::kNiCameraProj, m)) {
			bool fin = true;
			for (float x : m) if (!std::isfinite(x)) fin = false;
			const float n3 = std::sqrt(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);   // row 3 = view-space depth: unit forward vector
				const float n0 = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);   // row 0 = the camera's right vector times the focal scale: its length does not depend on how the map is rotated
			if (fin && n3 > 0.98f && n3 < 1.02f && n0 > 0.1f) { std::memcpy(out.proj, m, sizeof(m)); out.hasProj = true; }
		}
		return out.hasProj;
	}
}
