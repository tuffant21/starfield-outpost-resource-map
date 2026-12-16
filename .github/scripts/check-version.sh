#!/usr/bin/env bash
# Pull request check: the plugin version must go up when the change is more than documentation.
#
# The version is the one line in the VERSION file (a.b.c; see version.sh, which also reads the old Pack(a, b, c, d) in src/main.cpp of base revisions from before VERSION existed), so a.b.c must be greater than on the base branch.
# A pull request that only changes documentation or repository configuration passes without a bump (a change is not a feature or a bug fix then).
#
# Environment: BASE (base branch name, for example main), HEAD_SHA (the pull request's head commit).
# Optional: EXEMPT (extended regular expression of paths that never need a bump).
set -euo pipefail

: "${BASE:?BASE is not set}"
: "${HEAD_SHA:?HEAD_SHA is not set}"
# docs/, .ai/ (agent and developer documentation), .github/ (workflows, instructions), release-notes/ (the release notes), scripts/ (helper scripts, never in the zip), release/ (the old docs folder, now docs/) and Markdown files in the repository root (README.md, QA.md, CLAUDE.md ...)
# Keep this list in step with EXEMPT in check-release-notes.sh.
EXEMPT="${EXEMPT:-^(docs/|\\.ai/|\\.github/|release-notes/|scripts/|release/|[^/]+\\.md\$)}"
BASE_REF="${BASE_REF:-origin/${BASE}}"
FILE="VERSION"

. "$(dirname "${BASH_SOURCE[0]}")/version.sh"

summary() { if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then printf '%s\n' "$1" >> "$GITHUB_STEP_SUMMARY"; fi; }

changed="$(git diff --name-only "${BASE_REF}...${HEAD_SHA}")"
if [ -z "$changed" ]; then
	echo "::notice title=Version check::No changed files; nothing to check."
	exit 0
fi

others="$(printf '%s\n' "$changed" | grep -Ev "$EXEMPT" || true)"
if [ -z "$others" ]; then
	echo "::notice title=Version check::Only documentation / repository configuration changed; no version increment needed."
	summary "### Version check"
	summary "Only documentation or repository configuration changed, so no version increment is needed."
	exit 0
fi

head_version="$(version_at "${HEAD_SHA}")"
base_version="$(version_at "${BASE_REF}")"
line=1

if [ -z "$head_version" ]; then
	echo "::error file=${FILE},title=Version check::Could not find the version in ${FILE} on this branch (it must hold one line like 1.2.0)."
	exit 1
fi
if [ -z "$base_version" ]; then
	echo "::error file=${FILE},title=Version check::Could not find the version on ${BASE} (neither ${FILE} nor Pack(a, b, c, d) in src/main.cpp), so it cannot be compared."
	exit 1
fi

newest="$(printf '%s\n%s\n' "$base_version" "$head_version" | sort -V | tail -n 1)"
if [ "$head_version" != "$base_version" ] && [ "$newest" = "$head_version" ]; then
	echo "::notice file=${FILE},line=${line:-1},title=Version check::Version incremented: ${base_version} -> ${head_version}."
	summary "### Version check"
	summary "Version incremented: \`${base_version}\` -> \`${head_version}\`."
	exit 0
fi

echo "::error file=${FILE},line=${line:-1},title=Version not incremented::This pull request changes more than documentation but the version is still ${head_version} (${BASE} has ${base_version}). Raise the version in ${FILE} (scripts/bump-version.sh does it)."
summary "### Version check failed"
summary "The version is \`${head_version}\` and \`${BASE}\` has \`${base_version}\`. Raise the version in \`${FILE}\` (\`scripts/bump-version.sh\` does it)."
summary ""
summary "Files that need a version increment:"
summary '```'
summary "$others"
summary '```'
exit 1
