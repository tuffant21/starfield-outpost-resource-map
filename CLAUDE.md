# Notes for AI sessions on this repository

* **Before touching `src/scaleform.*` or `src/menuui.cpp` read `docs/SCALEFORM.md`.** Calling into the game's menu movies corrupts memory in non-obvious ways (copying a managed value, reading a
  string, wrong thread). The document lists the rules, every crash we hit and how to debug a crash from Event Viewer / a minidump.
* General design, game facts and findings: `docs/NOTES.md`. Game-version portability (Address Library IDs): `docs/PORTABILITY.md`.
* Never push to `main` without asking (a push to `main` runs the release workflow). Do not commit extracted game files or decompiled code.
