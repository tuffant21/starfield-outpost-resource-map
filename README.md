# Outpost Resource Map

A Starfield mod that shows you the resources on the planet where you have landed. They're painted, color-coded, over the
game's own Surface Map, so you can pick the best spot for an outpost. It also lists what an outpost beacon placed where you
stand could extract, and shows nearby resources on a mini map.

## Features
- **Surface Map overlay** - open the Surface Map and see the resources drawn directly on the terrain, one color per resource.
  A legend shows the nearest of each, and a circle follows your cursor to show what a beacon built there would extract.
- **Outpost Resources panel** - the resources within beacon range of where you stand, and how much of the area each covers.
- **Mini map** - nearby resources around you, with a legend of the nearest of each. It turns with your view in first person, third person and vehicles.

## Keys
| Key | Action |
|---|---|
| `F1` | Outpost Resources panel on/off; while the Surface Map is open: hold it to switch the resource squares on the map on/off |
| `F2` | Mini map on/off |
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

The scanner and the Surface Map show these keys in the game's own button bars (OUTPOST PANEL, MINI MAP, CYCLE RESOURCES), and the Surface Map has the game-style
RESOURCES button on its info panel: hold it with the mouse (or `LB`) to switch the resource squares. They follow the keys you set.

These are the defaults. To change a key, edit `Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini` (created the first time the game runs)
and restart the game. A key is `F1`-`F24`, a letter or digit, `Num0`-`Num9`, `Num+`, `Num-`, `Num*`, `Num/`, `Num.`, a named key such as `Insert` or `PageUp`,
or a raw code like `0x75`; leave it empty to switch that action off. Controller buttons use the `pad_*` lines of the same file (`LB RB LT RT A B X Y Start Back L3 R3 DPad_Up`...,
joined with `+` for a combination, `None` to turn one off; `pad_enabled=0` turns the controller off). The hints in the game's button bars follow what you set.

The mod remembers which views you have open (panel, mini map, Surface Map overlay) and the mini map zoom in
`Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini`, so they come back the next time you start the game (and after a
hot reload, see below). The panel and the mini map hide themselves while a game menu (pause, Tab, inventory, loading) is open and come back when it
closes. Delete that file to go back to the defaults.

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
The `scripts/` folder has PowerShell helpers (run them from the repo folder with `powershell -ExecutionPolicy Bypass -File scripts\<name>.ps1`; all of them take `-WhatIf` to show what they would do):

| Script | What it does |
|---|---|
| `install-release.ps1` | Builds the release plugin and installs it into the game (the game must be closed). `-SkipBuild` installs the last build as it is. |
| `install-dev.ps1` | Builds the hot reload build and installs its loader. When the loader is already installed it only rebuilds the core, which works while the game runs: press `F11` to load it. |
| `uninstall.ps1` | Removes the plugin: `-Kind release`, `-Kind dev` or `-Kind all` (the default). `-RemoveSettings` also deletes `controls.ini` and the other saved files; `-Force` tries while the game runs. |
| `bump-version.ps1` | Sets the version everywhere it is written: `-Version 1.2.0`, or `-Bump major\|minor\|patch`. `-Check` lists places that disagree. A version that is not higher is refused unless `-Force` is given. |

The game folder is found from Steam; pass `-GameDir <folder>` or set `STARFIELD_DIR` if it is somewhere else.

## Creating a release
From the repo folder, run:

```
powershell -ExecutionPolicy Bypass -File package.ps1 -Version 1.1.0
```

This builds the plugin and creates **`dist/OutpostResourceMap-<version>.zip`**. The zip contains:

```
Data/SFSE/Plugins/OutpostResourceMap.dll    <- the mod
Licenses/                                <- ImGui and MinHook licenses
README.txt                               <- short player instructions (edit release/README.txt)
```

What to do with it:
- **Install it yourself:** extract the zip into your Starfield folder (or install it with a mod manager) and start the game with `sfse_loader.exe`.
- **Publish it:** upload the zip as the main file on the mod's Nexus Mods page, or attach it to a GitHub release. Players install it the same way.
- **Version number:** the `-Version` option only names the zip. The version inside the plugin is set in `src/main.cpp`, so change it there first.

### Automatic releases
The workflow in `.github/workflows/release.yml` does this on GitHub. Every time a branch is merged into `main` (or `master`), it
builds the plugin and publishes a release with the zip attached. The release is tagged `v<version>`, using the version in
`src/main.cpp`; if that tag already exists, a build number is added (for example `v1.0.0-12`). To publish a new numbered
version, raise the version in `src/main.cpp` before merging (`scripts\bump-version.ps1` does it everywhere).

A merge that does not raise the version (a documentation change, for example, which the pull request version check allows) publishes nothing: the first job of the
workflow compares the version before and after the push and stops there. Run the workflow by hand from the Actions tab (Release > Run workflow) to build and upload
to Nexus Mods without a GitHub release, whatever the version is.

## Credits
Uses [Dear ImGui](https://github.com/ocornut/imgui) (MIT) and [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause).
Author: tuffant21.
