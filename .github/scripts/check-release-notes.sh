#!/usr/bin/env bash
# Checks the release note of a version, exports it for the GitHub release and Nexus Mods, or checks a pull request for the note it needs.
#
# The release notes live in release-notes/<version>.md (.ai/RELEASE-NOTES.md has the format and says how they are written; scripts/new-release-notes.sh writes one with AI).
#
# Usage:
#   .github/scripts/check-release-notes.sh --version 1.2.0
#       checks release-notes/1.2.0.md in the working tree
#   .github/scripts/check-release-notes.sh --version 1.2.0 --export-to DIR
#       checks it, then writes the texts the release workflows publish into DIR:
#         github.md              the GitHub release body (the summary, then the notes)
#         nexus-description.txt  the one-line file description on Nexus Mods (the summary, 255 characters at most)
#         nexus-changelog.txt    the changelog on Nexus Mods (plain text: no Markdown marks)
#   BASE=main HEAD_SHA=<sha> .github/scripts/check-release-notes.sh
#       pull request mode (used by .github/workflows/release-notes-check.yml): when the change is more than documentation or repository configuration,
#       release-notes/<version>.md must exist in the head commit, where <version> is the one in the VERSION file, and the pull request must add or change it
#       (an existing note of an earlier release does not count). Optional: EXEMPT, BASE_REF.
# Exit code 0 when everything is fine, 1 with the reasons otherwise.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../.."

# docs/, .ai/, .github/, release-notes/ (the notes themselves), scripts/, release/ (the old docs folder) and Markdown files in the repository root never need a note. Keep this list in step with EXEMPT in check-version.sh.
EXEMPT="${EXEMPT:-^(docs/|\\.ai/|\\.github/|release-notes/|scripts/|release/|[^/]+\\.md\$)}"
MAX_SUMMARY=255   # what Nexus Mods allows for a file description
MAX_LENGTH=6000

summary_out() { if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then printf '%s\n' "$1" >> "$GITHUB_STEP_SUMMARY"; fi; }
problem() {   # problem "message" [file]
	if [ -n "${GITHUB_ACTIONS:-}" ]; then
		if [ -n "${2:-}" ]; then echo "::error file=$2,title=Release notes::$1"; else echo "::error title=Release notes::$1"; fi
	else
		echo "  $1" >&2
	fi
}
ok() { if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::notice title=Release notes::$1"; else echo "$1"; fi; }

. "$(dirname "${BASH_SOURCE[0]}")/version.sh"   # version_at REV: the version in the VERSION file as of a revision

# ---- the parts of a note. All of them read the file with the line endings removed.
note_clean() { tr -d '\r' < "$1" | sed '1s/^\xEF\xBB\xBF//'; }
# the line number of the closing "---" of the front matter (nothing when the note has none)
front_end() { note_clean "$1" | awk 'NR == 1 { if ($0 !~ /^---[[:space:]]*$/) exit; next } /^---[[:space:]]*$/ { print NR; exit }'; }
front_value() {   # front_value file key
	local end; end="$(front_end "$1")"
	[ -n "$end" ] || return 0
	note_clean "$1" | sed -n "2,$((end - 1))p" | sed -nE "s/^[[:space:]]*$2[[:space:]]*:[[:space:]]*(.*[^[:space:]])[[:space:]]*\$/\\1/Ip" | head -n 1
}
note_body() {
	local end; end="$(front_end "$1")"
	[ -n "$end" ] || return 0
	note_clean "$1" | sed -n "$((end + 1)),\$p"
}

# check_note file expected_version relative_path: prints each problem and returns 1 when there are any
check_note() {
	local file="$1" expected="$2" rel="$3" bad=0 end version summary length
	end="$(front_end "$file")"
	if [ -z "$end" ]; then
		problem "The note must start with a front matter block: a line '---', 'version: ...', 'summary: ...', and a closing line '---'." "$rel"
		return 1
	fi
	version="$(front_value "$file" version)"
	summary="$(front_value "$file" summary)"
	if [ -z "$version" ]; then problem "The front matter has no 'version:' line." "$rel"; bad=1
	elif [ "$version" != "$expected" ]; then problem "The front matter says version ${version} but this note is for ${expected}." "$rel"; bad=1; fi
	if [ -z "$summary" ]; then problem "The front matter has no 'summary:' line (one sentence; it becomes the Nexus file description)." "$rel"; bad=1
	elif [ "${#summary}" -gt "$MAX_SUMMARY" ]; then problem "The summary is ${#summary} characters; Nexus Mods allows ${MAX_SUMMARY}." "$rel"; bad=1; fi
	if ! note_body "$file" | grep -Eq '^[[:space:]]*[-*][[:space:]]+[^[:space:]]'; then problem "The note has no bullet (a line starting with '- ')." "$rel"; bad=1; fi
	length="$(note_clean "$file" | wc -m | tr -d '[:space:]')"
	if [ "$length" -gt "$MAX_LENGTH" ]; then problem "The note is ${length} characters; keep it under ${MAX_LENGTH}." "$rel"; bad=1; fi
	if note_clean "$file" | grep -Eiq '\b(TODO|TBD|FIXME)\b|lorem ipsum|<[^>]+>'; then problem "The note still contains a placeholder (TODO, TBD, FIXME or <...>)." "$rel"; bad=1; fi
	return "$bad"
}

# the note as plain text for Nexus Mods: headings become "Heading:", links keep only their text, no bold or code marks, no (#123) issue references, bullets are "- ", a blank line before each heading
plain_text() {
	sed -E 's/^#{1,6}[[:space:]]*(.*[^[:space:]])[[:space:]]*$/\1:/; s/\[([^]]+)\]\([^)]*\)/\1/g; s/\*\*//g; s/`//g; s/[[:space:]]*\(#[0-9]+(, #[0-9]+)*\)//g; s/^[[:space:]]*\*[[:space:]]+/- /; s/[[:space:]]+$//' |
		awk '/^[^-].*:$/ && NR > 1 && prev != "" { print "" } { print; prev = $0 }' |
		sed -e :a -e '/^\n*$/{$d;N;ba' -e '}'
}

export_note() {   # export_note file dir
	local file="$1" dir="$2"
	mkdir -p "$dir"
	{ front_value "$file" summary; echo; note_body "$file" | sed -e :a -e '/^\n*$/{$d;N;ba' -e '}'; } > "$dir/github.md"
	front_value "$file" summary > "$dir/nexus-description.txt"
	note_body "$file" | plain_text > "$dir/nexus-changelog.txt"
}

# ---- arguments
VERSION=""; EXPORT_TO=""
while [ $# -gt 0 ]; do
	case "$1" in
		--version) VERSION="${2:?--version needs a value}"; shift 2 ;;
		--export-to) EXPORT_TO="${2:?--export-to needs a folder}"; shift 2 ;;
		-h|--help) sed -n '2,19p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) echo "Unknown argument: $1 (see --help)" >&2; exit 1 ;;
	esac
done

# ---- one version: check the file in the working tree (and export it)
if [ -n "$VERSION" ]; then
	rel="release-notes/${VERSION}.md"
	if [ ! -f "$rel" ]; then
		problem "There is no release note for version ${VERSION}: create ${rel} (scripts/new-release-notes.sh writes it with AI; the format is in .ai/RELEASE-NOTES.md)." "$rel"
		exit 1
	fi
	if ! check_note "$rel" "$VERSION" "$rel"; then exit 1; fi
	if [ -n "$EXPORT_TO" ]; then export_note "$rel" "$EXPORT_TO"; fi
	ok "${rel} is valid."
	exit 0
fi

# ---- pull request mode
: "${BASE:?BASE is not set (or give --version)}"
: "${HEAD_SHA:?HEAD_SHA is not set}"
BASE_REF="${BASE_REF:-origin/${BASE}}"

changed="$(git diff --name-only "${BASE_REF}...${HEAD_SHA}")"
others="$(printf '%s\n' "$changed" | grep -Ev "$EXEMPT" | grep -v '^$' || true)"
if [ -z "$others" ]; then
	ok "Only documentation or repository configuration changed; no release note needed."
	summary_out "### Release notes"
	summary_out "Only documentation or repository configuration changed, so no release note is needed."
	exit 0
fi

version="$(version_at "${HEAD_SHA}")"
if [ -z "$version" ]; then problem "Could not find the version in the VERSION file on this branch (it must hold one line like 1.2.0)." "VERSION"; exit 1; fi
rel="release-notes/${version}.md"
# The note of the version in VERSION may already exist (an earlier release, or a pull request that did not raise the version): it must be part of this pull request's change.
if ! printf '%s\n' "$changed" | grep -Fxq "$rel"; then
	problem "This pull request changes more than documentation, but it does not add or change ${rel}, the note for version ${version}. Raise the version (scripts/bump-version.sh), then run scripts/new-release-notes.sh and commit the file (the format is in .ai/RELEASE-NOTES.md)." "$rel"
	summary_out "### Release notes check failed"
	summary_out "This pull request does not add or change \`${rel}\`. Raise the version, then run \`scripts/new-release-notes.sh\` and commit the file."
	exit 1
fi
if ! git cat-file -e "${HEAD_SHA}:${rel}" 2>/dev/null; then
	problem "This pull request changes more than documentation, so version ${version} needs a release note, and ${rel} does not exist. Run scripts/new-release-notes.sh and commit the file (the format is in .ai/RELEASE-NOTES.md)." "$rel"
	summary_out "### Release notes check failed"
	summary_out "Version \`${version}\` needs \`${rel}\`. Run \`scripts/new-release-notes.sh\` and commit the file."
	exit 1
fi
tmp="$(mktemp)"; trap 'rm -f "$tmp"' EXIT
git show "${HEAD_SHA}:${rel}" > "$tmp"
if ! check_note "$tmp" "$version" "$rel"; then
	summary_out "### Release notes check failed"
	summary_out "\`${rel}\` exists but is not valid; see the errors above."
	exit 1
fi
ok "${rel} exists and is valid."
summary_out "### Release notes"
summary_out "\`${rel}\` exists and is valid."
exit 0
