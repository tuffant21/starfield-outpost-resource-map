#include "gamepad.h"
#include "log.h"

#include <windows.h>
#include <xinput.h>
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
		bool       g_haveSnapshot = false;     // the first snapshot after a connect / focus change only records the state, so a held button never fires

		std::atomic<int>   g_count[kPadActionCount];
		std::atomic<int>   g_taps{ 0 }, g_done{ 0 };
		std::atomic<bool>  g_held{ false };
		std::atomic<float> g_progress{ 0.f };

		constexpr DWORD kFillDelayMs = 120;   // a held button shows the fill only after this long: a quick tap must not flash it
		constexpr DWORD kTapMaxMs = 250;      // a press shorter than this is a tap

		bool   g_prev[kPadActionCount] = {};
		bool   g_ltDown = false, g_rtDown = false;
		bool   g_surfDown = false, g_surfDone = false;
		DWORD  g_surfStart = 0;

		void Load()
		{
			g_loadTried = true;
			for (const wchar_t* n : { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" }) {
				g_lib = LoadLibraryW(n);
				if (g_lib) { g_getState = reinterpret_cast<GetStateFn>(GetProcAddress(g_lib, "XInputGetState")); if (g_getState) { Log("pad: using %ls", n); return; } FreeLibrary(g_lib); g_lib = nullptr; }
			}
			Log("pad: no XInput library found - controller bindings are off");
		}

		bool BindDown(const PadBind& b, WORD buttons)
		{
			if (!b.Bound()) return false;
			if ((buttons & b.buttons) != b.buttons) return false;
			if (b.lt && !g_ltDown) return false;
			if (b.rt && !g_rtDown) return false;
			return true;
		}

		void ResetState()
		{
			for (bool& p : g_prev) p = false;
			g_ltDown = g_rtDown = false; g_surfDown = g_surfDone = false; g_haveSnapshot = false;
			g_held.store(false); g_progress.store(0.f);
		}
	}

	void PadPoll(const PadKeys& k, bool focused)
	{
		if (!k.enabled) return;
		if (!g_loadTried) Load();
		if (!g_getState) return;
		const DWORD now = GetTickCount();
		if (g_slot < 0) {
			if (now - g_lastProbe < 1500) return;
			g_lastProbe = now;
			XINPUT_STATE probe{};
			for (int s = 0; s < 4; ++s) if (g_getState(s, &probe) == ERROR_SUCCESS) { g_slot = s; ResetState(); Log("pad: controller %d connected", s); break; }
			if (g_slot < 0) return;
		}
		XINPUT_STATE st{};
		if (g_getState(g_slot, &st) != ERROR_SUCCESS) { Log("pad: controller %d disconnected", g_slot); g_slot = -1; ResetState(); return; }
		if (!focused) { ResetState(); return; }

		const WORD buttons = st.Gamepad.wButtons;
		const BYTE lt = st.Gamepad.bLeftTrigger, rt = st.Gamepad.bRightTrigger;
		g_ltDown = lt >= k.triggerPress ? true : (lt < k.triggerRelease ? false : g_ltDown);   // hysteresis: a trigger pulled half way does not flutter
		g_rtDown = rt >= k.triggerPress ? true : (rt < k.triggerRelease ? false : g_rtDown);

		// The first snapshot after a connect / focus change only records the state (nothing fires), so a button that is already held does not count as a press.
		const bool record = !g_haveSnapshot;
		g_haveSnapshot = true;

		const PadBind* const all[kPadActionCount] = { &k.panel, &k.miniMap, &k.zoomIn, &k.zoomOut, &k.cycle };
		for (int i = 0; i < kPadActionCount; ++i) {
			const bool d = BindDown(*all[i], buttons);
			if (d && !g_prev[i] && !record) g_count[i].fetch_add(1);
			g_prev[i] = d;
		}

		// the Surface Map button: tap or hold
		const bool sd = BindDown(k.surface, buttons);
		if (record) { g_surfDown = sd; g_surfDone = sd; g_surfStart = now; return; }
		if (sd && !g_surfDown) { g_surfStart = now; g_surfDone = false; }
		if (sd) {
			const DWORD held = now - g_surfStart;
			if (!g_surfDone && held >= static_cast<DWORD>(k.holdMs)) { g_surfDone = true; g_done.fetch_add(1); }
			const bool visible = held >= kFillDelayMs;
			const DWORD span = static_cast<DWORD>(k.holdMs) > kFillDelayMs ? static_cast<DWORD>(k.holdMs) - kFillDelayMs : 1;
			g_held.store(visible);
			g_progress.store(visible ? static_cast<float>(held - kFillDelayMs) / static_cast<float>(span) : 0.f);
		} else {
			if (g_surfDown && !g_surfDone && now - g_surfStart < kTapMaxMs) g_taps.fetch_add(1);   // letting go half way through a hold does nothing
			g_held.store(false); g_progress.store(0.f);
		}
		g_surfDown = sd;
	}

	int PadTake(PadAction a) { return g_count[a].exchange(0); }
	int PadSurfaceTakeTaps() { return g_taps.exchange(0); }
	int PadSurfaceTakeDone() { return g_done.exchange(0); }
	bool PadSurfaceHeld() { return g_held.load(); }
	float PadSurfaceProgress() { const float p = g_progress.load(); return p < 0.f ? 0.f : (p > 1.f ? 1.f : p); }
	void PadStop()
	{
		if (g_lib) { FreeLibrary(g_lib); g_lib = nullptr; }
		g_getState = nullptr; g_loadTried = false; g_slot = -1;
	}
}
