---
name: release-notes
description: Write, revise or check the release note (release-notes/<version>.md) of Outpost Resource Map. Use when the user asks for release notes, a changelog, or says a pull request fails the "Release notes present" check.
---

# Release notes

The release note of a version lives in `release-notes/<version>.md`. The release workflows publish it as the GitHub release body and as the Nexus Mods changelog, and a pull request
that changes more than documentation cannot merge without one.

**The single source of truth for how to write the note is `.ai/RELEASE-NOTES.md`.** Read it first and follow it exactly (audience, what goes in, what stays out, style limits, the
file format, examples). Do not keep a second copy of those rules here: when the user wants the writing tuned, they edit that file.

## Write a new note
1. Find the version: the one line in the `VERSION` file at the repository root (`a.b.c`).
2. Fastest: run `scripts/new-release-notes.sh` (add `--hint "..."` for advice that only applies to this release, `--force` to replace an existing note, `--show-prompt` to see the short task the agent is started with). The script only starts an agent; the agent finds out what changed by itself, as `.ai/RELEASE-NOTES.md` describes.
3. Or write it yourself in this session: follow "How to find out what changed" in `.ai/RELEASE-NOTES.md` (previous tag, history, code, docs, issues), then write `release-notes/<version>.md` in the format from that file. Only describe what the history and the code actually show.
4. Check it: `bash .github/scripts/check-release-notes.sh --version <version>` must print that the note is valid (it is the same check the pull request runs).
5. Show the user the note and let them edit it before it is committed.

## Revise a note
Edit `release-notes/<version>.md` in place, keep the front matter (`version:` and `summary:`), and run the check again. The summary becomes the Nexus file description and must stay
under 255 characters.

## Tune how the notes are written
Edit `.ai/RELEASE-NOTES.md` (not this file), then regenerate with `scripts/new-release-notes.sh --force` and compare. `--show-prompt` shows the task the agent is given.
