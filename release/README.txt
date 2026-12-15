OUTPOST RESOURCE MAP

Resources drawn over Starfield's Surface Map, an outpost resource panel and a rotating mini map.

REQUIREMENTS AND INSTALL
Starfield (Steam), SFSE and the matching Address Library for SFSE Plugins.
Copy Data into the Starfield folder (or install with a mod manager), then launch sfse_loader.exe.
Installed plugin: Data\SFSE\Plugins\OutpostResourceMap.dll

DEFAULT KEYS
F1          Outpost panel; on the Surface Map, hold to toggle resource squares
F2          Mini map
F3          Biome tint on both maps
F4          Estimated latitude/longitude on the Surface Map (XYZ stays visible)
F5          Switch native game/plugin resource colors
Numpad -/+  Mini map zoom out/in
Numpad .    Cycle individual resources

Cycle Resources, Biomes and Lat/Lon use the existing bottom-right Surface Map controls.
The information panel shows only the palette shortcut at its bottom. Remapped keys are honored.

CONFIGURATION
Active files are in Documents\My Games\Starfield\SFSE\OutpostResourceMap.
controls.ini contains key bindings; settings.ini contains behavior and remembered visibility.
Restart after editing. The reference settings.ini and controls.ini are in the release folder of the source repository.
Missing files are created; existing settings are honored. Toggled options and listed settings persist.
CONTROLLER (Xbox-style pads through XInput; other pads need Steam Input or DS4Windows)
Scanner open:  LT Outpost Resources panel, RT mini map, D-pad up/down mini map zoom, R3 cycle the resource shown
Surface Map:   LB tap = cycle the resource, LB hold = resource squares on/off
The triggers also fire your weapons, so they only act while the scanner is open.
The scanner and the Surface Map list these keys in the game's own button bars, and the Surface Map has a game-style RESOURCES button
on its info panel (hold it with the mouse or LB) that switches the resource squares.


Default settings:
panel=0
miniMap=0
surfaceMap=1
miniMapZoom=-1
miniMapInnerRing=0
miniMapOuterRing=-1
overlayInnerRing=0
overlayOuterRing=-1
VerboseLogs=0
UseGameResourceColors=1
biomeOverlay=0
mapCoordinates=0
coordinateFormat=radians

RINGS
New installs use one green ring at the loaded outpost radius on each map. Existing INI values take precedence.
For either ring, use 0 to hide it, -1 for the live radius, or a positive distance in metres.
The plugin reads OutpostBuildAreaRadius (0x63FC5) from OutpostBeaconActivator (0x2C60E9), including loaded overrides.
A matching radius is green. Other radii are yellow. If the read fails, automatic rings use 250 m in yellow.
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

COLORS AND BIOMES
UseGameResourceColors=1 (default) uses loaded native resource colors with
per-resource fallback. Set 0 for the plugin palette. F5 switches without rescanning.
F3 enables native biome tints at approximately 25% opacity beneath resources. Black main colors
use Surface Color 1; collisions try Rock Tint. Unknown squares stay untinted. The player biome
name appears below the mini map and in the upper-right Surface Map panel with visible biome swatches when enabled. Membership is cached
on the native 100m grid across map reopen/pan/zoom and sublocation movement, then invalidated
on planet/loading/coordinate-origin changes.

COORDINATES
Cell XYZ uses metre offsets from the current worldcell origin. Player readings update once
per second. The Surface Map shows selected XY and ground Z, or unavailable until captured.
Moving the cursor sends the latest point to the next game update for estimated angles.
F4 adds estimated player and cursor/center Lat(Y), then Lon(X), on the Surface Map only.
coordinateFormat=radians displays six decimals; dms shows degrees/minutes/seconds and hemispheres.
Native doubles are retained. Stale/missing values are labeled unavailable.
A checked POI-derived local formula and the game's native projection provide continuous estimates;
cached native grid-center interpolation is the fallback. Calibration waits for the first Surface Map
marker list. Six displayed decimals do not establish geographic accuracy.
The new native color, spatial biome and coordinate paths are gated to verified Starfield 1.16.244
mappings. Runtime observations cover Bessel III-b and Kreet; face seams, other planets and DMS
remain unvalidated in-game.

LOGGING AND DEPTH CAPTURE
VerboseLogs=0 is the default, also when absent. VerboseLogs=1 enables detailed depth, redraw,
scanner, color, biome, POI and coordinate diagnostics after restart. Essential startup/resize,
accepted depth sources and errors remain logged in Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log.
Both logging settings use the same rendering and calibration rules. The native terrain pass
ran at 5120x1440 SDR with logging on and off. Compatible RGBA8 outputs
draw beneath the native interface. If the native pass is unavailable, fallback drawing at Present
can overlap POIs. Coarse squares appear first. Finer detail and cached geometry follow as scanning settles.
Capture uses observed texture dimensions, excludes retired resource batches and tries untried
candidates before cooldown retries. Fullscreen 5120x1440 and nonstandard windowed captures were
observed working; preset support is not a guarantee for every mode. 6K/8K remain unverified.

UNINSTALL
Delete Data\SFSE\Plugins\OutpostResourceMap.dll. Optionally remove the settings folder and log.
Windows Smart App Control can block unsigned plugins.

CREDITS AND SOURCE
SFSE team, Address Library author and CommonLibSF community. Dear ImGui (MIT) and MinHook
(BSD 2-Clause); their licenses are in the source repository. Source and bug reports:
https://github.com/tuffant21/starfield-outpost-resource-map
