#!/bin/bash
# gh-close.sh <issue> <commit-ish> [extra comment text ...]
#
# Close a GitHub issue with a "Fixed in <hash> — <subject>" comment. The hash
# is resolved into a shell variable BEFORE the comment is built: a
# `$(git rev-parse …)` written inside `gh --comment "…"` from an agent
# prompt has been posted LITERALLY three times (#902, #958, #962).
# Uses github-token.txt from the repo root when present (never printed).
set -eu
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ $# -ge 2 ] || { echo "usage: $0 <issue> <commit-ish> [comment text]" >&2; exit 2; }
issue=$1; ref=$2; shift 2
hash=$(git rev-parse --short=8 "$ref")
subject=$(git log -1 --format=%s "$ref")
if ! git merge-base --is-ancestor "$hash" main; then
    echo "warning: $hash is not on main yet" >&2
fi
body="Fixed in ${hash} — ${subject}"
[ $# -gt 0 ] && body="$body"$'\n\n'"$*"
if [ -f github-token.txt ]; then
    GH_TOKEN=$(tr -d '[:space:]' < github-token.txt); export GH_TOKEN
fi
gh issue close "$issue" --comment "$body"
echo "closed #$issue: $body" | head -1
