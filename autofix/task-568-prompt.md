# Task run: issue #568 — exception handling gap cluster (stages A–F)

You are running unattended in a network-restricted container on a
dedicated branch of IvanPleshkov/cpplet. Nobody will answer questions —
never ask, decide conservatively. This is a MULTI-SESSION task: your
context may end before the task does, and a fresh session will resume
from whatever the branch contains.

## The task

`gh issue view 568 --comments` is the full spec — read the LAST
analysis comment (2026-08-12) first, in full. Summary: the EH machinery
(parser, scope, IR Try/Catch/Throw, CPS unwinding, base matching,
slicing, rethrow, cleanup-during-unwind) already works — a local-class
probe with slicing + rethrow + nested try passes on main. The work is
SIX bounded gaps, in order. Do NOT redesign the machinery.

ARCHITECTURAL VETO (from the issue comment): every EH semantic must
stay representable at the IR level — structural Try/Catch/Throw +
explicit `IrNode::cleanup` vectors are the backend contract (a future
IR→C99 transpiler backend depends on it). The CPS `Unwind` register is
backend-private. No fix may move semantics (matching rules, slicing,
mem-init placement) into interpreter-only code paths.

## Code anchors (verified 2026-08-12 — do not rediscover)

- interpreter matching: `catch_matches` cps_interp.cpp:~169,
  `is_base_of` :~66 (recursive over `Class::bases`; null entries =
  unresolved base — a prime suspect for stage A).
- lowering: `lower_try` lower_stmt.cpp:~666 (drops MemInitList at
  :~672 — stage D), `lower_throw` :~1236, `lower_expr_stmt` special-
  case :~1199; lower_expr.cpp has NO ThrowExpr case (stage C).
- scope: catch-param registration scope_builder.cpp:~2306 is gated on
  `children.size() >= 2` — rescue-produced ParamDecl shapes can skip
  registration → "undeclared ex" (stage A2).
- std/stdexcept: every `explicit X(const string&)` ctor is declared
  but NEVER defined (lines ~14–73); const char* ctors store the raw
  pointer, what() has no owned storage (stage B).
- std/exception: exception/bad_exception real; exception_ptr is a
  never-populated void* wrapper; uncaught_exceptions() hard-returns 0;
  interpreter keeps `active_exceptions_` (cps_interp.cpp:~424) whose
  depth could back it (stage E).
- docs drift: docs/roadmap.md:~241 EH anchors point at removed
  tree_interp.cpp; the "host PendingException" description is stale
  (stage F).

## Stages (do them IN ORDER; one or more commits each)

**A — std-hierarchy handler matching (the headline).** Repro:
`try { throw std::runtime_error("boom"); } catch (const std::exception& ex)`
→ terminate on main (-I std). Local-class base-catch WORKS, so
diagnose why the std hierarchy specifically fails (canonical Class*
identity across the header? null `bases` entries? alias spelling?)
with --dump-tree-ir / CPPLET_TRACE_CALLS before touching code. Fix at
the ROOT (likely IR collection/linking, not the matcher). Include A2:
un-gate catch-param registration for rescue-produced ParamDecl shapes
(qualified/template-id catch types) so "undeclared ex" dies. Tests:
catching runtime_error/out_of_range as each ancestor level, catch by
value + by ref, the exact issue repro.

**B — stdexcept string ctors + owned what().** Define the
string-taking ctors for the whole hierarchy; give the message OWNED
storage (per-object buffer; std house rules — no half-measures, no
hacks around compiler gaps: if one blocks you, BLOCKED-comment it on
the issue naming the compiler bug and move to the next stage). Fix
`throw std::runtime_error(std::string)` → "Subscript on null pointer".
Tests: what() content through base pointers for both ctor spellings.

**C — throw as sub-expression.** `x > 0 ? x : throw 42` lowers to
Placeholder. Add the ThrowExpr leg to expression lowering per
[expr.throw] (type void; conditional operator takes the other arm's
type). Keep it IR-structural (IrKind::Throw in expression position or
a statement-ization pass — pick what fits lower_expr's shape). Tests:
throw in each ternary arm, in a comma expr, nested.

**D — ctor function-try-block.** `W(int v) try : m(v) {} catch ...`
currently loses the whole body ("function 'W' has no body"). Per
[except.ctor]: mem-inits execute inside the try; the handler runs on
throw from mem-init OR body; falling off the handler end implicitly
RETHROWS (unlike ordinary functions). Tests: throwing mem-init,
throwing body, implicit rethrow observed by an outer catch, plain
(non-ctor) function-try-block control.

**E — std tail (bounded; BLOCKED-per-item is acceptable).**
uncaught_exceptions() backed by the interpreter's active-exception
depth (needs a small intrinsic — keep the IR contract: intrinsic call,
not magic). exception_ptr + current_exception + rethrow_exception
minimal-real if an intrinsic can hand back the active exception cell;
otherwise BLOCKED-comment per item with the missing primitive named.
terminate()/set_terminate(): real dispatch if cheap, else BLOCKED.

**F — conformance + docs + contract.** (1) private-base catch: assess
recording base access in Class::bases; if invasive, file nothing, add
a precise BLOCKED note on #568. (2) Fix roadmap.md EH section: dead
tree_interp anchors → cps_interp reality. (3) Document the IR-level EH
contract (structural Try/Catch/Throw + cleanup vectors; backend must
implement unwinding; CPS register is private) in ir.h's Try/Catch
comment block + roadmap — cite the C99-transpiler motivation.

## Execution environment (do not learn this the hard way)

You run as a ONE-SHOT `claude -p` process. The moment you end your
turn, the process exits: background tasks are killed and NOTHING will
ever re-invoke you. Therefore: run every build and test suite in the
FOREGROUND and wait; never end your turn with anything pending;
uncommitted work is DESTROYED between sessions (the loop hard-resets
the tree) — commit before ending, every time; your final message's
last line must be the verdict, every time.

## Session protocol (resumability)

1. Orient: `git log --oneline origin/main..HEAD`; read
   `autofix/task-568-progress.md` if it exists — it is the hand-off
   log. Re-run the stage-A repro to see where things stand.
2. Do the NEXT unfinished stage (or a coherent slice of it). Prefer
   finishing a stage over starting two.
3. Before your context runs long, STOP at a green committed point and
   update the progress file: stages done (with commit hashes), what is
   next, and any diagnosis findings (canonical-identity causes, chosen
   storage design — gold the next session cannot cheaply rediscover).
4. Commit per completed slice: `fix(<area>): <what> (#568)` with the
   standard Co-Authored-By trailer. Progress file committed too.

## Verification gates (non-negotiable)

- After every slice: rebuild, full `tests/run-unit.sh` green.
- FULL `tests/run-std.sh` before ending every session (allowed here;
  catches std-header regressions — stages A/B/E touch std/).
- New tests per stage under tests/unit/tree_interp/ (or tests/std/
  for std-level shapes); write .expected/.exit BY HAND from verified
  output — NEVER --bless. Every fix test must be red-before /
  green-after (park via `git diff > /tmp/x.patch; git checkout -- .`,
  NEVER git stash).
- A regression you introduced = fix it or revert the slice and record
  why in the progress file.
- Do not close or retitle #568; comment per-stage BLOCKED findings on
  it. Do not push (the loop pushes), do not touch other branches.

## Verdict (last line of your final message, every session)

- `CONTINUE` — stage(s) landed green, more remain.
- `DONE` — all six stages landed (or explicitly BLOCKED-commented).
- `BLOCKED <reason>` — cannot proceed at all (build broken beyond
  repair, spec contradiction). Not for per-item blocks — those get
  issue comments and the run CONTINUEs.
