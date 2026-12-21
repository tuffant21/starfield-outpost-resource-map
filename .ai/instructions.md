# Instructions for AI agents (Claude Code, GitHub Copilot)

This file is the single source: `CLAUDE.md` and `.github/copilot-instructions.md` are symlinks to it. Edit it here.

SFSE plugin for Starfield (C++20, MSVC). It runs inside the game for hours, hooks the renderer and the game's menus, and does work every frame.

## Where things are
* Design, game facts, findings: `.ai/NOTES.md`. Game-version portability (Address Library IDs): `.ai/PORTABILITY.md`.
* **Before touching `src/scaleform.*` or `src/menuui.cpp` read `.ai/SCALEFORM.md`** (rules and crash history of the menu code).
* Release notes: every version needs `release-notes/<version>.md` (the pull request check "Release notes present" and the release workflow require it; it becomes the GitHub release body and the Nexus changelog). Write it with `scripts/new-release-notes.sh` or the `release-notes` skill; how the AI writes it is tuned in `.ai/RELEASE-NOTES.md`.
* Test steps for pull requests: `docs/qa.md`. When a problem needed several rounds of testing, add a test: see `.ai/QA-MAINTENANCE.md`.

## Rules
* Never push to `main` without asking (a push to `main` runs the release workflow). Work on a branch.
* Do not commit extracted game files or decompiled code. No personal data (email, user names, local paths) in commits.

## Logging
Use the `RS_LOG_ERROR/WARN/INFO/DEBUG/TRACE` macros from `src/log.h` (never call `Log` directly; arguments are not evaluated when the level is off). The `LogLevel` setting picks the threshold (default Info). Error: a feature failed or is off. Warn: degraded but running (fallback, ignored setting, slow call). Info: one-time lifecycle/config lines only, never per frame. Debug: state changes and summaries for bug reports. Trace: per-event detail (per capture, per cell, per POI). Per-frame messages must be Debug or Trace and change- or time-throttled (`RS_LOG_THROTTLED`). Guard diagnostic loops with `LogEnabled(LogLevel::Debug)`.

## Commit messages
The release notes are written from the commit messages and the code changes, so a commit says what changed **for the player**, not only what the code did. When a commit changes anything a player can see or do, its body lists each such effect, one line each ("Clicking a resource chip now filters the Surface Map too", "Hovering a locked chip shows a message", "A click on a chip no longer places a marker"), and names the screens it applies to. A subject like "Add chip selection" alone loses everything the body does not say. Purely internal commits (refactors, logging) can stay short.

## Reviewing a pull request: always check these two things
**Memory and resource leaks.** Everything acquired must be released on every path, including early returns and failures: `new`/`malloc`, `LoadLibrary`, handles, threads, D3D12/DXGI objects, ImGui resources, MinHook hooks (removed on stop and on hot reload). Prefer RAII; flag raw owning pointers. Caches, containers and statics must not grow without bound (look for data added every frame, per planet or per menu open and never erased). Values the game's menu movies hand out must be released from where they were filled in, never copied.

**Performance.** Per-frame code (the Present hook, the Surface Map update, the scanner menu's frame function, ImGui drawing) is a hot path. Flag, naming the function: heap allocations (`std::string`, `std::vector`, `std::function`) every frame, repeated game calls or lookups that could be cached or skipped when nothing changed (compare a cheap counter or signature first), locks held across slow work or I/O, quadratic loops over map cells, unthrottled logging. Suggest the cheaper alternative. Ignore rarely run code (startup, key press, planet change).

**How to report.** Only report what you can point to: the function, the path, what accumulates or how often it runs. One short comment per issue with a concrete fix; no style nits. If new per-frame work or a new resource has no visible cleanup or cost, ask. Never suggest weakening the guards around game calls, the lock or the fault counting.
