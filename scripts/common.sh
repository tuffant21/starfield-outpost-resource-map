#!/usr/bin/env bash
# Shared helpers for the scripts in this folder (sourced: . "$(dirname "${BASH_SOURCE[0]}")/common.sh"). Not meant to be run on its own.
# Runs in Git Bash on Windows.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DLL_NAME="OutpostResourceMap.dll"
RELEASE_DLL="$REPO_ROOT/build/Release/$DLL_NAME"
DEV_STUB_DLL="$REPO_ROOT/build-dev/dev/$DLL_NAME"
DEV_CORE_DLL="$REPO_ROOT/build-dev/Release/OutpostResourceMapCore.dll"

DRY_RUN=0   # set to 1 by --dry-run: say what would be done, change nothing

die() { echo "error: $1" >&2; exit 1; }
say_ok() { printf '\033[32m%s\033[0m\n' "$1"; }
say_warn() { printf '\033[33m%s\033[0m\n' "$1"; }

# the game folder: --game-dir, else the STARFIELD_DIR environment variable, else the Starfield folder of any Steam library
get_game_dir() {
	local override="${1:-}" candidates=() steam vdf line path c
	[ -z "$override" ] || candidates+=("$override")
	[ -z "${STARFIELD_DIR:-}" ] || candidates+=("$STARFIELD_DIR")
	steam="${PROGRAMFILES_X86:-/c/Program Files (x86)}/Steam"
	candidates+=("$steam/steamapps/common/Starfield")
	vdf="$steam/steamapps/libraryfolders.vdf"
	if [ -f "$vdf" ]; then
		while IFS= read -r line; do
			if [[ "$line" =~ \"path\"[[:space:]]+\"([^\"]+)\" ]]; then
				path="${BASH_REMATCH[1]//\\\\/\\}"
				candidates+=("$(cygpath -u "$path")/steamapps/common/Starfield")
			fi
		done < "$vdf"
	fi
	for c in "${candidates[@]}"; do
		# a Windows path (D:\Games\Starfield) is as good as a Unix one
		if [[ "$c" =~ ^[A-Za-z]:[\\/] ]]; then c="$(cygpath -u "$c")"; fi
		if [ -f "$c/Starfield.exe" ]; then (cd "$c" && pwd); return 0; fi
	done
	die "Starfield was not found. Pass --game-dir <folder with Starfield.exe> or set the STARFIELD_DIR environment variable."
}

get_plugin_dir() { printf '%s/Data/SFSE/Plugins\n' "$1"; }

game_running() { tasklist //FI "IMAGENAME eq Starfield.exe" //NH 2>/dev/null | grep -qi "Starfield.exe"; }

# "release", "dev" (the hot reload stub) or "none": what is installed, told by the plugin name that is inside the stub
get_installed_kind() {
	local dll="$1/$DLL_NAME"
	if [ ! -f "$dll" ]; then echo none; return; fi
	if grep -aqF "Outpost Resource Map (hot reload)" "$dll"; then echo dev; else echo release; fi
}

# cmake from PATH, or the copy that ships with Visual Studio
find_cmake() {
	local cmake root
	cmake="$(command -v cmake || true)"
	if [ -z "$cmake" ]; then
		for root in "/c/Program Files (x86)/Microsoft Visual Studio" "/c/Program Files/Microsoft Visual Studio"; do
			if [ -d "$root" ]; then
				cmake="$(find "$root" -type f -ipath '*/CMake/bin/cmake.exe' 2>/dev/null | head -n 1)"
				[ -z "$cmake" ] || break
			fi
		done
	fi
	[ -n "$cmake" ] || die "cmake not found: install CMake or the Visual Studio C++ workload"
	printf '%s\n' "$cmake"
}

# configures (when needed) and builds one folder. invoke_build <folder> <ON|OFF hot reload> <deps folder>
invoke_build() {
	local folder="$1" hot="$2" deps="$3" cmake deps_abs
	cmake="$(find_cmake)"
	[ -d "$REPO_ROOT/$deps" ] || [ -d "$deps" ] || die "the dependencies folder '$deps' was not found (give --deps <folder>)"
	if [ -d "$deps" ]; then deps_abs="$(cd "$deps" && { pwd -W 2>/dev/null || pwd; })"; else deps_abs="$(cd "$REPO_ROOT/$deps" && { pwd -W 2>/dev/null || pwd; })"; fi
	"$cmake" -S "$REPO_ROOT" -B "$REPO_ROOT/$folder" -A x64 "-DHOT_RELOAD=$hot" "-DDEPS=$deps_abs" || die "cmake configure failed"
	"$cmake" --build "$REPO_ROOT/$folder" --config Release || die "build failed"
}

file_hash_short() { sha256sum "$1" | cut -c1-12; }
