#!/bin/bash
# Single-task refactor loop for cpplet. Runs INSIDE the devcontainer
# image, launched detached by start-task-run.sh. Unlike loop.sh (one
# issue per iteration from a queue), every `claude -p` here is one
# RESUMABLE session on the SAME task and branch: the prompt tells the
# model to orient from `origin/main..HEAD` + a committed progress file,
# do the next stage, and end at a green committed point. Stops on:
# DONE, BLOCKED, 2 consecutive no-verdict iterations, MAX_ITER, or the
# MAX_HOURS deadline.
set -uo pipefail

: "${REPO:=IvanPleshkov/cpplet}"
: "${TASK_BRANCH:?set TASK_BRANCH (e.g. refactor/471-pickers)}"
: "${PROMPT_MD:?set PROMPT_MD (file name under /autofix)}"
: "${MAX_ITER:=5}"
: "${MAX_HOURS:=12}"
: "${ITER_TIMEOUT_MIN:=150}"
: "${MODEL:=}"
: "${DRY_RUN:=0}"

WORK=/home/ubuntu/work

say() { echo "[$(date +%H:%M:%S)] $*"; }

say "bringing up egress firewall"
sudo /usr/local/bin/init-firewall.sh || { say "firewall failed — aborting"; exit 1; }

gh auth status >/dev/null 2>&1 \
    || { say "gh auth missing (set GH_TOKEN or log into the gh volume) — aborting"; exit 1; }
gh auth setup-git >/dev/null 2>&1 || true
git config --global user.name  "cpplet autofix"
git config --global user.email "pleshkov.ivan@gmail.com"

say "cloning $REPO"
gh repo clone "$REPO" "$WORK" -- --quiet || { say "clone failed — aborting"; exit 1; }
cd "$WORK"
# Resume the branch if an earlier run already pushed it.
if git ls-remote --exit-code -q origin "refs/heads/$TASK_BRANCH" >/dev/null 2>&1; then
    git checkout -q -t "origin/$TASK_BRANCH"
    say "resuming existing origin/$TASK_BRANCH"
else
    git checkout -q -b "$TASK_BRANCH"
fi

say "baseline build"
make -j"$(nproc)" >/tmp/build.log 2>&1 \
    || { tail -30 /tmp/build.log; say "baseline build failed — aborting"; exit 1; }

deadline=$(( $(date +%s) + MAX_HOURS * 3600 ))
fails=0 n=0 final="TIMEBOX"

while (( n < MAX_ITER && $(date +%s) < deadline )); do
    n=$((n+1))
    # Clean slate for tracked files; keep build artifacts for fast rebuilds.
    git reset --hard -q HEAD
    git clean -fdq -e build -e cpplet

    prompt="$(cat "/autofix/$PROMPT_MD")

Task branch: $TASK_BRANCH (already checked out). This is session $n."

    say "session $n"
    if (( DRY_RUN )); then
        out="DONE"; rc=0
    else
        out=$(timeout "${ITER_TIMEOUT_MIN}m" \
              claude -p "$prompt" --dangerously-skip-permissions \
              ${MODEL:+--model "$MODEL"} 2>&1)
        rc=$?
    fi
    printf '%s\n' "$out" | tail -25

    # Push whatever got committed, regardless of verdict — progress is
    # the product, and the next session resumes from origin.
    if [ -n "$(git log --oneline origin/main..HEAD 2>/dev/null)" ]; then
        git push -q -u origin "$TASK_BRANCH" \
            && say "pushed $TASK_BRANCH" \
            || say "PUSH FAILED — commits remain in container"
    fi

    verdict=$(printf '%s\n' "$out" \
              | grep -Eo '^(CONTINUE|DONE|BLOCKED.*)$' | tail -1)
    case "$verdict" in
        DONE)      final="DONE";    say "task reports DONE";        break ;;
        BLOCKED*)  final="$verdict"; say "task reports $verdict";   break ;;
        CONTINUE)  fails=0;          say "session $n done — continuing" ;;
        *)
            fails=$((fails+1))
            say "session failed (rc=$rc, no verdict) — strike $fails/2"
            (( fails >= 2 )) && { final="ABORTED"; say "two consecutive failures — stopping"; break; } ;;
    esac
done

say "run over: $final after $n session(s) on $TASK_BRANCH"
