# Making the mod survive game updates

Without the Address Library file for the running game version there is no fallback: the address-dependent features switch off.

Status: steps 1, 2, 3 (partly) and 6 of section 5 are implemented in 0.2.0 (resolver `src/addr.cpp`, RTTI discovery, per-feature switch-off, corrected SFSE declaration).
Not yet done: signature fallback (step 4) and multi-version testing (step 5). Verified so far only on 1.16.244.

## 1. The problem
The plugin is pinned to Starfield 1.16.244. It depends on:

| Kind | What | Today |
|---|---|---|
| Functions (3) | resource lookup `queryAt`, `getPlanet` helper, engine `free` | hard-coded RVAs in `resources.cpp` |
| Function hook (1) | `StarMap::SurfaceMapState::Update` | hard-coded RVA in `surfacemap.cpp` |
| Globals (4) | world object `G`, map-bounds object pointer, bounds `K` and margin settings | hard-coded RVAs |
| Vtable (1) | `PlayerCharacter` (used to find the player) | hard-coded RVA |
| Struct offsets (~20) | player `+0x8C/+0x28`, `G+0x80/+0x130`, `BGSResource +0x28/+0xB0`, controller `+0x78`, params `+0x20/+0x30/+0x50/+0x64`, NiCamera `+0x180`, cell flag `+0x48` ... | hard-coded |
| D3D12 | Present / resource-creation / queue hooks | API level, **already version independent** |

Every update moves all of the RVAs (e.g. `queryAt`: 0x791030 / 0x791270 / 0x79E940 / 0x79E9B0 / 0x79DF70 across 1.15.216, 1.15.222, 1.16.236, 1.16.242, 1.16.244).

## 2. Findings
### 2.1 The Address Library already covers every address the mod uses
The installed Address Library files from 1.15.216 onward are **format 5**: a flat `u32 offset` array indexed by ID, one file per game version. The entry
count grows every version (953,854 -> 1,274,968), i.e. IDs are appended, not renumbered. Reverse-looking-up each RVA the mod uses in the 1.16.244 file
(a one-off research script, not in this repo) finds an exact ID for **all** of them, and the same ID resolves to consistent addresses in the four older versions (for example the
player pointer and the bounds pointer both move by exactly 0x5300 between 1.15.216 and 1.15.222). IDs: `queryAt` 51930, `getPlanet` 52188, `free` 37286,
`SurfaceMapState::Update` 94986, `G` 937609, player ptr 883420, bounds object 883589, `K` 916832, margin 916835, `PlayerCharacter` vtable 452447,
`SurfaceMapState` vtable 447074, `PlayerCamera` singleton 937788, `UI` object 937580.

Caveats:
- The older files (before 1.15.216) are a different, older ID space (format 2). CommonLibSF's IDs (checked out at an older commit) belong to that space,
  which is why they resolved to garbage here. Use IDs from the format-5 file only.
- A rewritten function gets a new ID (a plugin broke in the 1.12 update when Bethesda rewrote `IsMenuOpen`). Validation is therefore still required.
- The Address Library is a community mod; a new game version needs its file first (normally hours to days). SFSE itself shows the "address library needs to
  be updated" prompt when the file is missing.

### 2.2 SFSE's loading rules (from `ianpatt/sfse` `PluginManager.cpp` / `PluginAPI.h`)
- `versionIndependent = (addressIndependence & (Signatures | AddressLibraryV2)) && (structureIndependence & (NoStructs | 1_14_70_Layout))`.
  Only when it is **not** version independent does SFSE check `compatibleVersions`.
- `addressIndependence` bits: 0 = signatures, 1 = Address Library v1 (does not count), **2 = Address Library v2 (1.15.216+)**.
- `structureIndependence` bits: 0 = uses no game structs, 3 = works with the 1.14.70+ layout.
- The game-menu buttons (menuui.cpp) need these IDs: 169746 (ObjectRelease), 169748 (GetMember), 169749 (SetMember), 169750 (Invoke), 169782 (SetText) of Scaleform::GFx::Value::ObjectInterface, and the
  structure facts in docs/NOTES.md (IMenu +0x58 / +0x88, MovieImpl +0x18, CreateObject at slot 0x2E). Without them the buttons are simply not shown.
- If an Address Library bit is set, SFSE also requires `Data\SFSE\Plugins\versionlib-<ver>-0.bin` to exist, else the plugin is disabled with a prompt.
- Our current declaration (`structureIndependence = NoStructs`, `compatibleVersions = {1.16.244}`) is both wrong (we do use game structs) and blocks every other version.

### 2.3 What the Address Library does *not* cover
Struct layouts. Offsets like `player+0x8C` or `NiCamera+0x180` can move in a big update and nothing translates them. They need runtime validation.

## 3. Recommended design
1. **Resolver layer** (`addr.cpp`): read the exact game version from `Starfield.exe`, open `versionlib-<ver>-0.bin` (format 5; check the header), resolve IDs
   to RVAs. Constants in code are IDs, not addresses. The ID table was generated from the Address Library files of each game version.
2. **Name-based discovery where possible**: vtables from RTTI type names (`.?AVSurfaceMapState@StarMap@@`, `.?AVPlayerCharacter@@`) - the names survive updates and
   need no Address Library. Hook the update by vtable slot, cross-checked against the ID.
3. **Signature fallback** for the few functions/globals (`queryAt`, `getPlanet`, `free`, `G`): byte patterns with wildcarded displacements, generated from
   this build and checked for uniqueness. Used when an ID is missing or fails validation.
4. **Validation before use** (known-answer tests): player formID == 0x14 and position finite; `G` planet id plausible; the NiCamera rows satisfy
   `|row3.xyz| = 1`, `row0[0] = 1/tan(hfov/2)`; the decoded depth at the map target matches the camera model (already implemented); bounds rectangle
   contains the player. Struct offsets with more than one possible layout are probed at runtime.
5. **Graceful degradation per feature**: outpost panel + maps need {`queryAt`, `G`, `getPlanet`, player}; the surface overlay needs {controller hook, camera,
   depth buffer, bounds}. A failed feature turns itself off, logs why, shows a one-line notice, and never crashes the game.
6. **Declare honestly to SFSE**: `addressIndependence = AddressLibraryV2 | Signatures`, `structureIndependence = 1_14_70_Layout`, empty `compatibleVersions`.
7. **Fallback for the bounds**: if the bounds globals do not validate, derive the rectangle from where the resource lookup returns data (the same ~7.2 km window).

## 4. Testing without the other game versions
- Unit-test the resolver against all five installed format-5 files (IDs resolve, offsets in range, deltas consistent).
- Get older/newer executables for a real test: Steam beta/depot manifests (e.g. DepotDownloader) for versions the owner is entitled to. Run the pattern
  scanner and validators offline against each executable; ship only what passes.
- In-game "self-test" log on every start: one line per target (`ok via id` / `ok via signature` / `FAILED`) so users can report problems precisely.

## 5. Work plan
1. Resolver + ID table + SFSE flags (small). 2. RTTI discovery for vtables (small). 3. Validators + per-feature degradation (medium).
4. Signature generator + fallback (medium). 5. Multi-version offline tests (needs the executables). 6. Release packaging.

## 6. What "any version" can honestly mean
Works unmodified across updates as long as the Address Library for that version exists and Bethesda has not changed the ~20 struct offsets or rewritten the
handful of engine functions. When something does change, the affected feature switches itself off with a clear log line instead of breaking the game.
