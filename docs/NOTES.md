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
- Player position is at `player+0x8C` (x, y, z in metres, 1 unit = 1 m). The player object is found at runtime by scanning `.data` for a pointer to an
  object whose first qword is the `PlayerCharacter` vtable (`0x4CBC448`) and whose formID (`+0x28`) is `0x14`.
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
  arbitrary textures back gives aliased leftovers. See `SurfaceMapProbe/`.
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
  (tools/tracediff*.js) only showed generic update chains. Scripts (.pex, tools/ba2.js + pexgrep.js) contain no placement rule.
- Tools: tools/esmkw.js (who uses a keyword), esmdfob.js (default objects), esmfind.js (dump a form), esmprops.js (actor value properties).

## Structure offsets (src/offsets.h)
Every game-structure offset the mod reads is a named constant in `src/offsets.h` with its source:
- Confirmed by CommonLibSF (Starfield-Reverse-Engineering/CommonLibSF, `main`): `TESForm::formID // 28`, `TESObjectREFR::data // 80` (angle 0x00, location 0x0C -> rotation z 0x88, position 0x8C),
  `parentCell // B0`, `BGSResource::formEditorID // A8` (editor-id string pointer 0xB0). These also match what was measured in game.
- Found by reverse engineering (not in CommonLibSF): the string-pool entry, the world service `G` (+0x80 planet, +0x130 resource manager), the Surface Map
  controller/camera objects, and the NiAVObject world transform (+0x80).
The Address Library has no entries for field offsets; they are validated at run time instead.
