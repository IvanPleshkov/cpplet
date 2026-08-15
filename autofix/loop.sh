#!/bin/bash
# Overnight autonomous bugfix loop for cpplet. Runs INSIDE the
# devcontainer image, launched detached by start-night-run.sh.
# One `claude -p` invocation = one issue = at most one commit on a
# dedicated autofix/<date> branch, pushed after every verified fix.
# Stops on: empty queue, 2 consecutive failed iterations (usually the
# subscription usage limit), MAX_ITER, or the MAX_HOURS deadline.
set -uo pipefail

: "${REPO:=IvanPleshkov/cpplet}"
: "${MAX_ITER:=20}"
: "${MAX_HOURS:=8}"
: "${ITER_TIMEOUT_MIN:=50}"
: "${MODEL:=}"          # optional --model override for claude -p
: "${DRY_RUN:=0}"       # 1 = full plumbing test, no claude calls

WORK=/home/ubuntu/work
SKIPLIST=/home/ubuntu/skiplist.txt
# Date+time: two sweeps on one UTC day must not collide on the branch
# (a stale same-name remote branch rejects every push as non-ff).
BRANCH="autofix/$(date +%Y-%m-%d-%H%M)"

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
git checkout -q -b "$BRANCH"

say "baseline build"
make -j"$(nproc)" >/tmp/build.log 2>&1 \
    || { tail -30 /tmp/build.log; say "baseline build failed — aborting"; exit 1; }

# Baseline sanity gate (2026-08-15): the whole night's "no new
# failures" verification is worthless against a broken base — the
# night-7 run burned 5 hours on a main whose residual loop blew up
# only under libstdc++ (325/832 std failures locally invisible).
# The unit suite is cheap enough to gate on; a non-green base means
# the bug is on MAIN, which no unattended iteration may "fix".
say "baseline unit suite"
tests/run-unit.sh >/tmp/baseline-unit.log 2>&1 || true
if ! tail -1 /tmp/baseline-unit.log | grep -q "failed: 0"; then
    grep "^FAIL" /tmp/baseline-unit.log | head -20
    tail -1 /tmp/baseline-unit.log
    say "baseline unit suite not green — main itself is broken; aborting"
    exit 1
fi

touch "$SKIPLIST"
deadline=$(( $(date +%s) + MAX_HOURS * 3600 ))
fails=0 fixed=0 n=0

while (( n < MAX_ITER && $(date +%s) < deadline )); do
    n=$((n+1))
    # Clean slate for tracked files; keep build artifacts for fast rebuilds.
    git reset --hard -q HEAD
    git clean -fdq -e build -e cpplet

    skipped=$(paste -sd, "$SKIPLIST")
    prompt="$(cat /autofix/prompt.md)

Tonight's branch: $BRANCH
Issue numbers already attempted tonight — do NOT pick these: ${skipped:-none}"

    say "iteration $n"
    if (( DRY_RUN )); then
        out="NO_ELIGIBLE_ISSUES"; rc=0
    else
        out=$(timeout "${ITER_TIMEOUT_MIN}m" \
              claude -p "$prompt" --dangerously-skip-permissions \
              ${MODEL:+--model "$MODEL"} 2>&1)
        rc=$?
    fi
    printf '%s\n' "$out" | tail -25

    verdict=$(printf '%s\n' "$out" \
              | grep -Eo '(FIXED|BLOCKED|NO_ELIGIBLE_ISSUES)[[:space:]]*#?[0-9]*' \
              | tail -1)
    case "$verdict" in
        FIXED*)
            fails=0; fixed=$((fixed+1))
            git push -q -u origin "$BRANCH" \
                && say "$verdict — pushed to $BRANCH" \
                || say "$verdict but PUSH FAILED — commits remain in container" ;;
        BLOCKED*)
            fails=0
            echo "${verdict##*#}" | tr -dc '0-9\n' >> "$SKIPLIST"
            say "$verdict — added to skiplist" ;;
        NO_ELIGIBLE_ISSUES*)
            say "queue empty — done"
            break ;;
        *)
            fails=$((fails+1))
            say "iteration failed (rc=$rc, no verdict) — strike $fails/2"
            (( fails >= 2 )) && { say "two consecutive failures (usage limit?) — stopping"; break; } ;;
    esac
done

say "night over: $fixed fix(es) on $BRANCH, $(wc -l < "$SKIPLIST" | tr -d ' ') blocked, $n iteration(s) run"
