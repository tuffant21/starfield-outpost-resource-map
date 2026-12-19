// The mod's buttons inside the game's own menus. See menuui.h, scaleform.h and .ai/SCALEFORM.md (read that before changing anything here).
//
// Three features, all driven from the game's own threads:
//   * Surface Map: the map menu's info panel holds the game's hold-to-fill "Scan" button, built but hidden. We show it, call it RESOURCES and watch its hold
//     animation: when it completes, the resource squares are switched. Mouse clicks over the button are swallowed so they do not place a map marker.
//   * Scanner: three buttons (Outpost panel, mini map, cycle resources) are added to the scanner's own button bar. The game rebuilds that bar whenever the
//     target changes, which drops ours from its button manager, so the manager's button count is checked every frame and ours are registered again when it changes.
//   * Planet map: the same menu and the same hint bar as the Surface Map, but a different screen. The bar holds only a "cycle resources" hint there; the Surface Map's other hints are
//     hidden, and a click on ours is refused so the map does not act on it. Kept by the map menu's own per-frame function.
#include "menuui.h"
#include "addr.h"
#include "gamepad.h"
#include "inflight.h"
#include "keybinds.h"
#include "log.h"
#include "overlay.h"
#include "planetfilter.h"
#include "resources.h"
#include "scaleform.h"
#include "surfacemap.h"
#include "MinHook.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

namespace rs
{
	namespace
	{
		using gfx::Obj;
		using gfx::Ref;
		using gfx::Value;

		// the Surface Map's info panel and its hidden hold button (see NOTES.md for how these were found)
#define ORM_PANEL "SurfaceMap_mc.PlanetData_mc"
#define ORM_BUTTON ORM_PANEL ".Scan_mc.HoldButton_mc.HoldButtonHint_mc"
#define ORM_CAP_PC ".PCButton_mc.ButtonInstance_mc.PCButton_tf"
#define ORM_CAP_PAD ".ConsoleButton_mc.ButtonInstance_mc.ConsoleButton_tf"
#define ORM_BUTTON_DATA "Shared.Components.ButtonControls.ButtonData.ButtonBaseData"
#define ORM_EVENT_DATA "Shared.Components.ButtonControls.ButtonData.UserEventData"

		constexpr DWORD kPromptTextRefreshMs = 16;   // over a map prompt the game rewrites the Resources button's key cap itself: ours is written back every frame, only while the prompt is up
		constexpr DWORD kTextRefreshMs = 250;   // the game rewrites button texts when it refreshes its panels and bars; texts cannot be read back, so ours are written again regularly
		constexpr int kFaultLimit = 3;   // guarded calls that may fault before the feature stops for the session

		using ShouldHandleFn = bool(__fastcall*)(void* self, const void* ev);
		using MenuTickFn = bool(__fastcall*)(void* self);

		ShouldHandleFn g_origShould = nullptr;
		MenuTickFn g_origTick = nullptr;
		std::atomic<void*> g_scannerVtable{ nullptr };           // the scanner menu's vtable: how the per-frame hook recognizes it
		std::atomic<void*> g_mapVtable{ nullptr };               // the map menu's vtable: the per-frame hook below tells the planet map apart by it
		MenuTickFn g_origMapTick = nullptr;                      // set only when the map menu's per-frame slot is not the scanner's function
		std::mutex g_lock;                         // the movies are not thread safe: the map frame and the scanner tick take turns
		std::atomic<bool> g_ready{ false };
		std::atomic<bool> g_failed{ false };       // the feature is off until the game restarts
		std::atomic<unsigned> g_mapHover{ 0 };      // bit i: the mouse is over our hint i on the Surface Map's bar (clicks there are ours, and must not reach the map)
		std::atomic<bool> g_buttonLive{ false };   // the Resources button is showing on the Surface Map (clicks over it are ours)
		std::atomic<HWND> g_wnd{ nullptr };         // read from the input filter thread and the map thread
		std::atomic<DWORD> g_wndTry{ 0 };           // last FindWindowW (a missing window is looked for at most every 500 ms)

		HWND GameWindow()
		{
			HWND w = g_wnd.load(std::memory_order_relaxed);
			if (w && IsWindow(w)) return w;
			const DWORD now = GetTickCount();
			if (now - g_wndTry.load(std::memory_order_relaxed) < 500) return nullptr;
			g_wndTry.store(now, std::memory_order_relaxed);
			w = FindWindowW(L"Starfield", nullptr);
			g_wnd.store(w, std::memory_order_relaxed);
			return w;
		}

		void Fail(const char* what)
		{
			if (!g_failed.exchange(true)) Log("menu ui: %s - the game menu buttons are switched off for this session", what);
		}

		// Logs a call that took long (more than 2 ms), at most once every 5 seconds per place: a frame hook that is slow shows up as a slow game.
		class SlowLog
		{
			public:
			explicit SlowLog(const char* what, DWORD& lastLog) : m_what(what), m_last(lastLog) { QueryPerformanceCounter(&m_t0); }
			~SlowLog()
			{
				static const LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }();
				LARGE_INTEGER t1;
				QueryPerformanceCounter(&t1);
				const double ms = 1000.0 * static_cast<double>(t1.QuadPart - m_t0.QuadPart) / static_cast<double>(f.QuadPart);
				const DWORD now = GetTickCount();
				if (ms > 2.0 && now - m_last > 5000) { m_last = now; Log("menu ui: %s took %.1f ms", m_what, ms); }
			}
			SlowLog(const SlowLog&) = delete;
			SlowLog& operator=(const SlowLog&) = delete;

			private:
			const char* m_what;
			DWORD& m_last;
			LARGE_INTEGER m_t0{};
		};
		DWORD g_slowMap = 0, g_slowScanner = 0;

		bool Unusable()
		{
			if (!g_ready || g_failed || g_stopping) return true;
			if (gfx::Faults() >= kFaultLimit) { Fail("the game's menu movies faulted repeatedly"); return true; }
			return false;
		}

		// Which device the game itself is showing prompts for: the "uiController" member of a menu's root object (0 keyboard and mouse, 2 controller; measured), which the game updates
		// on every change of the last device used. The hint bars follow it, so our caps change at the same moment as the game's own. Unreadable: keyboard.
		bool GameUsesController(void* menu)
		{
			Ref root;
			return root.Resolve(menu, "") && root.Num("uiController", 0) != 0.0;
		}

		// ---- key caps ------------------------------------------------------------------------------------------------------------------------------------
		std::string PcCap(int vk) { const std::string s = KeyName(vk); return s.empty() ? "-" : s; }
		// the cap is drawn with the game's controller-button font: it needs the letters of the icons, not the names
		std::string PadCap(const PadBind& b) { const std::string s = PadGlyphs(b, GetKeys().pad.playStationNames); return s.empty() ? "-" : s; }

		void Mix(std::uint64_t& h, std::uint64_t v) { h = (h ^ v) * 1099511628211ull; }

		// What the key-caps depend on, as one number: caps are only written again when it changes.
		std::uint64_t CapsSignature(bool padMode)
		{
			const Keys& k = GetKeys();
			std::uint64_t h = 14695981039346656037ull;
			for (int vk : { k.panel, k.miniMap, k.cycle, k.biome, k.coordinates }) Mix(h, static_cast<std::uint64_t>(vk));
			for (PadBind PadKeys::* m : kPadBinds) { const PadBind& b = k.pad.*m; Mix(h, b.buttons); Mix(h, b.lt); Mix(h, b.rt); }
			Mix(h, k.pad.enabled); Mix(h, k.pad.playStationNames); Mix(h, padMode);
			return h;
		}

		// writes a key-cap text into the PC and console cap of the button clip at this path (both are texts of the game's own button)
		void SetCapTexts(void* menu, const char* clipPath, const std::string& pc, const std::string& pad)
		{
			char path[200];
			Ref t, c;
			std::snprintf(path, sizeof(path), "%s" ORM_CAP_PC, clipPath);
			if (t.Resolve(menu, path)) t.SetText(pc.c_str());
			std::snprintf(path, sizeof(path), "%s" ORM_CAP_PAD, clipPath);
			if (c.Resolve(menu, path)) c.SetText(pad.c_str());
		}

		// ===============================================================================================================================================
		// Surface Map
		// ===============================================================================================================================================
		// Frame facts of the hold button (measured with the mouse): idle is frame 20; pressing it plays 1..10 (the press-in) and sets "Held", it waits there while the fill clip
		// runs; then 31..38 play, at 39 Held drops and 40 is the full gold; letting go early plays 11..20.
		constexpr int kIdleFrame = 20, kPressLast = 10, kHoldFirst = 31, kHoldLast = 38, kFullFrame = 40, kReleaseFrame = 11;
		// The gold fill is not the button's own timeline but its child clip HoldAnimClip_mc: once the press-in (frames 1..10) has run, the game plays that clip from frame 2
		// (the gold grows from the left, a width 1 -> 320) to 27, then 28..34 (a flash); it sits on frame 1 at rest. We step it by hand.
		constexpr int kFillFirst = 2, kFillLast = 27, kFillFinish = 28;

		struct MapState
		{
			void* menu = nullptr;
			DWORD tFind = 0, tCheck = 0;
			bool applied = false;
			DWORD tTexts = 0;
			bool labelOn = false;   // the state the button's label currently describes
			// the hold button's state machine
			bool mouseSawHeld = false, mouseWaitIdle = false, padFilling = false, padFinishing = false;
		};
		MapState g_map;

		void SetMapTexts(void* menu)
		{
			const Keys& k = GetKeys();
			Ref label;
			g_map.labelOn = OverlaySurfaceOn();
			if (label.Resolve(menu, ORM_BUTTON ".Label_mc.LabelInstance_mc.Label_tf")) label.SetText(g_map.labelOn ? "HIDE RESOURCES" : "SHOW RESOURCES");
			SetCapTexts(menu, ORM_BUTTON, PcCap(k.panel), PadCap(k.pad.surface));
		}

		// Shows the hold button (with the tall panel background) and the hint bar entry. False when the movie is not as expected.
		bool ApplyMapUi(void* menu)
		{
			Ref scan, bgLarge, bgSmall;
			if (!scan.Resolve(menu, ORM_PANEL ".Scan_mc") || !bgLarge.Resolve(menu, ORM_PANEL ".BGLarge_mc") || !bgSmall.Resolve(menu, ORM_PANEL ".BGSmall_mc")) return false;
			if (!(scan.SetBool("visible", true) & bgLarge.SetBool("visible", true) & bgSmall.SetBool("visible", false))) { Fail("showing the Resources button failed"); return false; }

			Ref hold;
			SetMapTexts(menu);
			if (hold.Resolve(menu, ORM_BUTTON)) hold.CallInt("gotoAndStop", kIdleFrame);
			if (!g_map.applied) Log("menu ui: Resources button shown on the Surface Map");
			g_map.applied = true;
			g_map.tTexts = GetTickCount();
			return true;
		}

		void FillClip(void* menu, const char* fn, int frame)
		{
			Ref fill;
			if (fill.Resolve(menu, ORM_BUTTON ".HoldAnimClip_mc")) fill.CallInt(fn, frame);
		}

		// One frame of the hold button. Three things move it, in this order of priority:
		//   1. the controller / keyboard hold: the gold (the fill clip's frames 2..27) is stepped by hand by progress, then the game's own finish plays; letting go early plays the game's own release animation;
		//   2. the mouse hold: played by the game itself; we only watch it, and when it ends (frame 39, "Held" dropped) the squares are switched;
		//   3. at rest the button shows the real state: gold (frame 40) while the squares are on, beige (frame 20) while off.
		void DriveMapButton(void* menu)
		{
			Ref hold;
			if (!hold.Resolve(menu, ORM_BUTTON)) return;
			const int frame = static_cast<int>(hold.Num("currentFrame", -1));
			if (frame < 0) return;
			MapState& s = g_map;
			auto stopAt = [&](int f) { if (f != frame) hold.CallInt("gotoAndStop", f); };

			const PadSurfacePhase phase = PadSurfaceGetPhase();
			if (phase == PadSurfacePhase::Filling) {
				s.padFilling = true;
				stopAt(kPressLast);   // the pressed look
				FillClip(menu, "gotoAndStop", kFillFirst + static_cast<int>(PadSurfaceProgress() * (kFillLast - kFillFirst + 0.99f)));   // the gold, by progress
				return;
			}
			const bool completed = PadSurfaceTakeDone() > 0;
			if (completed) OverlayToggleSurface();
			if (s.padFilling) {   // the fill ended: finished (rest frame below) or let go early (the game's release animation, which also ends on the idle frame)
				s.padFilling = false;
				if (!completed && phase == PadSurfacePhase::Idle) { FillClip(menu, "gotoAndStop", 1); hold.CallInt("gotoAndPlay", kReleaseFrame); return; }
			}
			if (completed) { s.padFinishing = true; FillClip(menu, "gotoAndPlay", kFillFinish); hold.CallInt("gotoAndPlay", kHoldFirst); return; }   // the game's own finish (31..40, ends on full gold; the rest frames below fix it when the squares went off)
			if (s.padFinishing && frame > kHoldLast) { s.padFinishing = false; FillClip(menu, "gotoAndStop", 1); }   // the fill clip goes back to its rest frame
			if (phase == PadSurfacePhase::Completed || s.padFinishing) return;   // the finish plays

			const bool held = hold.Num("Held", 0) > 0.5;
			// The mouse, read every frame (either button: they may be swapped). The low bit says a button went down since the last read, so a quick release and press between two frames is seen too.
			const SHORT mouseLeft = GetAsyncKeyState(VK_LBUTTON), mouseRight = GetAsyncKeyState(VK_RBUTTON);
			const bool mouseDown = ((mouseLeft | mouseRight) & 0x8000) != 0, mousePressed = ((mouseLeft | mouseRight) & 1) != 0;
			// A new press after the toggle is a new hold, not the repeat of the one that just toggled: it must be able to arm again at once (release and press right away).
			if (s.mouseWaitIdle && mousePressed) { s.mouseWaitIdle = false; s.mouseSawHeld = false; }
			if (held && !s.mouseWaitIdle && frame >= kHoldFirst && frame <= kHoldLast) s.mouseSawHeld = true;   // a repeated hold while the button stays down does not arm another toggle
			if (s.mouseSawHeld && !held && frame > kHoldLast) { s.mouseSawHeld = false; s.mouseWaitIdle = true; OverlayToggleSurface(); GetAsyncKeyState(VK_LBUTTON); GetAsyncKeyState(VK_RBUTTON); }   // the reads drop the press that made this hold   // holding the mouse button repeats the hold: toggle once
			// The toggle ends on frame 40 (full gold), above the idle frame, so the flag cannot wait for frame 20 alone: with the squares switched on or off the button rests on 40
			// (the correction below only runs once the flag is clear). It clears when the button is not held and either back at idle or the mouse button is up. While a button stays down
			// a held mouse repeats the hold, and that must not toggle a second time.
			if (s.mouseWaitIdle && !held && (frame <= kIdleFrame || !mouseDown)) s.mouseWaitIdle = false;
			{
				static int lastFrame = -2; static bool lastHeld = false, lastWait = false, lastSaw = false, lastDown = false;
				if (VerboseLogsEnabled() && (frame != lastFrame || held != lastHeld || s.mouseWaitIdle != lastWait || s.mouseSawHeld != lastSaw || mouseDown != lastDown)) {
					RS_VERBOSE_LOG("resources button: frame=%d held=%d waitIdle=%d sawHeld=%d mouseDown=%d squares=%d", frame, held, s.mouseWaitIdle, s.mouseSawHeld, mouseDown, OverlaySurfaceOn());
					lastFrame = frame; lastHeld = held; lastWait = s.mouseWaitIdle; lastSaw = s.mouseSawHeld; lastDown = mouseDown;
				}
			}
			if (s.mouseWaitIdle || held || s.mouseSawHeld) return;
			if (frame == kIdleFrame || frame == kFullFrame) stopAt(OverlaySurfaceOn() ? kFullFrame : kIdleFrame);   // only the two rest frames are swapped; the game's own animations in between are left alone
		}

		// ===============================================================================================================================================
		// Hint bars: our buttons on the scanner's bar and on the Surface Map's hint bar
		// ===============================================================================================================================================
		// Both bars are the game's shared button bar class. Our buttons are real clips of their own (not the game's spare slots: the map's "zoom in" slot flashes
		// whenever the mouse wheel zooms), found by instance name. The game rebuilds its button list whenever its state changes (the scanner: what you look at; the map:
		// the screen), which drops ours from the bar's manager: the manager's button count is checked every frame and ours are registered again when it differs.
		struct Hint { const char* name; const char* label; };
		constexpr int kHintCount = 5;
		constexpr int kMaxManagedButtons = 32; // Surface Map observed with 18 entries including our hints
		constexpr Hint kHints[kHintCount] = { { "ORM_Panel", "OUTPOST PANEL" }, { "ORM_Mini", "MINI MAP" }, { "ORM_Cycle", "CYCLE RESOURCES" },
			{ "ORM_Biomes", "BIOMES" }, { "ORM_Angles", "LAT/LON" } };

		struct BarSpec
		{
			const char* bar;      // path of the bar from the menu's root
			const char* manager;  // path of its button manager
			unsigned mask;        // which of kHints belong on this bar
			bool onMap;           // the Surface Map's bar: the cycle button's controller cap is the Surface Map button (LB), not the gameplay one
			bool planet;          // the same bar on the planet map: only the cycle hint, with the gameplay cycle button as its controller cap
		};
		constexpr BarSpec kScannerBar{ "ButtonBar_mc", "ButtonBar_mc.MyButtonManager", 0x7, false, false };
		constexpr BarSpec kMapBar{ "ButtonHintBar_mc.HintBar_mc", "ButtonHintBar_mc.HintBar_mc.MyButtonManager", 0x1c, true, false };
		constexpr BarSpec kPlanetBar{ "ButtonHintBar_mc.HintBar_mc", "ButtonHintBar_mc.HintBar_mc.MyButtonManager", 0x4, true, true };

		struct BarState
		{
			void* menu = nullptr;
			int expect = -1;            // the bar's managed button count right after we registered ours
			std::uint64_t sig = 0;      // CapsSignature of the caps last written
			DWORD tCaps = 0;
			unsigned wanted = 0;        // WantedHints of the bar
			unsigned mask = 0;          // the BarSpec mask this state was made for: the planet map and the Surface Map share one bar with different hints
			unsigned hover = 0;         // bit i: the mouse is over our hint i (its gray background is shown)
			int failures = 0;
			int logged = 0;
			int orderLogBudget = 5;     // "putting the buttons in order failed" lines still allowed
			// the cost of each frame is kept small: the device, the hover state and the background fit are looked at on a timer, not every frame
			DWORD tRebuild = 0;         // last time ours were registered again (a rebuild is at most every kMinRebuildMs)
			DWORD tWindow = 0;          // start of the window rebuilds are counted in
			int rebuilds = 0;
			DWORD tBlocked = 0;         // no rebuild before this tick (a storm: the game rebuilds its list every frame, so keeping up would cost every frame)
			bool blocked = false;
			bool stormLogged = false;
			DWORD tPad = 0;
			bool padMode = false;
			DWORD tHover = 0;
			DWORD tFit = 0;
		};
		BarState g_scannerBar, g_mapBar;

		void HintCaps(const BarSpec& spec, int i, std::string& pc, std::string& pad)
		{
			const Keys& k = GetKeys();
			if (i >= 3) {
				pc = PcCap(i == 3 ? k.biome : k.coordinates);
				pad = "-";
				return;
			}
			pc = PcCap(i == 0 ? k.panel : i == 1 ? k.miniMap : k.cycle);
			const PadBind& bind = i == 0 ? k.pad.panel : i == 1 ? k.pad.miniMap : (spec.planet ? k.pad.cycle : spec.onMap ? k.pad.surface : k.pad.cycle);
			pad = k.pad.enabled ? PadCap(bind) : std::string("-");
		}

		// Which of the hints belong on this bar (bit i): those with a key or a button. The bindings never change while the game runs, so this is worked out once per bar.
		unsigned WantedHints(const BarSpec& spec)
		{
			unsigned wanted = 0;
			for (int i = 0; i < kHintCount; ++i) {
				std::string pc, pad;
				HintCaps(spec, i, pc, pad);
				if ((spec.mask >> i & 1) && (pc != "-" || pad != "-")) wanted |= 1u << i;   // no key and no button: nothing to tell the player
			}
			return wanted;
		}

		// Each of our clips carries a marker in its tabIndex (a plain number every clip has), so the manager's list can be searched for them.
		constexpr int kHintTab = 7700;

		// Which of our hints this button of the manager's list is (its number), or -1 for one of the game's.
		int OurHint(const Ref& button)
		{
			const int tab = static_cast<int>(button.Num("tabIndex", -1));
			return tab >= kHintTab && tab < kHintTab + kHintCount ? tab - kHintTab : -1;
		}

		int ManagedButtons(void* menu, const BarSpec& spec)
		{
			Ref manager;
			if (!manager.Resolve(menu, spec.manager)) return -1;
			return static_cast<int>(manager.Num("NumButtons", -1));
		}

		// our clip number i on the bar, then a path below it (empty: the clip itself)
		bool OpenHint(Ref& out, void* menu, const BarSpec& spec, int i, const char* below)
		{
			return out.Resolve(menu, spec.bar) && out.Child(kHints[i].name) && out.Step(below);
		}

		// Which of our buttons the bar's manager already holds (bit i for hint i). A reload of the mod or a partial rebuild by the game must not register one twice:
		// every copy takes room on the bar and pushes the others along.
		unsigned RegisteredHints(void* menu, const BarSpec& spec)
		{
			unsigned mask = 0;
			const int n = ManagedButtons(menu, spec);
			for (int index = 0; index < n && index < kMaxManagedButtons; ++index) {
				Ref item;
				if (!item.Resolve(menu, spec.manager) || !item.Item("GetButtonByIndex", index)) continue;
				const int hint = OurHint(item);
				if (hint >= 0) mask |= 1u << hint;
			}
			return mask;
		}

		// Puts our buttons on the bar and into its button manager (the ones in "present" are already there): a clip we already made is only registered again,
		// a missing one is created first.
		bool RegisterHints(void* menu, const BarSpec& spec, unsigned wanted, unsigned present)
		{
			Ref bar;
			if (!bar.Resolve(menu, spec.bar)) return false;
			bool any = false;
			for (int i = 0; i < kHintCount; ++i) {
				if (!(wanted >> i & 1) || (present >> i & 1)) continue;
				any = true;
				// The bar's event loop asks every button to handle each key event, and a button whose data has no event list (a ButtonBaseData made without arguments) throws, which stops the
				// loop: any button behind ours (BACK) would never see the event. So the data is made with an event that never matches.
				Obj never, data;
				const Value neverArgs[2] = { Value::String("ORM_Unused"), Value{} };
				if (!never.Create(menu, ORM_EVENT_DATA, neverArgs, 2)) return false;
				const Value dataArgs[2] = { Value::String(kHints[i].label), never.Get() };
				if (!data.Create(menu, ORM_BUTTON_DATA, dataArgs, 2)) return false;
				data.SetBool("bEnabled", true);
				data.SetBool("bVisible", true);

				Ref existing;
				if (OpenHint(existing, menu, spec, i, "")) {
					existing.SetInt("tabIndex", kHintTab + i);
					existing.SetBool("visible", true);   // hidden earlier when the other screen of the shared bar did not want it
					const Value args[2] = { existing.Current(), data.Get() };   // arguments are only read by the game: copies are fine
					if (!bar.Call("AddButtonWithData", args, 2)) return false;
				} else {
					Obj clip;
					if (!clip.Create(menu, "BasicButton")) return false;
					clip.SetInt("tabIndex", kHintTab + i);
					clip.SetString("name", kHints[i].name);   // our clips are told apart from the game's by instance name (the bar's class is sealed: no extra members)
					const Value args[2] = { clip.Get(), data.Get() };
					if (!bar.Call("addChild", args, 1) || !bar.Call("AddButtonWithData", args, 2)) return false;
				}
			}
			return !any || bar.Call("RefreshButtons");
		}

		// The bar lays its buttons out in the order of its manager's list, so ours would come after the game's last button, BACK. The list cannot be edited one entry at a time (RemoveButton
		// throws inside the game's script engine and the array itself is private), and moving the clips after the layout flickers: the game lays the bar out again every few frames. So the list
		// is emptied (ClearButtons) and the same clips are added again through the bar's AddButton: [the game's buttons but the last, ours, the game's last]. The clips keep their data, nothing is
		// created. Done each time the list was rebuilt. Returns true when it changed the list.
		bool ComposeOrder(void* menu, const BarSpec& spec, unsigned wanted, int& logBudget)
		{
			const int n = ManagedButtons(menu, spec);
			if (n < 2 || n > kMaxManagedButtons) return false;
			// Managed refs must keep their original addresses across ClearButtons and AddButton: they live on the heap (a Ref is about 0.5 KB, so 32 of them are too much for
			// the game's stack) and are never moved. Only reached when the game rebuilt its list, so one allocation there is fine.
			const std::unique_ptr<Ref[]> items = std::make_unique<Ref[]>(static_cast<size_t>(n));
			// A hint of ours that this screen does not want (the Surface Map's hints are still in the list when the shared bar is shown for the planet map, and the other way round)
			// is left out of the new list and its clip hidden.
			int order[kMaxManagedButtons], games = 0, mine = 0, lastGame = -1, k = 0, hintOf[kMaxManagedButtons];
			unsigned dropped = 0;
			bool isMine[kMaxManagedButtons];
			for (int index = 0; index < n; ++index) {
				if (!items[index].Resolve(menu, spec.manager) || !items[index].Item("GetButtonByIndex", index)) return false;
				hintOf[index] = OurHint(items[index]);
				isMine[index] = hintOf[index] >= 0 && (wanted >> hintOf[index] & 1);
				if (hintOf[index] >= 0 && !isMine[index]) dropped |= 1u << hintOf[index];
				if (isMine[index]) ++mine; else if (hintOf[index] < 0) { ++games; lastGame = index; }
			}
			if (mine != static_cast<int>(__popcnt(wanted)) || (mine == 0 && dropped == 0) || games < 2) return false;
			for (int index = 0; index < n; ++index) if (hintOf[index] < 0 && index != lastGame) order[k++] = index;
			for (int index = 0; index < n; ++index) if (isMine[index]) order[k++] = index;
			order[k++] = lastGame;
			bool inOrder = dropped == 0 && k == n;
			for (int j = 0; inOrder && j < n; ++j) inOrder = order[j] == j;
			if (inOrder) return false;
			Ref manager, bar;
			if (!manager.Resolve(menu, spec.manager) || !bar.Resolve(menu, spec.bar) || !manager.Call("ClearButtons")) return false;
			bool ok = true;
			for (int j = 0; j < k; ++j) { const Value arg = items[order[j]].Current(); ok = bar.Call("AddButton", &arg, 1) && ok; }   // a copy of a managed value is fine as an argument: the game only reads it
			for (int i = 0; i < kHintCount; ++i) {
				Ref clip;
				if ((dropped >> i & 1) && OpenHint(clip, menu, spec, i, "")) clip.SetBool("visible", false);
			}
			if (!ok && logBudget > 0) { --logBudget; Log("menu ui: %s bar: putting the buttons in order failed (%d buttons now, was %d)", spec.onMap ? "map" : "scanner", ManagedButtons(menu, spec), n); }
			return true;
		}

		// The planet map and the Surface Map share one hint bar. The game empties its button list when the screen changes, but the clips we added stay on the bar as display
		// objects (still visible, at their old place), so the hints of the screen we came from would keep showing. Hide ours that this screen does not want.
		void HideUnwantedHints(void* menu, const BarSpec& spec, unsigned wanted)
		{
			for (int i = 0; i < kHintCount; ++i) {
				if (wanted >> i & 1) continue;
				Ref clip;
				if (OpenHint(clip, menu, spec, i, "")) clip.SetBool("visible", false);   // false when the clip was never made: nothing to hide
			}
		}

		void RefreshBar(void* menu, const BarSpec& spec)
		{
			Ref bar;
			if (bar.Resolve(menu, spec.bar)) bar.Call("RefreshButtons");
		}

		// The gray hover background of the game's hint buttons starts 2.0 left of the label, ends 1.9 right of the key cap, is 40 high and 2.0 above the cap (measured
		// with getBounds on DATABASE and MISSIONS: label [-82.2 .. -5.0], cap [0 .. 36] (36 high), background [-84.2 .. 37.9]). A clip we make keeps the symbol's default
		// 100 x 25 background at a fixed place, so it is sized and placed here from the bounds of our own label and the key cap that is showing, in the button's coordinates.
		// True when the background got a different width (the bar has to lay out its buttons again then: it spaces them by their widths).
		bool FitBackground(void* menu, const BarSpec& spec, int i, bool padMode)
		{
			Ref clip, bg, label, cap;
			if (!OpenHint(clip, menu, spec, i, "") || !OpenHint(bg, menu, spec, i, "ButtonBackground_mc") || !OpenHint(label, menu, spec, i, "Label_mc")
				|| !OpenHint(cap, menu, spec, i, padMode ? "ConsoleButton_mc" : "PCButton_mc")) return false;
			Ref::Rect labelBox, capBox, bgBox;
			if (!label.Bounds(clip.Current(), labelBox) || !cap.Bounds(clip.Current(), capBox)) return false;
			const double left = labelBox.x - 2.0, right = capBox.x + capBox.width + 1.9, top = capBox.y - 2.0;
			if (right - left < 20.0 || right - left > 600.0) return false;
			const bool widthChanged = std::abs(bg.Num("width", 0.0) - (right - left)) > 0.5;
			bg.SetNum("width", right - left);
			bg.SetNum("height", 40.0);
			if (bg.Bounds(clip.Current(), bgBox)) {   // move it so its top left corner is where it belongs
				bg.SetNum("x", bg.Num("x", 0.0) + (left - bgBox.x));
				bg.SetNum("y", bg.Num("y", 0.0) + (top - bgBox.y));
			}
			return widthChanged;
		}

		// The key caps are texts of the game's button clip; its PC cap or its controller cap is shown, depending on the last input device.
		bool SetBarCaps(void* menu, const BarSpec& spec, unsigned wanted, bool padMode, bool fit)   // true when a button changed its width (only checked when `fit`: the background fit costs most of the calls)
		{
			bool widths = false;
			for (int i = 0; i < kHintCount; ++i) {
				if (!(wanted >> i & 1)) continue;
				std::string pc, pad;
				HintCaps(spec, i, pc, pad);
				const bool showPad = padMode && i < 3;
				Ref pcText, padText, pcClip, padClip;
				// the cap clips have a SetText of their own that also sizes the key box to the text; writing into their text field leaves the box as it was
				const Value pcArg = Value::String(pc.c_str()), padArg = Value::String(pad.c_str());
				if (OpenHint(pcText, menu, spec, i, "PCButton_mc.ButtonInstance_mc")) pcText.Call("SetText", &pcArg, 1);
				if (OpenHint(padText, menu, spec, i, "ConsoleButton_mc.ButtonInstance_mc")) padText.Call("SetText", &padArg, 1);
				if (OpenHint(pcClip, menu, spec, i, "PCButton_mc")) pcClip.SetBool("visible", !showPad);
				if (OpenHint(padClip, menu, spec, i, "ConsoleButton_mc")) padClip.SetBool("visible", showPad);
				if (fit) widths = FitBackground(menu, spec, i, showPad) || widths;
			}
			return widths;
		}

		// The bar tells every button when the mouse is over it (IsMouseOver), and the game's own buttons answer by fading their gray background in (alpha 0.6; measured on
		// DATABASE). The class of a clip we make does not, so it is done here.
		constexpr double kHoverAlpha = 0.6;
		constexpr DWORD kHoverPollMs = 33;
		constexpr DWORD kPadPollMs = 100;       // how often the last input device is read
		constexpr DWORD kFitMs = 1000;          // the background is fitted again at least this often (and at once when a cap changed)
		constexpr DWORD kMinRebuildMs = 100;    // our buttons are registered again at most this often per bar
		constexpr int kStormRebuilds = 20;      // this many rebuilds within kStormWindowMs: the game rebuilds its list every frame
		constexpr DWORD kStormWindowMs = 2000, kStormPauseMs = 5000;

		void UpdateHover(void* menu, const BarSpec& spec, BarState& s, DWORD now)
		{
			if (now - s.tHover < kHoverPollMs) return;   // up to 3 game calls per button: a hover that follows within a few frames is enough
			s.tHover = now;
			for (int i = 0; i < kHintCount; ++i) {
				if (!(s.wanted >> i & 1)) continue;
				Ref clip;
				if (!OpenHint(clip, menu, spec, i, "")) continue;
				const bool over = clip.Num("IsMouseOver", 0.0) > 0.5;
				if (over == ((s.hover >> i & 1) != 0)) continue;
				Ref bg;
				if (OpenHint(bg, menu, spec, i, "ButtonBackground_mc") && bg.SetNum("alpha", over ? kHoverAlpha : 0.0)) s.hover = over ? (s.hover | 1u << i) : (s.hover & ~(1u << i));
			}
		}

		// One frame of keeping our buttons on a bar: one read of its manager when nothing changed.
		void ServiceBar(void* menu, const BarSpec& spec, BarState& s)
		{
			if (s.menu != menu || s.mask != spec.mask) { s = BarState{ menu }; s.mask = spec.mask; s.wanted = WantedHints(spec); }
			const int managed = ManagedButtons(menu, spec);
			if (managed < 0) return;   // the bar is not built yet: next frame
			const DWORD now = GetTickCount();

			if (managed != s.expect) {   // the game rebuilt its list (or this is a new bar): ours are not in it
				if (s.blocked && static_cast<int>(now - s.tBlocked) < 0) return;   // a rebuild storm: left alone for a while
				s.blocked = false;
				if (now - s.tRebuild >= kMinRebuildMs) {   // not on every frame: a bar that is rebuilt each frame would cost a dozen calls per frame for nothing
					s.tRebuild = now;
					if (now - s.tWindow > kStormWindowMs) { s.tWindow = now; s.rebuilds = 0; }
					if (++s.rebuilds > kStormRebuilds) {
						s.blocked = true;
						s.tBlocked = now + kStormPauseMs;
						s.tWindow = now; s.rebuilds = 0;
						if (!s.stormLogged) { s.stormLogged = true; Log("menu ui: the %s bar is rebuilt by the game again and again - our buttons are put back only every few seconds", spec.onMap ? "map" : "scanner"); }
						return;
					}
					HideUnwantedHints(menu, spec, s.wanted);
					if (!RegisterHints(menu, spec, s.wanted, RegisteredHints(menu, spec))) {
						if (++s.failures >= 5) Fail("adding the hint buttons failed repeatedly");
						return;
					}
					s.failures = 0;
					if (ComposeOrder(menu, spec, s.wanted, s.orderLogBudget)) RefreshBar(menu, spec);
					s.expect = ManagedButtons(menu, spec);
					s.sig = 0;
					if (s.logged < 20) { ++s.logged; Log("menu ui: %s buttons registered (the bar now manages %d buttons)", spec.onMap ? "map" : "scanner", s.expect); }
				}
			}
			if (now - s.tPad >= kPadPollMs || s.tPad == 0) { s.tPad = now; s.padMode = GameUsesController(menu); }   // the game's own device flag changes on a key press: a tenth of a second is soon enough
			const bool padMode = s.padMode;
			const std::uint64_t sig = CapsSignature(padMode);
			const bool capsChanged = sig != s.sig;
			if (capsChanged || now - s.tCaps >= kTextRefreshMs) {
				const bool fit = capsChanged || now - s.tFit >= kFitMs;
				const bool widthsChanged = SetBarCaps(menu, spec, s.wanted, padMode, fit);
				s.sig = sig;
				s.tCaps = now;
				if (fit) s.tFit = now;
				if (capsChanged || widthsChanged) RefreshBar(menu, spec);   // the buttons size their background from their texts
			}
			if (spec.onMap) UpdateHover(menu, spec, s, now);   // the scanner has no mouse cursor
		}

		// true while any map menu exists (it opens over the scanner: leave the scanner's movie alone from then on); looked up at most every 50 ms
		bool MapMenuExists()   // called with g_lock held: the statics are only touched under it
		{
			static DWORD s_t = 0;
			static bool s_exists = false;
			const DWORD now = GetTickCount();
			if (now - s_t >= 50) { s_t = now; s_exists = gfx::FindMenu(".?AVStarMapMenu@StarMap@@") != nullptr; }
			return s_exists;
		}

		// Runs right after the scanner menu's own per-frame function, on the thread the game ticks it on.
		void ScannerTick(void* menu)
		{
			if (Unusable() || SurfaceMapOpen()) return;
			std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
			if (!lock.owns_lock()) return;
			if (MapMenuExists()) return;
			const SlowLog slow("the scanner frame", g_slowScanner);
			ServiceBar(menu, kScannerBar, g_scannerBar);
		}

		// ---- the planet map ---------------------------------------------------------------------------------------------------------------------------
		// The planet map is the same menu as the Surface Map and uses the same hint bar, but nothing of ours ran while only the planet map was up: the hints added on the Surface Map stayed.
		// Its per-frame function now keeps the bar right for this screen: only the cycle hint (which steps through the resources shown on the globe).
		std::atomic<bool> g_planetBarLive{ false };   // our cycle hint is on the bar of the planet map

		void PlanetMapHintClick(unsigned hover)
		{
			static bool s_down = false;
			const HWND wnd = GameWindow();
			const bool down = wnd && GetForegroundWindow() == wnd && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
			if (down && !s_down && (hover & (1u << 2))) pf::Cycle();
			s_down = down;
		}

		void PlanetMapTick(void* menu)
		{
			if (Unusable() || SurfaceMapOpen()) { g_planetBarLive = false; return; }   // on the Surface Map the map frame below keeps the bar
			std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
			if (!lock.owns_lock()) return;
			const SlowLog slow("the planet map frame", g_slowMap);
			ServiceBar(menu, kPlanetBar, g_mapBar);
			g_mapHover = g_mapBar.hover;
			PlanetMapHintClick(g_mapBar.hover);
			g_planetBarLive = true;
		}

		// ===============================================================================================================================================
		// Hooks
		// ===============================================================================================================================================
		// A left click on our hint button of the Surface Map's bar does what its key does; the click itself is refused in HookShouldHandle.
		void MapHintClick(unsigned hover)
		{
			static bool s_down = false;
			const HWND wnd = GameWindow();
			const bool down = wnd && GetForegroundWindow() == wnd && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
			if (down && !s_down) {
				if (hover & (1u << 2)) MapCycleFilter();
				else if (hover & (1u << 3)) QueueMapFeature(MapFeature::Biomes);
				else if (hover & (1u << 4)) QueueMapFeature(MapFeature::Coordinates);
			}
			s_down = down;
		}

		// True when the cursor is over the Resources button or the map's hint bar (the game's UI is a 16:9 area centered on the screen that scales with the window height).
		bool OverButton()
		{
			const HWND wnd = GameWindow();
			RECT rc{};
			POINT pt{};
			if (!wnd || !GetClientRect(wnd, &rc) || !GetCursorPos(&pt) || !ScreenToClient(wnd, &pt) || rc.bottom <= 0) return false;
			const float h = static_cast<float>(rc.bottom);
			const float uiW = std::min(static_cast<float>(rc.right), h * 16.f / 9.f), left = (static_cast<float>(rc.right) - uiW) * 0.5f;   // on a wider screen the menus sit between side bars
			const float x = static_cast<float>(pt.x) - left;
			const bool resourcesButton = x >= 0.1208f * h && x <= 0.417f * h && pt.y >= 0.6556f * h && pt.y <= 0.7326f * h;
			// the map's hint bar (its buttons are drawn between 92 % and 95.5 % of the height, from 43 % of the width on): a click on one of its buttons must not place a marker either
			const bool hintBar = pt.y >= 0.915f * h && pt.y <= 0.965f * h && x >= 0.40f * uiW;
			return resourcesButton || hintBar;
		}

		// the input event's device (+0x08: 1 is the mouse) and type (+0x10: 0 is a button), read with a guard: the event belongs to the game
		void EventKind(const void* ev, std::uint32_t& device, std::uint32_t& type)
		{
			__try { device = *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const char*>(ev) + 0x08); type = *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const char*>(ev) + 0x10); }
			__except (EXCEPTION_EXECUTE_HANDLER) { }
		}

		// The map menu's input filter: a left click anywhere on the Surface Map places a marker, also one on our button. Mouse button events over the button are refused.
		bool __fastcall HookShouldHandle(void* self, const void* ev)
		{
			InFlight inflight;
			if (!g_stopping && ev && g_buttonLive.load(std::memory_order_relaxed) && SurfaceMapOpen()) {
				std::uint32_t device = 99, type = 99;
				EventKind(ev, device, type);
				if (type == 0 && device == 1 && (OverButton() || g_mapHover.load(std::memory_order_relaxed) != 0)) return false;   // a mouse button event over our button or hint
			} else if (!g_stopping && ev && g_planetBarLive.load(std::memory_order_relaxed) && g_mapHover.load(std::memory_order_relaxed) != 0) {
				// the planet map: only a click on our own cycle hint is refused (the game's other buttons, among them its own Resources button, keep working)
				std::uint32_t device = 99, type = 99;
				EventKind(ev, device, type);
				if (type == 0 && device == 1) return false;
			}
			return g_origShould(self, ev);
		}

		// The scanner menu's per-frame function (vtable slot 9, about one call per frame also while nothing is touched). The slot is shared with other menus.
		bool __fastcall HookScannerTick(void* self)
		{
			InFlight inflight;
			const bool result = g_origTick(self);
			if (!g_stopping && self) {
				void* const vtable = *reinterpret_cast<void**>(self);
				if (vtable == g_scannerVtable.load(std::memory_order_relaxed)) ScannerTick(self);
				else if (vtable == g_mapVtable.load(std::memory_order_relaxed)) PlanetMapTick(self);
			}
			return result;
		}

		// The same for the map menu when its per-frame slot is a function of its own (when it is the scanner's function, the hook above already sees its calls).
		bool __fastcall HookMapTick(void* self)
		{
			InFlight inflight;
			const bool result = g_origMapTick(self);
			if (!g_stopping && self && *reinterpret_cast<void**>(self) == g_mapVtable.load(std::memory_order_relaxed)) PlanetMapTick(self);
			return result;
		}

		bool Hook(std::uintptr_t target, void* detour, void** original)
		{
			MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(target), detour, original);
			// a restart of the same module finds its earlier hook still created: fine as long as we still hold the trampoline it gave us
			if (st == MH_ERROR_ALREADY_CREATED && *original) st = MH_OK;
			if (st != MH_OK) return false;
			st = MH_EnableHook(reinterpret_cast<void*>(target));
			return st == MH_OK || st == MH_ERROR_ENABLED;
		}

		bool ReadSlot(std::uintptr_t vtable, int slot, std::uintptr_t& out)
		{
			return addr::ReadPtr(vtable + 8ull * slot, out) && out;
		}
	}

	bool InstallMenuUi()
	{
		if (!gfx::Init()) { Log("menu ui: the game's menu functions are not available for this game version - no game menu buttons"); return false; }

		// the map menu's input filter: its BSInputEventUser base sits at +0x10 in the object, slot 1 of that vtable is ShouldHandleEvent
		addr::VtableAt vt[16];
		const int n = addr::FindAllVtablesByRtti(".?AVStarMapMenu@StarMap@@", vt, 16);
		std::uintptr_t filter = 0, mapTick = 0;
		for (int i = 0; i < n && !filter; ++i) if (vt[i].offset == 0x10) ReadSlot(vt[i].vtable, 1, filter);
		for (int i = 0; i < n && !mapTick; ++i) if (vt[i].offset == 0 && ReadSlot(vt[i].vtable, 9, mapTick)) g_mapVtable.store(reinterpret_cast<void*>(vt[i].vtable));
		if (!filter || !Hook(filter, reinterpret_cast<void*>(&HookShouldHandle), reinterpret_cast<void**>(&g_origShould))) {
			Log("menu ui: the map menu's input filter could not be hooked - no Resources button");
			return false;
		}

		// the scanner menu's per-frame function
		const int sn = addr::FindAllVtablesByRtti(".?AVMonocleMenu@@", vt, 16);
		std::uintptr_t tick = 0;
		for (int i = 0; i < sn && !tick; ++i) if (vt[i].offset == 0 && ReadSlot(vt[i].vtable, 9, tick)) g_scannerVtable.store(reinterpret_cast<void*>(vt[i].vtable));
		if (!tick || !Hook(tick, reinterpret_cast<void*>(&HookScannerTick), reinterpret_cast<void**>(&g_origTick))) {
			g_scannerVtable.store(nullptr);
			Log("menu ui: the scanner's per-frame function could not be hooked - no scanner hint buttons");
		}
		// the planet map's per-frame function: the scanner's own hook when the slot holds the same function, a hook of its own when not
		bool planetHooks = false;
		if (mapTick && mapTick == tick && g_scannerVtable.load()) planetHooks = true;
		else if (mapTick && Hook(mapTick, reinterpret_cast<void*>(&HookMapTick), reinterpret_cast<void**>(&g_origMapTick))) planetHooks = true;
		if (!planetHooks) g_mapVtable.store(nullptr);
		g_ready = true;
		Log("menu ui: ready (map click filter%s%s)", g_scannerVtable.load() ? ", scanner hint buttons" : "", planetHooks ? ", planet map hint button" : "");
		return true;
	}

	bool MenuUiMapButtonLive() { return g_buttonLive.load(); }

	void MenuUiStop()
	{
		g_ready = false;
		g_buttonLive = false;
		g_planetBarLive = false;
		g_mapHover = 0;
		{
			// frames only try_lock, so this never waits on the game: it only makes sure none is half way through our state
			std::lock_guard<std::mutex> lock(g_lock);
			g_map = MapState{};
			g_mapBar = BarState{};
			g_scannerBar = BarState{};
			g_scannerVtable.store(nullptr);   // the scanner hook (if it stays installed) then passes every call through; Install finds the vtable again
			g_mapVtable.store(nullptr);
			g_slowMap = g_slowScanner = 0;
		}
		g_wnd.store(nullptr);
		g_wndTry.store(0);
		// g_origShould / g_origTick are kept: a restart that finds its hooks still created (MH_ERROR_ALREADY_CREATED) needs the trampolines. g_failed and the fault count are
		// kept too: they describe the game's movies, not this run.
	}

	void MenuUiMapFrame()
	{
		if (Unusable()) { g_buttonLive = false; g_mapHover = 0; return; }   // the click filter and the overlay's own toggle must not wait for a button that is gone (no movie calls here)
		std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
		if (!lock.owns_lock()) return;
		const SlowLog slow("the Surface Map frame", g_slowMap);

		MapState& s = g_map;
		const DWORD now = GetTickCount();
		if (!s.menu || now - s.tFind >= 100) {
			s.tFind = now;
			void* found = gfx::FindMenu(".?AVStarMapMenu@StarMap@@");
			if (found != s.menu) { s = MapState{}; s.menu = found; s.tFind = now; }   // a new map: start over
		}
		if (!s.menu) { g_buttonLive = false; g_mapHover = 0; return; }
		if (OverlayMapPromptOpen()) {   // a prompt is over the map (fast travel, the marker): the Resources button and clicks are left alone, but the game rebuilds its hint bar for the prompt: ours is kept in order
			g_buttonLive = false; g_mapHover = 0;
			// The prompt makes the game rewrite the panel texts too (our key cap F1 turns into its own R): write ours again every frame while it is up (a slower refresh shows the R), though the button is not live.
			if (s.applied && now - s.tTexts >= kPromptTextRefreshMs) { s.tTexts = now; SetMapTexts(s.menu); }
			ServiceBar(s.menu, kMapBar, g_mapBar);
			return;
		}

		// every 100 ms: is our button still shown? (the map re-shows its own state when it changes planet or screen) and are its texts current?
		if (now - s.tCheck >= 100) {
			s.tCheck = now;
			Ref scan;
			if (!scan.Resolve(s.menu, ORM_PANEL ".Scan_mc")) { s.applied = false; g_buttonLive = false; return; }
			if (!s.applied || scan.Num("visible", 0) < 0.5) {
				if (!ApplyMapUi(s.menu)) { g_buttonLive = false; return; }
			} else if (now - s.tTexts >= kTextRefreshMs) {
				s.tTexts = now;
				SetMapTexts(s.menu);
			}
		}
		if (s.applied && OverlaySurfaceOn() != s.labelOn) SetMapTexts(s.menu);   // the squares were switched: the label says what the button does next
		ServiceBar(s.menu, kMapBar, g_mapBar);
		g_mapHover = g_mapBar.hover;
		MapHintClick(g_mapBar.hover);
		g_buttonLive = s.applied;
		if (s.applied) DriveMapButton(s.menu);
	}
}
