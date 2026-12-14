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
- Depth-buffer terrain heights (src/depthcap.cpp) are kept separately. The mod holds references to at most 10 depth textures (and 256 MB of video memory) so the game cannot free them while a readback is pending.

## Drawing the resource squares on the Surface Map (src/overlay.cpp, src/depthcap.cpp)
- Each square is placed on the terrain with a height taken from the scene depth buffer (read back every ~66 ms while the view changes, once a second when still).
  `TerrainHeightRobust` replaces a height that is more than 12 m off the median of its neighbours; the base circle also smooths its heights along the ring.
- The game has no per-point terrain height function, so a square can only be placed where the Surface Map camera has seen the ground.
- Squares are not depth-tested by the overlay, so a square with a slightly low height used to appear "inside" a hill as a stray dot. `DepthHidden` fixes that
  the way a renderer would: the newest depth capture is kept (`DepthView`, together with the view-projection it was rendered with); a square whose
  centre lies clearly behind the surface in that capture (tolerance max(6 m, 1.2 % of its distance), whole 3 x 3 pixel neighbourhood) is skipped.
  This also hides squares behind ridges.
- Tried and dropped: wider hole filling of the height grid, hiding a coarse square only once all its fine cells are scanned, rejecting cells whose depth
  samples disagree (rejected far too many valid cells on slopes), and only replacing a known height after a second reading.

### Surface Map frame cost (what keeps it at full frame rate)
- A still map costs almost nothing: the finished quads are kept (`s_quads`) and only rebuilt when the camera, the map data or (every 3 s) the depth capture changes.
- While the view moves, a rebuild culls squares that are clearly off screen first, then looks up heights and tests visibility.
- Level of detail follows the zoom: coarse squares (drawn as 2 x 2 pieces of 16 m, each with its own height and visibility test) from the 250 m scale-bar step up, fine squares closer in.
  The fine scan is paused while the coarse view is shown. Joining neighbouring squares into one quad only happens while they are narrower than 7 px.
- Quads are written straight into the ImGui draw list (`PrimReserve` / `PrimWriteVtx`); `AddQuadFilled` would add an anti-aliasing fringe to every square.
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
- `F11` (hot reload, dev build only) is fixed and not part of this file. The old on-screen log (F7) was removed; the log file is the only log.

### Controller
`pad_*` lines in the same file (all optional, defaults in code): `pad_enabled`, `pad_require_scanner`, `pad_panel=LT`, `pad_miniMap=RT`, `pad_zoomIn=DPad_Up`, `pad_zoomOut=DPad_Down`,
`pad_cycle=R3`, `pad_surface=LB`, `pad_hold_ms=500`, `pad_trigger_press=120`, `pad_trigger_release=60`, `pad_labels=xbox|playstation`. A binding is up to three names joined with `+`.
- XInput is loaded at run time (`xinput1_4`, then `1_3`, `9_1_0`) and slots 0-3 are probed every 1.5 s while no pad is connected, so a pad plugged in later works. The first snapshot after a connect
  or a focus change only records the state (a held button never fires). Triggers use hysteresis (press 120, release 60). Nothing fires while the game window is not focused.
- The plugin only reads the pad: the game still gets every press. LT / RT fire weapons, so the gameplay actions only count while the scanner (`MonocleMenu`) is open and no other menu is up.
- Surface Map, `pad_surface`: a press under 250 ms is a tap (cycle the resource), holding for `pad_hold_ms` completes a hold (switch the squares); letting go in between does nothing.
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
- **Hint bar entry on the Surface Map**: the map's hint bar (`ButtonHintBar_mc.HintBar_mc`) is the same shared button bar class as the scanner's, so the "cycle resources" entry is a button of our own (same method as the scanner buttons below). The game's spare
  slots are not used: the `ZoomIn` slot flashes whenever the mouse wheel zooms, which made the cycle hint flash while scrolling.
- **Scanner hint buttons** (and the map's cycle entry): the scanner's bar (`ButtonBar_mc`, class `MonocleButtonBar`, sealed: no extra members) has six `BasicButton` clips and no spare. We create a `BasicButton` (instance name `ORM_Panel` / `ORM_Mini` / `ORM_Cycle`)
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
