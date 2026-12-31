#!/usr/bin/env bash
# Builds the plugin and creates the release zip: dist/OutpostResourceMap-<version>.zip
#
# MSVC_TOOLSET, when set, is passed to CMake as -T to fix the compiler (build.yml sets v143,version=14.44).
# The version defaults to the one in the VERSION file (the only place it is written, see version.sh); --version only changes the name of the zip.
# Runs in Git Bash on Windows (the build is MSVC through CMake) and in GitHub Actions on windows-latest. Run it from anywhere:
#   bash .github/scripts/package.sh [--version 1.1.0] [--deps ../deps]
#
# The zip is written with forward-slash entry names (zip, 7-Zip, or Windows' own tar.exe; PowerShell's Compress-Archive only as the last resort), and its entries are checked afterwards:
# a zip with backslash separators or a missing file fails the script instead of reaching players (MO2 and Vortex read such zips wrongly).
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../.."
. .github/scripts/version.sh

VERSION=""
DEPS="../deps"
while [ $# -gt 0 ]; do
	case "$1" in
		--version) VERSION="${2:?--version needs a value}"; shift 2 ;;
		--deps) DEPS="${2:?--deps needs a folder}"; shift 2 ;;
		-h|--help) sed -n '2,10p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) echo "Unknown argument: $1 (see --help)" >&2; exit 1 ;;
	esac
done

die() { echo "package: $1" >&2; exit 1; }

[ -n "$VERSION" ] || VERSION="$(version_now)"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "the version must be like 1.2.0 (found '${VERSION}'); it comes from the VERSION file."
[ -d "$DEPS/imgui" ] && [ -d "$DEPS/minhook" ] || die "imgui and minhook were not found in '$DEPS' (give --deps <folder>)."

# ---- cmake: from PATH, or the copy that ships with Visual Studio
CMAKE="$(command -v cmake || true)"
if [ -z "$CMAKE" ]; then
	for root in "/c/Program Files (x86)/Microsoft Visual Studio" "/c/Program Files/Microsoft Visual Studio"; do
		if [ -d "$root" ]; then
			CMAKE="$(find "$root" -type f -ipath '*/CMake/bin/cmake.exe' 2>/dev/null | head -n 1)"
			[ -z "$CMAKE" ] || break
		fi
	done
fi
[ -n "$CMAKE" ] || die "cmake not found: install CMake or the Visual Studio C++ workload."

# the dependencies folder as CMake (a Windows program) wants to read it: D:/path, not /d/path
DEPS_ABS="$(cd "$DEPS" && { pwd -W 2>/dev/null || pwd; })"

"$CMAKE" -S . -B build -A x64 ${MSVC_TOOLSET:+-T "$MSVC_TOOLSET"} "-DDEPS=${DEPS_ABS}" || die "cmake configure failed"
"$CMAKE" --build build --config Release || die "build failed"
[ -f build/Release/OutpostResourceMap.dll ] || die "build failed: OutpostResourceMap.dll not found"

# ---- the layout inside the zip
STAGE="dist/pkg"
rm -rf "$STAGE"
# The zip root is the content of the game's Data folder (SFSE/...), like the Address Library archive, so MO2 and Vortex accept it.
# Nothing else goes in: a Licenses or Examples folder at the root makes MO2 report "content of data not valid".
# The readme, example ini files and licenses are in the repository (docs/) and on the Nexus page.
mkdir -p "$STAGE/SFSE/Plugins"
cp build/Release/OutpostResourceMap.dll "$STAGE/SFSE/Plugins/"

# ---- the zip. Paths are relative to the staging folder so that no Windows/MSYS path conversion is involved.
ZIP="dist/OutpostResourceMap-${VERSION}.zip"
rm -f "$ZIP"
ENTRIES=(SFSE)
make_zip() {
	local sevenzip="" wintar="/c/Windows/System32/tar.exe"
	if command -v zip >/dev/null 2>&1; then
		( cd "$STAGE" && zip -q -r "../OutpostResourceMap-${VERSION}.zip" "${ENTRIES[@]}" ); return
	fi
	for candidate in 7z 7za "/c/Program Files/7-Zip/7z.exe" "/c/Program Files (x86)/7-Zip/7z.exe"; do
		if command -v "$candidate" >/dev/null 2>&1 || [ -x "$candidate" ]; then sevenzip="$candidate"; break; fi
	done
	if [ -n "$sevenzip" ]; then
		( cd "$STAGE" && "$sevenzip" a -tzip -bso0 -bsp0 "../OutpostResourceMap-${VERSION}.zip" "${ENTRIES[@]}" ); return
	fi
	if [ -x "$wintar" ]; then   # Windows 10+ ships bsdtar, which writes a zip when asked by the extension
		( cd "$STAGE" && "$wintar" -a -c -f "../OutpostResourceMap-${VERSION}.zip" "${ENTRIES[@]}" ); return
	fi
	if command -v powershell.exe >/dev/null 2>&1; then
		echo "package: warning: no zip, 7-Zip or tar.exe found; using Compress-Archive (the entry check below catches backslash separators)" >&2
		( cd "$STAGE" && powershell.exe -NoProfile -Command "Compress-Archive -Path SFSE -DestinationPath ../OutpostResourceMap-${VERSION}.zip" ); return
	fi
	die "no tool to create a zip was found (zip, 7z, Windows tar.exe or PowerShell)."
}
make_zip
[ -f "$ZIP" ] || die "the zip was not created."

# ---- check the entries: forward slashes only, and the files the installers expect
list_zip() {
	if command -v unzip >/dev/null 2>&1; then unzip -Z1 "$ZIP"; return; fi
	if [ -x /c/Windows/System32/tar.exe ]; then /c/Windows/System32/tar.exe -tf "$ZIP"; return; fi
	return 1
}
if entries="$(list_zip)"; then
	if printf '%s\n' "$entries" | grep -q '\\'; then die "the zip has backslash path separators ($(printf '%s\n' "$entries" | grep -m1 '\\')). Install zip or 7-Zip and run again."; fi
	for needed in SFSE/Plugins/OutpostResourceMap.dll; do
		printf '%s\n' "$entries" | grep -qx "$needed" || die "the zip has no '${needed}'."
	done
else
	echo "package: warning: no unzip or tar.exe to list the zip, so its entries were not checked." >&2
fi

echo "Created $ZIP"
