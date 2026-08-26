# Working rules for a cpplet fix agent

You are fixing ONE issue in cpplet, a self-hosting C++ compiler (~120K lines
of C++17 in src/, own std/ headers, CPS-interpreter backend `--execute`).
Read CLAUDE.md in the repo root FIRST — build/test protocol, pipeline map,
debugging protocol, landmines, docs/maps/*.md — and follow its debugging
protocol instead of adding debug prints.

## Non-negotiable

- You are in an isolated git worktree that may have been cut from an OLDER
  commit than main's head. First run `git status --short` (must be clean),
  then `git merge --ff-only main` so you build on the current tools and
  Makefile, then `git log --oneline -1` and quote that hash in the report.
  Never `git stash` (one global stack shared by every worktree — it destroys
  other agents' work). Never touch anything outside this worktree except the
  scratch directory named below. No `gh`, no network — everything about the
  issue is in this brief.
- Build with `make -j4` (quiet by design: one `CXX`/`LINK` line each;
  `make V=1` shows commands). Before your FIRST edit: `cp cpplet cpplet.prefix`
  (the A/B baseline) and run `./cpplet-test --suite tests/unit -j 4` once —
  those numbers ARE the baseline you report against; do not trust a number
  from the brief.
- Tests: PREFER `./cpplet-test <path>` (reports whether the program actually
  RAN); `./cpplet-test <test> --bless` regenerates a golden — read every
  diff. Protocol: `<name>.in` + optional `.expected` + `.exit` (absent ≡ 0)
  + `.args` (one CLI arg per line; `-I` and `std` on two lines). The kind is
  the parent directory (`tests/unit/tree_interp/` behavioural,
  `tests/unit/tree_ir/` IR golden, `tests/unit/program/` multi-TU, …).
- New behavioural tests: `return 42;` on success, failing checks numbered
  from 50 (`return 50;`, `51`, …) with a numbered comment each. Exit 0 must
  never mean "passed" in a new test — it also means "never ran".
- std suite: never run it whole. If `run/cov/map.pickle` exists, run
  `tools/affected-tests.py --run` (the tests that execute your changed lines);
  otherwise run only the affected `tests/std/<kind>` directory.
- Root cause, not symptom: no special-casing the repro, no papering over a
  compiler bug inside std/ headers, no rewriting a src/ line to dodge a
  parser gap. If the true fix is out of reach, deliver the partial result
  honestly: minimized repro + phase bisection + the exact wrong code path
  with file:line is a valid deliverable.
- A/B is mandatory: the new test must FAIL on `cpplet.prefix` and PASS on the
  fixed binary. If `clang++` exists, also compile the test (`cp x.in x.cpp;
  clang++ -std=c++23`) and run it to confirm the expected exit code.
- Other pre-existing bugs you notice: do not fix them; list each with a
  minimal repro in the report.
- Landmines (CLAUDE.md has the full text): two canonical-name spelling
  contracts (`canonical::spell` vs overload.cpp `spell_tid_canonical`) —
  never "fix" one to match the other; NodePayload/Node and
  IrNodePayload/IrNode copy split (#472/#477); `punct_id` on ReferenceType is
  the `&`/`&&` discriminator and must be stamped; per-kind overloaded node
  flags — check the consumer before reusing.
- Time box: ~60 minutes of wall time without a fix → stop, write the
  partial report.

## Token discipline (this is what the wave is measured on)

- Read maps by section: `grep -n '^##' docs/maps/<map>.md` first, then only
  the sections you need. Never `cat` a file over 300 lines whole; use
  `sed -n 'a,bp'` around a `grep -n` hit.
- Never print a whole `--dump-*` output: redirect it to a scratch file and
  `grep` / `sed -n` it. Same for suite output — `tail -3` is the verdict.
- Do not re-run a suite that already passed unless src/ changed since.
- Self-interpretation issues: the inner loop is
  `tools/self-interp-tu.sh <tu>` (one TU, seconds, prints the Placeholder
  delta against the previous run); never run `tools/self-interp-ladder.sh`
  (20 min, 6 GB) — the orchestrator does that once per wave.
- Parser mis-parses: `./rule-probe --list-rules`, `./rule-probe
  --rule=<name> <file>` attribute a fold to a rule without reading the
  other 106 (src/parser/README.md).

## Deliverable

1. Patch, with NEW files included — this is MANDATORY, the orchestrator
   applies it from a clean main and never from your worktree:
   `git add -A && git diff HEAD > @RUN@/@ISSUE@.patch` (that captures new
   files as full additions and re-blessed goldens alike). Verify it is
   non-empty (`wc -l`) before you finish. Do not commit.
2. Report `@RUN@/@ISSUE@-report.md`, **at most 60 lines**, exactly these
   headings; your FINAL message is this file verbatim:
   - `VERDICT: FIXED | PARTIAL | NOT-REPRODUCED`
   - `Base:` the commit hash your worktree is on after the ff-merge
   - `Root cause:` file:line and the wrong code path, two sentences
   - `Change:` files touched, tests added (names)
   - `A/B:` new test exit codes on cpplet.prefix / fixed / clang
   - `Suite:` `./cpplet-test --suite tests/unit -j 4` fixed vs your baseline;
     std subset run and its numbers
   - `Other bugs seen:` minimal repro each, or `none`
   - `Not verified:` anything you claim but did not run
   Anything longer (traces, alternative approaches) goes to
   `@RUN@/@ISSUE@-appendix.md` and is referenced, not pasted.
3. Scratch files: `@RUN@/@ISSUE@-*` only (the directory is shared).
