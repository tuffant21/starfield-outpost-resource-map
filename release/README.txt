Outpost Resource Map 1.0.0
=========================================
Shows the resources on the planet where you have landed. They are painted, colour-coded, over the in-game Surface Map, draped
on the 3D terrain, with a legend of the nearest of each and a cursor circle showing what a beacon built there would extract.
Also includes an Outpost Resources panel (what a beacon at your position could extract) and a mini map of nearby resources.

REQUIREMENTS
- Starfield (Steam) with SFSE (Starfield Script Extender)
- Address Library for SFSE Plugins (versionlib file for your game version must be in Data\SFSE\Plugins)
- Windows 11/10 with D3D12 (the game's own renderer)

INSTALL
Copy the Data folder into your Starfield folder (or install with a mod manager). Launch through sfse_loader.exe.
Result: Starfield\Data\SFSE\Plugins\OutpostResourceMap.dll

KEYS
F6          Outpost Resources panel on/off
F8          Mini map on/off
F10         Surface Map overlay on/off
F7          Show/hide the mod's log on screen (hidden by default, for troubleshooting)
Numpad - +  Mini map zoom out / in
Numpad .    Show one resource at a time on the maps (cycle)

SETTINGS
The mod remembers which views you have open and the mini map zoom in
Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini. Delete that file to go back to the defaults.
The panel and the mini map hide while a game menu (pause, Tab, inventory, loading) is open and come back when it closes.

UNINSTALL
Delete Data\SFSE\Plugins\OutpostResourceMap.dll. Optional: delete Documents\My Games\Starfield\SFSE\OutpostResourceMap (settings)
and Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log.

NOTES
- Features switch off by themselves when a check fails for your game version (see the log).
- The plugin never edits game files or saves. It only reads game memory and draws an overlay.
- Windows Smart App Control can block unsigned plugins.

CREDITS
Dear ImGui (MIT) and MinHook (BSD 2-Clause), see the Licenses folder.
