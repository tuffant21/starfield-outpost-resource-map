// Start / tick / stop of the whole plugin. The release build calls CoreStart once; the hot-reload core also calls CoreStop.
#include "core_api.h"
#include "inflight.h"
#include "log.h"
#include "overlay.h"
#include "resources.h"
#include "surfacemap.h"
#include "depthcap.h"
#include "camera.h"
#include "MinHook.h"

#include <windows.h>

namespace rs
{
	bool CoreStart(const void* sfse, bool registerTask, const HandOff* in)
	{
		g_stopping = false;
		InitWithSFSE(sfse, registerTask);
		InstallOverlay();
		InstallSurfaceMapHook();
		InstallDepthTracking();
		InstallViewModeHook();
		if (in) {
			DepthAdopt(in);
			if (in->viewMode >= 0) SetViewMode(in->viewMode);
		}
		return true;
	}

	void CoreTick() { ResourcesTick(); }

	// true once no thread is inside a detour (checked twice, a little apart, to cover a thread that is just entering)
	static bool WaitQuiet(DWORD timeoutMs)
	{
		const DWORD t0 = GetTickCount();
		int quietChecks = 0;
		while (GetTickCount() - t0 < timeoutMs) {
			if (g_inFlight.load(std::memory_order_acquire) == 0) { if (++quietChecks >= 3) return true; }
			else quietChecks = 0;
			Sleep(15);
		}
		return false;
	}

	bool CoreStop(HandOff* out)
	{
		g_stopping = true;
		MH_DisableHook(MH_ALL_HOOKS);   // MinHook suspends the other threads while it patches, so none is left half-way through a patched entry
		if (!WaitQuiet(3000)) {
			Log("hot reload: a thread is still inside the plugin after 3 s, keeping this copy loaded");
			return false;
		}
		HandOff h;
		h.viewMode = GetViewMode();
		ResourcesStop();        // the next core rebuilds the map from the game
		CameraStop();
		DepthStop(&h);          // joins the worker, waits for the GPU, hands the depth textures over
		OverlayStop();          // joins the input thread, tears down ImGui and the D3D objects
		MH_Uninitialize();
		if (out) *out = h;
		Log("hot reload: core stopped cleanly");
		return true;
	}
}
