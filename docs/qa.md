# QA checklist for pull requests

AI sessions: when a problem needed several rounds of testing, add a test for it here; the rules are in `.ai/QA-MAINTENANCE.md`.

Run this before asking for a review. You do not need every section for every change: run **section 1 and 2 always**, then the sections that match what you touched (the table below),
and say in the PR description which ones you ran and what you saw.

Sections 3 to 7 describe the game-menu buttons and controller support (`src/menuui.cpp`, `src/scaleform.*`, `src/gamepad.*`) and `.ai/SCALEFORM.md`, which arrive with the controller / menu branch; they apply as soon as that is merged.

The plugin hooks a running game, so a mistake rarely fails at build time. Most of the problems listed here were found by playing, not by compiling. Each section ends with
the failure that section exists to catch ("Seen before"), so you know what a regression looks like.

| You changed | Run sections |
|---|---|
| anything | 1, 2, 10 |
| `src/scaleform.*`, `src/menuui.cpp`, hooks, anything that calls into a game menu | 3, 4, 5 (all of them, plus 6 if the controller code is touched) |
| `src/gamepad.*`, controller keys in `src/keybinds.*` | 6, 7 |
| the squares, panel, mini map, map scanning (`src/overlay.cpp`, `src/resources.cpp`, `src/surfacemap.cpp`, `src/depthcap.cpp`) | 3, 8 |
| `.github/scripts/package.sh`, `docs/`, workflows, README | 9 |
| the Present / ExecuteCommandLists / ResizeBuffers hooks, anything that holds the game's device, queue, swapchain or GPU resources (`src/overlay.cpp`, `src/depthcap.cpp`, `src/terrainbatch.cpp`) | 11 |
| the planet map filter or its hint (`src/planetfilter.*`, the planet map code in `src/menuui.cpp`, the texture hook in `src/depthcap.cpp`) | 3, 11, 12 |

## 0. Setup

* Starfield **1.16.244** (the Address Library file for it, and SFSE, installed). A planet or moon with outposts and several resources; ideally one where you have been before and one new one.
* Build both: dev (`-DHOT_RELOAD=ON`) for day-to-day testing (F11 reloads the core while the game runs) and release (`-DHOT_RELOAD=OFF`) at the end. Both must build with **no errors and no warnings from our code**.
* Install the dev stub only with the game closed.
* Keep these open while testing: the log (`Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log`) and Event Viewer (Windows Logs > Application > "Application Error").
* Test at your normal resolution, then once at another resolution or aspect ratio (the menu code positions things from the window height).
* Start from a save where the scanner works (you can open it and scan).

## 1. Smoke test (every PR)

1. Start the game, load a save on a planet. The log shows the startup lines (`hooks installed`, `menu ui: ready ...`) and the `self-test` lines all resolve. No line starting `fault` or `menu movie:`.
2. Walk around; the Outpost Resources panel (F1 by default) and the mini map (F2) toggle and show the resource list for the area.
3. Open the Surface Map (G). The colored squares appear; holding F1 switches them off and on; the legend and "Nearest to you" box are there.
4. Close the map, leave the game from the main menu. The game exits normally (no crash on exit, no hang).
5. At the end of the session: the log has no `faulted repeatedly` line and Event Viewer has no new "Application Error" for Starfield.exe.

Seen before: a build that compiled and started fine but crashed the first time the scanner was opened.

## 2. Hot reload and installs

Only needed for dev tooling changes, but cheap:

* Press F11 several times (also with the Surface Map open and with the scanner open). The core stops cleanly (`core stopped cleanly`), reloads, and the UI looks identical afterwards.
* After 5 reloads on the Surface Map the hint bar is the same width and has exactly one "CYCLE RESOURCES".

Seen before: every F11 added another copy of our button to the hint bar and pushed the rest of the bar sideways.

## 3. Crash and corruption regression (any change near the menu code)

This code calls into the game's Scaleform menus. Corrupting memory there does not crash at once; the game dies seconds later in unrelated code. Do **all** of these, in one session, and read the log and Event Viewer after:

1. **Scanner open and close fast:** press the scanner key 20 times in a row, as quickly as you can.
2. **Scanner to map and back:** open the scanner, press G (Surface Map) while it is open, close the map, open the scanner again. Repeat 5 times.
3. **Map from normal play** (no scanner first), then close.
4. **Idle scanner:** open the scanner and do not touch the mouse for 30 seconds. The hint buttons must appear without any mouse movement.
5. **Change targets in the scanner:** look at a plant, a rock, the ground, a door, a creature. The extra hint buttons stay put and do not flicker or disappear.
6. **Load a save, change planet / fast travel, open map and scanner** on the new planet.
7. **F11 reload** with the map open and with the scanner open.
8. **Leave the map open for a minute**, scroll the mouse wheel, pan, open the planet map (the same menu) and come back to the Surface Map.

Pass criteria for all of them: no crash, no freeze, no `fault:` / `menu movie:` / `faulted repeatedly` line in the log, no new Event Viewer entry. If the game dies, **do not just retry**: note the exception code and offset from Event Viewer
(`0xC0000409` means a local buffer was overwritten, `0xC0000005` an access violation) and the last 20 log lines, and read `.ai/SCALEFORM.md` (it describes how to read a crash dump).

Code review points for the same change (look for these in the diff):
* A managed `GFx::Value` is never copied, stored in a container, returned by value or moved after the game filled it in. It is filled in place and released in place.
* No string value is read back from a menu.
* No call into a menu from the render (Present) hook. Menu work runs on the game's own threads, under the one lock, with `try_lock`.
* Every new call into the game goes through a `__try` guard in `src/scaleform.cpp`.

Seen before: bursts of access violations at one address in `Starfield.exe` (`ObjectRelease`); `0xC0000409` stack-cookie crashes in our own helper; an instruction pointer pointing at the stack after a menu change; the game freezing/crashing when the Surface Map was opened from the scanner; menu features silently stopping for the rest of the session after a few faults.

## 4. Surface Map UI

Open the Surface Map on a planet that has resources.

* **Resources button (left panel):** the game's own beige/gold hold button is visible under the info panel, with the panel's key on its cap (F1 by default) and the label **SHOW RESOURCES** when the squares are off, **HIDE RESOURCES** when they are on.
* The label and the key cap are still right **10 seconds later** and after changing planet or screen (the game rewrites its texts when it refreshes the panel; ours must be written again).
* **Toggling:** hold the mouse button on it until it fills: the squares switch and the label changes at once. Holding F1 switches the squares and the button follows (gold when on, beige when off). Tapping F1 does nothing; Num. cycles the resource on each press. A short click that does not fill it does nothing.
* **Same binding for both:** set `surface_cycle=F1`: on the map a tap of F1 cycles and a hold shows / hides. With `surface_cycle` different from `surface`, a press of it cycles at once and holding it does not hide anything. Repeat on the controller with `pad_surface_cycle=LB` (tap / hold on LB). Without the line: L3 cycles; with `pad_surface=X` and no `pad_surface_cycle` line, X taps to cycle and holds to show / hide.
* **Surface Map key and hold time:** set `surface=F6` and `hold_ms=1500`: holding F6 shows and hides as above, the hold takes about 1.5 s, the button cap shows F6, and F1 does nothing on the map (it still toggles the panel elsewhere). The controller hold time is unaffected.
* **No map marker from the button:** clicking or holding on the button does not place a map marker and does not open the "replace / remove marker" prompt. Clicking elsewhere on the map still places a marker as normal.
* **Hint bar entry "CYCLE RESOURCES":** one entry, shows the cycle key (or L3 when the controller was used last). Scrolling the mouse wheel to zoom does **not** make it flash. Clicking it cycles once without zooming or placing a marker.
* **Native controls:** CYCLE RESOURCES appears once beside the game controls, with no BIOMES or LAT/LON buttons. On the map bar, verify Back stays last. Click each plugin control, switch input devices, reopen prompts and test Back again. No top hint strip. At the information panel bottom, check the lines Toggle Biomes, Toggle Latitude/Longitude and Toggle Color Palette show the configured keys (an unbound one has no line), the panel background covers them, and verify F5 updates all resource colors.
* **Biome legend:** F3 toggles visible biome swatches in the top-right panel. The player biome remains there. Verify names, changing visibility on pan, and matching tint colors.
* **Hover look:** hover the mouse over "CYCLE RESOURCES" and over DATABASE next to it. Both show a gray rectangle that fits the text and the key cap and is vertically centered on them. Moving away removes it.
* **Cycling:** the cycle key changes the displayed resource on the very next frame (no half-second delay), and the "Nearest to you" box and legend follow.
* **Squares and the panel:** no colored squares are drawn over the info panel, including over the button, at any zoom or pan. Check at two resolutions.
* A moon or planet **with** and **without** traits / with a tall and a short info panel: the button and panel still line up.
* Opening and closing the map repeatedly: the button is there every time, never stuck half-filled.
* **Planet map** (the other screen of the same menu): see section 12 (it has one hint of its own; the Surface Map hints above must not show there).

Seen before: the button text reverting to "SCAN [R]" and the hint to "[MOUSEWHEELUP]"; the hint flashing while scrolling; a gray hover area that was tiny, missing, shifted to the right or too low; squares peeking out from under the tall panel; the first click on the button placing a marker; a half-second delay when cycling resources.

## 5. Scanner hint buttons

Open the scanner.

* "OUTPOST PANEL", "MINI MAP" and "CYCLE RESOURCES" appear in the scanner's button bar **on the first frame** (no mouse movement needed), with the right key caps (for example F1, F2, NUM.). The default "A KEY" cap is never visible, not even briefly, and the PC cap and the controller cap never show on top of each other.
* They stay after looking at different targets and after pressing scan.
* Close and reopen quickly many times: never two copies, never missing.
* After F11 there is still exactly one of each.
* A key bound to `none` removes that button (and a button whose key and pad binding are both none).
* Hover gray works on these too.
* Press a controller button, then a keyboard key: the caps switch between controller and keyboard glyphs.

Seen before: buttons that only appeared after the mouse moved, buttons that only appeared while closing the scanner, buttons that vanished whenever the target changed, and a doubled cap ("A KEY" with the controller glyph on top).

## 6. Controller (needs a gamepad)

With the scanner open and nothing else on screen: LT toggles the Outpost panel, RT the mini map, D-pad up/down zoom the mini map, L3 cycles the resource. Check all of these do **not** also do something else (no weapon fire, no scanner zoom).

* Outside the scanner (normal gameplay) the mod ignores LT / RT / D-pad / L3. With any other menu open it ignores them too.
* On the Surface Map: a press of L3 cycles the resource; holding LB (500 ms by default) fills the Resources button and toggles the squares; releasing early does nothing and plays the release animation.
* Biome tint, palette and lat/lon do nothing on the pad until bound. Bind each: biome and palette work while scanning and on the Surface Map, lat/lon on the Surface Map.
* The Surface Map's cycle hint shows L3; the scanner's hints show LT, RT, L3 when the pad was the last device.
* Unplug and replug the pad: no phantom toggle on reconnect. Alt-tab away and back: nothing fires.
* A trigger held down does not fire twice.
* `pad_enabled=0` turns all of it off; `pad_require_scanner=0` allows the gameplay actions outside the scanner.
* Not testable by most people, so say so in the PR instead: DualSense (`pad_labels=playstation` shows L1/R1/L2/R2 in the hints), Steam Input remapping, the Game Pass build.

## 7. Settings (`controls.ini`)

* A **new** install writes the default file including the `pad_*` keys. An **existing** file is never rewritten: remove nothing, add nothing.
* A bad value (`pad_panel=banana`) keeps that key's default and logs one line; the rest of the file still applies.
* Changing a key and restarting changes the key cap on every hint and button that shows it.
* Combinations work (`LB+A`), longer combinations win over shorter ones, `none` unbinds.
* **Migration from old versions** (game closed): in `Documents\My Games\Starfield\SFSE\OutpostResourceMap` create an empty `planet_5.dat`, and put `VerboseLogs=1` plus `log=1` in `settings.ini` next to your other values. Start the game. **The `.dat` file is gone**, `settings.ini` is rewritten with `LogLevel=Debug` and no `VerboseLogs`/`log` lines, every other value is unchanged, and the log shows two `migration:` lines. A second start prints no `migration:` lines. Other files in the folder (`controls.ini`) are untouched.
* **Log size limit:** set `LogMaxSizeMB=1` and `LogLevel=Trace`, start the game and play for a few minutes. `OutpostResourceMap.log` never grows far past 1 MB; when it fills, `OutpostResourceMap.old.log` appears (about 1 MB) and the log starts again with a short file. Starting the game with an existing log over the limit moves it to `.old.log` first. `LogMaxSizeMB=0` or `abc` keeps the default of 10 and logs a warning.

### OSF Settings menu (needs OSF Settings installed)
* The menu has an "Outpost Resource Map" page showing the values of the two ini files. The log says "osf: settings page added to OSF Settings".
* Rebind a key and a controller action in the menu, close it: the new one works at once, the old one does nothing, and the key caps on the scanner bar, Surface Map button and hint bar show it. Set a key to unbound: its hint goes away.
* Binding a key or button does not also trigger that action.
* The sidebar has one "Keyboard" and one "Controller" section with headings per screen. Change a gameplay binding (cycle, biome tint, palette): the Surface Map and planet map rows keep their old value, and each works only on its own screen. Change a Surface Map or planet map binding: the gameplay row keeps its value, the page does not jump or lose the selection, and rows for different screens that share a key are not reported as key conflicts. With `resourceColors` at F4, the Surface Map palette is F5, and F4 there toggles only latitude/longitude. The Surface Map sections list Biome Tint, Latitude/Longitude, then Color Palette.
* Only the changed lines of `controls.ini` differ afterwards; comments and your own lines are unchanged. Restart the game: the changes are still there.
* Change text size, a ring radius and a ring color: visible at once, and saved in `settings.ini`. A bad color is refused.
* Press F3, F4 or F5 in game, then open the page: the switch shows the new state.
* Edit a file by hand with a custom controller combination (for example `pad_panel=X+Y+Back`): the page shows "Custom", and changing another setting keeps that line.
* Without OSF Settings the mod behaves as before. In the dev build, reload with F11 with OSF Settings installed: the page stays and still works, no crash.

## 8. Squares, panel, mini map, performance

* A planet visited for the first time scans from scratch: the log shows the first scan passes complete and the squares fill in. No resources are listed that are not there (compare with the game's own scanner).
* Squares sit on the ground (not floating or under it) at several zoom levels; the level of detail switches cleanly with zoom.
* While scanning, close and immediately reopen the Surface Map. Hold still for 20 seconds, then pan to the edge and back. **Squares stay aligned** while depth recovers. With `LogLevel=Debug`, check that deferred candidates do not replace terrain and that valid captures resume. Repeat after travel and check for old terrain.
* Move the Surface Map cursor across a ridge and toward unscanned edges. Both rings should follow the relief without spikes or a visible seam. Check that sparse rings fall back to a complete flat circle, recover over known ground, hide under prompts and keep their configured colors. Compare the unchanged mini map.
* Start with a fresh configuration and a loaded beacon radius greater than 150 m. Check a single matching white circle (ringColor) and a resource beyond 150 m on both reports. Repeat with manual 150/400 m, reversed, equal and disabled rings. Check a shared resource appears once and the divider is present only for exclusive outer hits. Verify partial scans update.
* Restart with LogLevel=Info and Debug at the same save, view and settings. Compare layering at 5120x1440 and 2560x1440, including first open, prompts, POIs, lower controls and resize. Check for one pre-UI draw and no missing or doubled terrain. Check coordinates with F4.
* Time the initial coarse and fine passes separately. After settling, compare 30 seconds each with overlay off, stationary, moving the cursor, rotating and panning. Repeat with the mini map. Record FPS and frame times. Inspect surface redraw summary for idle rebuilds and cell refreshes. With `LogLevel=Debug`, compare overlay CPU wait, UI and submit times separately from the game FPS counter.
* **Squares after a long session:** load a save, travel to another planet, play for a few minutes, then open the Surface Map for the first time. The squares appear within a few seconds. With `LogLevel=Debug`, `depth height: using the ... depth buffer` follows the open closely and `candidate ... deferred` lines stop. Seen before: the squares took a minute or never appeared because the texture holding the terrain was no longer tracked.
* **Video memory:** note the game's video memory use (Task Manager, Performance, GPU), travel between planets and change the resolution a few times, and return to the first planet and resolution. It settles near where it started. With `LogLevel=Debug`, `depth tracking: released N texture(s)` or `letting go of N older texture(s)` appears.
* A still Surface Map is cheap: the frame rate does not drop while nothing moves.
* Compare the frame rate on the Surface Map with the mod unloaded and loaded. No `took ... ms` lines in the log.
* Set `fontSize` in settings.ini to 13 (default), 26 and 8, then restart. At 13 nothing looks different from before. At 26 the Outpost Resources panel, mini map frame and text, the upper-right legend, Build at the + panel and scale bar are all twice as large with backgrounds that still fit their text and no overlap; the mini map square keeps its size. Zero, negative or text values fall back to 13.
* The in-game HUD never disappears or flickers while the mod is loaded (a debug dump of the HUD once made the whole HUD vanish: dev-only dumpers must never dump the HUD menu).

Seen before: squares scattered across the screen after a quick reopen.

## 9. Packaging and release (only if you touched these)

* Release build compiles with no warnings. The zip contains exactly what is described in `README.md` (one `Data` folder, forward-slash paths, licenses present), and Mod Organizer 2 installs it without a warning.
* The version is written only in the `VERSION` file; the release note `release-notes/<version>.md` exists and matches it.
* The README and `docs/nexus-page.md` describe the behavior as it is now (button names, keys, the controller table, the `pad_*` keys). Screenshots in them still match.
* No test data, no screenshots larger than 8 MB (the Nexus image limit).
* **Pre-releases** (`.github/workflows/prerelease.yml`): Actions tab > Pre-release > Run workflow. A GitHub pre-release appears (not marked Latest), the nightly file under Optional on Nexus gets a new version named `Outpost Resource Map Nightly <version>`, and the main file, its version and the latest GitHub release are unchanged.
* **A push to `main` runs the release workflow** (build, GitHub release, Nexus upload): never push to `main` yourself; open a PR from a branch.

## 10. Hygiene (every PR)

* No extracted game files (SWFs, BA2 contents, dumps) and no decompiled code in the repo. Research notes stay out of git.
* No personal data in commits: use a noreply commit identity, and check the diff for local paths, user names and email addresses.
* New code follows the existing style (tabs, braces on the same line as in the file, American spelling in text).
* Documentation updated when behavior changed: `.ai/NOTES.md` for findings and design, `.ai/PORTABILITY.md` for new Address Library IDs or offsets, `.ai/SCALEFORM.md` for anything learned about the menu movies.
* New game-facing IDs or offsets are verified by a `self-test` line and degrade gracefully (a missing function turns that feature off with one log line, never a crash) on other game versions.

## 11. Display mode and graphics settings changes (anything that holds the game's GPU objects)

A display mode change (borderless to windowed) makes the game replace its swapchain and rebuild its renderer (a debugger prints `D3D12: Removing Device.`). The overlay owns objects built on the old device, queue and swapchain; if it keeps using them the game crashes in its own Scaleform renderer (a null write inside `Starfield.exe`, with no frame of ours on the stack).

1. At the main menu, in the game settings, change the display mode from borderless to windowed (framed), apply it, then change it back. The game keeps running both times.
2. The log shows `overlay: device or swapchain replaced (...)`, then `overlay: startup probe ...` and `overlay: ImGui initialised`, for each change. A `resize probe` line alone (the swapchain was only resized) is also fine.
3. Load a save on a planet and repeat step 1 if the game allows it there. Check that the panel (F1), the mini map (F2) and the Surface Map (G) all draw again at the right size and position.
4. Change the resolution and the upscaler setting once each, then press F11 once. No crash, no `overlay: ... disabled` line.
5. Frame generation (FSR 3 and the other upscalers; the game then presents on its own high-priority queue): switch it on and off a few times. The log shows `overlay: using swapchain direct queue ...` after each swapchain replacement, `overlay: captured scene direct queue ...` once per replacement when the game renders on a separate queue, and the panel (F1), mini map (F2) and Surface Map (G) draw steadily without flicker. Then unload with F11 (dev build): no crash.
6. DLSS frame generation: with the mod enabled, turn frame generation on and off several times, also switch DLSS off, both at the main menu and on a planet. The game keeps running. The log shows `overlay: the game is creating a swapchain on its window, released the back buffers of the old one`, then `device or swapchain replaced` and `ImGui initialised`.
7. With frame generation on, open the Surface Map. The squares appear and sit on the ground; the log has `depth copies follow the Surface Map composite pass` and no `composite pass was not submitted within 250 ms` line.
8. With a `dxgi.dll` in the game folder (OptiScaler or ReShade), repeat steps 1 and 6. With OptiScaler's DLSS frame generation on: the game starts, the log shows `is presented through wrapper`, and it keeps running through several frame generation toggles and display mode changes.

Pass criteria: no crash, no freeze, no new Event Viewer "Application Error", no `overlay: ... disabled` line.

If the game dies it may leave no Windows crash report and no dump (the game's own crash handler can swallow it, and the mod's log simply ends). Attach WinDbg before changing the setting (`windbgx -pn Starfield.exe`, then `g`; read the stack when it stops), or log first-chance exceptions with a vectored exception handler in a dev build. `.ai/SCALEFORM.md` explains how to read a dump.

Seen before: a crash when frame generation was switched, the log ending at a `resize probe` line, because the mod still held the old swapchain's back buffers. Also seen before: the game crashed every time the display mode was changed in the settings, with no Windows crash report and no dump, and the mod's log ended with no error line. The first guess, the swapchain resize hook, was wrong: the hook never ran, because the game replaced the swapchain instead of resizing it.

## 12. Planet map resource filter and its hint (`src/planetfilter.*`, the planet map part of `src/menuui.cpp`)

The planet map is the globe you see after Tab > Star Map > a body. Turn its resource view on (the game's own RESOURCES button) on a body whose resources have been scanned, so the globe is coloured.

1. **Cycling:** press the cycle key (Num. by default) or click the "CYCLE RESOURCES" hint in the bottom bar. The globe shows one resource at a time, in the order of the chips in the left panel, then all of them again. With a controller, the cycle button (L3) does the same.
2. **Hint bar:** the planet map's bar shows the game's buttons, then **only** "CYCLE RESOURCES", then BACK last. Go to the Surface Map (G): its cycle hint (CYCLE RESOURCES) appears, with no BIOMES or LAT/LON. Go back to the planet map: only the cycle hint stays, with the planet map's key. Repeat several times, with the mouse and with the controller.
3. **Same body again:** close the planet map and open it again for the same body: the selection is kept. Open another body: everything is shown again.
4. **Not the planet you are standing on:** do all of the above for a body you have never visited.
5. **At the default log level:** set `LogLevel=Info` (restart the game), repeat step 1.
6. **Left alone:** the game's own RESOURCES / HIDE button, the other hint buttons, and a click on the globe still work. A click on our hint does not select anything on the map.
7. **Release:** close the map, wait a few seconds, quit to the desktop from the main menu: the game exits normally. F11 (dev build) with the planet map open and again with it closed: no crash, and exactly one cycle hint afterwards.
8. **Log:** `planet filter: pass hook installed` at start, and for each map `planet filter: N resource(s) on this planet map` with one colour line per resource. No `planet filter: ... faulted` or `menu movie:` line.

Pass criteria: no crash, no freeze, no stray colours left on the globe after "all", no `menu movie:` / `faulted repeatedly` line.

Seen before: the filter did nothing with `VerboseLogs=0` (the textures were only tracked when verbose logging was on; the setting is now `LogLevel`); the controller button did nothing on the planet map because the Tab menu is open beneath it and counted as a menu over the map; the Surface Map's hints stayed on the planet map's bar (the bar is shared and nothing kept it while only the planet map was up); the first filter tests changed nothing because the roles of the game's textures were guessed the wrong way round, and one test hook on the game's resource-map pass left the Surface Map's cycling dead until it was removed.

## PR description template

```
What changed:
Why:
Sections run: (for example 1, 3, 4, 5)
Game version / resolution / input device:
What I saw (log excerpt, screenshots, Event Viewer if anything):
Not tested (and why):
```

## Known failure modes at a glance

| What you see | Where to look first |
|---|---|
| Game dies a few seconds after a menu change, no log line | Event Viewer exception code; `.ai/SCALEFORM.md` (a managed value copied or a string read) |
| `menu movie: <call> faulted` in the log | the call named in the line; a guard caught a fault inside the game's menu code |
| `faulted repeatedly` | the menu features are off for the session; find the first `menu movie:` line before it |
| Our text reverts to the game's ("SCAN [R]") | the periodic text refresh (`kTextRefreshMs`) is not running |
| Bar grows or buttons shift after F11 | registration marker (`tabIndex`) check before registering |
| Buttons only appear on mouse movement | the trigger is an event hook, not the per-frame function |
| Hover gray missing, tiny or misplaced | `FitBackground` / `UpdateHover` in `src/menuui.cpp` |
| Resource change shows a moment late | the map revision is not bumped on the cycle |
| Squares scatter after reopening | Check depth measurements and deferred candidates in src/depthcap.cpp (ProcessJob) |
| Game dies right after a display mode / graphics setting change, no crash report | `ResetForNewDevice` and the swapchain check at the top of `PresentFrame` in `src/overlay.cpp`; attach a debugger (section 11) |
| Squares over the info panel | the cull rectangle in `src/overlay.cpp` is shorter than the panel |
| The planet map's cycle hint shows the Surface Map's key or button | `HideUnwantedHints` and the `BarSpec` change in `ServiceBar` (`src/menuui.cpp`); the map menu's per-frame hook (`PlanetMapTick`) is not running |
| Planet map: cycling does nothing | the log: no `planet filter: N resource(s)` line means the pass hook is off (`PassTarget` in `src/planetfilter.cpp`: wrong game version?) or the textures were not tracked (`NoteTexture`); `LogLevel` must not matter |
| Planet map: the globe keeps stale colours or flickers after cycling | resource states in `Capture` / `Rewrite` (`src/planetfilter.cpp`); `.ai/NOTES.md`, "Planet map resource filter" |
