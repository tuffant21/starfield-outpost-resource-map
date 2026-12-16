# Outpost Resource Map

A Starfield mod that shows you the resources on the planet where you have landed. They're painted, color-coded, over the
game's own Surface Map, so you can pick the best spot for an outpost. It also lists what an outpost beacon placed where you
stand could extract, and shows nearby resources on a mini map.

## Features
- **Surface Map overlay** - open the Surface Map and see the resources drawn directly on the terrain, one color per resource.
  A legend shows the nearest of each, and a terrain-following ring marks the outpost radius. A second ring is optional.
- **Outpost Resources panel** - the resources within beacon range of where you stand, and how much of the area each covers.
- **Mini map** - nearby resources around you, with a legend of the nearest of each. It turns with your view in first person, third person and vehicles.

## Keys
| Key | Action |
|---|---|
| `F1` | Outpost Resources panel on/off; while the Surface Map is open: hold it to switch the resource squares on the map on/off |
| `F2` | Mini map on/off |
| `F3` | Biome tint on/off on both maps |
| `F4` | Estimated latitude/longitude on/off on the Surface Map (XYZ stays visible) |
| `F5` | Switch between native game and plugin resource colors |
| `Numpad - / +` | Mini map zoom out / in |
| `Numpad .` | Show one resource at a time (press again to cycle) |

**Controller** (Xbox-style pads, read through XInput; PlayStation and Switch pads need Steam Input or a tool like DS4Windows):

| Where | Button | Action |
|---|---|---|
| Scanner open | `LT` | Outpost Resources panel on/off |
| Scanner open | `RT` | Mini map on/off |
| Scanner open | D-pad up / down | Mini map zoom in / out |
| Scanner open | `R3` (right stick click) | Show one resource at a time (press again to cycle) |
| Surface Map | `LB` tap | Show one resource at a time (cycle) |
| Surface Map | `LB` hold | Resource squares on/off (the RESOURCES button fills like the game's own) |

The triggers also fire your weapons in the game, so they only act while the scanner is open. The mod does not take any button away from the game.

The scanner keeps its native panel, mini map and resource cycle buttons. The Surface Map uses the existing
bottom-right controls for CYCLE RESOURCES, BIOMES and LAT/LON. Click them or use the configured keys.
Hold RESOURCES on the planet card to toggle the overlay. The only shortcut shown in the information
panel is the palette toggle (F5 by default).

These are the defaults. To change a key, edit `Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini` (created the first time the game runs)
and restart the game. A key is `F1`-`F24`, a letter or digit, `Num0`-`Num9`, `Num+`, `Num-`, `Num*`, `Num/`, `Num.`, a named key such as `Insert` or `PageUp`,
or a raw code like `0x75`; leave it empty to switch that action off. Controller buttons use the `pad_*` lines of the same file (`LB RB LT RT A B X Y Start Back L3 R3 DPad_Up`...,
joined with `+` for a combination, `None` to turn one off; `pad_enabled=0` turns the controller off). The hints in the game's button bars follow what you set.

The mod remembers which views you have open (panel, mini map, Surface Map overlay) and the mini map zoom in
`Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini`, so they come back the next time you start the game (and after a
hot reload, see below). The panel and the mini map hide themselves while a game menu (pause, Tab, inventory, loading) is open and come back when it
closes. Delete that file to go back to the defaults.

Edit `Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini` and restart the game to configure the displayed rings:

```ini
panel=0
miniMap=0
surfaceMap=1
miniMapInnerRing=0
miniMapOuterRing=-1
overlayInnerRing=0
overlayOuterRing=-1
ringColor=FFFFFF
otherRingColor=FFDC3C
miniMapZoom=-1
VerboseLogs=0
UseGameResourceColors=1
biomeOverlay=0
mapCoordinates=0
coordinateFormat=radians
```

New installs use one white ring at the loaded outpost radius on each map. Existing INI values take precedence.
For either ring, use 0 to hide it, -1 for the live radius, or a positive distance in metres.
The plugin reads OutpostBuildAreaRadius (0x63FC5) from OutpostBeaconActivator (0x2C60E9), including loaded overrides.
A ring at the live outpost radius uses `ringColor` (white by default). Rings at any other radius use `otherRingColor` (yellow by default). Both take six hex digits (`RRGGBB`, for example `46E65A` for the old green), or one of: white, yellow, green, red, blue, cyan, magenta, orange, black. An invalid value keeps the default. If the read fails, automatic rings use 250 m and `otherRingColor`.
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
The settings save path preserves all listed values when visibility or zoom changes. Key bindings remain in `controls.ini`.

## Biomes, colors and coordinates

New installs use game colors. Press F5 to switch resource colors on both maps and their legends. `UseGameResourceColors=0` keeps the plugin palette; `1` reads the loaded resource records, including overrides. An unreadable or invalid native color falls back to the plugin color for that resource. Switching palettes reuses existing resource samples.

F3 toggles the biome layer (`biomeOverlay=0` by default). It draws native biome colors at approximately 25% opacity underneath resource squares. Main Color is used unless it is black, in which case Surface Color 1 is used. A collision with an already assigned biome color tries Rock Tint; assignments stay stable for the current worldcell. Unknown squares remain untinted. The current-player biome name appears below the mini map and in the upper-right Surface Map panel. F3 also shows swatches for visible biomes there.

Biome membership is cached on the native 100m grid while resources are sampled. Reopening, panning, zooming and moving between sublocations reuse recent results. The cache holds up to 65,536 cells and protects the current view when distant samples replace older entries. Planet, loading and coordinate-origin changes invalidate it. The point lookup is enabled only after matching the native player-biome result and parent-cell grid.

Player Cell XYZ appears on the mini map; selected cursor/center Cell XY and depth-derived ground Z appear on the Surface Map. Values are metres relative to the current worldcell origin. Unknown ground height is labeled unavailable. Player coordinates and biome checks update once per second. Moving the cursor sends the latest selected point to the next game update. When latitude and longitude are available, the displayed XYZ and angles come from the same sample.

F4 enables estimated player and selected-point latitude/longitude on the Surface Map only (`mapCoordinates=0` by default). The order is **Lat(Y), then Lon(X)**. `coordinateFormat=radians` displays six decimals; `coordinateFormat=dms` displays degrees/minutes/seconds with hemisphere letters. Canonical values remain double-precision radians. Stale or missing readings are labeled unavailable.

The angular conversion calibrates a local surface-coordinate formula from three distinct, non-collinear POI grid centers and requires an independent fourth-point check. It then applies the game's nonlinear angular projection to player/cursor XY. Before calibration, or outside its supported face, cached native grid-center interpolation supplies estimates when available. Calibration waits for the Surface Map marker list; no visit to each POI is required. Display precision is not a guarantee of geographic accuracy.

Native colors, spatial biome lookup and the new coordinate helpers are verified and gated to **Starfield 1.16.244**. Unsupported mappings disable the corresponding feature rather than using guessed layouts. User runtime observations cover split biomes and coordinate movement/reopening on Bessel III-b and Kreet; other planets, face seams and DMS display have not been validated in-game. Technical findings and validation limits are in [.ai/BIOME_RESEARCH.md](.ai/BIOME_RESEARCH.md).

## Diagnostics and configuration

If the game crashes with the mod installed, [docs/crash-report.md](docs/crash-report.md) explains, step by step, how to capture a crash report to send to the author.

`VerboseLogs=0` is the default, including when the key is absent. Set `VerboseLogs=1` in `settings.ini` and restart to enable detailed depth probes, redraw/visibility traces, scanner and biome snapshots, native color reads, POI references and coordinate calibration/cache diagnostics when coordinates are enabled. Radians use nine decimal places in verbose logs. Disabled mode skips optional diagnostic formatting and file writes; functional capture, retries and enabled coordinate features still run. Essential startup, resize, accepted-depth and failure messages remain logged in `Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log`.

Depth capture prefers observed full-size/padded output textures, then standard half-size candidates and validated fallbacks. Retired resource batches are excluded; untried candidates precede cooldown retries. Actual swapchain/texture dimensions remain authoritative for projection and readback. Diagnostics label observed 3840x1440, 5120x1440, 3840x2160 and 5120x2160 modes; a preset label does not imply runtime testing. Fullscreen 5120x1440 and nonstandard windowed captures were observed working after repeated opens and zoom/scroll. 6K/8K presets remain unverified.

Reference `settings.ini` and `controls.ini` files are in [docs/reference/](docs/reference/). The plugin creates a missing active settings file with every default key and preserves listed settings when saving. Existing files are honored at startup. Key bindings belong in `controls.ini`; behavior and visibility belong in `settings.ini`. Invalid values retain defaults or the previous valid value. New optional features and verbose diagnostics default off.

## Requirements
- Starfield (Steam)
- [SFSE](https://sfse.silverlock.org/) (Starfield Script Extender)
- Address Library for SFSE Plugins (Nexus Mods), matching your game version

## Install
Copy the `Data` folder into your Starfield folder (or install with a mod manager) and start the game with `sfse_loader.exe`.

To uninstall, delete `Data\SFSE\Plugins\OutpostResourceMap.dll`. Your settings live in
`Documents\My Games\Starfield\SFSE\OutpostResourceMap` and can be deleted too.

> If the mod doesn't load, Windows **Smart App Control** may be blocking the unsigned DLL.

## Building from source
You need Visual Studio 2022 (or its Build Tools) with the "Desktop development with C++" workload, CMake, and Git.

**1. Get the two libraries.** Put them in a `deps` folder **next to** this repo, like this:

```
Projects/
  OutpostResourceMap/           <- this repo
  deps/
    imgui/                      <- Dear ImGui
    minhook/                    <- MinHook
```

```
mkdir deps && cd deps
git clone https://github.com/ocornut/imgui.git
git clone https://github.com/TsudaKageyu/minhook.git
git -C imgui checkout 2a38b6d
git -C minhook checkout 1e2fe86
```

The two `checkout` lines pin the exact versions this mod was built with. Newer ImGui versions change their API and may not compile.

**2. Build.** From the repo folder:

```
cmake -S . -B build -A x64
cmake --build build --config Release
```

If your `deps` folder is somewhere else, add `-DDEPS=C:/path/to/deps` to the first command.

**3. Install.** Copy `build/Release/OutpostResourceMap.dll` to `Starfield/Data/SFSE/Plugins/`.

### Developer build with hot reload
To change the code without restarting the game, configure a separate build folder with `HOT_RELOAD`:

```
cmake -S . -B build-dev -A x64 -DHOT_RELOAD=ON
cmake --build build-dev --config Release
```

Copy `build-dev/dev/OutpostResourceMap.dll` (a small loader) into `Starfield/Data/SFSE/Plugins/` once. It loads the real mod from
`build-dev/Release/OutpostResourceMapCore.dll`. While the game runs, rebuild with the second command and the new code is loaded within
a couple of seconds; `F11` forces a reload. The reload messages are in the log file. This build is for development only;
the release zip never contains the loader.

### Helper scripts
The `scripts/` folder has bash helpers (run them in Git Bash from the repo folder, for example `scripts/install-dev.sh`; the install, uninstall and version scripts take `--dry-run` to show what they would do):

| Script | What it does |
|---|---|
| `install-release.sh` | Builds the release plugin and installs it into the game (the game must be closed). `--skip-build` installs the last build as it is. |
| `install-dev.sh` | Builds the hot reload build and installs its loader. When the loader is already installed it only rebuilds the core, which works while the game runs: press `F11` to load it. |
| `uninstall.sh` | Removes the plugin: `--kind release`, `--kind dev` or `--kind all` (the default). `--remove-settings` also deletes `controls.ini` and the other saved files; `--force` tries while the game runs. |
| `new-release-notes.sh` | Writes `release-notes/<version>.md` for the current version with AI (the Claude Code CLI) from the changes since the last release, including changes not committed yet. `--hint "..."` adds advice for one release, `--force` replaces a note, `--show-prompt` prints the prompt without calling the AI. |
| `bump-version.sh` | Sets the version, which is written in one place only, the `VERSION` file: `--version 1.2.0`, or `--bump major\|minor\|patch`. `--check` prints it. A version that is not higher is refused unless `--force` is given. |

The game folder is found from Steam; pass `--game-dir <folder>` or set `STARFIELD_DIR` if it is somewhere else.

## Creating a release
From the repo folder, run:

```
bash .github/scripts/package.sh
```

The script runs in bash (Git Bash, which comes with Git for Windows). `--version 1.2.0` only renames the zip (the plugin's version is the one in `VERSION`), and `--deps <folder>` says where the `deps` folder is.
It checks the zip afterwards: forward-slash entry names and the expected files, so a broken archive fails the build.

This builds the plugin and creates **`dist/OutpostResourceMap-<version>.zip`**. The zip contains:

```
SFSE/Plugins/OutpostResourceMap.dll    <- the mod (the zip root is the Data folder's content, for MO2/Vortex; nothing else is in the zip)
```

The readme, reference `settings.ini` / `controls.ini` and licenses are not in the zip: MO2 rejects extra top-level folders. They are in [docs/](docs/) and on the Nexus page.

What to do with it:
- **Install it yourself:** extract the zip into your Starfield\Data folder (or install it with a mod manager) and start the game with `sfse_loader.exe`.
- **Publish it:** upload the zip as the main file on the mod's Nexus Mods page, or attach it to a GitHub release. Players install it the same way.
- **Version number:** it is written once, in the `VERSION` file at the repository root (`scripts/bump-version.sh` edits it). CMake compiles it into the plugin and `.github/scripts/package.sh` names the zip from it; the `--version` option only renames the zip.

### Automatic releases
The workflow in `.github/workflows/release.yml` does this on GitHub. Every time a branch is merged into `main` (or `master`), it
builds the plugin and publishes a release with the zip attached. The release is tagged `v<version>`, using the version in
the `VERSION` file; if that tag already exists, a build number is added (for example `v1.1.0-12`). To publish a new numbered
version, raise the version in the `VERSION` file before merging (`scripts/bump-version.sh` does it).

A merge that does not raise the version (a documentation change, for example, which the pull request version check allows) publishes nothing: the first job of the
workflow compares the version before and after the push and stops there. Run the workflow by hand from the Actions tab (Release > Run workflow) to build and upload
to Nexus Mods without a GitHub release, whatever the version is.

#### Release notes
Every version needs a release note in `release-notes/<version>.md`. Create it after raising the version: `scripts/new-release-notes.sh` asks Claude
(the Claude Code CLI, signed in) to write it from the changes since the last release, checks it and saves it. Read it, edit it if you like, and commit it with the version bump. How the AI writes
the notes (audience, what to leave out, length, examples) is in `.ai/RELEASE-NOTES.md`: edit that file to tune it, then run the script again with `--force`. The `release-notes` skill
lets a Claude Code session do the same. `-Version 1.1.0` writes the note of an older release from its tags and merged pull requests (write them oldest first).
The notes for the earlier releases are in `release-notes/` too.

The note is required in two places. The pull request check `Release notes present` (`.github/workflows/release-notes-check.yml`, `.github/scripts/check-release-notes.sh`) fails when a change
more than documentation has no valid note for the version in `VERSION`; make it block merging under Settings > Branches > branch protection rule for `main` > Require status checks. The release
workflow checks it again before building and publishes it: the GitHub release body is the note, and Nexus Mods gets the one-line summary as the file description and the note as the changelog.
The Nexus upload needs the repository variable `NEXUS_MOD_ID` (the number in the mod page's URL) in addition to `NEXUS_FILE_ID` and the `NEXUSMODS_API_KEY` secret.

### Surface Map render order

On Starfield 1.16.244, the plugin tries to draw biome and resource colors before the native UI on matching
single-sample RGBA8 UNORM outputs. This lets the game draw cards, POIs and controls above the terrain.
VerboseLogs only controls diagnostics. At 5120x1440 SDR, the native pass recorded terrain with logging both
enabled and disabled. Other resolutions still need in-game validation. If the native pass is unavailable
or repeatedly misses, the Present fallback protects the card, prompt and lower controls. POI overlap
can still occur in that fallback.

The map displays coarse 32 m cells before refining to 8 m where needed. Initial scans and late-loading
resources can briefly increase work. Stationary views reuse geometry. Camera movement reprojects
cached world cells and heights while the view stays within the cached bounds. The mini map reuses
its cells and projected corners until movement, rotation, zoom or underlying data changes.

Both paths reuse unchanged terrain in a single instanced draw on RGBA8 UNORM output. Other formats and unavailable GPU batches fall back to ImGui. The new Present batching path still needs in-game verification.

## Credits
Uses [Dear ImGui](https://github.com/ocornut/imgui) (MIT) and [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause).
Author: tuffant21.
