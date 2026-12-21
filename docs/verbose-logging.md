This document explains how to turn up logging for Outpost Resource Map. The `LogLevel` setting in settings.ini controls how much is written to OutpostResourceMap.log:

| LogLevel | Writes |
|---|---|
| Off (0) | nothing |
| Error (1) | failures: a feature is off or unusable |
| Warn (2) | the above plus degraded but working situations (fallbacks, ignored settings) |
| **Info (3)**, default | the above plus startup, hooks, game version, planet changes, key bindings |
| Debug (4) | the above plus state changes and summaries. **Use this for bug reports.** |
| Trace (5) | the above plus per-capture and per-event detail. Very large; only when asked. |

The log is size limited: `LogMaxSizeMB` (default 10) is the most `OutpostResourceMap.log` may grow to. A full log is moved to `OutpostResourceMap.old.log` (replacing the previous one) and a new log starts, so at most about twice that is on disk. Send both files if a bug happened just before a rotation. Names are not case sensitive. Older settings files with `VerboseLogs=1` are read as Debug until LogLevel is set.

**With a command**

1. Close Starfield.
2. Press the Windows key, type PowerShell, and press Enter.
3. Paste this line and press Enter:
4. `$f="$([Environment]::GetFolderPath('MyDocuments'))\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini"; (Get-Content $f) -replace '^\s*LogLevel\s*=.*','LogLevel=Debug' | Set-Content $f`
5. If nothing is printed, it worked. A red error means the file wasn't found, so use the manual steps.
6. Start Starfield, make it crash, then send OutpostResourceMap.log from Documents\My Games\Starfield\SFSE\Logs to [GitHub issues](https://github.com/tuffant21/starfield-outpost-resource-map/issues).
7. To check it worked, open settings.ini and look for LogLevel=Debug.

**Manual**

1. Close Starfield.
2. Press the Windows key and R, type `%USERPROFILE%\Documents\My Games\Starfield\SFSE\OutpostResourceMap`, and press Enter. If that folder doesn't exist, look under OneDrive\Documents instead.
3. Right-click settings.ini, choose Open with, then Notepad.
4. Find the line LogLevel=Info and change Info to Debug.
5. Press Ctrl+S to save, then close Notepad.
6. Start Starfield, make it crash the same way, then send the file OutpostResourceMap.log from Documents\My Games\Starfield\SFSE\Logs to [GitHub issues](https://github.com/tuffant21/starfield-outpost-resource-map/issues).
