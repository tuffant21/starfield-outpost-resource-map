This document explains how to enable verbose logging for Outpost Resource Map.

**With a command**

1. Close Starfield.
2. Press the Windows key, type PowerShell, and press Enter.
3. Paste this line and press Enter:
4. `$f="$([Environment]::GetFolderPath('MyDocuments'))\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini"; (Get-Content $f) -replace '^\s*VerboseLogs\s*=.*','VerboseLogs=1' | Set-Content $f`
5. If nothing is printed, it worked. A red error means the file wasn't found, so use the manual steps.
6. Start Starfield, make it crash, then send OutpostResourceMap.log from Documents\My Games\Starfield\SFSE\Logs to [GitHub issues](https://github.com/tuffant21/starfield-outpost-resource-map/issues).
7. To check it worked, open settings.ini and look for VerboseLogs=1.

**Manual**

1. Close Starfield.
2. Press the Windows key and R, type `%USERPROFILE%\Documents\My Games\Starfield\SFSE\OutpostResourceMap`, and press Enter. If that folder doesn't exist, look under OneDrive\Documents instead.
3. Right-click settings.ini, choose Open with, then Notepad.
4. Find the line VerboseLogs=0 and change the 0 to 1.
5. Press Ctrl+S to save, then close Notepad.
6. Start Starfield, make it crash the same way, then send the file OutpostResourceMap.log from Documents\My Games\Starfield\SFSE\Logs to [GitHub issues](https://github.com/tuffant21/starfield-outpost-resource-map/issues).
