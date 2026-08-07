#!/bin/bash
# Launch a single-task refactor container (multi-session, one branch).
# Usage:  ./autofix/start-task-run.sh <task-name> <prompt-file-name>
#   e.g.  MODEL=claude-fable-5 ./autofix/start-task-run.sh 471-pickers task-471-prompt.md
# Auth: same two options as start-night-run.sh (env tokens or the
# named config volumes).
# Tuning via env: MAX_ITER (5), MAX_HOURS (12), ITER_TIMEOUT_MIN (150),
# MODEL (plan default), DRY_RUN=1.
set -euo pipefail
cd "$(dirname "$0")/.."

TASK="${1:?usage: start-task-run.sh <task-name> <prompt-file-name>}"
PROMPT_MD="${2:?usage: start-task-run.sh <task-name> <prompt-file-name>}"
[ -f "autofix/$PROMPT_MD" ] || { echo "autofix/$PROMPT_MD not found"; exit 1; }

docker build -t cpplet-autofix .devcontainer

# Mount an immutable SNAPSHOT of autofix/, not the live directory: the
# loop re-reads the prompt every session, and a host-side checkout
# (e.g. reviewing a branch) would silently swap it mid-run.
SNAP=$(mktemp -d "${TMPDIR:-/tmp}/cpplet-autofix-snap.XXXXXX")
cp autofix/*.md autofix/*.sh "$SNAP/"

NAME="cpplet-task-$TASK"
docker run -d --name "$NAME" \
    --cap-add=NET_ADMIN --cap-add=NET_RAW \
    -e CLAUDE_CODE_OAUTH_TOKEN -e GH_TOKEN \
    -e TASK_BRANCH="refactor/$TASK" \
    -e PROMPT_MD="$PROMPT_MD" \
    -e MAX_ITER="${MAX_ITER:-5}" \
    -e MAX_HOURS="${MAX_HOURS:-12}" \
    -e ITER_TIMEOUT_MIN="${ITER_TIMEOUT_MIN:-150}" \
    -e MODEL="${MODEL:-}" \
    -e DRY_RUN="${DRY_RUN:-0}" \
    -v cpplet-claude-config:/home/ubuntu/.claude \
    -v cpplet-gh-config:/home/ubuntu/.config/gh \
    -v "$SNAP:/autofix:ro" \
    cpplet-autofix bash /autofix/task-loop.sh

echo "started $NAME"
echo "  follow:   docker logs -f $NAME"
echo "  stop:     docker stop $NAME"
echo "  review:   git fetch && git log --oneline origin/refactor/$TASK"
