# Nexus Mods page for Outpost Resource Map

Copy each block into the matching field on the Nexus mod page. Description text is BBCode (the Nexus editor accepts it).
Nexus changes its tag picker and category list now and then, and only the tags it offers can be used, so recheck them on the form.
The full description follows the sections Nexus suggests: Description, Installation instructions, Main features, Requirements, Shout outs.

## Name
Outpost Resource Map

## Summary (the one line shown in search results and the mod list)
See every resource on the planet you've landed on, color-coded on the Surface Map. Plus a beacon-range panel and a mini map. SFSE plugin.

## Category
User Interface (second choice: Gameplay / Outposts if the form offers it)

## Tags (Nexus only offers a preset list, so these are the ones on the page)
AI-Generated Content (added because of the AI disclosure), Terrain, Textures, User Interface, Quality of Life

## Requirements to list on the page
- Starfield Script Extender (SFSE)
- Address Library for SFSE Plugins

## Description (BBCode)

```
[size=4][b]Description[/b][/size]
Outpost Resource Map shows you the resources on the planet where you have landed, so you can find the best outpost spot without guessing. Open the Surface Map and every resource is drawn directly on the terrain, one color per resource, before you build anything. It also has a panel that lists what an outpost beacon placed where you stand could extract, and a mini map of the resources around you.

[size=4][b]Installation instructions[/b][/size]
[list=1]
[*]Install SFSE (Starfield Script Extender) if you don't have it.
[*]Install Address Library for SFSE Plugins. The file for your game version (versionlib-...bin) must be in Data\SFSE\Plugins.
[*]Install this mod with your mod manager, or extract the archive into your Starfield\Data folder so that OutpostResourceMap.dll ends up in Data\SFSE\Plugins.
[*]Start the game with sfse_loader.exe, load a save on a planet surface and open the Surface Map.
[/list]
The first time the game runs the mod creates its settings in [i]Documents\My Games\Starfield\SFSE\OutpostResourceMap[/i].

[size=4][b]Main features[/b][/size]
[list]
[*][b]Surface Map overlay[/b] - resources painted on the 3D terrain, one color per resource. A legend shows the nearest of each resource, and a circle at your cursor shows what a beacon built there would extract.
[*][b]Outpost Resources panel[/b] - the resources within beacon range of where you stand, and how much of the area each covers.
[*][b]Mini map[/b] - nearby resources around you. It has a legend with the distance and direction of the nearest of each.
[*][b]One resource at a time[/b] - cycle through the resources to see only one on the maps.
[/list]

The default green ring follows the loaded outpost radius. Set a second radius in settings.ini to compare two areas. Resources found only beyond the smaller circle appear under Outer Radius. Terrain-following rings preserve horizontal distances. A yellow ring indicates a custom distance or a fallback when the live radius is unavailable.

[b]Default keys[/b]
[list]
[*][b]F1[/b] - Outpost Resources panel on/off (while the Surface Map is open: hold it to switch the resource squares on the map on/off)
[*][b]F2[/b] - Mini map on/off
[*][b]F3[/b] - toggle biome tints and Surface Map swatches
[*][b]F4[/b] - toggle estimated Surface Map latitude and longitude
[*][b]F5[/b] - switch between game and plugin resource colors
[*][b]Numpad - / +[/b] - mini map zoom out / in
[*][b]Numpad .[/b] - show one resource at a time (press again to cycle)
[/list]
[b]Controller[/b] (Xbox-style pads; other pads need Steam Input or DS4Windows)
[list]
[*]Scanner open: [b]LT[/b] Outpost Resources panel, [b]RT[/b] mini map, [b]D-pad up/down[/b] mini map zoom, [b]R3[/b] cycle the resource shown
[*]Surface Map: [b]LB tap[/b] cycles the resource, [b]LB hold[/b] switches the resource squares
[/list]
The triggers also fire your weapons, so they only act while the scanner is open. The scanner and the Surface Map list the keys in the game's own button bars, and the Surface Map has a game-style RESOURCES button on its info panel (hold it with the mouse or LB) that switches the resource squares.
To change a key, edit [i]Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini[/i] and restart the game. The file lists the names you can use (F1-F24, letters, digits, Num0-Num9, Num+ Num- Num* Num/ Num., Insert, PageUp and more); leave a key empty to switch that action off. Controller buttons are the pad_* lines of the same file.

[size=4][b]Requirements[/b][/size]
[list]
[*]Starfield (Steam) with the Starfield Script Extender (SFSE)
[*]Address Library for SFSE Plugins (the file for your game version)
[*]Windows with the game's own DirectX 12 renderer. No other mods are needed.
[/list]

[size=4][b]Uninstall[/b][/size]
Remove the mod in your mod manager, or delete Data\SFSE\Plugins\OutpostResourceMap.dll. Optionally delete the folder Documents\My Games\Starfield\SFSE\OutpostResourceMap (settings and key bindings) and the log file Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log.

[size=4][b]FAQ and troubleshooting[/b][/size]
[b]Does it change my save or the game files?[/b] No. It reads game data, hooks the game's rendering to draw its overlay, and writes only its own settings and log. Nothing is written to your save.
[b]Will it break when the game updates?[/b] It finds what it needs through the Address Library, so it is built to survive updates once the Address Library file for the new version exists. If an update changes something it relies on, the affected feature switches itself off and says why in the log instead of crashing.
[b]Does it affect achievements?[/b] It does not touch achievements.
[b]Does it work on any planet?[/b] Yes, on the planet or moon you are standing on, once you have landed. It shows nothing in space or at the main menu.
[b]The overlay doesn't show.[/b] Make sure SFSE and the Address Library file for your game version are installed, launch with sfse_loader.exe, and press the key for that view (F1 and F2 by default). If you changed keys in controls.ini, check the names there. The mod's log is in Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log. If it still doesn't load, Windows Smart App Control may be blocking the unsigned plugin.

[size=4][b]Shout outs[/b][/size]
[list]
[*]The SFSE team for the Starfield Script Extender, which makes plugins like this possible.
[*]The author of Address Library for SFSE Plugins, which keeps mods working across game updates.
[*]The CommonLibSF reverse-engineering community, whose published structure layouts helped me understand how the game stores things.
[*]Dear ImGui (MIT) for the overlay drawing and MinHook by Tsuda Kageyu (BSD 2-Clause) for hooking.
[/list]
Source code and bug reports: https://github.com/tuffant21/starfield-outpost-resource-map
```

## Describe how AI was used (the form's AI disclosure field)

```
This mod was built with the help of Claude Code, an AI coding assistant from Anthropic. The AI wrote and revised most of the source code and the documentation (including the text of this page), researched how the game's data and the Address Library work, and helped find bugs by reading the mod's log files. I decided what the mod should do, directed each change, and tested it in the game myself.

The mod itself contains no AI. Nothing is generated while you play, and the mod makes no network connections. No AI-generated images, audio or other assets are used; the screenshots on this page are from the game.
```

## Images and video to prepare (in this order)
1. **Cover image:** the Surface Map with the color-coded resources draped on the terrain and the legend visible. This is the first thing people see, so it should explain the mod without text.
2. **Before / after:** the same Surface Map view with the overlay off and on.
3. **Mini map in first person**, then **the Outpost Resources panel**.
4. **Short video or GIF (20-40 s):** open the Surface Map, pan and tilt so the cells follow the ground, press Numpad . to isolate one resource, move the cursor circle.
5. A small key-binding image is optional; the description already lists the keys.

## First sticky comment (post it on the day you publish)
Thanks for trying Outpost Resource Map. Quick start: install SFSE and the Address Library, launch with sfse_loader.exe, open the Surface Map on a planet you've landed on, and press F1 if the overlay is off. Found a bug or have a request? Reply here or open an issue on GitHub. If it helps you place outposts, an endorsement is the best way to say thanks.

## Version and file info
- Main file name: Outpost Resource Map
- Version: the number in the `VERSION` file (the release workflow fills this in automatically, see below)
- Upload: `dist\OutpostResourceMap-<version>.zip` (use "Main file")
- Description of the file: the one-line `summary` of `release-notes/<version>.md` (the release workflow fills this in; Nexus allows 255 characters). Changelog: the rest of that note, also filled in by the workflow.
- The GitHub release workflow can upload new versions of this file for you (`.github/workflows/nexus-upload.yml`); it needs the repository secret `NEXUSMODS_API_KEY` and the repository variable `NEXUS_FILE_ID`.
