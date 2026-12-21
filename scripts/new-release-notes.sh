#!/usr/bin/env bash
# Writes the release note of the current version: starts a Claude Code agent and lets it find out what changed.
#
# The script only says which version the note is for and hands over to the agent. The agent follows .ai/RELEASE-NOTES.md: it looks at the git history, the code, the docs and the
# GitHub issues itself (read-only commands), and replies with the note. The script saves the reply as release-notes/<version>.md and runs the pull request check on it.
# To change how the note is found or written, edit .ai/RELEASE-NOTES.md. --hint adds advice for this release only.
# Needs the Claude Code CLI (`claude`) installed and signed in. GitHub issues are read with the `gh` CLI when it is installed (optional).
#
# Usage:  scripts/new-release-notes.sh
#         scripts/new-release-notes.sh --hint "say that the frame rate is better when zoomed out" --force
#   Options: --version X.Y.Z (default: the VERSION file; a released version is described as of its tag)  --hint "text"  --issue 5,7  --model <name>  --force  --show-prompt (print the task, do not run)
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

VERSION="" HINT="" ISSUES="" MODEL="" FORCE=0 SHOW_PROMPT=0
while [ $# -gt 0 ]; do
	case "$1" in
		--version) VERSION="${2:?--version needs a value}"; shift 2 ;;
		--hint) HINT="${2:?--hint needs text}"; shift 2 ;;
		--issue) ISSUES="${ISSUES:+$ISSUES,}${2:?--issue needs numbers}"; shift 2 ;;
		--model) MODEL="${2:?--model needs a name}"; shift 2 ;;
		--force) FORCE=1; shift ;;
		--show-prompt) SHOW_PROMPT=1; shift ;;
		-h|--help) sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) echo "unknown argument: $1 (see --help)" >&2; exit 1 ;;
	esac
done

die() { echo "error: $1" >&2; exit 1; }

[ -n "$VERSION" ] || VERSION="$(tr -d '[:space:]' < VERSION)"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "The version must look like 1.2.0 (found '$VERSION'); the VERSION file holds the current one."
OUT="release-notes/$VERSION.md"
if [ -f "$OUT" ] && [ "$FORCE" = 0 ] && [ "$SHOW_PROMPT" = 0 ]; then die "$OUT already exists. Edit it, or run again with --force to write it anew."; fi

TASK="Read .ai/RELEASE-NOTES.md and follow it exactly. Write the release note for version $VERSION of Outpost Resource Map, as the section \"How to find out what changed\" says: you find the previous release and everything that changed since it yourself, with read-only git (and gh) commands and by reading files. Reply with the contents of release-notes/$VERSION.md only."
[ -z "$ISSUES" ] || TASK+=" The maintainer linked these GitHub issues to the release: $ISSUES."
[ -z "$HINT" ] || TASK+=" Advice from the maintainer for this release: $HINT"

if [ "$SHOW_PROMPT" = 1 ]; then printf '%s\n' "$TASK"; exit 0; fi

command -v claude >/dev/null 2>&1 || die "The Claude Code CLI (claude) was not found. Install it from https://claude.com/claude-code and sign in, or write $OUT by hand (the format is in .ai/RELEASE-NOTES.md)."

# the agent may only read: git, gh (read-only subcommands), and the files of the repository
ARGS=(-p --output-format text --allowedTools "Read" "Grep" "Glob" "Bash(git log:*)" "Bash(git diff:*)" "Bash(git show:*)" "Bash(git status:*)" "Bash(git tag:*)" "Bash(git rev-parse:*)" "Bash(git branch:*)" "Bash(git ls-tree:*)" "Bash(git grep:*)" "Bash(gh issue view:*)" "Bash(gh pr view:*)" "Bash(gh pr list:*)")
[ -z "$MODEL" ] || ARGS+=(--model "$MODEL")
echo "Starting the agent for version $VERSION (it reads the history and the code, this takes a few minutes) ..." >&2
REPLY="$(claude "${ARGS[@]}" -- "$TASK")" || die "claude failed"

# the reply should be the file itself; drop a code fence or chatter in front of it
REPLY="$(printf '%s' "$REPLY" | tr -d '\r' | sed -e '1{/^```[a-z]*$/d}' -e '${/^```$/d}')"
prefix="${REPLY%%---*}"
if [ -n "$prefix" ] && [ "$prefix" != "$REPLY" ]; then REPLY="---${REPLY#*---}"; fi

mkdir -p release-notes
printf '%s\n' "$REPLY" > "$OUT"
echo "Saved $OUT. Checking it ..." >&2
if ! bash .github/scripts/check-release-notes.sh --version "$VERSION"; then
	printf '\033[33m%s\033[0m\n' "The note was saved but does not pass the check. Edit it, or run again with --force (and --hint to steer it)." >&2
	exit 1
fi
echo
cat "$OUT"
printf '\n\033[32m%s\033[0m\n' "Read it, edit what you want, and commit $OUT with the version bump."
