#!/usr/bin/env bash
# Sets the plugin version, which is written in one place: the VERSION file at the repository root.
#
# VERSION holds one line, a.b.c. Everything else reads it: CMake compiles it into the plugin (src/version.h), .github/scripts/package.sh names the zip from it, and the pull request
# version check, the release workflow and the release notes check read it in GitHub. No other file repeats the number.
# Give the new version with --version 1.2.0, or count up from the current one with --major, --minor (alias --feature) or --patch (alias --bug). A version that is not higher than the current one is refused (the pull
# request version check would fail on it) unless --force is given. --check prints the current version and checks that VERSION is well formed. --dry-run shows what would change.
# After raising the version, write its release note (release-notes/<version>.md): scripts/new-release-notes.sh does it with AI.
#
# Usage:  scripts/bump-version.sh --version 1.2.0
#         scripts/bump-version.sh --major
#         scripts/bump-version.sh --minor     (or --feature)
#         scripts/bump-version.sh --patch     (or --bug)
#         scripts/bump-version.sh --check
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

NEW="" BUMP="" CHECK=0 FORCE=0
while [ $# -gt 0 ]; do
	case "$1" in
		--version) NEW="${2:?--version needs a value}"; shift 2 ;;
		--major) BUMP=major; shift ;;
		--minor|--feature) BUMP=minor; shift ;;
		--patch|--bug) BUMP=patch; shift ;;
		--check) CHECK=1; shift ;;
		--force) FORCE=1; shift ;;
		--dry-run) DRY_RUN=1; shift ;;
		-h|--help) sed -n '2,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		-*) die "unknown argument: $1 (see --help)" ;;
		*) NEW="$1"; shift ;;   # a bare version works too
	esac
done

FILE="$REPO_ROOT/VERSION"
[ -f "$FILE" ] || die "The VERSION file is missing from the repository root."
text="$(tr -d '[:space:]' < "$FILE")"
[[ "$text" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "VERSION must hold one version like 1.2.0 (found '$text')."
IFS=. read -r cmaj cmin cpat <<< "$text"

if [ "$CHECK" = 1 ]; then say_ok "VERSION: $text"; exit 0; fi

if [ -n "$BUMP" ]; then
	case "$BUMP" in
		major) new="$((cmaj + 1)).0.0" ;;
		minor) new="${cmaj}.$((cmin + 1)).0" ;;
		patch) new="${cmaj}.${cmin}.$((cpat + 1))" ;;
		*) die "Unknown bump '$BUMP'." ;;
	esac
elif [ -n "$NEW" ]; then
	[[ "$NEW" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "A version is three numbers like 1.2.0 (got '$NEW')."
	new="$NEW"
else
	die "Give the new version (--version 1.2.0) or --major, --minor (--feature) or --patch (--bug). The current version is $text."
fi
IFS=. read -r nmaj nmin npat <<< "$new"
# the version is packed into SFSE's version record: major and minor are one byte each, patch twelve bits
if [ "$nmaj" -gt 255 ] || [ "$nmin" -gt 255 ] || [ "$npat" -gt 4095 ]; then die "Out of range: major and minor go up to 255, patch up to 4095."; fi
# higher than the current one? compare the three numbers
higher=0
if [ "$nmaj" -ne "$cmaj" ]; then [ "$nmaj" -gt "$cmaj" ] && higher=1
elif [ "$nmin" -ne "$cmin" ]; then [ "$nmin" -gt "$cmin" ] && higher=1
elif [ "$npat" -gt "$cpat" ]; then higher=1; fi
if [ "$higher" = 0 ] && [ "$FORCE" = 0 ]; then die "$new is not higher than the current $text (the pull request version check would fail). Add --force to set it anyway."; fi

echo "Version $text -> $new"
if [ "$DRY_RUN" = 1 ]; then echo "[dry-run] would set VERSION to $new"; else printf '%s\n' "$new" > "$FILE"; fi
say_ok "Done. Now write the release note: scripts/new-release-notes.sh (release-notes/$new.md is required to merge and to release)."
