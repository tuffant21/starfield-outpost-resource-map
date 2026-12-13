#!/usr/bin/env bash
# Pull request check: the plugin version must go up when the change is more than documentation.
#
# The version is Pack(a, b, c, d) in src/main.cpp; the release workflow publishes a.b.c (d is not part of the release version), so a.b.c must be greater than on the base branch.
# A pull request that only changes documentation or repository configuration passes without a bump (a change is not a feature or a bug fix then).
#
# Environment: BASE (base branch name, for example main), HEAD_SHA (the pull request's head commit).
# Optional: EXEMPT (extended regular expression of paths that never need a bump).
set -euo pipefail

: "${BASE:?BASE is not set}"
: "${HEAD_SHA:?HEAD_SHA is not set}"
# docs/, .ai/ (agent and developer documentation), .github/ (workflows, instructions), and Markdown files in the repository root (README.md, QA.md, CLAUDE.md ...)
EXEMPT="${EXEMPT:-^(docs/|\\.ai/|\\.github/|[^/]+\\.md\$)}"
BASE_REF="${BASE_REF:-origin/${BASE}}"
FILE="src/main.cpp"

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

# the first "Pack(a, b, c, d)" with numbers in the file: prints "a.b.c" (nothing when there is none)
read_version() {
	sed -nE 's/.*Pack\( *([0-9]+), *([0-9]+), *([0-9]+), *[0-9]+ *\).*/\1.\2.\3/p' | head -n 1
}

head_version="$(git show "${HEAD_SHA}:${FILE}" | read_version)"
base_version="$(git show "${BASE_REF}:${FILE}" | read_version)"
line="$(git show "${HEAD_SHA}:${FILE}" | grep -nE 'Pack\( *[0-9]+, *[0-9]+, *[0-9]+, *[0-9]+ *\)' | head -n 1 | cut -d: -f1 || true)"

if [ -z "$head_version" ]; then
	echo "::error file=${FILE},title=Version check::Could not find the version (Pack(a, b, c, d)) in ${FILE} on this branch."
	exit 1
fi
if [ -z "$base_version" ]; then
	echo "::error file=${FILE},title=Version check::Could not find the version (Pack(a, b, c, d)) in ${FILE} on ${BASE}, so it cannot be compared."
	exit 1
fi

newest="$(printf '%s\n%s\n' "$base_version" "$head_version" | sort -V | tail -n 1)"
if [ "$head_version" != "$base_version" ] && [ "$newest" = "$head_version" ]; then
	echo "::notice file=${FILE},line=${line:-1},title=Version check::Version incremented: ${base_version} -> ${head_version}."
	summary "### Version check"
	summary "Version incremented: \`${base_version}\` -> \`${head_version}\`."
	exit 0
fi

echo "::error file=${FILE},line=${line:-1},title=Version not incremented::This pull request changes more than documentation but the version is still ${head_version} (${BASE} has ${base_version}). Raise Pack(a, b, c, d) in ${FILE} (a.b.c is the release version; d is ignored)."
summary "### Version check failed"
summary "The version is \`${head_version}\` and \`${BASE}\` has \`${base_version}\`. Raise \`Pack(a, b, c, d)\` in \`${FILE}\` (\`a.b.c\` is the release version; \`d\` is ignored)."
summary ""
summary "Files that need a version increment:"
summary '```'
summary "$others"
summary '```'
exit 1
