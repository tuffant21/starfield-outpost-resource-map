#!/usr/bin/env bash
# Builds the developer (hot reload) plugin and installs its stub into the game.
#
# The stub stays in Data/SFSE/Plugins and loads the core DLL straight from build-dev/Release, so after the first install a change only needs a rebuild of the
# core and F11 in the game (no restart). When the stub is already installed this script rebuilds just that: it works while the game runs.
# Installing the stub itself needs the game closed.
# Usage:  scripts/install-dev.sh [--skip-build] [--game-dir <folder>] [--deps ../deps] [--dry-run]
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

SKIP_BUILD=0 GAME_DIR="" DEPS="../deps"
while [ $# -gt 0 ]; do
	case "$1" in
		--skip-build) SKIP_BUILD=1; shift ;;
		--game-dir) GAME_DIR="${2:?--game-dir needs a folder}"; shift 2 ;;
		--deps) DEPS="${2:?--deps needs a folder}"; shift 2 ;;
		--dry-run) DRY_RUN=1; shift ;;
		-h|--help) sed -n '2,7p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) die "unknown argument: $1 (see --help)" ;;
	esac
done

game="$(get_game_dir "$GAME_DIR")"
plugins="$(get_plugin_dir "$game")"
kind="$(get_installed_kind "$plugins")"

if [ "$SKIP_BUILD" = 0 ]; then
	if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would configure and build the developer build"; else invoke_build build-dev ON "$DEPS"; fi
fi
if [ "$DRY_RUN" = 0 ] && { [ ! -f "$DEV_STUB_DLL" ] || [ ! -f "$DEV_CORE_DLL" ]; }; then die "The developer build is missing (run without --skip-build)."; fi

if [ "$kind" = dev ]; then
	if [ "$DRY_RUN" = 1 ]; then echo "The dev stub is already installed; a real run only rebuilds the core."; exit 0; fi
	say_ok "The dev stub is already installed: the core was rebuilt ($(file_hash_short "$DEV_CORE_DLL"))."
	if game_running; then echo "Press F11 in the game to load it."; fi
	exit 0
fi

if [ "$DRY_RUN" = 0 ] && game_running; then die "Starfield is running. Close it first (installing the stub needs the game closed; after that, rebuilds only need F11)."; fi
if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would install the dev stub in $plugins (replaces: $kind)"; exit 0; fi
mkdir -p "$plugins"
cp -f "$DEV_STUB_DLL" "$plugins/$DLL_NAME"
[ "$(get_installed_kind "$plugins")" = dev ] || die "The installed file is not the dev stub."
say_ok "Installed the dev stub in $plugins"
echo "It loads $DEV_CORE_DLL. After a change: scripts/install-dev.sh, then F11 in the game."
