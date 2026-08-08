# Task run: issue #318 — one `<` disambiguator for the parser

You are running unattended in a network-restricted container on a
dedicated branch of IvanPleshkov/cpplet. Nobody will answer questions —
never ask, decide conservatively. This is a MULTI-SESSION refactor: a
fresh session resumes from whatever the branch contains.

## The task

`gh issue view 318` is the spec; `gh issue view 227` and
`gh issue view 228` are the acceptance bugs (their repros become tests
in stage 3 — do NOT patch them rule-by-rule). Summary: the template-
argument-list vs less-than decision for `<` is reimplemented in
template_id_typed.cpp (the "unmatched `<`" walk), binary_op.cpp,
func_call.cpp, pointer_type.cpp and the prefold `is_pack` detector
(~180 lines total); the copies diverged and which parse wins depends on
rule firing order. Build ONE shared disambiguator they all call.

## Execution environment

You run as a ONE-SHOT `claude -p` process. Ending your turn kills the
process and its background tasks; nothing re-invokes you. Run all
builds/suites in the FOREGROUND; never end with pending work;
uncommitted work is destroyed between sessions; the verdict is your
final line, every time.

## Session protocol

1. Orient: `git log --oneline origin/main..HEAD` + read
   `autofix/task-318-progress.md` if it exists (the hand-off log).
2. Do the next unfinished stage (below); prefer finishing a stage.
3. Stop at a green committed point; update the progress file with what
   is done, what is next, and every behavioral difference discovered
   between the five copies (gold — the next session cannot rediscover
   them cheaply).
4. Commit per slice: `refactor(parser): <what> (#318)`; stage-3 fix
   commits: `fix(parser): <what> (#227)` / `(#228)`. Standard
   Co-Authored-By trailer. Commit the progress file too.

## Staging

1. **Characterization.** Read all five sites in full. Write the
   decision table each implements (what token context flips it to
   template-args vs comparison), as a header comment of the new shared
   module (e.g. src/parser/angle_disambig.h) — differences become
   NAMED policies with the evidence, a09d620/CB-105-style. Commit the
   doc before moving code.
2. **Behavior-preserving consolidation.** Extract the shared
   disambiguator; each site delegates but keeps its CURRENT quirks as
   named per-site policy flags. ZERO golden changes, unit suite green,
   FULL std green. If a golden must change in this stage, the slice
   took a wrong turn: revert it, record why.
3. **Divergence fixes, one commit each.** Resolve the diverging edge
   cases toward the standard's [temp.names] rule; #227 (`a < b > c`
   comparison chain) and #228 (`f(a < b, c > d)` argument list) are
   the acceptance tests — add their repros as tests, hand-written
   goldens, cross-checked against g++. Each commit: unit + FULL std.
   If a fix breaks existing goldens, STOP that fix: re-express the old
   behavior as a policy flag, document, file the remainder as a
   comment on #318 — do not force it.
4. **Docs**: docs/maps/parser.md hotspot + landmine entries; note what
   stays separate by design.

## Hazards (parser-specific — read before touching anything)

- Rule priority = array position in all_rules() (spike_rules.cpp);
  `spike_rules()` filters by rule-NAME STRING — renaming a rule's
  name() silently re-enrolls it in the main fixpoint.
- skeleton_compose.cpp's composer array is a hand-maintained mirror of
  rule priority — check it when a rule's firing context changes.
- The parser emits no diagnostics (except the #298 depth fatal):
  a wrong decision = silently different tree. Verify probes with
  --dump-ast, and use CPPLET_PARSER_STATS=1 to diff rule-firing counts
  before/after a slice on the same input — a big count shift on an
  unchanged input is a red flag even when tests pass.
- tests/unit has dump-kind goldens that pin exact tree shapes — they
  are your behavior-preservation canaries; never --bless them.

## Verification gates

- Every slice: rebuild, `tests/run-unit.sh` green (zero golden
  changes in stages 1-2; only NEW tests in stage 3).
- Every slice: FULL `tests/run-std.sh` green (773+ tests; template-
  heavy TUs are exactly where `<` decisions bite).
- Scope: src/parser/, new tests, docs/maps/parser.md, the progress
  file. Nothing under src/semantics/, src/ir/, src/backends/, std/.

## Hard rules

- Do not push (the outer loop pushes), do not close issues, do not
  touch other branches, do not merge main.
- No drive-by fixes; findings go to `gh issue comment 318`.

## Report

Last line of your final message, exactly one of:
- `CONTINUE` — progress committed, more stages remain
- `DONE` — all stages complete, full suites green
- `BLOCKED: <one-line reason>`
