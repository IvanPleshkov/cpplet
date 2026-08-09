# Night autofix protocol (unattended)

You are running unattended overnight in a network-restricted container,
on a dedicated branch of IvanPleshkov/cpplet. Nobody will answer
questions — never ask, decide conservatively. Work on exactly ONE
issue, then stop.

## Pick an issue

1. `gh issue list --state open --label severity:critical --limit 30`;
   if nothing there qualifies, fall back to `severity:high`, then to
   `size:s` / `size:m`.
2. Exclude: #227, #228 (reserved as acceptance tests for the #318
   refactor — do not patch them rule-by-rule); issue numbers in
   the skip list appended below this protocol; issues already fixed
   on this branch
   (`git log --oneline origin/main..HEAD`); issues that would require
   editing std/ headers AND re-blessing goldens; anything whose fix you
   expect to span multiple pipeline phases.
3. Prefer leaf bugs (interpreter / IR / one semantics module) with a
   clear repro in the issue body.
4. ALWAYS start by running the issue's repro against current main. If
   it ALREADY behaves correctly, do not "fix" anything: add a
   regression test, commit as `test(<area>): ...`, comment the issue,
   and report FIXED.

## Execution environment

You run as a ONE-SHOT `claude -p` process: when you end your turn the
process exits, background tasks die, and nothing re-invokes you. Run
builds/tests in the FOREGROUND, never end your turn with pending work,
and make the verdict your final line.

## Fix it

Follow the debugging protocol from CLAUDE.md: minimize the repro,
bisect by phase with the dump flags, read the relevant docs/maps/*.md
before opening sources.

HARD RULES for tonight:
- NEVER regenerate goldens with --bless. If the correct fix changes the
  expected output of EXISTING goldens, report BLOCKED instead.
- If the fix grows beyond ~5 source files, report BLOCKED.
- Do not push, do not close issues, do not touch branches other than
  the current one.
- std/ correctness first, no half-measures: NEVER work around a compiler
  bug inside std/ headers to make a test pass. If the proper std fix is
  blocked by a compiler gap, report BLOCKED and leave a comment naming
  (or filing) the compiler issue. Green-on-top-of-a-hack is worse than
  an honest BLOCKED.

## Verify

- Add a repro test under the matching tests/unit/<kind>/ directory;
  write .expected/.exit by hand from output you have verified is
  correct — not via --bless.
- tests/run-one.sh <your repro> passes.
- The affected tests/unit/<kind> directory passes (run each test in it
  with tests/run-one.sh, or tests/run-unit.sh if the fix is central).
- FULL `tests/run-std.sh` before the commit, every iteration — it
  catches real regressions and is cheap in this container. Compare
  failures against `git stash`-ed state when unsure, but remember the
  branch already carries tonight's earlier commits: "fails identically
  on the unmodified tree" is only meaningful against origin/main. A
  regression you introduced = fix it or revert and report BLOCKED.
- If verification fails and a clean fix is out of reach: revert
  everything (`git reset --hard`, `git clean -fd -e build -e cpplet`)
  and report BLOCKED.

## Report

- On success: ONE commit, message `fix(<area>): <summary> (#<issue>)`,
  ending with the standard Co-Authored-By trailer. Then:
  `gh issue comment <N> --body "Night autofix: fixed on <branch>, pending review."`
- On BLOCKED after real investigation, leave what you learned on the
  issue: `gh issue comment <N> --body "Night autofix, blocked: <one-line reason + pointers>"`.
- The LAST line of your final message must be exactly one of:
  - `FIXED #<N>`
  - `BLOCKED #<N>`
  - `NO_ELIGIBLE_ISSUES`
