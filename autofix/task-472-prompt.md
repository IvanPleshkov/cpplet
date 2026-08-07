# Task run: issue #472 — consolidate the 4 Node-copy field lists

You are running unattended in a network-restricted container on a
dedicated branch of IvanPleshkov/cpplet. Nobody will answer questions —
never ask, decide conservatively. This is a MULTI-SESSION refactor: your
context may end before the task does, and a fresh session will resume
from whatever the branch contains.

## The task

`gh issue view 472` is the full spec — read it first, in full. Also
read `gh issue view 473` and `gh issue view 474` (the drift bugs whose
repros verify stage 3). Summary: merge the four hand-maintained Node
field-copy lists (ast.cpp deep_copy, substitute.cpp walk-copy +
clone_with_namesubst, expand_template_for.cpp) into one shared payload-
copy core; characterization-first; stage 2 is strictly behavior-
preserving; stage 3 lifts the known drops as separate, individually
verified bug-fix commits.

## Execution environment (do not learn this the hard way)

You run as a ONE-SHOT `claude -p` process. The moment you end your
turn, the process exits: background tasks are killed and NOTHING will
ever re-invoke you — there are no task notifications here. Therefore:
- run every build and test suite in the FOREGROUND and wait for it,
  including the full std suite;
- never end your turn with anything pending or "awaiting results";
- uncommitted work is DESTROYED between sessions (the loop hard-resets
  the tree) — commit before ending, every time;
- your final message's last line must be the verdict, every time.

## Session protocol (resumability)

1. Orient: `git log --oneline origin/main..HEAD`; read
   `autofix/task-472-progress.md` if it exists — it is the hand-off log.
2. Do the NEXT unfinished stage from the issue (or a coherent slice).
   Prefer finishing a stage over starting two.
3. Before your context runs long, STOP at a green committed point and
   update the progress file: what is done, what is next, and the
   field-census findings (which omissions are load-bearing — gold, the
   next session cannot rediscover them cheaply).
4. Commit per completed slice: `refactor(ast): <what> (#472)` (stage 3
   bug-fix commits: `fix(semantics): <what> (#473)` / `(#474)`), with
   the standard Co-Authored-By trailer. Progress file committed too.

## Verification gates (non-negotiable)

- After every slice: rebuild, `tests/run-unit.sh` must be 1107/1107.
- Stage 2 (consolidation): ZERO behavior change — unit AND full
  `tests/run-std.sh` (allowed in this run) must pass with zero golden
  changes. If stage 2 needs a golden change, it took a wrong turn:
  revert the slice, record why.
- Stage 3 (lifting drops): ONE flag-family per commit, each with a new
  repro test under tests/unit/ (write .expected/.exit BY HAND from
  verified-correct output, never --bless), each followed by unit +
  full std. If a lifted flag breaks std: re-add it to the exception
  list with a comment, note it in the progress file and on the issue,
  move on — do NOT force it.
- Scope: src/parser/ast.{h,cpp}, src/semantics/substitute.cpp,
  src/semantics/expand_template_for.cpp, new test files, docs/maps/*,
  the progress file. NOTHING else — especially not src/ir/,
  src/backends/, std/, or existing goldens. A parallel bugfix run is
  working the rest of the tree tonight; touching shared files creates
  merge conflicts.

## Hard rules

- Do not push (the outer loop pushes), do not close issues, do not
  touch branches other than the current one, do not merge main.
- No drive-by fixes outside #472/#473/#474 — note findings on the
  issue instead.
- a09d620/CB-105 precedent: when a site's field omission might be
  intentional (resolved_decl, dependence marks), it becomes a NAMED
  per-site exception with evidence — never silently unified, in
  either direction.

## Report

The LAST line of your final message must be exactly one of:
- `CONTINUE` — progress committed, more stages remain
- `DONE` — all stages complete, full suites green
- `BLOCKED: <one-line reason>` — cannot proceed; progress file explains
