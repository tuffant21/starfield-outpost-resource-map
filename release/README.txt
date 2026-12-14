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
F1          Outpost Resources panel on/off (while the Surface Map is open: hold it to switch the resource squares on the map on/off)
F2          Mini map on/off
Numpad - +  Mini map zoom out / in
Numpad .    Show one resource at a time on the maps (cycle)

CONTROLLER (Xbox-style pads through XInput; other pads need Steam Input or DS4Windows)
Scanner open:  LT Outpost Resources panel, RT mini map, D-pad up/down mini map zoom, R3 cycle the resource shown
Surface Map:   LB tap = cycle the resource, LB hold = resource squares on/off
The triggers also fire your weapons, so they only act while the scanner is open.
The scanner and the Surface Map list these keys in the game's own button bars, and the Surface Map has a game-style RESOURCES button
on its info panel (hold it with the mouse or LB) that switches the resource squares.

These are the defaults. To change a key, edit
Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini (created the first time the game runs) and restart the game.
The file lists the key names you can use (F1-F24, letters, digits, Num0-Num9, Num+ Num- Num* Num/ Num., Insert, PageUp ...); leave a key empty to switch
that action off. Controller buttons are the pad_* lines of the same file (LB RB LT RT A B X Y Start Back L3 R3 DPad_Up ...; join with + for a
combination; None turns one off; pad_enabled=0 turns the controller off). The game button bars follow what you set.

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
