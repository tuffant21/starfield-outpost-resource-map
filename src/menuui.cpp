// The mod's buttons inside the game's own menus. See menuui.h, scaleform.h and .ai/SCALEFORM.md (read that before changing anything here).
//
// Two features, both driven from the game's own threads:
//   * Surface Map: the map menu's info panel holds the game's hold-to-fill "Scan" button, built but hidden. We show it, call it RESOURCES and watch its hold
//     animation: when it completes, the resource squares are switched. Mouse clicks over the button are swallowed so they do not place a map marker.
//   * Scanner: three buttons (Outpost panel, mini map, cycle resources) are added to the scanner's own button bar. The game rebuilds that bar whenever the
//     target changes, which drops ours from its button manager, so the manager's button count is checked every frame and ours are registered again when it changes.
#include "menuui.h"
#include "addr.h"
#include "gamepad.h"
#include "inflight.h"
#include "keybinds.h"
#include "log.h"
#include "overlay.h"
#include "resources.h"
#include "scaleform.h"
#include "surfacemap.h"
#include "MinHook.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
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

		constexpr DWORD kTextRefreshMs = 250;   // the game rewrites button texts when it refreshes its panels and bars; texts cannot be read back, so ours are written again regularly
		constexpr int kFaultLimit = 3;   // guarded calls that may fault before the feature stops for the session

		using ShouldHandleFn = bool(__fastcall*)(void* self, const void* ev);
		using MenuTickFn = bool(__fastcall*)(void* self);

		ShouldHandleFn g_origShould = nullptr;
		MenuTickFn g_origTick = nullptr, g_origMapTick = nullptr;
		void* g_mapVtable = nullptr;               // the map menu's vtable: its per-frame function runs our bar check once more, after the menu has laid its bar out
		void* g_scannerVtable = nullptr;           // the scanner menu's vtable: how the per-frame hook recognizes it
		std::mutex g_lock;                         // the movies are not thread safe: the map frame and the scanner tick take turns
		std::atomic<bool> g_ready{ false };
		std::atomic<bool> g_failed{ false };       // the feature is off until the game restarts
		std::atomic<unsigned> g_mapHover{ 0 };      // bit i: the mouse is over our hint i on the Surface Map's bar (clicks there are ours, and must not reach the map)
		std::atomic<bool> g_buttonLive{ false };   // the Resources button is showing on the Surface Map (clicks over it are ours)
		HWND g_wnd = nullptr;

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
				LARGE_INTEGER t1, f;
				QueryPerformanceCounter(&t1);
				QueryPerformanceFrequency(&f);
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
			for (int vk : { k.panel, k.miniMap, k.cycle }) Mix(h, static_cast<std::uint64_t>(vk));
			for (const PadBind* b : { &k.pad.panel, &k.pad.miniMap, &k.pad.cycle, &k.pad.surface }) { Mix(h, b->buttons); Mix(h, b->lt); Mix(h, b->rt); }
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
			if (held && frame >= kHoldFirst && frame <= kHoldLast) s.mouseSawHeld = true;
			if (s.mouseSawHeld && !held && frame > kHoldLast) { s.mouseSawHeld = false; s.mouseWaitIdle = true; OverlayToggleSurface(); }   // holding the mouse button repeats the hold: toggle once
			if (!held && frame <= kIdleFrame) s.mouseWaitIdle = false;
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
		constexpr Hint kHints[3] = { { "ORM_Panel", "OUTPOST PANEL" }, { "ORM_Mini", "MINI MAP" }, { "ORM_Cycle", "CYCLE RESOURCES" } };

		struct BarSpec
		{
			const char* bar;      // path of the bar from the menu's root
			const char* manager;  // path of its button manager
			unsigned mask;        // which of kHints belong on this bar
			bool onMap;           // the Surface Map's bar: the cycle button's controller cap is the Surface Map button (LB), not the gameplay one
			bool backLast;        // the game's last button (BACK) is moved behind ours, so that it stays the last one on the bar
		};
		constexpr BarSpec kScannerBar{ "ButtonBar_mc", "ButtonBar_mc.MyButtonManager", 0x7, false, true };
		constexpr BarSpec kMapBar{ "ButtonHintBar_mc.HintBar_mc", "ButtonHintBar_mc.HintBar_mc.MyButtonManager", 0x4, true, true };

		struct BarState
		{
			void* menu = nullptr;
			int expect = -1;            // the bar's managed button count right after we registered ours
			std::uint64_t sig = 0;      // CapsSignature of the caps last written
			DWORD tCaps = 0;
			unsigned wanted = 0;        // WantedHints of the bar
			unsigned hover = 0;         // bit i: the mouse is over our hint i (its gray background is shown)
			int failures = 0;
			int logged = 0;
		};
		BarState g_scannerBar, g_mapBar;

		void HintCaps(const BarSpec& spec, int i, std::string& pc, std::string& pad)
		{
			const Keys& k = GetKeys();
			pc = PcCap(i == 0 ? k.panel : i == 1 ? k.miniMap : k.cycle);
			const PadBind& bind = i == 0 ? k.pad.panel : i == 1 ? k.pad.miniMap : (spec.onMap ? k.pad.surface : k.pad.cycle);
			pad = k.pad.enabled ? PadCap(bind) : std::string("-");
		}

		// Which of the hints belong on this bar (bit i): those with a key or a button. The bindings never change while the game runs, so this is worked out once per bar.
		unsigned WantedHints(const BarSpec& spec)
		{
			unsigned wanted = 0;
			for (int i = 0; i < 3; ++i) {
				std::string pc, pad;
				HintCaps(spec, i, pc, pad);
				if ((spec.mask >> i & 1) && (pc != "-" || pad != "-")) wanted |= 1u << i;   // no key and no button: nothing to tell the player
			}
			return wanted;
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

		// Each of our clips carries a marker in its tabIndex (a plain number every clip has), so the manager's list can be searched for them.
		constexpr int kHintTab = 7700;

		// Which of our buttons the bar's manager already holds (bit i for hint i). A reload of the mod or a partial rebuild by the game must not register one twice:
		// every copy takes room on the bar and pushes the others along.
		unsigned RegisteredHints(void* menu, const BarSpec& spec)
		{
			unsigned mask = 0;
			const int n = ManagedButtons(menu, spec);
			for (int index = 0; index < n && index < 32; ++index) {
				Ref item;
				if (!item.Resolve(menu, spec.manager) || !item.Item("GetButtonByIndex", index)) continue;
				const int tab = static_cast<int>(item.Num("tabIndex", -1));
				if (tab >= kHintTab && tab < kHintTab + 3) mask |= 1u << (tab - kHintTab);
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
			for (int i = 0; i < 3; ++i) {
				if (!(wanted >> i & 1) || (present >> i & 1)) continue;
				any = true;
				Obj data;
				if (!data.Create(menu, ORM_BUTTON_DATA)) return false;
				data.SetString("sButtonText", kHints[i].label);
				data.SetBool("bEnabled", true);
				data.SetBool("bVisible", true);

				Ref existing;
				if (OpenHint(existing, menu, spec, i, "")) {
					existing.SetInt("tabIndex", kHintTab + i);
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

		// The bar lays its buttons out in the order of its manager's list, so ours come after the game's, behind BACK. The list cannot be changed from outside (RemoveButton and
		// the ButtonsA array are not reachable, and adding BACK again leaves an empty slot), so the clips are moved after the layout instead: ours take BACK's place and BACK
		// goes behind them. The game lays the bar out again whenever it rebuilds it, which puts BACK back in front: this is checked every frame (two reads) and done again.
		void KeepBackLast(void* menu, const BarSpec& spec, const BarState& s, int managed)
		{
			int count = 0;
			int ids[3];
			for (int i = 0; i < 3; ++i) if (s.wanted >> i & 1) ids[count++] = i;
			const int backIndex = managed - count - 1;   // the list is [the game's buttons..., ours...] and BACK is the game's last
			if (count == 0 || backIndex < 0) return;
			Ref back, ours[3];
			if (!back.Resolve(menu, spec.manager) || !back.Item("GetButtonByIndex", backIndex)) return;
			if (static_cast<int>(back.Num("tabIndex", -1)) >= kHintTab && static_cast<int>(back.Num("tabIndex", -1)) < kHintTab + 3) return;   // not the game's
			for (int j = 0; j < count; ++j) if (!OpenHint(ours[j], menu, spec, ids[j], "")) return;
			if (back.Num("x", 0.0) > ours[0].Num("x", 0.0)) return;   // BACK is already behind ours

			Ref bar;
			Ref::Rect rb, rFirst, rLast;
			if (!bar.Resolve(menu, spec.bar) || !back.Bounds(bar.Current(), rb) || !ours[0].Bounds(bar.Current(), rFirst) || !ours[count - 1].Bounds(bar.Current(), rLast)) return;
			const double gap = rFirst.x - (rb.x + rb.width);                 // the space the bar leaves between two buttons
			const double dxOurs = rb.x - rFirst.x;                           // ours move to where BACK started
			const double dxBack = (rLast.x + rLast.width + dxOurs + gap) - rb.x;   // BACK moves behind them
			if (gap < -50.0 || gap > 200.0) return;   // not the layout we know
			for (int j = 0; j < count; ++j) ours[j].SetNum("x", ours[j].Num("x", 0.0) + dxOurs);
			back.SetNum("x", back.Num("x", 0.0) + dxBack);
		}

		// The gray hover background of the game's hint buttons starts 2.0 left of the label, ends 1.9 right of the key cap, is 40 high and 2.0 above the cap (measured
		// with getBounds on DATABASE and MISSIONS: label [-82.2 .. -5.0], cap [0 .. 36] (36 high), background [-84.2 .. 37.9]). A clip we make keeps the symbol's default
		// 100 x 25 background at a fixed place, so it is sized and placed here from the bounds of our own label and the key cap that is showing, in the button's coordinates.
		void FitBackground(void* menu, const BarSpec& spec, int i, bool padMode)
		{
			Ref clip, bg, label, cap;
			if (!OpenHint(clip, menu, spec, i, "") || !OpenHint(bg, menu, spec, i, "ButtonBackground_mc") || !OpenHint(label, menu, spec, i, "Label_mc")
				|| !OpenHint(cap, menu, spec, i, padMode ? "ConsoleButton_mc" : "PCButton_mc")) return;
			Ref::Rect labelBox, capBox, bgBox;
			if (!label.Bounds(clip.Current(), labelBox) || !cap.Bounds(clip.Current(), capBox)) return;
			const double left = labelBox.x - 2.0, right = capBox.x + capBox.width + 1.9, top = capBox.y - 2.0;
			if (right - left < 20.0 || right - left > 600.0) return;
			bg.SetNum("width", right - left);
			bg.SetNum("height", 40.0);
			if (bg.Bounds(clip.Current(), bgBox)) {   // move it so its top left corner is where it belongs
				bg.SetNum("x", bg.Num("x", 0.0) + (left - bgBox.x));
				bg.SetNum("y", bg.Num("y", 0.0) + (top - bgBox.y));
			}
		}

		// The key caps are texts of the game's button clip; its PC cap or its controller cap is shown, depending on the last input device.
		void SetBarCaps(void* menu, const BarSpec& spec, unsigned wanted, bool padMode)
		{
			for (int i = 0; i < 3; ++i) {
				if (!(wanted >> i & 1)) continue;
				std::string pc, pad;
				HintCaps(spec, i, pc, pad);
				Ref pcText, padText, pcClip, padClip;
				if (OpenHint(pcText, menu, spec, i, "PCButton_mc.ButtonInstance_mc.PCButton_tf")) pcText.SetText(pc.c_str());
				if (OpenHint(padText, menu, spec, i, "ConsoleButton_mc.ButtonInstance_mc.ConsoleButton_tf")) padText.SetText(pad.c_str());
				if (OpenHint(pcClip, menu, spec, i, "PCButton_mc")) pcClip.SetBool("visible", !padMode);
				if (OpenHint(padClip, menu, spec, i, "ConsoleButton_mc")) padClip.SetBool("visible", padMode);
				FitBackground(menu, spec, i, padMode);
			}
		}

		// The bar tells every button when the mouse is over it (IsMouseOver), and the game's own buttons answer by fading their gray background in (alpha 0.6; measured on
		// DATABASE). The class of a clip we make does not, so it is done here.
		constexpr double kHoverAlpha = 0.6;

		void UpdateHover(void* menu, const BarSpec& spec, BarState& s)
		{
			for (int i = 0; i < 3; ++i) {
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
			if (s.menu != menu) { s = BarState{ menu }; s.wanted = WantedHints(spec); }
			const int managed = ManagedButtons(menu, spec);
			if (managed < 0) return;   // the bar is not built yet: next frame

			if (managed != s.expect) {   // the game rebuilt its list (or this is a new bar): ours are not in it
				if (!RegisterHints(menu, spec, s.wanted, RegisteredHints(menu, spec))) {
					if (++s.failures >= 5) Fail("adding the hint buttons failed repeatedly");
					return;
				}
				s.failures = 0;
				s.expect = ManagedButtons(menu, spec);
				s.sig = 0;
				if (s.logged < 20) { ++s.logged; Log("menu ui: %s buttons registered (the bar now manages %d buttons)", spec.onMap ? "map" : "scanner", s.expect); }
			}
			const bool padMode = GameUsesController(menu);
			const std::uint64_t sig = CapsSignature(padMode);
			const DWORD now = GetTickCount();
			const bool capsChanged = sig != s.sig;
			if (capsChanged || now - s.tCaps >= kTextRefreshMs) {
				SetBarCaps(menu, spec, s.wanted, padMode);
				s.sig = sig;
				s.tCaps = now;
				if (capsChanged) { Ref bar; if (bar.Resolve(menu, spec.bar)) bar.Call("RefreshButtons"); }   // the buttons size their background from their texts
			}
			UpdateHover(menu, spec, s);
			if (spec.backLast) KeepBackLast(menu, spec, s, s.expect);   // expect: the count after our registration
		}

		// true while any map menu exists (it opens over the scanner: leave the scanner's movie alone from then on); looked up at most every 50 ms
		bool MapMenuExists()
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
			if (Unusable() || SurfaceMapOpen() || MapMenuExists()) return;
			std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
			if (!lock.owns_lock()) return;
			const SlowLog slow("the scanner frame", g_slowScanner);
			ServiceBar(menu, kScannerBar, g_scannerBar);
		}

		// Runs right after the map menu's own per-frame function: the game lays the hint bar out there, so the order of its buttons is put right before the frame is drawn.
		void MapBarTick(void* menu)
		{
			if (Unusable()) return;
			std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
			if (!lock.owns_lock() || menu != g_map.menu) return;
			ServiceBar(menu, kMapBar, g_mapBar);
		}

		// ===============================================================================================================================================
		// Hooks
		// ===============================================================================================================================================
		// True when the cursor is over the Resources button or the map's hint bar (the game's UI scales with the window height and is anchored at the left).
		// A left click on our hint button of the Surface Map's bar does what its key does (the cycle hint is the only one there); the click itself is refused in HookShouldHandle.
		void MapHintClick(unsigned hover)
		{
			static bool s_down = false;
			if (!g_wnd || !IsWindow(g_wnd)) g_wnd = FindWindowW(L"Starfield", nullptr);
			const bool down = g_wnd && GetForegroundWindow() == g_wnd && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
			if (down && !s_down && (hover >> 2 & 1)) MapCycleFilter();
			s_down = down;
		}

		bool OverButton()
		{
			if (!g_wnd || !IsWindow(g_wnd)) g_wnd = FindWindowW(L"Starfield", nullptr);
			RECT rc{};
			POINT pt{};
			if (!g_wnd || !GetClientRect(g_wnd, &rc) || !GetCursorPos(&pt) || !ScreenToClient(g_wnd, &pt) || rc.bottom <= 0) return false;
			const float h = static_cast<float>(rc.bottom);
			const bool resourcesButton = pt.x >= 0.1208f * h && pt.x <= 0.417f * h && pt.y >= 0.6556f * h && pt.y <= 0.7326f * h;
			// the map's hint bar (its buttons are drawn between 92 % and 95.5 % of the height, from 43 % of the width on): a click on one of its buttons must not place a marker either
			const bool hintBar = pt.y >= 0.915f * h && pt.y <= 0.965f * h && pt.x >= 0.40f * static_cast<float>(rc.right);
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
				if (vtable == g_scannerVtable) ScannerTick(self);
				else if (vtable == g_mapVtable) MapBarTick(self);   // the slot is shared when both menus use the same function
			}
			return result;
		}

		bool __fastcall HookMapTick(void* self)   // only when the map menu has a per-frame function of its own
		{
			InFlight inflight;
			const bool result = g_origMapTick(self);
			if (!g_stopping && self && *reinterpret_cast<void**>(self) == g_mapVtable) MapBarTick(self);
			return result;
		}

		bool Hook(std::uintptr_t target, void* detour, void** original)
		{
			return MH_CreateHook(reinterpret_cast<void*>(target), detour, original) == MH_OK && MH_EnableHook(reinterpret_cast<void*>(target)) == MH_OK;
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
		std::uintptr_t filter = 0;
		for (int i = 0; i < n && !filter; ++i) if (vt[i].offset == 0x10) ReadSlot(vt[i].vtable, 1, filter);
		if (!filter || !Hook(filter, reinterpret_cast<void*>(&HookShouldHandle), reinterpret_cast<void**>(&g_origShould))) {
			Log("menu ui: the map menu's input filter could not be hooked - no Resources button");
			return false;
		}

		// the scanner menu's per-frame function
		const int sn = addr::FindAllVtablesByRtti(".?AVMonocleMenu@@", vt, 16);
		std::uintptr_t tick = 0;
		for (int i = 0; i < sn && !tick; ++i) if (vt[i].offset == 0 && ReadSlot(vt[i].vtable, 9, tick)) g_scannerVtable = reinterpret_cast<void*>(vt[i].vtable);
		if (!tick || !Hook(tick, reinterpret_cast<void*>(&HookScannerTick), reinterpret_cast<void**>(&g_origTick))) {
			g_scannerVtable = nullptr;
			Log("menu ui: the scanner's per-frame function could not be hooked - no scanner hint buttons");
		}
		// the map menu's per-frame function (the same slot): the hint bar is checked there once more, after the game has laid it out
		if (tick && g_scannerVtable) {
			std::uintptr_t mapTick = 0;
			const int mn = addr::FindAllVtablesByRtti(".?AVStarMapMenu@StarMap@@", vt, 16);
			for (int i = 0; i < mn && !g_mapVtable; ++i) if (vt[i].offset == 0 && ReadSlot(vt[i].vtable, 9, mapTick)) g_mapVtable = reinterpret_cast<void*>(vt[i].vtable);
			if (g_mapVtable && mapTick != tick && !Hook(mapTick, reinterpret_cast<void*>(&HookMapTick), reinterpret_cast<void**>(&g_origMapTick))) g_mapVtable = nullptr;
			Log("menu ui: map hint bar check after the map's frame: %s", g_mapVtable ? (mapTick == tick ? "shared function" : "own function") : "not available");
		}
		g_ready = true;
		Log("menu ui: ready (map click filter%s)", g_scannerVtable ? ", scanner hint buttons" : "");
		return true;
	}

	bool MenuUiMapButtonLive() { return g_buttonLive.load(); }

	void MenuUiStop()
	{
		g_ready = false;
	}

	void MenuUiMapFrame()
	{
		if (Unusable()) return;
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
