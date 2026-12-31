# Findings (Starfield 1.16.244)

All addresses are RVAs from the `Starfield.exe` image base. They are specific to this build.

## Address Library / CommonLibSF
- The installed Address Library is **format 5**: a flat array of u32 offsets indexed by ID, 0x60-byte header.
- CommonLibSF's IDs (vtables, singletons) are **stale for this build** - they resolve to unrelated data. Find things from the exe itself
  (RTTI type descriptors -> COL -> vtable, string cross-references, `.pdata` function table).

## Resource lookup ("what is at this coordinate")
- Global world object `G` at `0x5FD9C30`: `G+0x80` = current planet id, `G+0x130` = resource-vein manager.
- `0x79DF70  queryAt(mgr, const float* pos, Vec* out)` appends `BGSResource*` for that spot (out = {begin,end,cap}, 8-byte entries).
- Free the out buffer with `0x31A780(unused, begin)`.
- `0x7BCBD0  getPlanet(ref, int* planetId, int* other)`.
- `BGSResource`: formID `+0x28`, editor-id pool string pointer `+0xB0`. Editor ids look like `ResInorgCommonNickel`.
- Player position is at `player+0x8C` (x, y, z in metres, 1 unit = 1 m). The player object is read from a global (Address Library id 883420, `addr::PlayerPointer`), which
  is null until a game is loaded; each read checks that the object has the `PlayerCharacter` vtable and formID (`+0x28`) `0x14`. Nothing is searched for.
- Vein data only exists for a window (~7 km across) around the player that the game loads gradually; elsewhere the query returns nothing.
  An "empty" cell is therefore only trustworthy inside areas where resources were seen.

## Surface Map camera
- `StarMap::SurfaceMapState` vtable `0x4C99A00`; per-frame update is vtable slot 4 = `0x16DA0B0(this, ?, float dt)` - hooked to capture `this`.
- Controller fields: pitch `+0x8F0`, yaw `+0x8F4`, zoom range `+0x8F8/+0x8FC`, zoom position `+0x900`.
- Camera parameter object = `*(this+0x78)`: target `+0x30` (x,y,z), camera position `+0x50`, distance `+0x64`, FOV `+0xB0` (stored 35).
  Camera sits `dist` away at 45 degrees pitch looking along +y. Measured in game: **60 degrees horizontal** (= ~36 vertical on 16:9) projects correctly.
- The map target uses the same world coordinates as the player.
- The live camera object is `*(params+0x20)` (a NiCamera): position at `+0x70`, and four 4-float rows at `+0x180`: x_clip, y_clip, depth, w.
  Row 0 [0] = 1/tan(hfov/2) (1.7321 = 60 degrees horizontal). Row 3 = view-space depth (unit forward vector, constant). Row 2 = lambda*row3 + mu.
- Stored depth (the main depth+stencil buffer, format R32G8X24_TYPELESS, half-res copy 1280x720 is complete) is `d = (1 - lambda) - mu / zview`,
  so `zview = -mu / (d - (1 - lambda))`. World position follows by inverting [row0; row1; row3]. Checked in game: predicted vs measured depth at the
  map target agree within 1%.
- The depth buffer always covers the whole screen. Empty space beyond the terrain is *not* zero depth - the game draws dark geometry there - so the
  visible edge cannot be found from depth.
- Visible terrain = the rectangle the camera is clamped to: bounds = (centreCell -/+ K) * 100 -/+ margin, with the centre cell ints at
  `*(base+0x5E716F8)+0x130/+0x134` (fallback `+0xC4/+0xC8`), K int at `base+0x5F2ACE0`, margin float at `base+0x5F2AD00` (K=36, margin 40 on Zamka).
  Confirmed visually: it lies exactly on the edge of the drawn terrain.

## Things that did not work
- The surface map's planet-wide resource layer is generated on the GPU (render-graph passes, 1024x1024 textures, unnamed); copying
  arbitrary textures back gives aliased leftovers.
- No usable per-point terrain-height function was found (`ExportTerrainHeightMap` is a stub in release); heights come from the depth buffer instead.

## Gotchas
- Ghidra 12.2 needs JDK 25+; headless heap comes from `GHIDRA_HEADLESS_MAXMEM`, not `launch.properties`.
- Do not run full Ghidra auto-analysis on `Starfield.exe` (runs out of memory even at 24 GB); import with `-noanalysis` and decompile single functions.
- Windows Smart App Control blocks unsigned plugin DLLs.

## Outpost placement rules (research, from Starfield.esm and the exe)
- Beacon build circle: actor value `OutpostBuildAreaRadius` (AVIF 0x63FC5) on `OutpostBeaconActivator` (0x2C60E9) = **150 m**. (Other activators: player house / FC07 outpost = 250.)
- `WorkshopRestrictedBuildRadius` (AVIF 0x6CA31) is **not** an area rule: it is a spacing of 15-50 m set on extractors/harvesters and wind turbines.
- Planet-wide gates: `OutpostAllowPlacementConditions` (CNDF 0x2DFD42) = four Planetary Habitation skill checks against temperature, pressure, atmosphere and gravity.
- Keyword `OutpostPreventPlacement` (KYWD 0x6902E, bound by default object `OutpostNoPlacementKeyword_DO`) is on 13 LCTN records: the big cities/settlements
  (New Atlantis, Akila, Cydonia, Neon, Hope Town, Kreet, New Homestead, Azure Brook Farms, Paradiso, Gagarin, Eleos Retreat, New Atlantis UC distribution).
- Engine placement result messages (game settings): PLACEMENT_RESTRICTED_AREA, RADIUS_OVERLAP, PLACEMENT_OVERLAPS_WORKSHOP, OUTSIDE_BUILD_AREA,
  OUTSIDE_PLAYABLE_AREA, IN_WATER / NOT_IN_WATER, TERRAIN_ONLY, FLOATING, INTERSECTING, sWorkshopOutpostPlacementError. Community sources say no outpost
  within about 500 m of an existing location (unverified).
- Not found: the engine function that evaluates these, or the runtime list of workshops/locations with positions. Two stack-sampling traces
  (research scripts, not part of this repo) only showed generic update chains. The Papyrus scripts contain no placement rule.

## Structure offsets (src/offsets.h)
Every game-structure offset the mod reads is a named constant in `src/offsets.h` with its source:
- Confirmed by CommonLibSF (Starfield-Reverse-Engineering/CommonLibSF, `main`): `TESForm::formID // 28`, `TESObjectREFR::data // 80` (angle 0x00, location 0x0C -> rotation z 0x88, position 0x8C),
  `parentCell // B0`, `BGSResource::formEditorID // A8` (editor-id string pointer 0xB0). These also match what was measured in game.
- Found by reverse engineering (not in CommonLibSF): the string-pool entry, the world service `G` (+0x80 planet, +0x130 resource manager), the Surface Map
  controller/camera objects, and the NiAVObject world transform (+0x80).
The Address Library has no entries for field offsets; they are validated at run time instead.

## Resource map (src/resources.cpp)
- Source: the engine's own "which resources are at this point" query, one call per cell (about 10 us each), run on the game thread inside a small per-frame budget.
- Two grids per planet, **in memory only** (nothing is saved to disk, so the map cannot go stale; it is rebuilt after a game load, a planet change, a loading screen / fast travel or a hot reload):
  - **coarse**: 32 m cells out to 5 km around the player, every cell probed once. Gives a complete map within seconds.
  - **fine**: 8 m cells around the player (1 km) or around what the Surface Map looks at (up to 2.6 km). Where the fine grid has scanned, it replaces the coarse cells on screen.
- The fine layer asks again about the cells within 160 m of its centre on every pass and replaces them by the live answer; everything else is probed once and kept (empty cells are re-checked while a layer is settling, below), so revisiting an area costs nothing.
- The scan works in 0.5 ms slices and releases the map lock between them, so the render thread never waits for a whole frame's budget.
- Memory: coarse is about 76k cells and fine at most about 330k cells (8 bytes each, allocated in 64 x 64 chunks); both are freed on a planet change.
- Depth-buffer terrain heights (src/depthcap.cpp) are kept separately. The mod holds references to at most 64 depth textures (and 256 MB of committed ones) so a candidate is still there when the Surface Map is opened; see "Held depth textures and the swapchain".

## Drawing the resource squares on the Surface Map (src/overlay.cpp, src/depthcap.cpp)
- Each square is placed on the terrain with a height taken from the scene depth buffer (read back every ~66 ms while the view changes, every 400 ms initially and every three seconds once settled).
  `TerrainHeightRobust` replaces a height that is more than 12 m off the median of its neighbours for resource squares. Surface rings require supported terrain samples and reject discontinuities before projection.
- The game has no per-point terrain height function, so a square can only be placed where the Surface Map camera has seen the ground.
- Squares are not depth-tested by the overlay, so a square with a slightly low height used to appear "inside" a hill as a stray dot. `DepthHidden` fixes that
  the way a renderer would: the newest depth capture is kept (`DepthView`, together with the view-projection it was rendered with); a square whose
  centre lies clearly behind the surface in that capture (tolerance max(6 m, 1.2 % of its distance), whole 3 x 3 pixel neighbourhood) is skipped.
  This also hides squares behind ridges.
- Tried and dropped: wider hole filling of the height grid, hiding a coarse square only once all its fine cells are scanned, rejecting cells whose depth
  samples disagree (rejected far too many valid cells on slopes), and only replacing a known height after a second reading.

### Surface Map frame cost
- The renderer retains finished quads until the view, map data or depth changes. Use overlay CPU and surface redraw summary to separate frame fence waits, UI work, submission and rebuilds. Actual FPS requires an in-game measurement.
- While the view moves, a rebuild culls squares that are clearly off screen first, then looks up heights and tests visibility.
- Level of detail follows the zoom: coarse squares (drawn as 2 x 2 pieces of 16 m, each with its own height and visibility test) from the 250 m scale-bar step up, fine squares closer in.
  The fine scan is paused while the coarse view is shown. Joining neighbouring squares into one quad only happens while they are narrower than 7 px.
- RGBA8 terrain uses an instanced draw. Fallback quads are written straight into the ImGui draw list (`PrimReserve` / `PrimWriteVtx`); `AddQuadFilled` would add an anti-aliasing fringe to every square.
- Tried and dropped: a height at each corner of a coarse square (the corners sit where heights are unreliable, so squares twisted into spikes).

### Data that arrives late (src/resources.cpp, `Layer::settling`)
- The game loads its resource data gradually in the first minute after a load. A cell probed early can answer "nothing" and be wrong a moment later;
  keeping that answer left whole parts of the map empty (reproducible when the player starts near an edge of the terrain). A reload minutes later found them all.
- While a layer is `settling` (at a planet start, and again when the Surface Map is opened more than a minute after the last settling ended) the cells that came back
  empty are asked again in extra passes 8 s apart, until two passes in a row find no new resources. The log says how many cells changed.
- While the Surface Map is open the coarse scan is centred on the terrain square (from the camera bounds) and reaches its corners; otherwise it is a 5 km disc around the player.

### Fast travel on the same planet
- After a loading screen the game re-centres its world coordinates on the new landing spot even when the planet is the same (the player is at about (60, 12) after every load).
  Everything keyed by world coordinates - the map cells and the depth-derived terrain heights - is then wrong, and the planet id alone does not tell.
- `Step()` therefore runs the scan's own "is the player on a planet surface?" check (`Prepare`) every 250 ms even when nothing is shown; a failure sets `g_worldGone`,
  and the next map use clears the layers and the registry (`LoadGrid`, `MapGeneration()` changes) and the height grid is wiped through that generation counter.
  Watching only for the planet number dropping to 0 is not enough: it stays non-zero during fast travel.

## Hiding over game menus
The game's UI object (Address Library id 937580, `addr::UiGlobal`) keeps an array of the menus that are up (count at +0x430, element pointer at +0x438).
In plain gameplay it holds `HUDMenu` and `HUDMessagesMenu` (plus `MonocleMenu` in the scanner view). Every full menu adds `CursorMenu` and its own entry
(`DataMenu` for Tab, `PauseMenu` for Escape, `StarMapMenu` for the map, a fader/loading menu while loading). The class name of each entry is read from
its RTTI (vtable, then the complete object locator, then the type descriptor), so no per-menu address is needed.
- Any menu outside the HUD set: the panel, the mini map and their scanning stop until it closes.
- On the Surface Map only the map's own menu and the cursor are expected; anything else (the fast-travel prompt) keeps the squares but leaves the
  prompt's area free, hides the base circle and cross, and freezes the "Build at the +" point.
- The panel and mini map are restored from `settings.ini` as before; they are only hidden while a menu or loading screen is up.

## Mini map heading (the live camera)
The mini map turns with the camera the player sees. That camera is one NiCamera that the game uses in every view (first person, third person, vehicles,
ships), reached without any search: the PlayerCamera singleton (Address Library id 937788, `addr::PlayerCamera`) -> `cameraRoot` (+0x08, an NiNode) -> its
NiCamera child (matched by the RTTI vtable) -> world transform at +0x80, whose first rotation row is the view direction (`atan2(x, y)` is the heading).
- The NiNode child array is found structurally (the first pointer array in the node, +0x100..+0x200, whose entries name the node as their parent at +0x38),
  because two other Starfield plugins disagree on its documented offset. The offset found is logged once.
- The camera is cached and re-checked on every call (vtable and parent still match); after a load the walk simply runs again, at most four times a second.
- Nothing is hooked and no memory is scanned. When a step fails the log says which one and the mini map follows the player's body heading instead.
- Not covered: free camera / photo mode may not follow this object (another plugin reports the renderer uses the active camera state there).

## Key bindings
`src/keybinds.cpp` reads `Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini` once at start-up (the file is written with the defaults when it is missing and
never rewritten, so a user's edits stay). Actions: `panel` (F1), `miniMap` (F2), `zoomIn` (Num+), `zoomOut` (Num-), `cycleResource` (Num.). A key is a name (`F1`..`F24`, letters, digits,
`Num0`..`Num9`, `Num+ Num- Num* Num/ Num.`, a few named keys) or a raw virtual-key code (`0x75`); empty or `None` switches the action off. A bad value is logged and the default kept.
- The panel key has two jobs: while the Surface Map is open it switches the resource squares on the map (held like the Resources button, so the button fills; it is the same tracker as the pad button, `SurfaceHoldPoll`), otherwise it switches the Outpost Resources panel.
- The 4 ms polling thread in `overlay.cpp` counts presses per action (keyboard) and polls the controller (`gamepad.cpp`) on the same thread; each frame the counts are drained.
- The key hints are no longer drawn by ImGui: they are buttons in the game's own button bars (see "Menu movies"), built from `KeyName()` / `PadName()` of the current bindings.
- Dev build only: `reload` (default F11) and `logWindow` (default F8) are read from this file and listed in the OSF page's Developer section; the stub asks the core for the reload key (`Core_ReloadKey`). The old on-screen log (F7) was removed; the log file is the only log.

### Controller
`pad_*` lines in the same file (all optional, defaults in code): `pad_enabled`, `pad_require_scanner`, `pad_panel=LT`, `pad_miniMap=RT`, `pad_zoomIn=DPad_Up`, `pad_zoomOut=DPad_Down`,
`pad_cycle=L3`, `pad_surface=LB`, `pad_surface_cycle=L3`, `pad_hold_ms=500`, `pad_trigger_press=120`, `pad_trigger_release=60`, `pad_labels=xbox|playstation`. A binding is up to three names joined with `+`.
- XInput is loaded at run time (`xinput1_4`, then `1_3`, `9_1_0`) and slots 0-3 are probed every 1.5 s while no pad is connected, so a pad plugged in later works. The first snapshot after a connect
  or a focus change only records the state (a held button never fires). Triggers use hysteresis (press 120, release 60). Nothing fires while the game window is not focused.
- The plugin only reads the pad: the game still gets every press. LT / RT fire weapons, so the gameplay actions only count while the scanner (`MonocleMenu`) is open and no other menu is up.
- Surface Map: holding `pad_surface` for `pad_hold_ms` switches the squares; `pad_surface_cycle` (L3) cycles the resource. If both are the same button, a press under 250 ms cycles and letting go between that and the hold does nothing. Without a `pad_surface_cycle` line, a `pad_surface` moved off LB (it did both before 1.6.0) is also the cycle button (`Follow`, keybinds.cpp).
  The fill of the game's button is stepped by hand while LB is held (the game only animates it for the mouse).
  The button is only followed while the map is open with no prompt over it, and only for a press that began then (`PadSurfaceActive`): LB held in gameplay or already held when the map opens does nothing. The fill starts after the tap window (250 ms).
- Not verified: Steam Input (a custom layout can change what XInput reports), DualSense / Switch pads without Steam Input or DS4Windows (invisible to XInput), the Game Pass build.

## Menu movies (the game's own buttons)
**Read `.ai/SCALEFORM.md` before changing this code**: it holds the rules (never copy managed values, never read strings, game threads only, guard every call) and the history of the crashes.
Code: `src/scaleform.*` (guarded access to the movies) and `src/menuui.cpp` (the features).
- **Surface Map and planet map share one movie** (`StarMap::StarMapMenu`). Its root holds the hint bar (`ButtonHintBar_mc`), `SurfaceMap_mc` and `BodyInspect_mc`, each with its own `PlanetData_mc` (the left info panel).
  The planet map's panel shows `Scan_mc` (the beige hold button, labelled RESOURCES there) and the tall background `BGLarge_mc`; the Surface Map's copy has `Scan_mc` built but hidden and uses `BGSmall_mc`.
  We show `Scan_mc` + `BGLarge_mc`, hide `BGSmall_mc`, relabel the button (`HoldButton_mc.HoldButtonHint_mc.Label_mc.LabelInstance_mc.Label_tf`) and set the key-cap text (`PCButton_mc.ButtonInstance_mc.PCButton_tf`).
  Reopening the map resets all of it, so it is re-applied whenever `Scan_mc.visible` is false (checked every 100 ms); the texts are only written again when the key bindings or the input device change.
- **The hold animation** is the button's own timeline (61 frames), measured with the mouse: idle 20; pressing plays 1..10 (the press-in) and sets `Held`; the gold itself is the child clip `HoldAnimClip_mc` (its `ExecuteButtonBackground_mc` grows from width 1 to 320 over its frames 2..27, then 28..34 flash; frame 1 at rest), which the game starts while the button waits on frame 10; then 31..38 play, at 39 `Held` drops and 40 is full gold; letting go early plays 11..20. The game runs it for mouse input;
  the end of the hold (38 -> 39 with `Held`) is our click. Holding the mouse button keeps repeating the hold about once a second, so we toggle once and wait for the idle frames.
  When the squares are on, the resting frame is set to 40 (gold), otherwise 20. The controller / keyboard hold parks the button on frame 10 and steps `HoldAnimClip_mc` through 2..27 by progress; on completion it plays the clip from 28 and the button from 31 (the game's own finish), and puts the clip back on frame 1.
- **Clicks**: the map places a marker on any left click, including one on the panel. The map menu's `BSInputEventUser` base (+0x10, `ShouldHandleEvent` is slot 1) is hooked and mouse-button events over the button
  rectangle (planet-map position, scaled by the window height) are reported as not handled while the Surface Map is open. The button's own fill still works.
- **Hint bar entry on the Surface Map**: the map's hint bar (`ButtonHintBar_mc.HintBar_mc`) is the same shared button bar class as the scanner's, so Cycle Resources is a button of our own (same method as the scanner buttons below). The game's spare
  slots are not used: the `ZoomIn` slot flashes whenever the mouse wheel zooms, which made the cycle hint flash while scrolling.
- **Scanner hint buttons** (and the map's three entries): the scanner's bar (`ButtonBar_mc`, class `MonocleButtonBar`, sealed: no extra members) has six `BasicButton` clips and no spare. We create a `BasicButton` (instance name `ORM_Panel` / `ORM_Mini` / `ORM_Cycle`)
  and a `Shared.Components.ButtonControls.ButtonData.ButtonBaseData`, call the bar's `addChild` and `AddButtonWithData`, then `RefreshButtons`. The game rebuilds its button list whenever the target changes
  (`UpdateButtonData`), which drops ours from the bar's manager: `MyButtonManager.NumButtons` is read every frame and our clips are registered again when it differs from what we left. Their key-caps are set from the bindings
  and the PC / console cap is chosen by the last input device.
- **Order on the bars**: the bar lays its buttons out in the order of its manager's list (`GetButtonByIndex`, skipping buttons that are not visible), so ours would land behind the game's last button, BACK. The list cannot be
  edited entry by entry (`RemoveButton` calls `Array.removeAt`, which throws in the game's script engine; `ButtonsA` is private). Moving the clips after the layout flickers: the game lays the bar out again every few frames and draws
  before our hook runs. So `ComposeOrder` (menuui.cpp) empties the list (`ClearButtons`) and adds the same clips again through the **bar's** `AddButton` (it also attaches the change listener): [game buttons but the last, ours, the last].
  It runs when the game has rebuilt its list (the count differs). A clip keeps its data, nothing is created.
- **Our button data needs an event list.** The bar's `ProcessUserEvent` asks every button, in list order, to handle each key event (`HandleUserEvent` -> `Data.UserEvents.CallForMatchingData`). A `ButtonBaseData` made without arguments has no
  `UserEvents`, so that call throws and the loop stops: with ours in front of BACK, the scanner could not be closed. Our data is made as `ButtonBaseData(text, UserEventData("ORM_Unused", undefined))` (`Obj::Create` takes constructor arguments).
- **Key caps**: with a valid event list the game's own `UpdateButtonText` runs (it sets the PC cap from the key bound to the event, and shows the PC or the console cap by `KeyHelper.usingController`). Our caps are set with the cap
  clip's own `SetText` (`PCButton_mc.ButtonInstance_mc`, `ConsoleButton_mc.ButtonInstance_mc`), which also sizes the key box to the text; writing into the inner text field leaves the box as it was. After a width changes, the bar is laid out again.
- **Clicks on the map's hint bar** reach the map and place a marker (also for the game's own hints, FAST TRAVEL TO SHIP and BACK). `HookShouldHandle` refuses mouse button events over the Resources button and over the hint bar strip; a click on our
  cycle hint is detected from the left button and the hint's hover state (`MapHintClick`). While a prompt is open the bar is still kept in order, the button and the click handling pause.
- **Threads and hooks**: the Surface Map work runs inside the Surface Map state update; the scanner work runs right after the scanner menu's own per-frame function (vtable slot 9, found with a call-count probe), on the thread
  the game ticks it on. Both take one lock (`try_lock`, skip the frame when busy). Nothing touches a movie from the render hook. Any fault is counted; after three the features switch themselves off and log one line.
- Tools for exploring the game's interface files live in `.ai/tools/` (see the next section); the member / display-list dumper we used is not part of the repository.

## Controller caps and the game's button font (src/keybinds.cpp `PadGlyphs`, src/menuui.cpp)
- The controller key cap of a hint button (`ConsoleButton_tf`) is drawn with the font `$Controller_Buttons` ("Genesis Controller  Buttons", from `interface/fonts_en.swf`): **every letter is an icon**. Writing "LT" shows the icons of `L` and `T`
  (RB and a left arrow). The caps therefore get one letter per button, `+` between the buttons of a chord.
- Xbox: A B C D = A B X Y, G = LB, L = RB, I = LT, N = RT, F / K = left / right stick, H / M = left / right stick click, O = menu, E = view, T U V W = arrows left right down up.
  PlayStation: g m j o = L1 R1 L2 R2, a b c d = cross triangle square circle, f / l = L3 / R3, e = share. (Other letters hold variants: D-pad pictures q..w, combined shoulder + trigger pills, a touchpad.)
- **Which caps to show (key or controller)** follows the game: `uiController` on a menu's root object is 0 while the keyboard / mouse was used last and 2 after any controller input (measured on 1.16.244, Xbox pad; `uiPlatform` stays 0).
  The native input device manager shows the same state in a byte at +0x60 (0xFF keyboard / mouse, 0 controller). `menuui.cpp` reads `uiController` from the scanner's or the map's own root every frame. Guessing from Windows input does not work:
  `GetLastInputInfo` also ticks for synthetic key / mouse events that follow controller use (Steam Input, drivers), so the hints flipped back when a stick was released.
- Found by drawing every glyph of the font (`fontglyphs.js`) and matching the letters in the screenshot of the wrong caps. The PC caps (`PCButton_tf`) are plain text.
- **Menu layout is 16:9**: the game lays its menus out in a 16:9 area centered on the screen. On a 21:9 screen they sit between side bars (at 3440 x 1440 the panels are shifted right by 440 px), so any screen position taken from a fraction of the full width is wrong there;
  use the 16:9 area (width = min(W, H * 16 / 9), left edge = (W - width) / 2). The squares' keep-out areas in `src/overlay.cpp` still use the full width.

## Tools for the game's interface files (.ai/tools/)
Read-only helpers run with Node; they read the user's own Starfield install and write only where told. Never commit what they extract (the game's SWFs, fonts, dumps): keep it in a git-ignored folder such as `research_notes/`.
- `ba2tool.js <Starfield - Interface.ba2> list|extract <regex> [outdir]`: lists or extracts files of the interface archive (menus are `interface/*.swf`, fonts `interface/fonts_en.swf`, `fontconfig_en.txt` maps font names).
- `swfinfo.js <file.swf>`: tag counts, exported symbols and the ActionScript string pool of a SWF (class, member and event names).
- `abcdis.js <file.swf> <class regex>`: a small ActionScript bytecode disassembler for the classes whose name matches: methods, traits and the code of each. This is how the button manager, the bar layout and the event loop were read
  (the answers to "why does RemoveButton fail" and "why can the scanner not be closed"). Output goes to the screen: keep it, like extracted SWFs, out of the repository.
- `fontglyphs.js <fonts.swf> <font name part> <out.png> [first glyph] [count]`: draws a font's glyphs in a grid (16 per row; `CELL` / `COLS` environment variables size it) and prints the characters in order.
- `minidump-stack.js`: reads a crash dump (see `.ai/SCALEFORM.md`).

## Displayed radius settings and beacon fallback

Edit `Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini` and restart the game to configure the displayed rings:

```ini
miniMapInnerRing=0
miniMapOuterRing=-1
overlayInnerRing=0
overlayOuterRing=-1
miniMapZoom=-1
```

New installs use one green ring at the loaded outpost radius on each map. Existing INI values take precedence.
For either ring, use 0 to hide it, -1 for the live radius, or a positive distance in metres.
The plugin reads OutpostBuildAreaRadius (0x63FC5) from OutpostBeaconActivator (0x2C60E9), including loaded overrides.
A matching radius is green. Other radii are yellow. If the read fails, automatic rings use 250 m in yellow.
This reads the base record only. Placed-beacon modifiers and curve-backed values are unsupported.

For example, set overlayInnerRing=150 and overlayOuterRing=400 for two Surface Map rings.
The player panel follows the mini map settings. Build at the + follows the selected Surface Map point.
Each report uses the smaller disk first. A resource found in both zones appears once, with its inner coverage.
Only resources found exclusively between the circles appear below the Outer Radius divider.
Percentages use the sampled part of each zone separately. A partial scan may change these results.
Equal radii count once. Two zeros hide both rings and disable the corresponding area report.
The scanner estimates coverage at sample points. Very large radii use wider spacing to bound work.
The Surface Map uses the fine resource grid where available and the coarse grid elsewhere.

The mini map is centered on the player. With miniMapZoom=-1 its half-width follows the largest enabled
radius plus 100 m, capped at 600 m. A saved numeric zoom takes precedence.
Surface Map rings follow validated terrain at a fixed horizontal distance from the cursor or map center.
Short gaps are interpolated. With insufficient data, the whole affected ring stays flat.
The settings save path preserves all five values when visibility or zoom changes. Key bindings remain in `controls.ini`.

## Resolution diagnostics and transient depth candidates

- At overlay startup and after a successful resize, logs report actual swapchain dimensions and label 3840x1440, 5120x1440, 3840x2160 and 5120x2160 target modes. Startup also reports backbuffer and client dimensions.
- Depth creation diagnostics report observed candidate texture dimensions matching full, half or quarter dimensions of those targets. A texture-size match alone does not establish the active output mode or a successful capture.
- Candidates allow dimensions from 640x360 through 8192x4320, with a 16 Mi-pixel ceiling, single sampling and the existing depth/stencil format checks. The existing held-texture count and memory budgets remain.
- Almost-empty captures and candidates missing centre terrain depth are deferred for 1000ms instead of permanently rejected, allowing streaming terrain to arrive and other candidates to be tried. Camera-model mismatches still reject new candidates.
- These are diagnostics and candidate/retry improvements, not evidence that an ultrawide rendering bug is fixed. None of the four target output modes was observed or validated during this change; no game runtime validation or tests were performed.

### Native beacon read implementation and validation limits
- SFSE revision 48535cc4306ab345252bf740c20a1c6194929b0e (0.2.21, Starfield 1.16.244) documents TESForm::GetFormByNumericID at RVA 0x5DE3B0 in sfse/GameForms.cpp. Reverse lookup in the installed format-5 versionlib-1-16-244-0.bin gives the unique ID 47401. The resolver gates this lookup to 1.16.244 and verifies that RVA before calling; other runtimes use the explicit fallback.
- Lookup source: https://github.com/ianpatt/sfse/blob/48535cc4306ab345252bf740c20a1c6194929b0e/sfse/GameForms.cpp
- CommonLibSF revision 9caec209f0a3662dbaa94baeeadc37b6aba7a42b documents BGSPropertySheet, BSTArray and BSTTuple3<TESForm*, TESForm*, SharedVal>. Its lookup ID 86125 is format 2, incompatible with our resolver, and must never be called through the format-5 database.
- Source: https://github.com/Starfield-Reverse-Engineering/CommonLibSF/tree/9caec209f0a3662dbaa94baeeadc37b6aba7a42b/include/RE
- The property component is located through the MSVC x64 RTTI base-class descriptors, rather than the stale TESObjectACTI field-offset comments. Reads validate returned form IDs/classes, non-virtual component metadata, array bounds, the exact AVIF pointer, no curve, a unique entry and a positive finite float. Faults fail closed.
- xEdit's Starfield PRPS definition documents Actor Value, Value and optional Curve Table: https://github.com/TES5Edit/TES5Edit/blob/dev-4.1.5/Core/wbDefinitionsSF1.pas
- Reads run every two seconds on the existing game-thread task; render code consumes a mutex-protected snapshot. Without a task tick, rendering keeps the explicit unavailable fallback. The area reports now follow the enabled radii.
- The initial native reader built successfully, but the 12:11:48 user log reported a guarded read fault and both rings stayed yellow. Review identified the incompatible format-2 lookup ID; the corrected format-5 mapping requires a new runtime validation. Fault logs now identify the read stage. No automated tests were added or run.

### User runtime observation, 2026-12-13
- Startup at 12:00:55 reports swapchain/backbuffer/client all 5120x1440. At 12:01:38, transient 2560x720 candidates are deferred, then a 2560x720 buffer is accepted with 100% depth coverage and 100,614 height cells updated. At 12:03:33 another capture is accepted with 99% coverage. The user reports the map working in this run.
- This validates capture initialization for that exact output/run; it does not prove all ultrawide modes are fixed. The earlier 5120x1409 session had no accepted capture and its cause is unresolved. The other target modes and resize recovery remain unverified.
- This session predates the native beacon-radius reader; it is not validation of that reader.

## Earlier standard depth preference (superseded by the windowed follow-up below)
- Output presets (width x height): FHD/1080p 1920x1080, UW-FHD 2560x1080, QHD/WQHD/1440p 2560x1440, UW-QHD 3440x1440, UW-QHD+ 3840x1440, Dual QHD/DQHD 5120x1440, 4K UHD 3840x2160, 5K2K/WUHD 5120x2160, 5K 5120x2880, 6K 6016x3384 and 6144x3456, 8K UHD 7680x4320. These are preference names, not tested-mode claims.
- Select the closest core preset by squared relative width/height distance (equivalently compare half dimensions). For output 5120x1409, actual half 2560x704.5 snaps to preferred standard depth 2560x720, from Dual QHD 5120x1440.
- Try eligible textures at the standard half-size first. If missing/rejected/deferred, try actual half-size/padded textures, then other candidates. Keep a successful texture until invalidated; camera mismatch of a selected texture now defers it so fallback can run. Output-size changes invalidate selection and discard pending captures from the previous output generation.
- Actual texture dimensions still define readback allocation/footprints and depth inversion; actual output dimensions still define projection. Rounding does not fabricate a texture, change the game resolution, rescale copied memory, or waive validation.
- Log all eligible depth texture dimensions, chosen preset/preferred half-size and actual attempted texture. A throttled message identifies an empty tracked-texture pool. Existing 16 Mi-pixel and held-texture budgets remain: at 8K output the 3840x2160 half-size fits, but a full 8K depth texture exceeds the pixel cap and is excluded.
- Native beacon read now observed succeeding at 150m (12:23:51) and 250m (12:27:28), with the expected colors. Fullscreen depth works at 5120x1440; nonstandard output selection and the added 6K/8K presets still require runtime validation.

## Windowed capture follow-up and runtime validation

- Correct Map's exclusive end to offset + (height-1)*pitch + width*sizeof(float). GetCopyableFootprints omits final-row padding: for 2508x704 the old range exceeded the allocation by 208 bytes and Map returned 0x80070057. Validate the range against the allocation.
- Candidate order (changed 2026-12-15): the standard half-size texture first, then the actual full-size/padded texture (relative squared size error <0.005), then other candidates. Preserve actual dimensions for copy and projection. Candidate presets through 8K are selection aids, not claims of tested modes.
- Why half-size first: measured with the depth coverage grid log (LogLevel=Debug). At 1920x1080 the half-size 960x540 texture held terrain depth in 100% of every screen block, while the full-size 1920x1080 one had about 74% overall and almost none in the top row (far ground), so far squares got no height. At a 2560x1421 output the exact-half 1280x710 texture was also 100%. Other depth-like textures of intermediate sizes (1440x800 to 1740x964, 47-63% coverage) fail the camera check. Why the game makes the full-size one incomplete is not known. Just after the Surface Map opens the half-size texture is still empty for about a second, so the full-size candidate is held back for up to 1.5 s while the half-size one is retried every 150 ms. The full-size and other candidates stay as a fallback because the 5120x1409 windowed run above had a half-size source that reconstructed extreme heights; that mode has not been re-tested.

### Why there is no single depth buffer (investigated 2026-12-15)
- There is no fixed "full-size" and "half-size" pair. The game keeps a pool of depth-like textures (about 40 on one Surface Map open, 1920x1080 down to 652x366). They are placed resources (CreatePlacedResource) in a heap the game shares between passes, and only one of them holds the live scene depth at a time. Several can have the same size: at 2560x1440 two 1280x720 textures sat in one heap (offsets 67174400 and 127205376); the newer was empty, the older was 100% complete.
- Which size is complete depends on the output resolution (VerboseLogs coverage grid, share of pixels with terrain depth): 1920x1080 output: the 960x540 texture 100%, the 1920x1080 one 74% (top row about 0-18%, second row about 45%, so the far ground had no depth); 2560x1421 and 2560x1440: the exact-half texture 100%; 3440x1409 (window height 1409): the full-size 3440x1408 texture 100% and the half-size 1720x704 never filled. So neither "always half" nor "always full" works. Intermediate sizes (1440x800 to 1740x964) held 47-63% and fail the camera check.
- Conclusion: keep content-based selection (validate each candidate against the camera projection and its depth coverage, retry empty ones, keep a working one until invalidated). Do not try to hard-code one buffer. Only reverse engineering the render graph (finding the depth by the role the terrain pass gives it, not by size) could replace this, and it was judged not worth it. Not known: why the game leaves part of the full-size texture empty at 1920x1080, and whether other passes alias and overwrite the depth memory (a log of every placed resource heap range would show it).
- How to look again: LogLevel=Debug logs a "depth coverage grid" (8 x 6 blocks, percent of valid pixels) and a "depth buffer origin" line (placed/committed, heap, offset, age) for every candidate tried. Textures restored after a hot reload are recorded as committed with heap 0 (artifact of DepthAdopt, not real).
- Possible improvement not done: remember which source (half or full) worked at each output size and try it first, to skip the up-to-1.5 s wait at sizes where the half-size texture stays empty (3440x1409).

### Surface Map far terrain (fixed 2026-12-15)
- Symptom: resource squares missing at the top (north, far side) of the Surface Map until the map was closed and reopened. Cause, in this order: (1) the full-size depth texture was picked first although it lacks the far ground (see above); (2) DepthSurfaceZ needed both ends of its +/-400 m height bracket on screen, so far (top) and near (bottom) rows found no height: a point above the top edge now counts as above the ground and one below the bottom edge as under it; (3) squares with no height were skipped: with a depth capture present they are now placed on the target plane (cam.tz), and a height more than max(150 m, 0.25 x camera distance) from that plane is treated as unknown, since it drew squares edge-on as thin dark lines.
- The requested square (half-width) is widened to the ground footprint of the screen corners and edge midpoints (Proj::OnPlane, capped at 6000 m) and the fine scan radius follows it. It was not the cause here (the screen reached 787 m, the old request was 1059 m) but is correct for steeper views.
- Diagnostics (LogLevel=Debug): "surface footprint", "surface squares top/middle/bottom third" (on screen / without height / hidden).
- Developer build only (HOT_RELOAD=ON): F8 (`logWindow`) shows an in-game window with the last 28 log lines (RS_DEV_BUILD, ring buffer in log.cpp). F9 loads the last save in the game, so it must not be used.
- Resource serials define conservative retirement boundaries before ResizeBuffers and for new near-half creation batches (>250ms apart). Include siblings created during the prior 250ms so full-size textures created just before half-size siblings remain eligible. (Changed in 1.6.1: a new batch now only restarts the selection. Older textures stay eligible; only a resize or a replaced swapchain retires them. Excluding them dropped the live terrain depth, issue 27.)
- Invalidate old capture epochs, clear selection/depth state, and retain in-flight references until completion. Try all untried candidates before deferred retries; retry the oldest eligible deadline, preserving ranked order for ties.
- Validate reconstructed heights across the capture before selecting or writing cells. Reject if >1% of decoded samples are non-finite or exceed target Z +/- max(1000m, 2*camera distance). This experimental heuristic is not a verified game terrain bound and may reject unusually tall/distant terrain. Individual outlier samples are excluded.
- Write heights for new cells or changes >5cm. With an unchanged camera matrix and dimensions, retain the published view when no cells materially change. Streaming, scan revisions and camera movement can still rebuild stationary geometry.
- Rings draw independently of temporary resource-scan invalidity. Hold cursor-ground coordinates during misses only while the camera/projection, output and map generation remain unchanged, without a rendering gap >=500ms. Rings and center marker continue to share one flat camera-target plane.
- `LogLevel` (Off, Error, Warn, Info, Debug, Trace; default Info, also when absent or invalid) replaced the `VerboseLogs` flag; an old `VerboseLogs=1` is read as Debug when `LogLevel` is absent and is never written back. Lines look like `[HH:MM:SS] [WARN ] text`. `LogMaxSizeMB` (1-1024, default 10) limits the log: every 128th line (and on open) the size is checked; a log at the limit is renamed to `OutpostResourceMap.old.log` (replacing it) and a new one starts. A module whose handle sees a smaller file at the path (rotated by another module, or deleted) reopens. Writers hold `g_ioLock` shared, open/close/rotate exclusive. Disabled levels skip argument evaluation, optional probe loops, redraw accounting and file writes. Startup/resize dimensions, accepted sources, warnings and failures are logged at Info and above.
- Runtime evidence: 5120x1440 startup accepted 2560x720 depth; nonstandard 5120x1409 exercised 5016x1408 full-size and 2508x704 half-size sources. A half-size source passed the center check but reconstructed extreme heights; full-size preference and multi-point validation address that observed failure. User subsequently verified multiple opens/reopens with zoom/scroll working. No universal resolution/terrain claim; 6K/8K remain unverified. Loaded beacon values 150m and 250m were observed with matching ring colors.
- Release builds passed; no automated tests added or run.
## Held depth textures and the swapchain (1.6.1, issue 27)
- The terrain depth texture can be one of the oldest: in the report's log at 2560x1440 it was the third one created (serial 3), while 25 newer half-size ones stayed empty. Keeping the newest 10, or excluding older batches, lost it.
- A reference on a placed resource keeps its whole heap allocated after the game releases the heap (measured with a standalone D3D12 program: a 512 MB heap stayed until the texture was released). A texture whose only reference is the mod's (AddRef then Release returns 1) has been released by the game and is dropped: at each depth texture creation and every 2 s from Present.
- A flip-model swapchain cannot be created on a window while anything references the previous one or one of its back buffers (measured: E_ACCESSDENIED, 0x80070005). The creation hooks therefore release the back buffers and the cached IDXGISwapChain3 before forwarding, and the next Present rebuilds. g_frameMu guards them and is never held across a DXGI create, resize or present call.
- Frame generation: the depth copy is armed at Present and submitted right after the game submits the composite pass's command list, when that happens on a thread other than the present thread; after 250 ms it goes out at Present as before. Not yet confirmed in game.
- Open: heights of -5776 to +2771 m were decoded zoomed far out, and "a terrain command list was never submitted" was logged once as the squares first drew. Neither cause is known.

## Native colors, biome membership and geographic estimates

The implemented paths, verified record layouts, Address Library IDs, ownership rules and runtime evidence are consolidated in [BIOME_RESEARCH.md](BIOME_RESEARCH.md). Player coordinates and biome snapshots poll once per second. With coordinates enabled, changes to the selected point also queue an update on the next game tick. Successful biome membership is cached on the native 100m grid within the existing planet/worldcell coordinate generation; projection changes reuse it. Native colors default on. Biome tint, geographic display and VerboseLogs default off. XYZ remains visible with its map.

Native resource colors use the verified 1.16.244 normalized floats at BGSResource+0xE0, not the older CommonLib +0xD8 layout. Biome tints use CNAM, black-to-BMC1 fallback and collision-to-BMC3 fallback, at approximately 25% opacity. Estimated lat/lon uses checked same-face POI controls and the native nonlinear projection, with cached spherical grid interpolation as fallback. Every native helper is version/RVA gated; no guessed offsets or hardcoded planetary radius are introduced.

## Review hardening: depth lifetime, polling and bounded work

- Worker scratch sums/counts are cleared on every normal exit after splatting, including epoch cancellation. A subsequent job also recovers scratch left by a guarded worker fault. The output-epoch checks remain in place.
- Retain a stationary depth view only when camera, averaged heights and the complete depth pixel array are unchanged. Compare immutable pixels on the worker outside the view mutex; changed coverage updates visibility even when 8m averages match.
- Back off failed capture object creation for one second; discard an unsuccessfully closed command list before retrying. Hot-reload handoff transfers only non-retired tracked textures and releases excluded references.
- Failed settings saves retain dirty state but retry no more often than every five seconds. Shared virtual keys are consumed once per frame, then the same press count is offered to every bound action. Verbose scanner/menu observation runs before the hidden-view gate, under the existing exception protection.
- Geographic fallback retains only the active player/selected stencils after each coordinate update (at most eight functional nodes, ten with verbose raw-point probes; at most twenty during replacement). Biome rendering probes only visible 100m grid keys, including partially visible boundary cells; it does not traverse the entire accumulated membership cache per frame.
- RGBA8 UNORM outputs can reuse a fenced GPU buffer of terrain quads at Present. This path applies card and prompt exclusions before upload. The normal pre-UI route uses an unfiltered batch for matching single-sample RGBA8 targets independently of logging. A batch can only be recorded on its intended route. Present batching still needs in-game verification.
- The Surface Map retains visible cells across depth-only reprojections. The verbose redraw summary counts cell refresh requests separately from geometry rebuild requests. The cursor ray cache also tracks depth publication. Flat rings reuse projected points while the camera, centre and radii stay fixed.

The same depth corrections are prepared independently on local branch review-fixes-pr6, with plugin version 1.0.1 to satisfy the version workflow. This feature branch includes that history and targets version 1.2.0. PR6's current description already explicitly authorizes the loaded-radius outer sentinel and 250m yellow fallback. Neither review thread state nor remote branch heads are changed by the local preparation.

## Rendering and report cache maintenance

- The guarded native movie pass consumes previously published terrain. Four missed presentations trigger filtered Present fallback. Keep UI exclusions out of the common geometry builder. Verify the native pass on additional output sizes before claiming support.
- Reuse cells across small camera moves with padded world bounds. Check level of detail, stride, generation, scan changes, clipping and palette. Heights belong to the retained cell list and terrain revision. Screen depth remains camera-specific.
- The mini map caches cells separately from rotation. The player panel copies only new snapshots. Area summaries cache both sorted radii, center, generation, palette and scan revision. Keep the per-zone denominators separate.
- Coordinate calibration is driven by display demand. Diagnostic probes must never supply additional production anchors. The existing map bar owns Cycle. The biome, Lat/Lon and palette key hints belong in the information panel.

## PR #8 runtime observations

- Starfield 1.16.244 at 5120x1440 SDR with VerboseLogs=0 recorded 24,404 terrain quads in one pre-UI draw. The coarse pass completed before the fine pass. The player report sampled 3,069 positions through 250 m and separated primary Lead from outer-only Alkanes with a live 150 m beacon radius.
- The map manager registered 18 buttons. The previous 16-entry order guard skipped reordering. Registration checks and sorting now share a 32-entry bound with fixed-address references. Verify final Back placement and input in game. The run predates this order fix.
- One 6.7 ms menu frame coincided with initial registration. The user reported responsive interaction. No sustained FPS benchmark was recorded.

## Planet map resource filter (src/planetfilter.*, issue #21)
Shows one resource at a time on the planet map's globe (cycle key, hint bar entry, controller button). Findings, all for game 1.16.244:
- **The globe's resource colours are native.** The map's ActionScript has nothing to control them (the chips only show a hover name; `SetShowingResourceHeatmap` is the "extreme environment" banner). The overlay comes from a compute pass, class
  `CreationRendererPrivate::ImageProcessCreateResourceMapRenderPass`. Slot 7 of its vtable (base+0x2B448D0, `(this, graph, pass)`) dispatches the shaders (`ResourceMapUpscaler_*`, `fResourceMapMaxSearchDistance`). It runs **once per map session**
  (when the planet map opens), not every frame. Skipping it hides every resource on the globe; the Surface Map is unaffected (its resources come from our own scan).
- **Textures** (all 1024 x 1024, 2 slices, 1 mip): an RGBA8 *clean map* (typeless, UAV flag), an R8G8 map, and the RGBA8 *output* (typeless, render target + UAV flags). In the clean map and in the output each resource is one flat colour (the resource's own
  colour, `TINC` RGB, the same bytes the Surface Map reads); 0 where there is nothing. The clean map's **alpha** grows with the resource's place in the panel's chip row (alpha = 255 * (chip + 2) / 7 for the first ones: 73, 109, 146), so sorting by alpha gives the chip order.
  The output has blended edges (about a dozen distinct values), the clean map only the flat colours. The game never copies them: the globe's material samples the output directly.
- **States** (from a barrier trace): around the pass the game moves the clean map and the R8G8 map to 0xC0 (pixel + non-pixel shader resource) and the output to unordered access; right after the pass its own next barriers expect the output at 0xC0. Our copies use exactly those states.
- **What we do.** In the detour, after the original pass, we record two copies in the game's own command list (the output into a pristine texture of ours, the clean map into a readback buffer). A compute shader (planetfilter.cpp, `kShader`) in OUR command list, submitted at Present on
  the presentation queue, rewrites the output from the pristine copy so that only the shown resource's flat colour (RGB within 2) stays: hidden resources AND the blended edges / halos / outlines the pass draws around regions are cleared (clearing only the hidden colours left thin outlines behind, even with a nearest-colour rule). With no filter the output is left as the game made it, blended edges included; the globe then shows the change on the next frame, also when the map stays open. The clean map's colours and alpha are read back once
  (a signal after a short delay says the copy has finished) to know which resources the planet has and their order, for planets the player is not standing on too (the Surface Map's registry only knows scanned cells nearby).
- **Why not compute inside the game's list.** The game keeps the root signature, pipeline and descriptor-table bindings it last set in its recording context (`FUN_1429d1180`: it skips a bind when its cache says it is unchanged) and does not re-set the descriptor heaps for each pass, so anything we bound there would be
  taken for its own state afterwards. Our own list at Present has none of that risk.
- **Textures are found when the game creates them**: `depthcap.cpp`'s creation hooks call `pf::NoteTexture` for every resource, which keeps the newest of the two by size / format / flags. A reference is held so the pointer cannot dangle by the time the pass runs;
  `pf::Frame` lets go of it (and of all our copies) when the map has been closed for 2 s, like the Surface Map releases its GPU objects, and `pf::Stop` on unload.
- **Version gate.** The hook is only installed when slot 7 resolves to exactly base+0x2B448D0 (`pf::PassTarget`); the state values and the record offset `+0x60` of the recording context are 1.16.244 facts, like the Address Library IDs in addr.h.
- **Selection** is kept for the same planet (same colour set) and reset for another. Only one resource is shown at a time (cycle: all, 1, 2 ..., all), no multi-select.
- **Mistakes on the way, so nobody repeats them:** (1) the three textures were first labelled by creation order, which swapped input and output: always check the barrier trace; (2) a test detour on this pass that only logged and forwarded left the Surface Map's resource cycling dead until it was removed
  (cause not found; the final hook does not do that); (3) the tracking of the textures was first behind `VerboseLogs`; (4) the controller check required "no menu over the map", but the Tab menu is open beneath the planet map; (5) with the Surface Map's hint clips left on the shared bar the planet map showed them (see `.ai/SCALEFORM.md`).
- Tools used to find all this (not shipped): a barrier / copy trace on the command list vtable (ResourceBarrier slot 26, CopyTextureRegion 16, CopyResource 17), a texture readback to raw files, and Ghidra headless on Starfield.exe (decompiling single functions; see "Gotchas").
