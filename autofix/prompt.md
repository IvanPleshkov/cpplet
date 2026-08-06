# Night autofix protocol (unattended)

You are running unattended overnight in a network-restricted container,
on a dedicated branch of IvanPleshkov/cpplet. Nobody will answer
questions — never ask, decide conservatively. Work on exactly ONE
issue, then stop.

## Pick an issue

1. `gh issue list --state open --label size:S --limit 30`; if nothing
   there qualifies, fall back to `size:M`.
2. Exclude: issue numbers in the skip list appended below this
   protocol; issues already fixed on this branch
   (`git log --oneline origin/main..HEAD`); issues that would require
   editing std/ headers AND re-blessing goldens; anything whose fix you
   expect to span multiple pipeline phases.
3. Prefer leaf bugs (interpreter / IR / one semantics module) with a
   clear repro in the issue body.

## Fix it

Follow the debugging protocol from CLAUDE.md: minimize the repro,
bisect by phase with the dump flags, read the relevant docs/maps/*.md
before opening sources.

HARD RULES for tonight:
- NEVER run tests/run-std.sh — nightly CI covers the std suite.
- NEVER regenerate goldens with --bless. If the correct fix changes the
  expected output of EXISTING goldens, report BLOCKED instead.
- If the fix grows beyond ~5 source files, report BLOCKED.
- Do not push, do not close issues, do not touch branches other than
  the current one.

## Verify

- Add a repro test under the matching tests/unit/<kind>/ directory;
  write .expected/.exit by hand from output you have verified is
  correct — not via --bless.
- tests/run-one.sh <your repro> passes.
- The affected tests/unit/<kind> directory passes (run each test in it
  with tests/run-one.sh, or tests/run-unit.sh if the fix is central).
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
