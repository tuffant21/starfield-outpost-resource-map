#!/usr/bin/env bash
# Removes the plugin from the game folder.
#
# --kind release removes only the release build, --kind dev only the dev stub, --kind all (the default) removes whichever is installed.
# Your settings (controls.ini) and the log stay unless --remove-settings is given. The game should be closed; --force tries anyway.
# Usage:  scripts/uninstall.sh [--kind release|dev|all] [--remove-settings] [--force] [--game-dir <folder>] [--dry-run]
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

KIND=all REMOVE_SETTINGS=0 FORCE=0 GAME_DIR=""
while [ $# -gt 0 ]; do
	case "$1" in
		--kind) KIND="${2:?--kind needs release, dev or all}"; shift 2 ;;
		--remove-settings) REMOVE_SETTINGS=1; shift ;;
		--force) FORCE=1; shift ;;
		--game-dir) GAME_DIR="${2:?--game-dir needs a folder}"; shift 2 ;;
		--dry-run) DRY_RUN=1; shift ;;
		-h|--help) sed -n '2,6p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) die "unknown argument: $1 (see --help)" ;;
	esac
done
case "$KIND" in release|dev|all) ;; *) die "--kind takes release, dev or all (got '$KIND')." ;; esac

game="$(get_game_dir "$GAME_DIR")"
plugins="$(get_plugin_dir "$game")"
installed="$(get_installed_kind "$plugins")"

if [ "$installed" = none ]; then echo "Nothing to remove: $DLL_NAME is not in $plugins"
elif [ "$KIND" != all ] && [ "$KIND" != "$installed" ]; then echo "Not removed: the installed plugin is the $installed build, not the $KIND build."
else
	if [ "$DRY_RUN" = 0 ] && [ "$FORCE" = 0 ] && game_running; then die "Starfield is running. Close it first, or add --force to try anyway."; fi
	if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would remove the $installed build ($plugins/$DLL_NAME)"
	else rm -f "$plugins/$DLL_NAME"; say_ok "Removed the $installed build."; fi
fi

if [ "$REMOVE_SETTINGS" = 1 ]; then
	# the Documents folder can be redirected (OneDrive): ask Windows where it is
	docs="$(powershell.exe -NoProfile -Command '[Environment]::GetFolderPath("MyDocuments")' 2>/dev/null | tr -d '\r' || true)"
	if [ -n "$docs" ]; then docs="$(cygpath -u "$docs")"; else docs="$HOME/Documents"; fi
	data="$docs/My Games/Starfield/SFSE/OutpostResourceMap"
	if [ -d "$data" ]; then
		if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would remove the settings folder $data"; else rm -rf "$data"; say_ok "Removed $data"; fi
	else echo "No settings folder at $data"; fi
fi
