# Nexus Mods page for Outpost Resource Map

Copy each block into the matching field on the Nexus "Add mod" form. Description text is BBCode (the Nexus editor accepts it).
Check the tag picker and category list on the upload form: Nexus changes them, and only the tags it offers can be used.

## Name
Outpost Resource Map

## Summary (the one line shown in search results and the mod list)
See every resource on the planet you've landed on, colour-coded on the Surface Map. Plus a beacon-range panel and a mini map. SFSE plugin.

## Category
User Interface (second choice: Gameplay / Outposts if the form offers it)

## Tags (pick the ones the form offers)
resources, outposts, map, surface map, mini map, hud, ui, quality of life, sfse, qol

## Requirements to list on the page
- Starfield Script Extender (SFSE)
- Address Library for SFSE Plugins

## Description (BBCode)

```
[size=5][b]Find the best outpost spot without guessing.[/b][/size]

Outpost Resource Map shows you the resources on the planet where you have landed. Open the Surface Map and every resource is drawn directly on the terrain, one colour per resource, so you can see where to put your outpost before you build it.

[size=4][b]What you get[/b][/size]
[list]
[*][b]Surface Map overlay[/b] - resources painted on the 3D terrain, with a legend of the nearest of each and a circle at your cursor showing what a beacon built there would extract.
[*][b]Outpost Resources panel[/b] - what an outpost beacon placed where you stand could extract, and how much of the area each resource covers.
[*][b]Mini map[/b] - nearby resources around you, with a legend of the nearest of each and its distance and direction.
[*]Switch it all off any time. With every view off the mod does nothing at all.
[/list]

[size=4][b]Keys[/b][/size]
[list]
[*][b]F1[/b] - Outpost Resources panel on/off (while the Surface Map is open: the resource squares on the map on/off)
[*][b]F2[/b] - Mini map on/off
[*][b]Numpad - / +[/b] - mini map zoom out / in
[*][b]Numpad .[/b] - show one resource at a time (press again to cycle)
[/list]
These are the defaults. Change any of them in [i]Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini[/i] (created the first time the game runs), then restart the game. The hints on screen follow your keys.

[size=4][b]Requirements[/b][/size]
[list]
[*]Starfield Script Extender (SFSE)
[*]Address Library for SFSE Plugins (the file for your game version)
[/list]

[size=4][b]Installation[/b][/size]
[list=1]
[*]Install SFSE and Address Library for SFSE Plugins if you don't have them.
[*]Install this mod with your mod manager, or extract the archive into your Starfield folder.
[*]Start the game with sfse_loader.exe.
[/list]

[size=4][b]Uninstall[/b][/size]
Remove the mod in your mod manager, or delete Data\SFSE\Plugins\OutpostResourceMap.dll. Settings are in Documents\My Games\Starfield\SFSE\OutpostResourceMap and can be deleted too.

[size=4][b]FAQ[/b][/size]
[b]Does it change my save or the game files?[/b] No. It reads game data and draws an overlay. Nothing is written to your save.
[b]Will it break when the game updates?[/b] It is built to survive updates: it finds what it needs through the Address Library instead of fixed addresses. If a game update changes something it relies on, the affected feature switches itself off instead of crashing.
[b]Does it affect achievements?[/b] It does not touch achievements. (Use Baka Achievement Enabler if your other mods disable them.)
[b]Does it remember my settings?[/b] Yes. Which views are open and the mini map zoom are saved and restored next time you start the game. The panel and mini map hide while a game menu (pause, Tab, inventory, loading) is open and come back when it closes.
[b]Does it work on any planet?[/b] It works on the planet you are standing on, once you have landed.
[b]The overlay doesn't show.[/b] Make sure SFSE and the Address Library file for your game version are installed, and press the key for that view. The mod's log is in Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log. If it still doesn't load, Windows Smart App Control may be blocking the unsigned plugin.

[size=4][b]Credits[/b][/size]
Dear ImGui (MIT) and MinHook (BSD 2-Clause). Source code: https://github.com/tuffant21/starfield-outpost-resource-map
```

## Images and video to prepare (in this order)
1. **Cover image:** the Surface Map with the colour-coded resources draped on the terrain and the legend visible. This is the first thing people see, so it should explain the mod without text.
2. **Before / after:** the same Surface Map view with the overlay off and on.
3. **Mini map in first person**, then **the Outpost Resources panel**.
4. **Short video or GIF (20-40 s):** open the Surface Map, pan and tilt so the cells follow the ground, press Numpad . to isolate one resource, move the cursor circle.
5. A small key-binding image is optional; the description already lists the keys.

## First sticky comment (post it on the day you publish)
Thanks for trying Outpost Resource Map. Quick start: install SFSE and the Address Library, launch with sfse_loader.exe, open the Surface Map on a planet you've landed on, and press F1 if the overlay is off. Found a bug or have a request? Reply here or open an issue on GitHub. If it helps you place outposts, an endorsement is the best way to say thanks.

## Version and file info
- Main file name: Outpost Resource Map
- Version: 1.0.0
- Upload: `dist\OutpostResourceMap-1.0.0.zip` (use "Main file")
- Description of the file: "First release. Requires SFSE and Address Library for SFSE Plugins."
