#include "gamepad.h"
#include "log.h"

#include <windows.h>
#include <xinput.h>
#include <algorithm>
#include <atomic>

namespace rs
{
	namespace
	{
		using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
		HMODULE    g_lib = nullptr;
		GetStateFn g_getState = nullptr;
		bool       g_loadTried = false;
		int        g_slot = -1;                // the connected pad; -1 = none (probed again every 1.5 s, so a pad plugged in later is found)
		DWORD      g_lastProbe = 0;
		bool       g_surfWait = false;         // the Surface Map button was already held at the first snapshot: ignored until released
		bool       g_haveSnapshot = false;     // the first snapshot after a connect / focus change only records the state, so a held button never fires

		std::atomic<int>   g_count[kPadActionCount];
		std::atomic<int>   g_taps{ 0 }, g_done{ 0 };
		std::atomic<int>   g_phase{ static_cast<int>(PadSurfacePhase::Idle) };
		std::atomic<float> g_progress{ 0.f };
		std::atomic<bool>  g_surfActive{ false };

		constexpr DWORD kTapMs = 250;        // a controller press shorter than this is a tap
		constexpr DWORD kFillStartMs = 100;  // the fill shows from here (a tap then shows a short flash, which is feedback too)

		bool   g_prev[kPadActionCount] = {};
		bool   g_ltDown = false, g_rtDown = false;
		std::atomic<bool> g_surfPadDown{ false };   // the pad's Surface Map button is down (written by PadPoll)
		bool   g_surfPadPress = false;   // this press began on the controller
		std::atomic<bool> g_cyclePadDown{ false };   // the pad's surface cycle button is down (written by PadPoll)
		bool   g_cycleWait = false;      // ... and was held at the first snapshot
		bool   g_cyclePadRaw = false, g_cycleKeyRaw = false;
		bool   g_rebaseline = false;     // the bindings changed: the next poll of the Surface Map actions only records
		bool   g_surfRaw = false;     // the Surface Map button is physically down
		bool   g_surfArmed = false;   // ... and went down while the Surface Map was active: only such a press counts
		bool   g_surfDone = false;    // the hold of this press has completed
		DWORD  g_surfStart = 0;

		void Load()
		{
			g_loadTried = true;
			for (const wchar_t* n : { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" }) {
				g_lib = LoadLibraryW(n);
				if (g_lib) { g_getState = reinterpret_cast<GetStateFn>(GetProcAddress(g_lib, "XInputGetState")); if (g_getState) { RS_LOG_INFO("pad: using %ls", n); return; } FreeLibrary(g_lib); g_lib = nullptr; }
			}
			RS_LOG_WARN("pad: no XInput library found - controller bindings are off");
		}

		bool BindDown(const PadBind& b, WORD buttons)
		{
			if (!b.Bound()) return false;
			if ((buttons & b.buttons) != b.buttons) return false;
			if (b.lt && !g_ltDown) return false;
			if (b.rt && !g_rtDown) return false;
			return true;
		}

		void SurfaceReset() { g_phase.store(static_cast<int>(PadSurfacePhase::Idle)); g_progress.store(0.f); }

		void ResetState()
		{
			for (bool& p : g_prev) p = false;
			g_ltDown = g_rtDown = false; g_haveSnapshot = false; g_surfWait = false; g_surfPadDown.store(false); g_cycleWait = false; g_cyclePadDown.store(false);
			SurfaceReset();
		}
	}

	void PadPoll(const PadKeys& k, bool focused)
	{
		if (!k.enabled) { g_surfPadDown.store(false); g_cyclePadDown.store(false); return; }
		if (!g_loadTried) Load();
		if (!g_getState) return;
		if (!focused) {   // nothing fires without the focus: do not ask XInput at 250 Hz (the state is cleared once, a pad that was unplugged meanwhile is noticed on the next focused poll)
			if (g_haveSnapshot || g_surfPadDown.load(std::memory_order_relaxed)) ResetState();
			return;
		}
		const DWORD now = GetTickCount();
		if (g_slot < 0) {
			if (now - g_lastProbe < 1500) return;
			g_lastProbe = now;
			XINPUT_STATE probe{};
			for (int s = 0; s < 4; ++s) if (g_getState(s, &probe) == ERROR_SUCCESS) { g_slot = s; ResetState(); RS_LOG_INFO("pad: controller %d connected", s); break; }
			if (g_slot < 0) { g_surfPadDown.store(false); g_cyclePadDown.store(false); return; }
		}
		XINPUT_STATE st{};
		if (g_getState(g_slot, &st) != ERROR_SUCCESS) { RS_LOG_INFO("pad: controller %d disconnected", g_slot); g_slot = -1; ResetState(); return; }

		const WORD buttons = st.Gamepad.wButtons;
		const BYTE lt = st.Gamepad.bLeftTrigger, rt = st.Gamepad.bRightTrigger;
		g_ltDown = lt >= k.triggerPress ? true : (lt <= k.triggerRelease ? false : g_ltDown);   // hysteresis: a trigger pulled half way does not flutter
		g_rtDown = rt >= k.triggerPress ? true : (rt <= k.triggerRelease ? false : g_rtDown);

		// The first snapshot after a connect / focus change only records the state (nothing fires), so a button that is already held does not count as a press.
		const bool record = !g_haveSnapshot;
		g_haveSnapshot = true;

		static_assert(kPadActionCount <= kPadBindCount, "one binding per action");
		for (int i = 0; i < kPadActionCount; ++i) {
			const bool d = BindDown(k.*kPadBinds[i], buttons);
			if (d && !g_prev[i] && !record) g_count[i].fetch_add(1);
			g_prev[i] = d;
		}

		const bool surfDown = BindDown(k.surface, buttons);   // held when the snapshot was taken: stays disarmed until it has been let go once
		if (record) g_surfWait = surfDown; else if (!surfDown) g_surfWait = false;
		g_surfPadDown.store(!g_surfWait && surfDown);
		const bool cycleDown = BindDown(k.surfaceCycle, buttons);
		if (record) g_cycleWait = cycleDown; else if (!cycleDown) g_cycleWait = false;
		g_cyclePadDown.store(!g_cycleWait && cycleDown);
	}

	// tap / hold of the Surface Map button (only a press that began while the Surface Map was active counts, and leaving it cancels the press)
	void SurfaceHoldPoll(const Keys& k, bool keyDown, bool cycleKeyDown, bool focused)
	{
		const DWORD now = GetTickCount();
		const bool padDown = g_surfPadDown.load(), sd = padDown || (keyDown && focused), active = g_surfActive.load();
		// each device's two actions share a binding (tap / hold) or not (press / hold)
		const bool padShared = k.pad.surfaceCycle == k.pad.surface, keyShared = k.surfaceCycle == k.surface;
		const bool cyclePad = g_cyclePadDown.load(), cycleKey = cycleKeyDown && focused;
		if (g_rebaseline) { g_surfRaw = sd; g_surfArmed = false; g_cyclePadRaw = cyclePad; g_cycleKeyRaw = cycleKey; g_rebaseline = false; }
		if (active && ((!padShared && cyclePad && !g_cyclePadRaw) || (!keyShared && cycleKey && !g_cycleKeyRaw))) g_taps.fetch_add(1);
		g_cyclePadRaw = cyclePad; g_cycleKeyRaw = cycleKey;   // followed while inactive too: a button held when the map opens does nothing
		if (sd && !g_surfRaw) { g_surfStart = now; g_surfDone = false; g_surfArmed = active; g_surfPadPress = padDown; }
		const int holdMs = g_surfPadPress ? k.pad.holdMs : k.holdMs;   // of the device the press began on
		const DWORD held = now - g_surfStart;
		const DWORD tapMs = std::min(kTapMs, static_cast<DWORD>(holdMs));
		if (!sd && g_surfRaw && g_surfArmed && active && !g_surfDone && held < tapMs && (g_surfPadPress ? padShared : keyShared)) g_taps.fetch_add(1);   // letting go half way through a hold does nothing
		g_surfRaw = sd;
		if (!sd || !active) g_surfArmed = false;
		const DWORD fillFrom = std::min(kFillStartMs, tapMs);
		if (g_surfArmed && held >= static_cast<DWORD>(holdMs)) {
			if (!g_surfDone) { g_surfDone = true; g_done.fetch_add(1); }   // counted before the phase changes: a reader that sees Completed also sees the count
			g_phase.store(static_cast<int>(PadSurfacePhase::Completed));
		} else if (g_surfArmed && held >= fillFrom) {
			const DWORD span = static_cast<DWORD>(holdMs) > fillFrom ? static_cast<DWORD>(holdMs) - fillFrom : 1;
			g_progress.store(static_cast<float>(held - fillFrom) / static_cast<float>(span));
			g_phase.store(static_cast<int>(PadSurfacePhase::Filling));
		} else {
			SurfaceReset();
		}
	}

	void PadRebaseline() { g_haveSnapshot = false; g_rebaseline = true; }

	int PadTake(PadAction a) { return g_count[a].exchange(0); }
	void PadSurfaceActive(bool active)
	{
		if (active && !g_surfActive.exchange(true)) { g_taps.store(0); g_done.store(0); }   // nothing stale from before the map opened
		else if (!active) g_surfActive.store(false);
	}
	int PadSurfaceTakeTaps() { return g_taps.exchange(0); }
	int PadSurfaceTakeDone() { return g_done.exchange(0); }
	PadSurfacePhase PadSurfaceGetPhase() { return static_cast<PadSurfacePhase>(g_phase.load()); }
	float PadSurfaceProgress() { const float p = g_progress.load(); return p < 0.f ? 0.f : (p > 1.f ? 1.f : p); }
	void PadStop()
	{
		if (g_lib) { FreeLibrary(g_lib); g_lib = nullptr; }
		g_getState = nullptr; g_loadTried = false; g_slot = -1;
	}
}
