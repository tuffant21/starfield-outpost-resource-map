#!/usr/bin/env bash
# Builds the release plugin and installs it into the game: Data/SFSE/Plugins/OutpostResourceMap.dll.
#
# Replaces whatever is installed (a dev stub too). The game must be closed. Add --skip-build to install the last build as it is.
# Usage:  scripts/install-release.sh [--skip-build] [--game-dir <folder>] [--deps ../deps] [--dry-run]
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

SKIP_BUILD=0 GAME_DIR="" DEPS="../deps"
while [ $# -gt 0 ]; do
	case "$1" in
		--skip-build) SKIP_BUILD=1; shift ;;
		--game-dir) GAME_DIR="${2:?--game-dir needs a folder}"; shift 2 ;;
		--deps) DEPS="${2:?--deps needs a folder}"; shift 2 ;;
		--dry-run) DRY_RUN=1; shift ;;
		-h|--help) sed -n '2,6p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) die "unknown argument: $1 (see --help)" ;;
	esac
done

game="$(get_game_dir "$GAME_DIR")"
plugins="$(get_plugin_dir "$game")"
if [ "$DRY_RUN" = 0 ] && game_running; then die "Starfield is running. Close it first (the plugin cannot be replaced while it is loaded)."; fi

if [ "$SKIP_BUILD" = 0 ]; then
	if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would configure and build the release build"; else invoke_build build OFF "$DEPS"; fi
fi
if [ "$DRY_RUN" = 0 ] && [ ! -f "$RELEASE_DLL" ]; then die "Nothing to install: $RELEASE_DLL does not exist (run without --skip-build)."; fi

before="$(get_installed_kind "$plugins")"
if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would install the release build in $plugins (replaces: $before)"; exit 0; fi
mkdir -p "$plugins"
cp -f "$RELEASE_DLL" "$plugins/$DLL_NAME"
[ "$(file_hash_short "$plugins/$DLL_NAME")" = "$(file_hash_short "$RELEASE_DLL")" ] || die "The installed file does not match the build."
say_ok "Installed the release build ($(file_hash_short "$plugins/$DLL_NAME")) in $plugins"
