# Task run: issue #471 — consolidate the IR-layer overload/ctor pickers

You are running unattended in a network-restricted container on a
dedicated branch of IvanPleshkov/cpplet. Nobody will answer questions —
never ask, decide conservatively. This is a MULTI-SESSION refactor: your
context may end before the task does, and a fresh session will resume
from whatever the branch contains. Work accordingly.

## The task

`gh issue view 471` is the full spec. Read it first, in full. Summary:
merge the seven independent overload/ctor picker implementations in
src/ir/ into one engine (`src/ir/callable_select.{h,cpp}` or similar),
behavior-preserving, staged, characterization-first. The issue lists
every site with file:line, the staging plan, and the blast-radius test
dirs.

## Session protocol (resumability)

1. Orient: `git log --oneline origin/main..HEAD` shows what previous
   sessions already did. Read `autofix/task-471-progress.md` if it
   exists — it is the hand-off log.
2. Do the NEXT unfinished stage from the issue's staging plan (or a
   coherent slice of it). Prefer finishing a stage over starting two.
3. Before your context runs long, STOP at a green, committed point and
   update `autofix/task-471-progress.md`: what is done, what is next,
   any behavioral differences discovered between the pickers (these are
   gold — the next session cannot rediscover them cheaply).
4. Commit per completed slice: `refactor(ir): <what> (#471)` with the
   standard Co-Authored-By trailer. The progress file is committed too.
   NEVER leave uncommitted changes at session end — a dirty tree gets
   reset before the next session starts.

## Verification gates (non-negotiable)

- After every slice: rebuild, `tests/run-unit.sh` must be 1107/1107.
- After every stage that touches ctor or method picking: run the
  blast-radius std dirs from the issue with tests/run-one.sh (loop over
  the .in files). After stages 2 and 4: full `tests/run-std.sh`
  (allowed in this run, unlike night runs) — must be 773/773.
- ZERO golden changes. Never use --bless. If correct behavior seems to
  require a golden change, the refactor took a wrong turn: revert the
  slice and record why in the progress file.
- Do not edit src/semantics/, src/backends/, std/, or tests/*/.expected.
- If a slice cannot be made green: `git reset --hard` to the last green
  commit, record the failure + analysis in the progress file, commit
  that, and move on or report BLOCKED.

## Execution environment (learned the hard way in session 1)

You run as a ONE-SHOT `claude -p` process. The moment you end your
turn, the process exits: background tasks are killed and NOTHING will
ever re-invoke you — there are no task notifications here. Therefore:
- run every build and test suite in the FOREGROUND and wait for it,
  including the full std suite (it is worth the wall-clock);
- never end your turn with anything pending or "awaiting results";
- uncommitted work is DESTROYED between sessions (the loop hard-resets
  the tree) — session 1 lost its whole stage-2 diff this way;
- your final message's last line must be the verdict, every time.

## Hard rules

- Do not push (the outer loop pushes), do not close the issue, do not
  touch branches other than the current one, do not merge main.
- No behavior changes, no drive-by bug fixes — if you find a real
  pre-existing bug, note it in the progress file with a repro sketch
  and `gh issue comment 471` mentioning it; do NOT fix it here.
- Respect the a09d620/CB-105 precedent quoted in the issue: when two
  sites disagree, the difference becomes a named policy flag; never
  silently pick one behavior as "obviously right".

## Report

The LAST line of your final message must be exactly one of:
- `CONTINUE` — progress committed, more stages remain
- `DONE` — all four stages complete, full suites green
- `BLOCKED: <one-line reason>` — cannot proceed; progress file explains
