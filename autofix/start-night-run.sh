#!/bin/bash
# Launch the overnight autofix container. Run on the server from a
# clone of the repo:   ./autofix/start-night-run.sh
#
# Auth, one of two ways:
#   a) env tokens (stateless):
#        export CLAUDE_CODE_OAUTH_TOKEN=...  # from `claude setup-token`
#        export GH_TOKEN=...                 # fine-grained PAT: contents rw + issues rw
#   b) one-time interactive login into the named volumes:
#        docker run -it --rm \
#          -v cpplet-claude-config:/home/ubuntu/.claude \
#          -v cpplet-gh-config:/home/ubuntu/.config/gh \
#          cpplet-autofix bash -lc 'claude /login && gh auth login'
#
# Tuning via env: MAX_ITER (20), MAX_HOURS (8), MODEL (plan default),
# DRY_RUN=1 (plumbing test without claude calls).
set -euo pipefail
cd "$(dirname "$0")/.."

docker build -t cpplet-autofix .devcontainer

# Immutable snapshot of autofix/ — the loop re-reads the prompt every
# iteration, and a host-side checkout would silently swap it mid-run.
SNAP=$(mktemp -d "${TMPDIR:-/tmp}/cpplet-autofix-snap.XXXXXX")
cp autofix/*.md autofix/*.sh "$SNAP/"

# Date+time, matching loop.sh's branch naming: two runs on one day
# (or two concurrent containers) must not collide on the name.
NAME="cpplet-night-$(date +%F-%H%M)"
docker run -d --name "$NAME" \
    --cap-add=NET_ADMIN --cap-add=NET_RAW \
    -e CLAUDE_CODE_OAUTH_TOKEN -e GH_TOKEN \
    -e MAX_ITER="${MAX_ITER:-20}" \
    -e MAX_HOURS="${MAX_HOURS:-8}" \
    -e ITER_TIMEOUT_MIN="${ITER_TIMEOUT_MIN:-50}" \
    -e MODEL="${MODEL:-}" \
    -e DRY_RUN="${DRY_RUN:-0}" \
    -v cpplet-claude-config:/home/ubuntu/.claude \
    -v cpplet-gh-config:/home/ubuntu/.config/gh \
    -v "$SNAP:/autofix:ro" \
    cpplet-autofix bash /autofix/loop.sh

echo "started $NAME"
echo "  follow:   docker logs -f $NAME"
echo "  stop:     docker stop $NAME"
echo "  morning:  git fetch && git log --oneline origin/autofix/$(date +%Y-%m-%d)"
