Outpost Resource Map 1.0.0
=========================================
Shows the resources on the planet where you have landed. They are painted, color-coded, over the in-game Surface Map, draped
on the 3D terrain, with a legend of the nearest of each and a cursor circle showing what a beacon built there would extract.
Also includes an Outpost Resources panel (what a beacon at your position could extract) and a mini map of nearby resources that turns with your view.

REQUIREMENTS
- Starfield (Steam) with SFSE (Starfield Script Extender)
- Address Library for SFSE Plugins (versionlib file for your game version must be in Data\SFSE\Plugins)
- Windows 11/10 with D3D12 (the game's own renderer)

INSTALL
Copy the Data folder into your Starfield folder (or install with a mod manager). Launch through sfse_loader.exe.
Result: Starfield\Data\SFSE\Plugins\OutpostResourceMap.dll

KEYS
F1          Outpost Resources panel on/off (while the Surface Map is open: the resource squares on the map on/off)
F2          Mini map on/off
Numpad - +  Mini map zoom out / in
Numpad .    Show one resource at a time on the maps (cycle)

These are the defaults. To change a key, edit
Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini (created the first time the game runs) and restart the game.
The file lists the key names you can use (F1-F24, letters, digits, Num0-Num9, Num+ Num- Num* Num/ Num., Insert, PageUp ...); leave a key empty to switch
that action off. The hints shown on screen follow the keys you set.

SETTINGS
The mod remembers which views you have open and the mini map zoom in
Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini. Delete that file to go back to the defaults.
The panel and the mini map hide while a game menu (pause, Tab, inventory, loading) is open and come back when it closes.

UNINSTALL
Delete Data\SFSE\Plugins\OutpostResourceMap.dll. Optional: delete Documents\My Games\Starfield\SFSE\OutpostResourceMap (settings)
and Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log.

NOTES
- Features switch off by themselves when a check fails for your game version (see the log).
- The plugin never edits game files or saves. It reads game data and hooks the game's rendering to draw its overlay.
- Windows Smart App Control can block unsigned plugins.

CREDITS
Thanks to the SFSE team (Starfield Script Extender), the author of Address Library for SFSE Plugins, and the CommonLibSF community whose
published structure layouts helped. Uses Dear ImGui (MIT) and MinHook by Tsuda Kageyu (BSD 2-Clause), see the Licenses folder.
Source code and bug reports: https://github.com/tuffant21/starfield-outpost-resource-map
