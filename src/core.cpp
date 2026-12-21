// Start / tick / stop of the whole plugin. The release build calls CoreStart once; the hot-reload core also calls CoreStop.
#include "core_api.h"
#include "inflight.h"
#include "log.h"
#include "overlay.h"
#include "resources.h"
#include "surfacemap.h"
#include "depthcap.h"
#include "menuui.h"
#include "osfmenu.h"
#include "MinHook.h"

#include <windows.h>

namespace rs
{
	namespace
	{
		bool g_started = false;

		// true once no thread is inside a detour (checked twice, a little apart, to cover a thread that is just entering)
		bool WaitQuiet(DWORD timeoutMs)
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

		// Takes every hook out. MinHook suspends the other threads while it patches, so none is left half-way through a patched entry.
		// MH_Uninitialize also frees the trampolines, so it only runs once no thread is inside a detour.
		bool UnwindHooks()
		{
			g_stopping = true;
			MenuUiStop();   // same order as CoreStop: the menu code stops reporting a live button before its hooks go
			MH_DisableHook(MH_ALL_HOOKS);
			if (!WaitQuiet(3000)) return false;
			MH_Uninitialize();
			return true;
		}
	}

	bool CoreStop(HandOff* out);

	bool CoreStart(const void* sfse, bool registerTask, const HandOff* in)
	{
		g_stopping = false;
		g_started = true;
		InitWithSFSE(sfse, registerTask);
		if (in) DepthAdopt(in);   // before any hook can run, so a tracked texture is never missed or double counted
		const bool overlay = InstallOverlay();
		InstallSurfaceMapHook();   // optional features: each switches itself off and logs when the game version does not support it
		InstallDepthTracking();
		InstallMenuUi();
		if (overlay) return true;

		RS_LOG_ERROR("core: the overlay hooks could not be installed, unwinding");
		if (!registerTask) {
			HandOff h;
			if (CoreStop(&h)) ReleaseHandOff(h);   // the references adopted above are released with the core; a retained core keeps them
		} else if (!UnwindHooks()) {
			RS_LOG_ERROR("core: a thread is still inside the plugin after 3 s, hooks stay disabled");
		}
		return false;
	}

	void CoreTick() { ResourcesTick(); }

	bool CoreStop(HandOff* out)
	{
		if (!g_started) { if (out) *out = HandOff{}; return true; }
		g_stopping = true;
		MenuUiStop();
		MH_DisableHook(MH_ALL_HOOKS);
		if (!WaitQuiet(3000)) {
			RS_LOG_WARN("hot reload: a thread is still inside the plugin after 3 s, keeping this copy loaded");
			return false;
		}
		if (!OsfMenuStop()) {
			RS_LOG_WARN("hot reload: OSF Settings did not release the menu page, keeping this copy loaded");
			return false;
		}
		HandOff h;
		ResourcesStop();        // the next core rebuilds the map from the game
		const bool drained = OverlayStop(); // confirms the direct queue before any depth resources are released
		DepthStop(drained ? &h : nullptr);
		if (!drained) {
			RS_LOG_WARN("hot reload: GPU completion unconfirmed, retaining this module and its resources");
			return false;
		}
		MH_Uninitialize();
		g_started = false;
		RS_LOG_INFO("hot reload: core stopped cleanly");
		if (out) *out = h; else ReleaseHandOff(h);
		LogClose();   // reopened by the next Log call (a new core, or none if the module is about to be unloaded)
		return true;
	}
}
