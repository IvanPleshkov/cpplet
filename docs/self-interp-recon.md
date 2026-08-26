# Self-interpretation recon — first honest map (F5, 2026-08-19)

Goal: measure the gap between cpplet's front end and cpplet's OWN
sources. Five small-to-medium TUs spanning subsystems were fed to the
compiler with the real include paths:

```
./cpplet --dump-<stage> -I std -I src <tu>.cpp
```

pushed through the dump stages in pipeline order (`--dump-ast` →
`--dump-symbols` → `--dump-resolved-ast` → `--dump-tree-ir`), recording
the FIRST failure per TU. Because silence is not validity, "exit 0" was
additionally audited two ways: the TU's own functions in the tree-ir
dump were scanned for `Placeholder` nodes (whole-dump counts are
useless — a trivial `#include <vector>` baseline already carries 322
Placeholders of std/ background noise), and symbol dumps were
spot-checked for declarations registered under the wrong kind.

## The 5-TU table

| TU | lines | verdict | first failure | issue |
|---|---|---|---|---|
| src/lexer/string_literal_concatenator.cpp | 159 | **clean through tree-ir** | none found: all dumps exit 0, own functions Placeholder-free | — |
| src/preprocessor/expression_evaluator.cpp | 722 | **lowering gap (silent)** | `if (const std::string_view tail = lexeme.substr(i); !is_integer_suffix(tail))` (line 670, `parse_pp_number`) lowers to 6 Placeholders — dumps exit 0, `--execute` would trap | [#714](https://github.com/IvanPleshkov/cpplet/issues/714) |
| src/parser/rules/paren_expr.cpp | 30 | **parse error (diagnosed)** | `void stamp_tu_order(Node& root);` (ast.h:724) misparses as a VarDecl initialized with `(Node & root)`; `validate_undeclared_names` flags `root`, exit 1 | [#713](https://github.com/IvanPleshkov/cpplet/issues/713) |
| src/semantics/validate_subscript_arity.cpp | 90 | **parse error (SILENT)** | same ast.h:724 misparse, undiagnosed in this stream: `--dump-symbols` exits 0 but registers `(Decl Variable stamp_tu_order)` — a function living in the symbol table as a variable | [#713](https://github.com/IvanPleshkov/cpplet/issues/713) |
| src/ir/constexpr_eval.cpp | 87 | **lowering gap (silent)** | `if (auto text = backend.evaluate_to_string(*sa.message_expr))` (line 55, `evaluate_static_asserts`) lowers to 2 Placeholders | [#714](https://github.com/IvanPleshkov/cpplet/issues/714) |

No TU was blocked by a missing system header — std/ resolved every
include of all five TUs (their std surface: `<cstdint>`, `<utility>`,
`<string>`, `<string_view>`, `<vector>`, `<variant>`, `<exception>`,
`<cstddef>`, `<memory>`, `<optional>` via the project headers).

## The two root causes

1. **#713 — parse:** a bodyless namespace-scope function declaration
   whose single parameter is a NAMED ref/ptr declarator (`void f(Node&
   root);`, `void f(Node* root);`) parses as a variable `f` initialized
   with the paren-expression `(Node & root)`. Three-line repro, no
   includes. With a body the same signature parses fine. The diagnostic
   is stream-dependent (#712-style: only paren_expr.cpp's stream fired
   it) but the misparse is universal — **every TU that includes
   parser/ast.h carries a corrupted symbol table today**, since ast.h
   declares `stamp_tu_order(Node& root)` at namespace scope. Same
   ambiguity family as the fixed #230/#533 expression-statement
   misparse, in declaration position.

2. **#714 — IR lowering:** `if` with a declaration — both the C++17
   init-statement `if (init; cond)` and the C++03 condition-declaration
   `if (auto x = f())` — parses and resolves CORRECTLY, then
   `Lowerer::lower_if` (lower_stmt.cpp:571) treats `children[0]` as the
   condition expression unconditionally and emits Placeholders (in the
   init-statement form the then/else children also shift into the wrong
   slots). Five-line repros. All dump modes exit 0; only `--execute`
   traps. Both idioms are pervasive in src/ (the recon hit them in 2 of
   5 TUs), so #714 is likely the single highest-leverage blocker this
   recon found.

## Method notes for the next sweep

- `--dump-symbols` exit 0 means little: audit the TU's OWN functions in
  `--dump-tree-ir` for Placeholders (awk over `(Function <name>` spans)
  and diff against the ~322-Placeholder std/ baseline noise floor.
- Symbol-kind spot checks catch what diagnostics miss (the #713 silent
  variant was found by grepping the symbol dump for a known function
  name and finding it filed as a Variable).
- Cost is low: ~1s per TU per dump stage at current std/ scale. A
  full-src/ sweep (~200 TUs × 4 stages) is a ~15-minute batch job once
  #713/#714 stop dominating every stream.

## Full-src/ sweep (2026-08-20, all 189 TUs)

Method above, scripted as `tools/self-interp-sweep.sh` (first-failing
dump stage + normalized one-line signature per TU). Headline:
**160/189 TUs (85%) exit 0 through all four dump stages** two days
after the first 5-TU probe. First-failure distribution: 25 at
--dump-symbols, 4 at --dump-tree-ir, 0 at --dump-ast (silence there is
not validity — the symbols failures are silent misparses one stage
earlier).

Clusters, each verified by a minimal repro where noted:

| # | shape | TUs | issue |
|---|---|---|---|
| 1 | lambda with pointer trailing-return-type loses its declaration (3-line repro) | ≥6 (+3 likely: the void-return secondaries) | #720 |
| 2 | `auto p = (const N*)nullptr;` C-style-cast initializer loses the declaration (2-line repro) | 8 (all Lowerer TUs via lower_internal.h:1719) | #722 |
| 3 | `const ::Node& tgt = …;` leading-:: qualified type drops the declarator (2-line repro) | 1 | #721 |
| 4 | ambiguous member via non-virtual inheritance (unordered_set/deque) at tree-ir; unminimized | 4 | #723 |
| 5 | interp: unsupported pointer binary op on pointer-key unordered_set (found probing #723; blocks EXECUTE, not compile) | n/a | #724 |

Residue (single TUs, unattributed — next sweep's targets):
`namespace fs = std::filesystem;` at function scope
(disk_file_system.cpp:35), `const Node*&` parameter
(instantiate.cpp:2312), multi-line `const double/bool x =` initializers
(parser.cpp:911, rules/enum_decl.cpp:117), `Variable* most_derived`
parameter (lower_collect.cpp:2594), `localtime_r`
(preprocessor.cpp — POSIX shim gap, #595 family),
`spell_owner_class_prefix` (canonical_name.cpp) and a digit-bearing
name in deduce.cpp that the signature normalizer mangled — re-derive
both from a fresh run.

Reading: the fixes for #720+#722 alone should flip ~11-17 TUs; the
plausible ceiling after this issue wave is ~180/189 compile-clean.

## Re-sweep after the wave (2026-08-20 evening)

Same tool, tree at the day-run merge (12 fixes: #720-#726 wave + #440
#717 #290 #299 #496): **170/191 clean (89%)**, up from 160/189 — and
the tree itself grew by the build-system feature TUs, which pass. The
21-TU residue re-clusters into two follow-ups plus known singles:

- **#728** — #720's sibling: a lambda with a CLASS-pointer parameter
  AND a trailing return type still loses its declaration (6-line
  repro); suspected to cover most of the remaining --dump-symbols
  singles.
- **#729** — #723's sibling: ambiguous member append/insert, 9 TUs at
  tree-ir (8× the two-arg `msg.append(ptr,len)` via
  lower_internal.h:2123, 2× the original unordered_set shape #723's
  fix missed). Standalone repro still clean — context-dependent.
- Known singles, unchanged: function-scope `namespace fs = ...`
  (disk_file_system), `localtime_r` (POSIX gap, #595 family),
  `spell_impl` default-arg arity (canonical_name — possibly distinct).

Trajectory: 85% → 89% in one wave; #728+#729 plausibly cover 17 of
the 21 — the ceiling after the next wave is ~187/191.

## 2026-08-21 — #729 root-caused

Hand debugging split the #729 cluster in two: the range-for `*p`
shape fell to 6c8af629 (deduce.cpp reference/cv peel), and the
remaining 9 TUs bottom out in **#731** — `infer_type`'s member-call
branch reads the return type from the primary TEMPLATE (still `auto`)
instead of from the already-deduced instance, so chained auto returns
across instances never resolve and lowering's fallback misreports the
call as an ambiguous member. The #577 truncation was re-landed along
the way (cff0036b: the CB-200 loop no longer stops while first-time
deductions are still landing) but does not flip these TUs on its own —
verified post-re-land: lower.cpp and bind_capture_types.cpp still fail
with the same signature. Next sweep gate: fix #731, expect ~187/191.

## Re-sweep after the #729 wave (2026-08-21)

Tree at 33dbff13 (#731 fix 2027a973, alias-chase slice 4502ae96,
lambda-parking + receiver alias-chase 363f4c51, `const typename`
using-alias parser fix 33dbff13): **180/191 clean (94%)**, up from
170/191 — the +10 is exactly the #729 cluster, closed 10/10. The
predicted ~187 overshot: the 21-TU residue of the last sweep held 11
non-#729 failures, not 4. Remaining 11, by signature:

- **8× `--dump-symbols: use of undeclared identifier`** (lower_collect
  `most_derived`, lower_expr `then_is_lv`, parser.cpp `fail_pct`,
  enum_decl `declarator_form`, deduce.cpp `fitsN`, instantiate.cpp
  `out_type`, disk_file_system `fs` (function-scope namespace alias,
  known), preprocessor `localtime_r` (POSIX gap, #595 family, known)).
  The six new-looking ones are plausibly one shape — likely the #728
  lambda-with-class-pointer-param family; needs minimization.
- **2× `too few arguments to function`** (canonical_name `spell_impl`,
  fold_variable_templates `rewrite`) — default-arg arity on
  out-of-line/overloaded helpers; possibly one bug.
- **1× ambiguous member `erase`** in `set<pair<const Variable*, int>>`
  (cps_interp, tree-ir) — NOT the #729 shape (that cluster is clean);
  new minimization target.

Trajectory: 85% → 89% → 94%. Ceiling after #728 + the two-arity bug +
the erase single: ~191/191 compile-clean.

## Re-sweep after the #763 wave (2026-08-21, evening)

Tree at 6433e832 (four Opus-agent fixes, reviewed and landed:
3de95c57 brace-construct `>=`/`<=>`; a12e0416 four declaration-loss
parser defects; 6c330bb8 multi-element brace-init re-pick scoring;
6433e832 unnamed-namespace identity + cross-declaration default
args): **185/191 clean (97%)**, up from 180. Remaining 6:

- lower_collect.cpp (`most_derived`) — func_pointer strict guard (e)
  rejects `function<R(std::size_t)>`-shaped template args; fix in
  flight (guard (f), two joint proofs).
- fold_variable_templates.cpp (`rewrite`) — hoisted-closure body
  resolves free names against a same-named namespace-scope function
  when the implicit `[&]` capture set is empty; fix in flight.
- lower_expr.cpp (`push_back(nullptr)`) + instantiate.cpp (`insert`) —
  single-arg members of the #530-misnomer re-pick family (the
  multi-element half fell in 6c330bb8); fix in flight.
- disk_file_system.cpp (`fs`) + preprocessor.cpp (`localtime_r`) —
  C/POSIX surface, gated on the C-interop design (2026-08-13 policy).

Measurement note: a sweep run CONCURRENTLY with other suites reports
phantom 45s timeouts on the 8 big src/ir TUs (~26-40s each when idle;
A/B-timed identical before/after the wave — no perf regression from
the default-arg sibling scan). Sweep on an idle machine only.

Trajectory: 85% → 89% → 94% → 97%. Ceiling without C-interop: 189/191.
Next axis: --program whole-program merge over src/*.cpp (recon in
flight), then the execution ladder (#797 will fire there first).

## --program recon over own sources (2026-08-21, #711 ladder)

Read-only recon by an Opus agent (full report in the session log;
artifacts 764d-* incl. 764d-ladder.tsv). Invocation:
`./cpplet --program <--execute|--dump-symbols..--dump-tree-ir> -I std
-I src <tus...>`; token/AST dumps refuse --program (per-TU views).

Ladder: 2 lexer TUs clean; 8 lexer TUs FAIL or PASS **depending on
argv order** (std ODR seed, #799/#800); parser 112 TUs clean through
IR (299s, 5.3GB); semantics 47 TUs FAIL (anon-ns collisions, #798);
all 191 FAIL at dump-symbols (8 leaked single-TU errors + 3
merge-caused).

Verdict: **the blocker is merge/scope machinery, not scale.**
- #798 (critical): one merged Root ⇒ one unnamed namespace for all
  191 TUs ⇒ measured SILENT cross-TU miscompile (first definition
  wins, exit 47 repro); statics false-redefinition; namespace aliases
  leak; single-TU errors can vanish. 181/191 TUs open an anon ns;
  ≥25 helper names collide. The 6433e832 caveat is live.
- #799: real ODR violation in our own std/ (unwrap_ref_decay:
  type_traits vs functional) + latent __reverse_fn/__transform_fn/
  __iota_fn (algorithm vs ranges).
  FIXED 2026-08-22: the family has one home in <type_traits>. The
  `__*_fn` triple was a FALSE positive of the name-only scan — the
  `<algorithm>`/`<numeric>` copies live in `std::ranges` (niebloids)
  and the `<ranges>` copies in `std::ranges::views` (adaptors), so
  they are different entities and the merge keys already differ
  (verified in both argv orders).
- #800: merger verdict argv-order-dependent; one conflict re-fires
  per remaining TU.

Scale: front end dominates (parse 83% of wall, avg 1.19s/TU; all
merged-tree passes post-LINK 1.7%, no superlinear growth). Memory is
the axis to watch: 5.7-6.5GB resident for 191 front ends
(program-arena keeps all alive); full-pipeline projection 10-15GB,
unmeasured — INST/LOWER at 191 TUs unreachable until PRE is clean.
Positive: on header-dominated own sources --program BEATS N processes
(8 lexer TUs: 21.9s/1.06GB vs 37.7s/0.38GB-per-proc) — opposite of
the synthetic bench verdict.

Execution-ladder blockers already filed: #797 #801 (nullptr/pair
ctor materialization), #802 (captured-callable call w/o receiver),
#803 (implicit this-capture), #804 (unordered_map iterator
std-departure vs our own sources' .first/.second).

## Re-sweep after wave 2 (2026-08-21, night)

Tree at 4a82e9ac (ebf5bce1 func_pointer guard (f); 15bfc4c4
bind_capture_types namespace-spine closure lookup — a same-day
363f4c51 regression, silent miscompile of every namespaced [=]/[&]
lambda; 4a82e9ac [P11] no-absolute-score-floor + CB-111 mirror):
**188/191 clean (98.4%)**, up from 185. Remaining 3:

- lower_collect.cpp — tree-ir `append` re-pick tie on basic_string
  (2-arg append, capture-typed args; same #530-misnomer family).
- disk_file_system.cpp (`fs`) + preprocessor.cpp (`localtime_r`) —
  C/POSIX surface, gated on the C-interop design.

Trajectory: 85% → 89% → 94% → 97% → 98.4%. Non-gated ceiling: 189/191.

## Ceiling reached (2026-08-21, late night)

Tree at 7e9234a3 (lower_switch enters the body Block's scope — the
switch-body-local ingredient no minimized repro caught): **189/191
clean (99.0%)** — the non-gated ceiling. The only remaining 2 are the
C-interop-gated pair (disk_file_system.cpp `fs`, preprocessor.cpp
`localtime_r`), blocked on the C/C++ surface design by policy.

Day trajectory (2026-08-21): 170 → 180 (#729+#731 cluster) → 185
(#763 wave 1) → 188 (wave 2) → 189 (switch scope). #763 closed.

The compile-clean axis is done. Next axes, in dependency order:
1. --program TU-locality (#798, critical) + std ODR (#799) + merger
   order (#800) — whole-program merge over src/*.cpp.
2. Execution ladder blockers: #811 (inherited-field FieldAccess —
   gates EVERYTHING, Node : NodePayload), #801/#797 (nullptr/pair
   ctor materialization), #802 (captured-callable receiver), #804
   (unordered_map iterator departure), #803.

## Night run 2026-08-21/22 — status preserved through 23 commits

Tree at 4a3b588b: **189/191 clean confirmed** on the final binary
(only the two C-interop-gated TUs remain). The night landed 23
commits: the whole-program merge unblocked (#798 TU-locality critical
fix, #799 std ODR single-home, #800 order-independent merger), the
execution-ladder blockers (#811 inherited members, #801/#823/#797
conversion-to-class family, #802 callable receivers, #803 implicit
this-capture, #804 conforming unordered_map iterator), and 14
owner-reported bugs (#793 #816 #812 #815 #809 #813 #791 #792 #794
#805 #806 #808 #814 #817 #818).

One regression shipped and was caught ONLY by this sweep (suites
green throughout): #803's correct this-capture rewrite routed
pick_constructor(base, {}) into the member ladder where the empty {}
tied the re-pick (189→187 for part of the night). Fixed in 4a3b588b
(empty-list [over.ics.list]/4-vs-/6 arm). LESSON, now in the ops
notes: run this sweep mid-night and at the end — the suites do not
cover the compiler's own source shapes.

Next axes unchanged: #830 (--program superlinear blow-up past ~6 TUs,
now the top whole-program blocker), then the execution ladder
(remaining: #826 structured bindings over class iterators, #825, #827,
#828 PMF, #831-#834).

## Day wave 2026-08-22 — #830 was the dump, not the pipeline

Four Opus agents + one Fable investigation; 5 commits
(1ca188de..1f911ace), sweep 189/191 preserved, container unit 1630/0,
std 849/0.

**#830 closed (1f911ace), and the whole-program picture changed.** The
"superlinear compile past ~6 TUs" was --dump-symbols OUTPUT: every
namespace-reopening Declaration re-printed the whole unified scope
(112MB for 1 TU, 9.7GB for 6). With the `reopen` marker the issue's
40-TU killer case runs in 28s / 2.7MB, and the timed()-instrumented
merger (observe 228ms / merge 360ms at 6 TUs) shows the merge itself
is cheap. The pipeline was NEVER superlinear here — front-end ~4s/TU,
phases ~12s at 6 TUs. Method note: two rounds of phase timing bounded
the cost to an untimed segment, and a mid-run `sample` named
print_scope/fwrite — the same evidence-first ladder as a miscompile,
just with a profiler as the last rung.

Wave fixes: #795+#828-gap1 (member-fn-pointer cv/ref/noexcept suffix,
1ca188de), #819+#820 (label-adjacent declarators; switch/while
condition-declarations across parser/scopes/IR, e7d32dca), #825
(substituted PointerType callee for T(), unordered_map<K,V*> usable,
51160dca), #832 closed as not-repro (it was #669, already fixed;
bisect by the agent) with a live cast-chain bug fixed instead
(471aee0c). Issue titles are hypotheses — twice more confirmed.

New issues from wave side-findings: #835 (PMF as function parameter),
#836 (int{5} brace functional cast), #837 (explicit operator int on
switch subject), #838 (goto-label sibling of #819), #839 ((S)(T)x
pass-ordering).

Next axes: whole-program — with #830 gone, re-measure the real ladder
(--program over 20-40 TUs through IR/execute) to find the next true
blocker; execution ladder — #826 (structured bindings over class
iterators), #827, #828 gaps 2-3, #831, #833, #834, #836.

## Ladder measurement 2026-08-22 (post-#830) — first full-program numbers

189 TUs (all src/ minus the two C-interop-gated ones), one process,
`--program -I std -I src`, machine idle:

| rung | verdict | time | note |
|---|---|---|---|
| PRE (merge+scopes+validators), --dump-symbols | clean, 0 errors | 2m17s | 7.3MB dump |
| resolve/instantiate, --dump-resolved-ast | clean | ~4min | cross-TU name resolution visible in dump |
| IR lowering, --dump-tree-ir | completes, **3116 Placeholders** | 21m37s | 72MB IR; 1 diagnostic (deleted unique_ptr ctor — triage) |

Placeholder histogram (top): call target unresolved 1157 · member is
not a data field 646 · member-call on non-class 345 · method not found
266 · ambiguous/unresolved name 222 · unsupported statement kind 142 ·
member-access on non-class 128 · subscript no-type 57 · qualified-name
51 · rest <35 each (incl. #826's structured-binding 11).

The distance to self-interpretation is now a NUMBER (3116 → 0 on hot
paths) plus two known walls: C-interop (disk_file_system/localtime_r —
the compiler cannot READ ITS INPUT under the interpreter without a
host FS surface; design doc is a hard prerequisite, owner-deferred)
and interpretation speed (~100-1000x: one small-TU compile ≈ minutes
to an hour under the interpreter — fine for a milestone test, not a
suite).

## C-interop design session 2026-08-22 — the C wall collapsed

The design session was held (full record: docs/build-system.md, "C
dependencies"). Outcome for THIS document: the "C-interop wall" above
is no longer a wall.

- disk_file_system.cpp was misfiled: its `fs` failure is a parser bug
  (block-scope `namespace fs = std::filesystem;` never folds — #840),
  and the host FS surface it needs ALREADY exists (`__cpplet_fs_*` +
  RuntimeHost back std/filesystem and std/fstream). The compiler CAN
  read its input under the interpreter once #840 lands.
- preprocessor.cpp needs exactly one new capability: wall-clock time
  for `__DATE__`/`__TIME__` — #841 (`__cpplet_time_now` + guest
  `<ctime>` subset).
- Two more ring-0 items for a usable self-interpreted compiler:
  #842 (read-only `__cpplet_env_get` — otherwise the guest compiler
  sees no `CPPLET_*` vars) and #843 (argv never reaches guest `main`
  under --execute — compiler.cpp:1201 passes an empty arg list; the
  self-interpreted compiler currently cannot be given `-I std` or an
  input path at all).

Everything else C (printf/varargs, FILE*, byte heap, `-x c`) is
deferred by owner decision to one packaged session after the C-as-asm
backend — none of it is on the self-interpretation critical path.
Remaining walls: the Placeholder count and interpretation speed.
Ring 0 = #840 + #841 + #843 (hard) and #842 (quality-of-life).

## 2026-08-22 wave: 191/191 — the sweep ceiling is GONE

Ring 0 landed the same day (commits 9ab05ad8 #840, 2f4ec44d #841,
da79807d cerr-traces, 55f399c6 #842, f06b9ac4 #843, plus ladder fixes
150fb48c #835 and 6a6af185 #836). Full sweep: **191/191 TUs clean
through all four dump stages — first time ever**. Gates: local unit
1638/0, harness self-test, container BUILD_OK + unit 1638/0 + std
849/0 (+2 skips).

The self-interpreted compiler can now also be INVOKED: `--execute
self.cpp -- -I std prog.cpp` delivers a real (argc, argv) (#843), the
guest sees the host environment read-only (#842), and `__DATE__`/
`__TIME__` work under the interpreter (#841).

**Wave 2, same day (evening): 3116 → 1999 whole-program Placeholders
(−36%).** Commits d19153b1 (#845 instance-key determinism — the
~200-site vector<CLASS>::operator= cluster), 20578591 (#776/#847 —
std::variant fully alive: converting assignment, enum/class
alternatives, emplace; four compiler roots), 7a7fb3cf (#844
out-of-line nested class), 8319ec12 (#848 using-directives before
their namespace — 4 of 9 shapes were SILENTLY wrong), 73782a4e (#849
param defaults on pre-folded ParamDecls). Gates: unit 1647/0, sweep
191/191, container unit 1647/0 + std 851/0. The one remaining
whole-program diagnostic is now root-located: lower_bodies.cpp:539
`const auto& c : children` deduced BY VALUE in the merged program only
(#854, #729-family) — it gates rc, so it is the top blocker for a
clean whole-program run. Residual std repro of #845 → #853 (T{list}
expression bypasses the initializer_list ctor).

Placeholder triage of the same day (see issues): the 1157 unique
sites cluster into few roots — #845 (defaulted-arg spelling
fragmentation, ~200+ sites, 9-line no-std repro), #846
(self-referential variant member — the exact shape of Value::payload,
~85 sites), #847 (enum/class variant alternatives — the exact shape
of TokenPayload, ~40+), #844 (out-of-line nested class definition
dropped, ~49), plus owner-filed #776 (variant converting assignment)
and #757 (stream manipulators). std::variant is the single biggest
enemy of self-interpretation: three distinct roots hit the
interpreter's Value::payload and the lexer's TokenPayload — the two
hottest types in the compiler.

## 2026-08-22 wave 3 — feature burn-down; #854 root-located to a PHANTOM INSTANCE

Six Opus agents + one personal fix, same day as waves 1-2. Commits
9bac2c7b (#846 residual leg — variant converting assignment from a
POINTER alternative: the #776 exact-type rule now compares through the
one Reference layer `template<class T> variant(const T&)` deduction
wraps; the original #846 self-referential-member root turned out
already fixed by the wave-2 series), b939e8fb (#826 structured
bindings over class iterators — unordered_map range-for decomposition
un-skipped), 19f08eaa (#829 lambda capture of inherited members),
58d3d9e2 (#850 functions RETURNING function pointers / PMF — new
parser rule), 4791ec03 (#828 PMF family: alias peel, MemberPointerType
legs in BOTH canonical spellers, [expr.unary.op]/4 &C::m deduction,
F&-carried PMF calls; also closed #851's real root), 5f416b0c (#853
T{list} expression → initializer_list ctor + a bind_ref
double-ownership carve-out caught by HEAP_POISON), 3028048f (#852
volatile member functions fold; volatile-twin prune for the
std/atomic pair; also #851's regression test).

Gates: unit 1661/0, sweep 191/191, container BUILD_OK + unit 1661/0 +
**std 853/0 skipped 1** (one skip un-skipped and passing). Ladder:
1999 → **1992** Placeholders — the modest delta is expected: wave 3
targeted std-usability and language-feature tail (variant pointers,
atomic, PMF, structured bindings), not the compiler's own hot shapes
(structured-binding placeholders in the corpus did drop 16 → 5).

**#854 fully diagnosed, still open (rc still 1).** The attribution in
the issue was wrong: `<unknown>:539:9` is std/vector:539 (`T tmp = x;`
in the COUNT insert overload, T = unique_ptr<Node>), not
lower_bodies.cpp:539. The real root is a merge-only PHANTOM instance
`ChildList::ChildList::insert<move_iterator<Iter>>` — the member
template instantiated with an UN-substituted `Iter` (the #268
dependent-spelling family at instance-request level; per-TU the same
call sites correctly produce `insert<move_iterator<NodePtr*>>`). The
phantom's body mis-binds `data_.insert(pos, first, last)` to the
count overload, and that call edge is what makes the #493 deferred
deleted-ctor diagnostic 'reachable'. Does NOT reproduce at 2 TUs —
needs full-corpus merge pressure. Fix point: a dependent-arg gate in
`materialize_one` (instantiate.cpp:3023) — design notes and caveats
on the issue. This stays the top blocker for whole-program rc=0.

New issues from agent findings: #855 (lowering-time ctor-template
instantiation yields a broken tget walker — write-only variant use),
#856 (__fn_holder::invoke cannot delegate to ANY helper template —
the NEW std::function blocker now that #828 is closed), #857 (statics
from lambda bodies, two shapes), #858 (doubly-nested fn-ptr
declarator, family-wide), #859 (new T{list} on the aggregate path),
#860 (decl-form string{"abc"} takes the IL ctor without an element
check — decl/expr forms now disagree).

Next wave heads: #854 (rc gate), the 706-strong "call target
unresolved" cluster, #856, #855, #857-#860 tail.

## Wave 4 (2026-08-22, 07de9ee0): whole-program rc=0 for the first time

Seven issues closed in six code commits, every patch through the new
two-stage review (independent Opus reviewer per patch; two patches
went to v2 on review findings, one of them for a real silent
regression the author's suites missed):
3e4a1b59 (#858 nested fn-ptr declarators — one-firing derivation
replay, fixpoint provably cannot fold these level-by-level),
df596b30 (#855 instances born at lowering time now get the resolve
pass they missed — drain→resolve bounded fixpoint; std/variant's
stale #716 KNOWN-LIMIT re-attributed), 60da0199 (#857 statics and
const-integral bounds from lambda bodies — StaticMemberQualifier +
decl_usable_in_constant_expr), 6eb56e5f (#856 std::function = &C::m
end-to-end — six stacked gaps incl. FunctionType/MemberPointerType/
ArrayType legs in spell_tid_canonical; reviewer caught a by-value
pack that silently broke function<void(int&)> mutation), eecd9afe
(#859+#860 one select_il_ctor predicate for all four list-init
sites; il_elems_convertible polarity re-cut on review to decline
only PROVEN non-convertibility), 07de9ee0 (#854 partially-concrete
instance keys rejected in materialize_one — the phantom
insert<move_iterator<Iter>> that faked the deleted-ctor diagnostic;
pure renamings deliberately kept, cb130 depends on them).

Gates (all on 07de9ee0): unit 1673/0 skipped 1, harness self-test,
fresh per-TU sweep **191/191 clean**, container on a clean clone —
BUILD_OK + unit 1673/0 + **std 855/0 skipped 1**. Ladder:
**rc=0, stderr EMPTY** for the first time — the whole-program
--dump-tree-ir run over the 191-TU corpus no longer errors; 1992 →
**1963** Placeholders (2000 pre-#854 on this base; #854's cut is a
strict subset, 0 new).

Triage of the "call target unresolved" cluster (706): 91% per-TU
reproducible, NOT merge artifacts; 8 buckets → issues #861-#865
(B1 fn-local alias as call scope in lambdas, 168 = two source lines
in compiler.cpp amplified 84x by generic-lambda instantiation; B3
allocator_traits member templates never instantiated, 108; B4
pointer prvalue T() vs Args&&..., 28; B5 compound-index operator[]
result type, 34; B6 nested empty {} in aggregate init, 10). Review
follow-ups filed: #866-#872 (incl. #870 — any lambda inside a member
function that is part of a template Placeholders, severity:high —
and #872 — mem-init v{1,2,3} runs NO ctor). #854 follow-ups:
#873 (bare-renaming keys audit), #874 (merged program never pins
make_move_iterator's Iter — 2 real call sites, severity:high).

Next wave heads: B1/#861 + B3/#862 (biggest Placeholder mass, 276
combined), #870 (lambda-in-template-member, blocks std internals),
#874, then #863-#865/#866-#869/#871-#873 tail. The remaining 1963
Placeholders are now ALL silent-lowering gaps — no diagnostic, no
rc gate — so the ladder metric (Placeholder count + per-bucket
histogram) is the only honest progress signal from here to a real
--execute attempt.

## Wave 5 (2026-08-23, de9ffb12): B1 closed — 1963 → 1714 Placeholders

One issue closed in one code commit. The wave was deliberately
single-threaded: wave 4's orchestrator ran four worktrees with four
parallel `make -j8` and kernel-panicked the machine, so wave 5 ran
**one fix agent, one worktree, `make -j4`, one heavy process at a
time** throughout. A machine sleep also ate the first 33 minutes
(a ladder run that produced 0 bytes); `caffeinate` held it off for
the rest.

de9ffb12 (#861 — a function-local type alias was invisible as the
scope of a qualified call inside a lambda). `lower_lambdas` hoists a
lambda's synthesised closure class out to the innermost enclosing
NamespaceBody and deep-copies the body into `operator()`. The copy
therefore escapes the block that declared the enclosing function's
locals; captures rebuild that block's **variables**, but nothing
rebuilt its **aliases**. Fix: re-declare the escaped blocks' alias
declarations at the head of the closure's `operator()` body — the
slot the P0847 `self` VarDecl injection already uses. The closure's
MEMBER list is deliberately untouched: it is read positionally
downstream (`sync_for_lambda`'s `field_idx`, `lower_expr`'s
`Construct` capture slots), while nothing reads the body's statement
list positionally.

The subtlety that made this a three-round patch: `lower_lambdas` runs
**before** `build_scopes`, so a copied alias is re-resolved in the
closure's namespace scope. "An alias is just a second name for an
existing entity" is therefore **false** as a safety argument — any
name in the alias target that means something different at namespace
scope silently rebinds. The independent reviewer built probes that
turned a correct program into a silently wrong one (rc 7 → 3) and a
loud trap into a wrong answer (trap → 77), none of which the author's
headline Placeholder metric could detect **by construction**: a silent
rebind removes a Placeholder exactly like a real fix does. Two review
rounds and three patch versions later the guards are all
reject-unless-provably-safe: `BlockFrame{blk, upto}` (only
declarations positioned before the lambda are eligible), a
namespace-rooted requirement on the alias target, `opaque_scope`
(passed by value so it cannot leak to siblings; set by a block-scope
`using namespace` or a base clause), the lambda's own template
parameters in the shadow set, and a worklist so alias chains travel
whole.

Deliberate known miss: `using Clock = SC;` with a namespace-scope
`SC` is now **declined** (Placeholder) rather than copied. A miss is
acceptable; a silent rebind is not. Three of the five new tests pin
shapes that must keep trapping **loudly** — they are the tripwires for
exactly the rebinds review caught.

Gates (all on de9ffb12): unit **1678/0 skipped 1** (1673 + 5 new
tree_interp tests), harness self-test all invariants hold, per-TU
sweep **191/191 clean**, container on a clean clone — BUILD_OK + unit
1678/0 + **std 855/0 skipped 1**. Ladder: **rc=0, stderr
still EMPTY**, 1963 → **1714** Placeholders (−249, against a predicted
−168; the merge amplifies the shape more than the per-TU count
suggested — `src/compiler.cpp` alone went 282 → 114 unresolved).

Placeholder histogram after the wave, **by message kind** (1714
total): `call target unresolved` **520** (was 706 — this wave's −186
is the whole of the B1 cut), `member-call on non-class type` 261,
`method not found` 259, `ambiguous or unresolved name` 224,
`unsupported statement kind` 144, `member-access on non-class type`
130, then `subscript: base has no type` 42, `member is not a data
field` 36, `compound-assign: child didn't lower` 32.

Read that alongside the largest single SITES, which are a different
cut of the same dump: 119 + 119 `method not found` @353:20/@369:20 and
84 `ambiguous or unresolved name` @675:22, versus a `call target
unresolved` tail whose biggest site is only 26. So "call target
unresolved" remains the largest bucket by MASS, but it is now spread
thin — its per-site amplification is gone, which is exactly what
killing a 168-occurrence two-line source shape does. The concentrated
mass now lives in the `method not found` and `ambiguous or unresolved
name` sites: those three sites alone are 322 occurrences from three
source lines, and they are the cheapest remaining targets.

Filed: **#875** (a CLASS-scope member type alias inside a lambda in a
member function — same closure hoist, but the #861 fix deliberately
does not transfer: a class-scope target may name other members or the
class's template parameters, so copying it out is not
identity-preserving; #857's `StaticMemberQualifier` requalification is
the closer precedent, and it would subsume the #861 known miss too).

Next wave heads: the two `method not found` sites @353:20/@369:20 and
the `ambiguous or unresolved name` site @675:22 (322 occurrences from
three source lines — the same "one source shape amplified by
instantiation" profile that made #861 worth 168, and not yet filed as
issues), #862 (allocator_traits member templates, 108, still needs
minimization), #863 (severity:critical, pointer prvalue `T()` vs
`Args&&...`), #865 (size:s, nested empty `{}` in aggregate init),
#870, #874, #875. Method note for wave 6: the Placeholder count alone
is **not** a sufficient gate — it cannot see a silent rebind. Every
patch that changes name resolution needs adversarial base-vs-patched
probes on top of the suites, which is what caught all five defects
in this wave.

## Wave 6 (2026-08-23, 12dff2e0): the concentrated sites are gone — 1714 → 1467 Placeholders

Two issues closed in two code commits, same discipline as wave 5 (one fix
agent, one worktree, `make -j4`, one heavy process at a time; no
instability). The wave opened by doing what wave 5 recommended:
**attributing** its three largest single Placeholder sites, which were
still unfiled. All three attributed cleanly from the ladder dump, and
neither of the two shapes behind them was known.

`method not found` @353:20 and @369:20 (119 + 119) are **`std/memory:353`
and `:369`** — `return a.max_size();` and
`return rhs.select_on_container_copy_construction();`, each inside an
`if constexpr` whose condition is a **concept**. `ambiguous or unresolved
name` @675:22 (84) is `src/compiler.cpp:675`, `std::fprintf(stderr, …)`
in the `CPPLET_PHASE_TIMING` STEP wrapper — unqualified `stderr`, which
`std/cstdio` declares only inside `namespace std` (**#877**, deferred: it
sits in the FILE\*/C surface the owner packaged for after the C-as-asm
backend).

**6bc4755d (#876 — `if constexpr (Concept<T>)` never folds).**
`rewrite_if_constexpr_child` folded only what `try_fold_constant` could
evaluate, and a concept-id was not on that list, so the discarded
statement survived into lowering and every name that only makes sense on
the other branch became a Placeholder. Two defects were both required:
the fold had no oracle for a concept-id, and `evaluate_if_constexpr` ran
only in the INST segment, so instances materialised later inside
`resolve_overloads` were never visited. The IR lowerer already evaluated
concept satisfaction — it emitted `BoolConst false` — so that evaluator
was hoisted out of `lower_expr.cpp` into `constraint.{h,cpp}` and both
sides now call it (one oracle, not two that can disagree), plus a second
run `evaluate_if_constexpr#final` in the FINAL segment. The fold walks
registry instance trees at **null scope**, matching `lower_bodies.cpp:144`
exactly, so fold and lowering are identical **by construction** rather
than observationally — the patch cannot select a different arm than the
program would have executed. `rewrite_if_constexpr_child` also loops until
it stops folding, so an `else if constexpr` chain (`std/numeric:410`)
collapses fully in the single pass a late instance gets.

The reviewer's decisive finding was not about the fix but about its
evidence: **five of the six new behavioural tests also passed on the base
binary.** An unfolded `if constexpr` lowers to `If (BoolConst c)` and the
interpreter takes the same arm, so behaviour alone is blind to this bug —
the suite would not have noticed the fold silently ceasing to work. The
cure is now the wave's most reusable trick: a
`static_assert(always_false<T>::value)` in the discarded arm, which
`evaluate_static_asserts` fires **iff the arm survived the fold**. All six
tests now fail on base (1→7, 1→41, 1→15, 1→63, 1→42, 1→7).

Known misses, filed rather than hidden: a deduced-argument instance still
**instantiates** the discarded arm (only its lowering is skipped —
**#878**; a third fold site inside the CB200 loop was deliberately refused,
because the verdict would be computed on a less-resolved tree), and a bare
`requires { … }` condition still does not fold (**#879**, its
dependent-ness lives in the types of the names in its body, which
`tree_has_dependent_name_ref` cannot see). Also **#880** —
`resolve_concept_id_decl` rung 4 is a bare parent-chain walk that honours
neither `lookup()`'s ambiguity verdict nor the #798 TU-local filter, which
matters more now that the same resolver is the fold's oracle.

**12dff2e0 (#865 — a nested empty `{}` element in an aggregate
brace-init).** Filed as size:s; it had **three** independent causes. (A) an
empty `{}` for a scalar member had no value-init lowering; (B) a **leading**
nested brace stayed a raw `Block` — the `block` rule wraps every `{ … }`
before anything knows what it is, and `brace-construct-expr` moved its
children over verbatim, leaving nested Blocks for `init-list` to fold "on
a re-pass" that can never come, because inside an `InitList` parent the
commas are gone and `init-list`'s prev-sibling test cannot fire again;
`U{1, {}, 3}` survived only because the middle element's comma let
`init-list` fold it first, while `U{{}, 2, 3}` stayed a Block forever;
(C) the prvalue form could not run a member's constructor. Both rules that
build an `InitList` now fold elements through one shared
`fold_brace_init_element`.

Review then found **two temp-local lifecycle bugs on the same path**, both
fixed here rather than shipped: the temp was pushed into
`current_fn_->locals` **before** the call that can refuse (every refusal
leaked a dead slot and shifted numbering — the single cause of all 47 std
IR diffs an earlier version produced, now 0), and `temp_counter_` was
reserved but never advanced across the builder call, so a nested prvalue
claimed the same number (`B{ A{1,{}}, {} }` gave two `__tmp_2` locals and
four ambiguous VarRefs — latent, since the interpreter binds by
`Variable*`, but the only one of 17 temp sites in `src/ir` not
incrementing).

Real site: `uw_ = Unwind{Unwind::Throw, e.value, {}, e.type};` in
`src/backends/cps_interp` — **9 of 10** occurrences fixed, that TU going
137 → 127 Placeholders. The tenth now lowers far enough to **expose** two
pre-existing `member-access on non-class type` Placeholders it had been
masking (**#883**; note the naive reduction — member vector, compound
index, `const auto&` — does **not** reproduce, and reproducing it at all
needs a patched build). `std::array{{1,2,3}}` was fixed incidentally.

Documented gap, accepted deliberately: **no golden pins the duplicate-temp-name
symptom.** Any golden for it encodes absolute temp numbers, so it would churn
for unrelated reasons and be blessed blind — worse than the gap. The
behavioural test `aggregate_prvalue_nested_fallback` (17 asserts, re-entrant
2–3 levels) covers the fix but would not catch a **return** of duplicate names.
**#884** carries the follow-up, and with it the better answer: assert
per-function uniqueness of local names in `lower_bodies.cpp` right after
`lower_stmt(*body_ast)` — it covers all 17 temp sites at once, needs no
absolute numbers, and makes both leaks self-testing.

Gates (all on 12dff2e0): unit **1689/0 skipped 1** (1678 + 11 new tests),
harness self-test all invariants hold, per-TU sweep **191/191 clean**,
container on a clean clone — BUILD_OK + harness invariants + unit
1689/0/1 + **std 856/0 skipped 1**, rc=0. Ladder: **rc=0, stderr still
EMPTY**, 1714 → **1467** Placeholders (−247).

Placeholder histogram after the wave, **by message kind** (1467 total),
with the wave-5 number in brackets: `call target unresolved` **511** [520],
`member-call on non-class type` 259 [261], `ambiguous or unresolved name`
**225** [224], `unsupported statement kind` 144 [144], `member-access on
non-class type` **132** [130], `subscript: base has no type` 42 [42],
`member is not a data field` 36 [36], `compound-assign: child didn't
lower` 32 [32], `method not found` **21** [259], `subscript: base is not
array or pointer` 14.

`method not found` **259 → 21** is the whole of #876: two source lines,
238 occurrences. Three of the small movements are worth naming because
they are ours and they went the *other* way. `ambiguous or unresolved
name` 224 → **225**: #876 adds one pipeline STEP, and every `STEP` macro
expands to one more `fprintf(stderr, …)` site — the fix paid one
Placeholder for itself. `member-access on non-class type` 130 → **132**:
the two #883 Placeholders that #865 un-masked. `call target unresolved`
520 → **511**: the nine `Unwind{}` sites.

Read against the largest single SITES, the picture that made waves 5 and 6
cheap is **gone**: 85 `ambiguous or unresolved name` @675:22 (that is
#877, the `stderr` one, and it is deferred), then 26, 26, 12, and a long
tail of 11s. There is no remaining source line worth three figures.

**What review produced this wave.** Of the nine issues filed, **six came
out of the review process rather than the fixing** — and two of those are
worth more than either patch. **#881**: the *omitted*-element spelling of
#865's semantics is broken and fails **silently** — `U u = U{1};` leaves a
ctor-needing member zeroed where the standard requires its default
constructor to run, with no Placeholder and no trap, so neither the suites
nor the Placeholder metric can see it. **#882**: cpplet has **no aggregate
predicate anywhere** — positional `T{7, 3}` is accepted for a class with a
user-provided constructor, one with private members, and a polymorphic one,
writing the fields and never running the constructor. That discovery also
*retired* a review objection: a new fallthrough to field-mapping cannot
"newly accept non-aggregates", because there is no gate to widen.

Next wave heads: the concentrated-site profile that made #861 worth 168 and
#876 worth 239 is now **exhausted** — after the 85 at `stderr` (#877), the
largest remaining sites are 26, 26, 12, then a long tail of 11s. The cheap
mass is gone; what is left is spread thin. So wave 7 is a choice between
breadth (#863 severity:critical pointer prvalue `T()` vs `Args&&...`, #864
compound-index subscript, #862 allocator_traits, #874, #870) and the two
**silent-wrongness** issues this wave surfaced (#881, #882) — the latter
invisible to every gate the project currently runs, which is an argument
for treating them as more urgent than their Placeholder yield (zero)
suggests.

Method note carried forward, now twice confirmed: the Placeholder count is
necessary but **not sufficient**, and neither are the suites. Wave 5 caught
five silent rebinds this way; wave 6 caught vacuous tests, a 47-diff temp
leak and a duplicate-numbering hole the same way. Every patch got
adversarial base-vs-patched probes, and every patch needed them.

## Wave 7 (2026-08-23, 8d38c17c): four criticals, and every one of them was ALSO a silent wrong answer

First wave orchestrated by the main session itself instead of a nested agent,
which dissolves the wave-5/6 protocol defect (child notifications arriving at
a relay rather than at the orchestrator). Three hours, four fix agents, four
independent adversarial reviewers, one worktree each, `make -j3`.

Selection rule was the owner's: take the issues left alone because they
needed the expensive model. All four were `severity:critical` or `high` and
none had ever been started. The result that matters more than the count:
**every one of the four turned out to be a silent wrong-answer bug in
addition to its filed symptom**, and in three of the four the issue's own
root-cause attribution was wrong.

**25f2f526 (#863 — a value-initialised pointer prvalue `T()`).** Filed as a
deduction failure against a forwarding pack. The cause is one step earlier
and much wider: `infer_type()`'s functional-cast leg recognised
`CallExpr(Type, ArgList)` only by LEAF spellings of the callee. Source cannot
spell `S*()`, but substitution can — `T()` with `T = S*` instantiates to
`CallExpr(PointerType(NameRef S), ArgList)`. No leaf test matched, so the
argument was left with **no type at all**, and every consumer went blind at
once: deduction against `Args&&...` produced no binding (the reported
symptom — `std::vector<T*> v(n)` trapping), and overload ranking silently
picked the wrong candidate. Five of the eleven divergences the probes found
were **silent wrong-overload picks on base** (`const S*` selecting `g(S*)`,
an rvalue `T()` binding to `X&`). The fix peels `PointerType` /
`MemberPointerType`, and `QualifiedType` only *under* a pointer, then asks the
same leaf question of the leaf; the returned type stays the unpeeled callee,
so pointee const cannot be lost. `ReferenceType` and a top-level
`QualifiedType` are deliberately not peeled — the first must keep failing
loudly, the second is [expr.type]/2's prvalue cv-strip and belongs at the
lowering site (**#887**). Ladder 1467 -> 1441, all 26 in `call target
unresolved`, matching the issue's predicted 28 sites. Review: **1611
differential base-vs-patched runs** over the existing corpus (1082
tree_interp, 319 dump-kind, 210 std) with zero diffs, plus 44 fresh probes on
top of the author's 32.

**a0974565 (#870 — a capturing lambda in a template member function).** The
issue was wrong twice. Per-instance closure synthesis already works; what
failed was **collection into IR** — the synthesized `ClassDecl` sits as a
trailing child of the instance subtree, outside `ClassBody`, with its Scope
parented in `st.root()`, and `collect_classes` / `collect_functions` recurse
into `ClassBody` only. And the symptom was stale: a *captureless* lambda in a
template member already worked on `72398e21`; the real trigger is "the lambda
captures AND the enclosing member function is templated".

Widening the traversal is 30 lines. The other 60 exist because that widening
opened **two silent wrong answers**, and the author's probes missed both for
one reason he named precisely: he had checked forms where a wrong binding
does not resolve (a bare member name) and generalised their loudness to the
family. (a) `[x, this]` where the capture name shadows a member and the body
says `this->name` — the synthesized closure has no `__this` and its body
never went through `BodyRewriter`, so `this` pointed at the closure and read
the capture field: want 13, got 6. One token separates it from the loud form.
(b) `this` **not last** in the capture list — the field loop drops the `This`
entry, so the closure has one field fewer than the capture list while
`Construct` fills slots **positionally**; everything shifts left, and the
shape is loud only when the displaced pointer happens to land in pointer
arithmetic. `[this,a,b]{ return b; }` returned 3 instead of 4.

Declining per-instance synthesis in both cases returns the *pattern* closure,
whose field list includes `__this` and is therefore aligned — so the second
family became **correct**, not merely loud (verified on slot-shift-sensitive
probes: differing field widths, base-7 weights, by-value snapshot vs by-ref
alias). #870 stays **open**, narrowed to `this`-last + `this->member` in a
class template and the family around it, all of which now fail loudly; a
guard test pins that loudness, and the remaining root cause is diagnosed:
the `LambdaExpr` body in an instance is never rewritten, because
`BodyRewriter` only runs on the copy inside the pattern closure's
`operator()`.

**9a15983c (#765 — `decltype(auto)` forwarding return).** `decltype(auto)`
did not model the **xvalue** category at all, and its lvalue test did not look
inside a cast, so `return static_cast<T&&>(t)` deduced a by-value type while
`lower_return` still lowered the operand as a reference binding — the caller
read the bits of an address as the value. A cast is the one form whose
category cannot be recovered from the deduced type afterwards, because
`infer_type` deliberately strips the reference from a cast target (and sets
it for a call, which is why that leg always worked). Wider than the title:
`static_cast<T&>` was broken identically, and a plain `auto f() { return
static_cast<int&>(g); }` handed an address out to bare `main`.

The classification moved into one place shared by both legs; `lower_stmt.cpp`
gained a narrow net matching the `AddrOf` **shape**, recursing into ternary
arms (`bind_ref` builds three different reference shapes), excluding `Struct`
and `Array`, and typing the result as the pointee so
`promote_integral_if_needed` can still insert the `Convert` a narrowing
return needs. Two wider spellings of that net were written and rejected, both
caught by tests rather than by reasoning, and both are documented at the
site: "any node of reference type" kills reference-typed `BinaryOp`
(`std::plus`, 14 unit tests plus `typed_functor`), and "anything `to_rvalue`
returned unchanged" dereferences `to_rvalue`'s own wrapper a second time.
78 probes agree with clang++; the deduced form's Tree IR is now
byte-identical to hand-written `int&&`. Residue filed as **#889** (a ternary
under a spelled REFERENCE return goes through `bind_ref`, where the net does
not participate).

**8d38c17c (#787 — NSDMI before base ctors).** NSDMI was applied by object
STORAGE construction rather than by the constructor: the interpreter eagerly
evaluated `Class::field_init_ir[i]` in `build_struct_fields` / `default_value`
before the constructor was entered, so it ran before the base ctors, knew
nothing about any mem-initializer, and a member named in the list was
constructed twice. The right to apply an NSDMI moves into the constructor
prologue — new `IrKind::NsdmiInit`, after the base phases, in DECLARATION
order, only for members absent from the mem-init-list — and the eager pass is
switched off exactly for classes where EVERY reachable ctor applies it
(`Class::nsdmi_ctor_owned` plus `mark_nsdmi_ctor_owned()`), with a
three-valued suppression mode carried into subobjects. Classes materialised
after the marking pass keep the old behaviour, a safe fallback rather than a
wrong answer.

Review caught two regressions, both the same silent class as the bug and both
invisible to a green suite: an NSDMI on an **array member** was lost entirely
(0 instead of 77, with **0 ctor / 0 dtor** instead of 2/2 — an array member is
the one subobject the prologue chain does not reach, since both element-ctor
emitters bail on `ft->kind != TypeKind::Struct`), and `S a[3] =
{S(),S(),S()}` applied the NSDMI **twice**. Fixes: lower `CtorOwned` to
`Eager` for array FIELDS only, and `ctored || array_elem_nsdmi_ctor_owned(…)`
at the covering-list site. The aggregate boundary was re-verified by ctor
COUNT, not only by value. Outlined limit filed as **#890**: an array member's
elements are never destroyed and the member keeps its old init position — the
`Eager` lowering exists only because per-element emission is missing.

**Method: what actually found the defects.** Five blocking defects were found
across the four patches. **Zero** were found by the test suites — every suite
was green with all five present — and zero by the Placeholder count. All five
came from adversarial base-vs-patched probes with the expected value computed
by hand (against `clang++` where the semantics are standard). The most
transferable formulation came from the #870 author after his second miss: for
a **positionally filled** structure, the correct check compares the value of
**each slot**, not whether the program trapped. Loudness that comes from a
name failing to resolve, or from a displaced pointer landing in arithmetic,
is an accident of the probe, not a property of the family.

**A process defect worth recording.** One patch was generated as a diff
against the moving `main` ref rather than against its own branch base. Applied
to a main that had advanced, it silently **reverted the previous fix of the
wave** — three source files and four test files deleted — and the unit suite
stayed green at a plausible-looking count, because the reverted fix's own
tests disappeared along with it. It was caught only because the landing script
runs the *previous* patches' tests by name after every apply, and two of them
reported "no test matching". Rule for future waves: generate the patch as
`git diff $(git merge-base HEAD <branch>) <branch>`, and after every apply
assert the expected test COUNT, not just "no failures".

**Gates.** Ladder `rc=0`, stderr empty, **1467 -> 1441 Placeholders**; per-TU
sweep **191/191 clean**; unit **1695 / 0 / 1** (+6 tests); harness self-test
holds. The whole full-program std suite ran locally at 853/4/1 — the four
failures are `tests/std/filesystem/{fstream,iteration,mutation,recursive}`,
which write to `/tmp/cpplet_*.txt` at the root of `/tmp`, a path this session's
sandbox denies; a binary built from the **pre-wave** commit `72398e21` returns
byte-identical exit codes (10/1/10/1) on the same four, so it is an environment
artifact, not a regression. The container gate was **NOT RUN** — 65 minutes does
not fit a 3h window alongside four fix/review cycles.

Worth stating plainly: the entire ladder delta is **#863's 26**. #870, #765 and
#787 moved the Placeholder count by **zero**, and for two of them that is by
construction — a fix that turns a wrong VALUE into the right one removes no
unresolved node. Three of this wave's four patches are invisible to the
project's headline metric, which is the sharpest form yet of the standing
method note: the Placeholder count is an upper bound on remaining work, not a
measure of correctness.

Also unchanged and worth repeating: neither gate **executes** anything. Both
stop at Tree IR. "cpplet compiles cpplet" today means the pipeline reaches
Tree IR with rc=0 and 1441 unbuilt nodes — the produced program has never been
run. The next real milestone is not a lower Placeholder count but a first
`--execute` of cpplet on cpplet, however small the input.

## Execution ladder 2026-08-25: the first --execute of cpplet on cpplet

The milestone the previous section named ("a first `--execute` of cpplet on
cpplet, however small the input") is reached. Method: for each module, a
small driver TU that calls its real public entry point on in-memory data,
run as `./cpplet --program --execute -I std -I src <probe> <module TUs…>`.
Every probe is first built and run on the host so its expected value is
established independently, and returns **42** on success per the #901
convention. Probes live in the session scratchpad (`sx-*.cpp`).

**Result: four of the seven translation phases already self-execute.**

| phase | module | verdict | blocker |
|---|---|---|---|
| 1 | SourceCharacterMapper | **42** | — |
| 2 | LineSplicer | trap | #924 |
| 3 | PreprocessingTokenLexer | trap | #924 |
| 4 | Preprocessor | **silent empty stream** | see below |
| 5 | LiteralEscapeResolver | **42** | — |
| 6 | StringLiteralConcatenator | **42** | — |
| 7 | TokenLexer | Placeholder | #925 |

Phase 1 was also re-run inside the 3-subsystem merge (same answer) and
phase 5 was re-run with the assertion strengthened from "one token came
back" to "the `\n` escape became one real newline byte" — still 42. Speed
is not the wall it was feared to be: the phase-3 probe compiles and runs
191 KB of merged source in **7 seconds**.

**The blockers are miscompiles, not unbuilt code.** The phase-3 slice's
Tree IR carries 179 Placeholders and **all 179 are inside std/** — 92
functions, every one of them an unreached template (`__heap_sift_down`,
`minmax_element`, the `std::hex`/`std::setw` manipulators, `cmp_less`).
Zero Placeholders in cpplet's own lexer code. This is the sharpest
evidence yet for the standing method note: the Placeholder count does not
measure the distance to self-interpretation.

Filed from this ladder:

* **#924** (critical) — an array element whose initializer needs a
  CONVERTING ctor is stored unconverted. `V a[2] = {1,2}` writes raw ints
  into struct slots; the trap comes later, at the first field read.
  `emit_array_assigns` reaches its ctor arms only through `InitList`
  (#597) and `CallExpr` (#705) shapes, so a bare expression falls to the
  generic `Assign` tail at lower_stmt.cpp:2633. Four sites in src/, two of
  them phases 2 and 3.
* **#925** (high, cheap) — `std/unordered_map` has no `initializer_list`
  ctor at all, while `unordered_set` and `map` both do. Blocks
  `keyword_table()`, i.e. phase 7 on every compile.
* **#926** (critical) — `p = std::string_view(...)` into a `std::variant`
  traps with `tget` self-recursing, while `variant p(sv)` works. This
  answers the STALE-RISK note standing in std/variant since #855: the
  #855 compiler fix covers the direct-construction route only. The
  discriminator is an alternative whose type is reached through an ALIAS
  — `tests/std/variant/assign_without_read.in` is this exact shape with
  `int, long` alternatives and passes 8/8. The Tree IR shows every `tget`
  instantiated twice, once per spelling, which points at the two-speller
  contract.

* **#927** (critical) — the parser folds `virtual void run(N& r) = 0;` into
  an EXPRESSION: `(N & r) = 0` is well-formed, so `virtual`/`void`/`run`
  are orphaned and no method is created. Needs all three of pure, non-const
  member, and exactly one parameter that is an identifier-spelled class by
  non-const reference or pointer; `const` on either side, a second
  parameter, a body, or an `int` parameter all parse correctly. One site,
  and it is `Phase::run(Node&)` at pipeline.h:50 — so the whole
  rule-rewriting pipeline is unreachable. `Rule::apply(Node&, size_t)
  const = 0` survives only because it is a const member.
* **#928** (critical) — phase 4's cause, and it is NOT #924. The
  `Preprocessor` constructor is never called: the IR has no `Call
  Preprocessor`, only positional field writes in declaration order, so
  `std::string("<probe>")` lands in the `int` field `cpp_standard_` and
  `src` lands in the `vector` field `all_sources_`. `run()` then reports
  `srcs=27` — the string's size read at the vector's offset. This is
  #882's positional fallback on the PAREN path, which the brace-side
  aggregate predicate does not gate. Six minimization attempts all pass,
  so the pick failure is specific to this constructor or to the merge.

**Phases 1–3 chained are byte-correct.** With #924's two array shapes
worked around in scratch copies, a verbatim replay of `push_source`'s body
returns `mapped=27 spliced=27 tokens=12`, identical to the host — and the
phase-3 probe's full token-kind histogram matches the host exactly. So
#924 is the ONLY blocker of phases 2 and 3, established by construction
rather than by hope: patch just that shape and both phases return 42.

**A method note that cost an hour.** The parser rung first came back with
`FieldAccess index out of range`, and the trap was in the **probe's own**
line — `t.payload = std::string_view(name)`, which is #926's shape — not
in any parser code. A probe is a program like any other and is subject to
every bug the subject is. Re-run with the shape avoided before believing
a module-level verdict.

## Ladder wave 1 (2026-08-25): three of the five blockers closed

First fixing pass over the ladder's own findings. All three landed with
the full gate set (unit + whole std suite + a baseline binary built from
the pre-fix sources to prove each new test actually detects its
regression).

**Lexer scoreboard now — five of the seven phases self-execute, on the
REAL sources, no scratch patches:**

| phase | module | before | after |
|---|---|---|---|
| 1 | SourceCharacterMapper | 42 | **42** |
| 2 | LineSplicer | trap | **42** |
| 3 | PreprocessingTokenLexer | trap | **42** |
| 4 | Preprocessor | silently empty | silently empty (#928) |
| 5 | LiteralEscapeResolver | 42 | **42** |
| 6 | StringLiteralConcatenator | 42 | **42** |
| 7 | TokenLexer | Placeholder | trap, further in (#929) |

Phase 3 returns the host compiler's exact token-kind histogram.

**#925 (67a59884)** — `std/unordered_map` simply had no
`initializer_list` constructor, while `unordered_set` and `map` both did;
`unordered_multimap` and `unordered_multiset` were missing one too. The
implementation is an index loop over `il.begin()`, NOT a delegation to the
`(first, last)` range ctor — that route is #827, which silently builds an
empty map, so the tidier-looking spelling would compile and make every
assert in the new test fail. Recorded at the site and in the test, because
this is exactly the kind of "simplification" a later reader would make.

**#924 (20a6544a)** — the aggregate-element conversion gap turned out to
exist in **four** copies of the same generic `Assign` tail, and a fix to
one is invisible to the other three: local array elements
(`emit_array_assigns`), class members and array-FIELD elements (both in
`emit_class_aggregate_assigns`), and namespace-scope arrays
(`lower_global_initializers`). A function-static array goes through the
LOCAL path, which is why `line_splicer.cpp`'s table was fixed by the first
change while `preprocessing_token_lexer.cpp`'s namespace-scope table
needed the fourth — the ladder caught that, the repro set did not. The fix
is `maybe_convert_arg_via_ctor`, the one-sided helper five other sites
already use; its one-sidedness is the whole safety argument.

**#927 (7e7aeae9)** — the parser blocker was not where the symptom
pointed. `func-param-rescue` exists precisely to undo the `(N & r)`
mis-fold; it simply never got its turn, because the pure-specifier gave
`binary-op` (priority 63) a second, outer expression reading `(N & r) = 0`
and it committed first. `= delete` / `= default` were never affected —
their RHS is a keyword, not an expression. Fixed as a deferral keyed on
the same shared `is_vexing_param_paren_expr` silhouette `var-decl` already
defers on (#713), so the deferral provably cannot strand tokens.

**Two new blockers surfaced behind the fixed ones**, both filed as **#929**
and both pre-existing (a pre-#924 binary answers identically):

* a namespace-scope `std::vector` is **silently** never built —
  `static std::vector<int> g = {1,2,3}; g.size()` is not 3, with no
  diagnostic and no trap; a namespace-scope `std::string` is fine;
* a function-static container whose initialization runs a CONSTRUCTOR
  traps when read through a returned `const&`, while the same static read
  inside its own function is fine. Not the `initializer_list` backing
  store — the paren-ctor form fails identically and the
  default-construct-then-`push_back` form works. Not statics in general
  either: the classic counter and `return &n` both behave.

That second one is phase 7's remaining blocker, and it is the
`keyword_table()` idiom exactly — three occurrences in
src/lexer/token_lexer.cpp.

**The parser rung moved too.** With #927 fixed it gets past
`Pipeline::run` into the prefold phase and dies in `ChildList::clear()` →
`vector<unique_ptr<Node>>::clear()` → `_reset_cell`, on
`allocator_traits<Allocator>::destroy` at std/vector:671 — one of TWELVE
`"call target unresolved"` Placeholders that instantiation carries, all of
them the same `construct`/`destroy` family. Filed as **#930**, with five
neighbour shapes ruled out by probe (a small local element type, the same
across two TUs under `--program`, placement-new plus explicit dtor, the
`std::array` fill / NSDMI / chained-assign that follow in the same
function, and a `unique_ptr<array<vector<…>>>` subscript) — so the trigger
is specific to `Node` as the pointee, not to `unique_ptr` elements
generally: `vector<unique_ptr<Phase>>` in the same program resolves fine.

That is also a **correction to today's #862 closure**, which claimed zero
remaining unresolved call sites in this family on the strength of a
322 → 325 instance count. The count was real; the conclusion drawn from it
was not, because the sweep did not cover this instantiation. #862's own
symptom stays fixed; #930 is the surviving leg.

**Method notes.** Two, both of which cost time this wave. The Tree IR
prints a function-`static` as `(Local t …)`, which reads as "statics have
automatic storage" and is not evidence of anything — the counter probe
disproves it immediately. And when a trace names a function, read the
Placeholder's `@line:col` out of the IR dump instead of guessing which
statement inside it is unbuilt: four probe rounds went into guessing
`_reset_cell`'s placement-new before the dump named its first line.

## Ladder wave 2 (2026-08-25): #930, and what it was really about

**#930 is not about `unique_ptr`, or about `Node`.** The wave-1 note
above ends by concluding "the trigger is specific to `Node` as the
pointee, not to `unique_ptr` elements generally". That was wrong, and
wrong in the expensive direction: it aimed the next session at the
parser's AST types when the actual trigger is one line of any program.

    template<class T> struct Box { T v; };
    using BI = Box<int>;
    std::vector<BI> v; v.push_back(BI{7}); v.clear();   // Placeholder

Thirteen lines, no ownership, no cpplet sources. The trigger is a
namespace-scope **alias to a class-template specialisation**, plus any
vector operation that routes through `_reset_cell` — `clear()` or
`pop_back()`. `NodePtr` in the parser is `using NodePtr =
std::unique_ptr<Node>;`; every neighbour I ruled out in wave 1 spelled
its element type OUT, which is exactly the half of the shape that
works. Five negative probes agreed with each other and all missed the
variable that mattered.

Two things about the shape are worth carrying forward.

The alias has to reach the **allocator** argument, not the element
argument. `vector<A, allocator<Written<Out>>>` is fine. `std::vector<A>`
supplies the bad spelling itself, through the default template argument
`Allocator = allocator<T>` substituted with a `T` that is still the
alias — so the failing form is the one nobody writes deliberately.

And a vector that is only pushed to and read never calls `destroy` at
all. That is why 1728 unit tests and 858 std tests never hit this: the
corpus builds containers and reads them, and comparatively rarely
clears them.

Cause and fix in the commit for #930 — `spell_tid_canonical`'s
namespace-scope alias peel had a second gate requiring the alias TARGET
to be a declarator shape, which put the two spellers back into
disagreement whenever the target was nominal. Owning scope was the whole
gate all along.

## Ladder wave 2: the phase-4 blocker was collection order, not `--program`

#928's own text blames "something specific to this constructor or to the
whole-program merge", and lists six shapes tried without reproducing.
Every one of those six was tried with the definition ABOVE `main` — the
ordering that works. The minimization was sound; the control was not.

    struct P { P(int k); int v; };
    int main() { P p(6); return p.v == 7 ? 42 : 50; }   // 50, silently
    P::P(int k) : v(k + 1) {}

Single TU. Move the definition up and the same program returns 42.
`--program` is not required — it only makes this the common case,
because "members declared in a header, defined in a .cpp that is not the
first input" is how essentially all C++ is written.

The predicate at fault — *is this Function callable at runtime* — was
spelled inline in **seven** places. An out-of-line definition satisfies
none of them until the body queue catches up: `ast_back` stays the
in-class `CtorDecl` and `body` is still null. Same shape as #924: one
question, N copies, and a fix to one invisible to the rest. This is now
the third wave in a row where the actual defect was a predicate
duplicated across files rather than a missing feature.

**Sibling found on the way (#931).** An out-of-line DESTRUCTOR body is
dropped, silently, as soon as the class declares any constructor —
because the qualifier's `P` then resolves to the ctor, the non-Type pin
is discarded, and the recovery lookup needs a `current_scope_` that is
null at namespace scope. `collect_out_of_line_constructor` fixed exactly
this for itself in #548 and its destructor sibling never got the port.
Worth stating plainly: `struct P { ~P(); };` worked and
`struct P { P(){} ~P(); };` did not, so the trigger was the class being
ORDINARY.

**Ladder position after wave 2.** Phases 1, 2, 3, 5, 6 self-execute on
the real sources. Phase 4 moves from "silently empty token stream" to
"stream non-empty, macro still not expanded exactly once" — the
constructor now runs; the residue is separate and not yet characterized.
The parser rung now calls `allocator_traits<allocator<uint8_t>>::destroy`
for real and dies further in, past `array<uint32_t,128>::fill`.

**Method note.** The probes are session-local and the negative results
are the ones worth writing down, because a negative probe is only as
good as the variable it varied. Wave 1 recorded five negatives for #930
and a conclusion drawn from them; the conclusion was the part that was
wrong. Record what a probe VARIED, not just what it showed.

## Ladder wave 2, continued: #929 was two bugs and neither was about containers

**Leg A** — `static std::vector<int> g = {1,2,3};` never built — was a
missing route, not a wrong one. The block-scope `initializer_list` path
gates on `current_fn_`, because every builder in it parks the backing
array and the IL object in the ENCLOSING FUNCTION'S locals. At
namespace scope there is none, so the whole route was unavailable and
the fall-through wrote the brace elements into the container's own
fields. The #495 `constexpr auto a = {1,2};` path had already solved
"park it as a global" for the IL object; leg A generalises that.

**Leg B** — the `keyword_table()` accessor — was not a container bug at
all, and the issue title saying otherwise cost time. `static S s(1,
E{2});` re-initialises on every call and never gets static storage;
returning `&s` then hands back a dead cell. `wrap_static_local_once`
looks for the declared object one Block level down, and an initialiser
that materialises a class temporary puts it one Block further.

The reason it presents as a container problem is worth remembering:
**`std::vector<int> v(3, 7)` materialises a temporary through its
defaulted allocator argument alone.** No user-written temporary is
involved. A scalar or by-value argument does not, which is why
`static S s(3)` was always fine and every container spelling was not.

And one earlier negative on that issue was true but uninformative:
"not statics in general, the classic `static int n = 0; ++n;` counter
behaves". A scalar static lowers to a single `VarDecl` and is gated by
the interpreter's own first-reach check — it never reaches the guard
path the bug was in. The probe and the bug were on different code
paths, which is the same failure as wave 1's five negatives for #930.

**Third bug on the same road (#933), and it was in the parser.**
`static std::vector<int> g(3, 7);` — the PAREN spelling — never folded
into a declaration at all. CB-178's `is_pack` marker tells `arg-list`
to stand down when a ParenGroup's left context looks like a function
declarator, which at namespace scope it always does; `param-list` then
could not fire either, because `3` is not a parameter. The declaration
fell between two rules and was left as loose tokens under Root.

So a container global had TWO independent failure modes — the brace
spelling in the IR and the paren spelling in the parser — and finding
one said nothing about the other.

**Ladder position after this wave.** Phases 1, 2, 3, 5, 6 self-execute.
Phase 4 got its constructor back (#928) and now returns a non-empty
token stream whose macro is still not expanded exactly once. Phase 7's
`keyword_table()` idiom works end to end, including
`unordered_map<string_view, Enum>`, and the rung dies further in. The
parser rung calls `allocator_traits<allocator<uint8_t>>::destroy` for
real and dies past `array<uint32_t,128>::fill`. Every rung moved; none
of them finished.

**Residue filed, not fixed:** #932 (a nested brace element against a
class element type — global `vector<vector<int>>` / `map`, and the
local `vector<vector<int>>` inner element). Both confirmed pre-existing
against a pre-fix binary, so they are findings rather than regressions.

**Method note for the next wave.** Every one of the six fixes this
session was found by asking "what did the previous session's negative
probe actually vary?" — not by re-reading the code it pointed at. Three
of the six issue reports named the wrong subsystem in their title, and
in each case the title came from where the SYMPTOM surfaced. Read the
repro, not the title.

## Ladder wave 3 (2026-08-25): #932, #934, #935 — and phase 7's real blocker

Three fixes, each gated (harness self-test, unit, std) and each new test
verified to FAIL on a binary built from the pre-fix sources.

**#932 — a brace list initialising a class-typed SLOT was not
list-initialised.** [over.match.list]/1 has two phases: an
`initializer_list` constructor is considered FIRST, and only if none is
viable does the rest of the overload set come into play.
`select_il_ctor` is the predicate that answers phase 1, and its own doc
block says every spelling of list-initialisation must route through it.
Two spellings did not.

The SLOT sites — an aggregate's class member, an array element, an
element of an `initializer_list`'s backing array — gated on
`class_needs_ctor_call(cls, n_elements)` alone, which is phase 2 asked
without phase 1. So `std::vector<std::vector<int>> g = {{1,2},{3}}`
matched each inner list by ARITY: `{1,2}` reached `vector(size_type,
const T&)` and became a ONE-element vector holding 2, silently, with the
outer `size()` right. At an element count no ctor accepts (`{1,2,3}`) the
same question answered false and the list was decomposed POSITIONALLY
into vector's private pointers, which traps. The three gates now ask one
predicate, `list_init_needs_call`.

The namespace-scope route declined a nested brace element outright, on a
premise that turned out to be wrong: #929 recorded that "a ctor CALL
needs a statement context this route does not have". It does not — the
`Construct` node the interpreter runs carries its own
`class_ref`/`callee`/`var_ref` receiver, so a nested element is just
another `Construct` one level down. Two shapes the issue listed that I
had not measured were also broken and are also fixed: `vector<P>` for a
plain aggregate `P` (the decline keyed on "class E", not on "E needs a
ctor"), and `vector<vector<vector<int>>>`.

**#934 — the arrow chain looked an instance up three ways short.**
`infer_type`'s #731 arrow-chain re-anchor resolves the pointee class
from a user `operator->`'s return type. For a `TemplateId` it spelled
ONE key (leaf-only ARG paths) and did ONE lookup (unqualified, from the
CALL SITE's scope). The sibling class-instance sites ~350 lines above
already carry all three of the retries that shape needs, with the rule
spelled out in a comment — *"the instance class is parked in its primary
template's owning namespace scope, not at the current call site's
scope"*. This arm had none of them.

**#935 — a member's return-type alias chain was chased one hop.** The
#517/#731 splice does one hop, and its rule deliberately leaves a BARE
NameRef target alone so `using value_type = T;` keeps a stable spelling.
Together those two mean a chain whose FIRST hop lands on another alias
stops dead. That is every CONST container iterator: `find(Key) const`
returns `const_iterator`, which is `using const_iterator = iterator;`
layered on `using iterator = __umap_iterator<Key, T>;`.

### What this wave cost in wrong turns, and what that teaches

**A minimization can drift off the bug it started from.** #934's issue
opened by claiming it was what phase 7 dies on. It is not. The phase-7
trace ends in `__umap_iterator::operator->` followed by
`variant::operator=`; when I minimized that I replaced the real iterator
with a hand-written wrapper around `std::pair`, which introduced a
namespaced-template condition the original never had. The result was a
real bug with a real test — and phase 7 unchanged afterwards. Correction
posted on the issue. The check that would have caught it earlier is
cheap: after minimizing, re-run the ORIGINAL and confirm the fix moves
it.

**A regression test can silence itself by exercising the working
sibling of the broken path.** #935's first test checked the two-hop case
AND a one-hop "must keep working" case in one file. It passed on a
pre-fix binary: resolving the one-hop `iterator` overload anywhere in the
same TU makes the const case resolve too. The test now carries a comment
saying not to add that check back.

**The same rule missing from one of N copies, three waves running.**
#928 was a predicate hand-written in seven places with the hole in all
seven; #932 was three gates asking phase 2 without phase 1; #934 was one
arm missing all three retries its siblings carry. In each case the
correct rule was already written down elsewhere in the same file.

**Ladder position after this wave.** Phases 1, 2, 3, 5, 6 self-execute.
Phase 4 is unchanged at rc=52 — a non-empty stream whose macro is not
expanded exactly once; the verbose probe says the whole stream is ONE
token, and printing a `std::string` through `operator<<` separately hits
`unsupported pointer binary op`, so the probe cannot yet show what that
token is.

Phase 7 MOVED, and its remaining blocker is now named. It gets past the
keyword lookup and into `variant::operator=`, where the trace shows
`tget<...>::at` recursing on the SAME instance six frames running —
`tget<basic_string_view<char, char_traits<char>>, PunctuatorId,
std::string_view, …>` peeling nothing — until `FieldAccess` runs off the
end. The alternative list spells `std::string_view` while the sought
type is spelled `basic_string_view<char, char_traits<char>>`, so the
peel never matches. That is **#926**, already filed, and it is now the
one thing standing between the ladder and a self-executing phase 7.

**Also found, not filed:** `std::map`'s iterator alias chain is a
separate defect from #935 — `iterator` is `pointer` is `typename
allocator_traits<A>::pointer`, bottoming out in a member-type PATH
rather than a class, which the splice rule declines by design. It fails
identically on a NON-const map, so it is not the const-iterator shape at
all.

## Ladder wave 4 (2026-08-25): phase 7 self-executes

Three fixes — #752, #926, #936 — and the phase-7 rung goes from a trap
to **42**. `TokenLexer::run` on real input now executes end to end under
cpplet's own interpreter. Six of the seven translation phases
self-execute: 1, 2, 3, 5, 6, 7.

**#752 — `cout << std::string` had no overload.** Two overloads on
`__ostream` next to the `const char*` one; `<iostream>` can name
`basic_string` because `<ios>` already includes `<string>`, so this adds
no dependency. Filed as a std gap, and it was — but its real cost was
diagnostic. The verbose phase-4 probe could report a token COUNT and
nothing else, which is why phase 4 sat for two waves behind the vague
note "a non-empty stream whose macro is not expanded exactly once".
With printing working, one run replaced that guess with a fact — see
below.

**#926 — a callee qualified by a class-template specialization fell
back to unqualified lookup.** The std/variant header's account of the
mechanism was right and had been right since #855: the converting-ctor
instance is created at LOWERING time, so nothing has pinned the call
sites in its body. What #855's drain/resolve fixpoint does not cover is
the SHAPE of this call. `tget<U, Tail...>::at(s.tail_)` is qualified by
a specialization, and `resolve_call_target_free` had no route for one —
a `TemplateId` qualifier carries no `text` for the #639 base walk, and a
`resolved_decl` pinned on it names the PRIMARY template, which never
gets an ir::Function. So it reached the bare-name fallback, which looks
the leaf up from `current_scope_` — the enclosing class's own scope —
and bound the call to ITSELF.

`class_for_qualifier`'s #581 branch already chases a TemplateId
qualifier through the registry. The #639 note that it is "not usable
here" turned out to be about a BARE NameRef qualifier specifically, so
it did not apply.

**#936 — an lvalue REFERENCE source skipped the converting ctor.** The
CB-183.d gate read the RHS class off `rhs_ir->type` without peeling a
Reference, so `IV& r = v; p = r;` bound the raw referent as the
`const variant&` argument while `p = v;` ran the ctor. Found directly
behind #926: with the walker fixed, phase 7 got through the keyword path
and died on `token.payload = *integer` — a dereferenced `optional`, which
is an lvalue reference too.

### The alternative-type table in #926 was a red herring

The issue recorded that `string_view` and `string` fail while `pair`,
a user `Box<int>`, a plain struct and `double` pass, and concluded the
failing two were "the alternatives whose own type is reached through an
alias". That reading survived because every row was measured and none
was varied further. It is wrong: the whole table passes now, and nothing
about the fix touches alias spelling. The double-keyed `tget` instances
the issue nominated as the suspect are real and still there — both
bodies are correct; the call BINDING was the defect.

### Phase 4, finally characterised

The first thing #752 bought:

| | `n` | stream |
|---|---|---|
| host | 6 | `int` `x` `=` `2` `;` EOF |
| cpplet | **1** | EOF |

`Preprocessor::run()` returns **only the EndOfFile token**, with
`has_errors()` false. Not a macro-expansion defect — every real token is
dropped, silently. Filed as #937. Two waves of "the macro is not
expanded exactly once" were an artefact of a probe that could count but
not print.

**Method note.** Two of this wave's three fixes were found by following
the ladder one step at a time rather than by reading the issue that
named the phase: #936 did not exist as an issue until phase 7 walked
into it, and #937's real shape only appeared once the tooling gap
(#752) was closed. The cheapest thing in this wave was fixing the
instrument.

## Ladder wave 5 (2026-08-25): phase 4 executes

Nine fixes — #938, #939, #940, #941, #942, #943, #944, #945 — and the
phase-4 rung goes from **one EndOfFile token** to the host build's
answer, at the host's offsets. `Preprocessor::run()` on real input
now executes end to end under cpplet's own interpreter. One
difference remains, isolated and filed: a `#define`d macro is
registered but not expanded (#946).

The wave started from #937, whose *cause* turned out to be one
line away from #932's neighbourhood and nothing like its symptom.

### #937 was never a preprocessor bug

`Preprocessor pp(fs, diags, path, src)` passes a derived filesystem
to a `VirtualFileSystem&` parameter. `ctor_param_score` rejected
every "both Struct, DIFFERENT classes" pair (the CB-49 rule that
protects the template-ctor fallback), and a derived-to-base
REFERENCE bind — [dcl.init.ref]/5, a *direct* binding — is such a
pair. So `pick_constructor` found nothing and `lower_var_decl` fell
through to its **P0960 paren-AGGREGATE fallback**, which assigns the
arguments to the first N members POSITIONALLY:

```
(VarDecl p)
(Assign (FieldAccess P.fs_ (VarRef p)) (AddrOf (VarRef fs)))
(Assign (FieldAccess P.n_  (VarRef p)) (IntConst 11))
```

No diagnostic, no trap, constructor body never runs. `active_stack_`
stayed empty, so `run()` returned its defensive fallback EOF with
`has_errors()` false — the entire observable behaviour of #937. It
also retro-explains #928's symptom (`std::string("<probe>")` landing
in the `int` field `cpp_standard_`): the same positional misinit, one
member offset over. Filed and fixed as #940.

The class has a user-provided constructor and private members, so it
is not an aggregate and that route should never have been reachable
for it at all. Making the fallback decline for a non-aggregate is
still open — it would turn a future miss of this kind from a silent
wrong answer into a visible `Placeholder`.

### The rest of the ladder, one step at a time

Each of the next five existed only because the step before it was
fixed; none was findable from the issue that named the phase.

* **#941** — a PLAIN capture of an `auto`-declared variable. `bind_capture_types` runs ~140 passes before `resolve_auto_types#1`, so what it splices into the closure field is the `auto` ANCHOR, and nothing revisits a field that has no initializer. `auto inner = …; auto outer = [&]{ inner(…); };` has no other spelling to fall back on.
* **#943** — a lambda in a member function naming a NESTED TYPE of its class. Statics and enumerators were already qualified on the way out of the hoisted closure (#857); a member type is object-free for the same reason and had never been added.
* **#944** — an out-of-line const/non-const member PAIR bound to NEITHER declaration, because the binder compared parameter types only and both halves declare identical (empty) parameter lists. Half of the fix was in the parser: `func_decl.cpp` skipped the `&`/`&&` ref-qualifier without recording it, so a declaration was indistinguishable from an unqualified one. `Preprocessor::top()` is exactly this pair.
* **#942 / #945** — two spelling gaps in `infer_type`'s MemberAccess branch, landed together because the first alone breaks `std::chrono`. A QUALIFIED receiver type (`ns::N d; d.field`) was rejected outright; and a method's return type written PARTLY qualified inside its own namespace (`chrono::year` under `std::chrono`) was handed to the caller unspellable.
* **#938 / #939** — found first, on the way in. `p->m()` inferred nothing when `operator->`'s pointee was an alias; and a ternary's condition was never contextually converted to bool, so every `p ? a : b` on a class took the ELSE arm.

### What the failures had in common

Seven of the nine produce **no diagnostic and no trap at the point of
the mistake**. The wrong ternary arm is a good value; an
aggregate-initialised object is a well-formed object; a raw struct
comparison is a good `bool`. What surfaces later is a `Placeholder`,
a trap in unrelated code, or nothing at all.

The single most productive instrument was the one that makes an
untyped operand LOUD: `std::cout << x`. When the AST-level type of
`x` is unknown, overload resolution finds no `operator<<` and the
expression lowers to a builtin shift over `cout`, which traps as
"unsupported pointer binary op". Three of this wave's bugs (#938,
#942, #945) were found by that trap and by nothing else — each had
been silently producing untyped locals for as long as it existed.

### Phase 4's residual

```
host:    int  x  =  2    ;  EOF
cpplet:  int  x  =  TWO  ;  EOF
```

`macros_.find(name) == macros_.end()` is always true inside
`expand_at_to_pp`, while `macros_.count(name)` is 1 at the same
point. Reduced to 18 lines with no compiler sources: a member
`unordered_map` whose VALUE type is a nested class of the same class
compares its iterators with a BUILTIN `Ne` instead of the free
`operator!=`, because the member's declared type spells the argument
bare (`Def`) while the instantiator registered it qualified
(`Host::Def`). Filed as #946 — and deliberately not fixed in this
wave: it sits on the canonical-name landmine, where a fix in one
speller has to be shown not to move the other.

### Method note

The probe is a program like any other. Two of this wave's dead ends
were the probe's own defects — a `std::string_view` used without
including `<string_view>` (cpplet's `<string>` only forward-declares
`basic_string_view`, libc++'s does not), and a trace line that
printed a `string_view` out of an unordered_map iterator, which trips
#946's own shape. Both looked exactly like compiler bugs until the
probe was read as carefully as the compiler.

## Ladder wave 6 (2026-08-25): phase 4 matches the host byte for byte

Three fixes — #909, #946, #947 — and the phase-4 rung's last difference
is gone. `Preprocessor::run()` under cpplet's own interpreter now
produces output **byte-identical** to the host build's on all four probe
inputs, macro expansion included:

```
define n=6
  0 kind=0 lex=[int] off=14 line=2 col=1
  1 kind=0 lex=[x]   off=18 line=2 col=5
  2 kind=4 lex=[=]   off=20 line=2 col=7
  3 kind=1 lex=[2]   off=12 line=1 col=13     <- the macro's replacement
  4 kind=4 lex=[;]   off=25 line=2 col=12
  5 kind=5 lex=[]    off=27 line=3 col=1
```

All seven translation phases self-execute.

### #946 — the THIRD speller

The issue's own warning was that this sits on the canonical-name
landmine and that a fix in one speller must be shown not to move the
other. It turned out to be neither speller: there is a **third** one.

`deduce.cpp`'s `spell_instance_key` (#405) reconstructs the key shapes a
class-template instance may be registered under, for `infer_type`'s
MemberAccess receiver lookup. Its NameRef leg was two lines — append the
text — with no #657 enclosing-class qualification, which BOTH other
spellers have. So a nested class named BARE from inside its own
enclosing class (`unordered_map<K, Def>` written in `Host`'s body)
spelled `Def`, while the instantiator had filed the instance under
`unordered_map<K, Host::Def, hash<K>, equal_to<K>>`. The receiver was
never found, `m_.find(k)`'s iterator type came back unknown, and
`find(k) != end()` fell through to a BUILTIN struct compare.

The fix applies the same prefix under a strictly NARROWER gate than the
other two use: only for a declaration whose `ast_node` is a real
`ClassDecl` / `EnumDecl`. The #405 landmine on this function is that its
keys match the as-registered spelling *verbatim, alias names included* —
so every alias keeps its bare spelling, which is the cb105 contract.

The discriminator that found it was not the map's storage at all. The
issue's table read "member of Host, compared in a member function" as
the trigger; varying one more axis showed it is purely the SPELLING:

| in the same member function | |
|---|---|
| `const unordered_map<string_view, Def>& r = m_;` | **fails** |
| `const unordered_map<string_view, Host::Def>& r = m_;` | passes |

Two lines apart, same object, same scope. Everything else in the
original table was a coincidence of how the type happened to be written.

### #909 / #947 — a pair that had to be fixed in that order

#909: two out-of-line member definitions overloaded on parameter TYPE
bound to NEITHER declaration. `same_type_shape` compares a parameter
type's source spelling — kind, text, punctuator, keyword, children — and
`long int` differs from `int` in none of them: `TypeKeywordRule` folds a
whole keyword run into ONE `BuiltinType` whose primary keyword is `Int`
for both, with the rest in the `type_modifiers` bitmask nothing read.
Every candidate matched every definition, the "more than one" guard
blanked the pick, and the silent fall-through left both bodies
unattached. Sibling of #944, which was the same binder failing on a
const/ref-qualified pair.

The array-extent leg of its regression test could not be written,
because `int f(int (&a)[3]);` — a declaration with no body — froze into
a `VarDecl`. That is #947, and inside a class body it is not cosmetic:
the member function became a DATA MEMBER and the out-of-line definition
bound to nothing. The deferral mechanism already existed (#713's
`is_vexing_param_paren_expr`, which lets `var-decl` decline at
declaration scope so `func-param-rescue` can rebuild the ParamList); it
just named one silhouette, and the array declarator collapses into a
second one that the rescue's own CB-56 branch already knew how to
decode. Trigger: exactly one parameter, and NAMED.

### Closed without a new fix

* **#912** — a duplicate of #940, filed independently from the same
  ladder. Its own repro returns 42 since b827a1e6.
* **#875** — a class-scope alias invisible inside a lambda. Fixed by
  #943: `DeclKind::Type` covers a `using` alias as well as a nested
  class, so the alias came along with the nested type. The issue's note
  that "#861's fix deliberately does not transfer" pointed at the wrong
  mechanism — the fix is in the qualification pass that runs when the
  closure leaves the class, not in lookup.

Three of the six issues touched this wave were already-fixed or
mis-attributed. Re-running an open issue's own repro before reading any
code cost seconds and closed two of them.

## Ladder wave 7 (2026-08-25): the parser rung's blocker, and six neighbours

Seven fixes — #902, #909, #921, #946, #947, #948, #949 — plus two issues
closed without new code. Phase 4's last difference from the host is gone
(wave 6); this wave went after the rung above it.

### None of the seven was architectural

That is the wave's most useful observation, and it holds for every one
of them. Each was a **missing leg in a mechanism that already worked**:

* `same_type_shape` compared four identity fields out of five, so
  `long int` and `int` were the same parameter type (#909).
* `is_vexing_param_paren_expr` named one of the two silhouettes a
  single-parameter declarator collapses into — and `func-param-rescue`
  already knew how to decode the second (#947).
* Of the three canonical spellers, two apply #657's enclosing-class
  qualification to a nested type and the third did not (#946).
* `infer_type`'s BinaryOp ladder runs `peel_arith_operand_type` on both
  operands; the UnaryOp arm one line above it ran nothing (#902).
* The #729 alias chase peels everything but replaces the base only when
  it lands on a `TemplateId` (#948).
* `[temp.deduct.call]/2` was applied by testing for a `ReferenceType`
  NODE, so a reference spelled through an alias was invisible (#949).
* The array branch of `KSubBase` bounds-checked the index; its own
  pointer-branch neighbour has always accepted one-past-the-end (#921).

Nothing needed redesign. That is not a guarantee about the rungs above,
but it is the best available signal that the machinery is in place and
the holes are at its edges.

### #948 — the parser rung's blocker

The trace named it precisely. `CPPLET_TRACE_CALLS=1` on the rung ended
with `ChildList::clear()`'s own last statement
(`kind_present_[0] = kind_present_[1] = 0`), so the Placeholder was the
NEXT line — parser.cpp:772:

```cpp
root.children.clear();
root.children = std::move(stack.front().children);
```

`vector::front()` returns `reference`, i.e. `using reference =
value_type&;` (std/vector:26). Reduced to four lines with no `std/`:

```cpp
struct Frame { int n = 5; };
struct Holder { using reference = Frame&; Frame f; reference get() { return f; } };
template <class U> U id(U x) { return x; }
int main() { Holder h; h.f.n = 7; return id(h.get().n) == 7 ? 42 : 50; }
```

`using iterator = __wrap_iter<T>;` always worked because its target IS
a TemplateId; `stack[0].children` works because the subscript path does
not go through that branch. Fixed as a RETRY rather than a replacement,
so `base` still spells the key every attempt below it needs and cb105's
contract (instance member keys use the ALIAS name) is untouched.

### Two issues closed by re-running their own repro

* **#912** — a duplicate of #940, filed independently from the same
  ladder; its repro has returned 42 since b827a1e6.
* **#875** — fixed by #943, because `DeclKind::Type` covers a class-scope
  `using` alias as well as a nested class. The issue's note that
  "#861's fix deliberately does not transfer" pointed at the wrong
  mechanism: the fix is in the qualification pass that runs when the
  closure leaves the class, not in lookup.

Two of the six issues touched this wave needed no code. Re-running an
open issue's repro before reading anything cost seconds.

### Method note: an A/B by file swap can silently measure nothing

`cp baseline.cpp src/x.cpp && make` is the cheap alternative to a
worktree baseline, and it is unreliable. `cp` stamps the current time,
and when the object file was written in the SAME second make prints
"Nothing to be done" and the OLD binary gets measured as the new one.
This wave it reported a FIXED binary still failing; `touch` on the
swapped file turned the same run into a pass. Always `touch` before
`make`, and check the direction — the pre-fix run MUST fail — before
believing either number.

### #949 was found by writing #948's test, not by testing #948

The regression test for #948 asserted `by_value(h.get())` — deducing
from the WHOLE aliased reference rather than from a member of it. It
failed, and A/B against a pre-#948 binary showed it failing there too:
a separate and older defect. `adjust_arg_for_param` applied
[temp.deduct.call]/2 by looking for a `ReferenceType` node, so `U`
deduced as `Frame&` and a by-value parameter silently became a
reference aliasing the caller's object. It was loud only because the
P2748 validator then rejected `return x;` in the instantiated body — a
correct complaint about an incorrectly deduced instance.

### The instrument, fixed one wave too late

The rung's blocker was located the expensive way: run (~15 min) →
`expression kind not yet supported: Placeholder` → **re-run** under
`CPPLET_TRACE_CALLS=1` (~15 min) → read the last function entered →
guess which statement after the last traced call is the one. That is
how #948 was found: the trace ended inside `ChildList::clear()`, so the
Placeholder had to be the next line.

The message was throwing away what the node already knew.
`IrNodePayload` carries `placeholder_reason` — stamped by the lowerer
for exactly this purpose, and printed by `--dump-tree-ir` — and
`start_loc`; the three "kind not yet supported" traps printed neither,
and `loc_suffix(const IrNode&)` had been sitting in the same file since
#645. Fixed as #950:

```
cpplet: cps-interp: expression kind not yet supported:
    Placeholder "call target unresolved" (at 259:13)
```

Six goldens moved, all of them tests that assert a trap deliberately;
each new golden points at the exact line its test is about, which makes
them stricter assertions than before.

It paid for itself on the next run. With #948 in, the parser rung
reaches `ChildList::operator=` — which before never dispatched at all —
and dies at std/vector:259, inside the ITERATOR-PAIR `assign`. That
names the defect without a second run: `kinds_.assign(data_.size(),
0xFF)` on a `vector<uint8_t>` picks the constrained template that
`requires (!is_integral_v<InputIt>)` exists to exclude. Filed as #952.

Wave 4's method note said the cheapest thing in that wave was fixing
the instrument (#752). This wave repeated the lesson by ignoring it
first.

`@line:col` still does not name a FILE — `SourceLocation` restarts per
included file and `IrNodePayload` has no `tu_index`, though the AST's
`NodePayload` has carried one since #798. Filed as #951.

### Ladder position after this wave

Phases 1–7 self-execute; phase 4 is byte-identical to the host build.
The parser rung moved from "the assignment never dispatched" to "the
assignment dispatches and the wrong `assign` overload is picked" — one
named defect further in, with the blocker filed rather than guessed.

## Ladder wave 8 (2026-08-25): three rungs in one session, and the instrument fixed twice

Five fixes landed, each one the blocker the previous one exposed. The
parser rung moved four times in a single session, which is the first
time that has happened.

| # | what | rung stopped at |
|---|---|---|
| #952 | `infer_type` had no case for `sizeof` | std/vector:259 — the wrong `assign` overload |
| #956 | an `extern` declaration plus its definition registered TWO Declarations | skeleton.cpp:319 — `skel::g_matches = 0;` |
| #957 | every runtime trap threw a bare message | skeleton.cpp:122 — `r.replacement` |
| #958 | `return {x};` / `return {};` collapsed instead of building the aggregate | still skeleton.cpp:122 — the other half |
| #959 | the expression builder could not run a member's constructor | skeleton.cpp:114 — the SECOND `try_apply_at`, still open |

### #952 — neither filed hypothesis was right

The issue offered two mechanisms: the constraint is not evaluated, or
it is evaluated and something re-picks the template afterwards.
`CPPLET_DBG_PICK=1` on the repro emitted **no trace lines at all**, so
`repick_method_by_score` never ran — mechanism 2 was out in one
command. And the constraint *was* evaluated. It simply evaluated to the
wrong answer.

The root cause was one level below both: `infer_type`'s switch had no
case for `sizeof`. [expr.sizeof]/1,6 types every `sizeof` expression as
`std::size_t`; cpplet answered NULL, and the null propagated three
ways, each hiding the next.

1. `f(sizeof(int))` could not deduce and lowered to `Placeholder "call
   target unresolved"`.
2. `<cstddef>` spells `using size_t = decltype(sizeof(0));`. The
   intrinsics' decltype fold asks `infer_type` for the operand's type,
   so that alias never folded, the traits got a bare `DecltypeExpr`
   where they wanted a `BuiltinType`, and `is_integral_v<std::size_t>`
   was a silent **false**.
3. That wrong `false` made `requires (!is_integral_v<InputIt>)`
   **true** for an integral `InputIt`. The constraint was doing exactly
   its job, on exactly the wrong input.

**Why the corpus never caught it:** `assign(3, 0xFF)` always worked.
`3` is an `int`; only a `size_t`-typed count — one that came from a
`sizeof`-rooted alias — reaches the broken path. Every entry in the
issue's scale table follows from that one line.

### #956 — six lines, and the shape `extern` exists for

```cpp
namespace ns { extern unsigned long g; }
namespace ns { unsigned long g = 0; }
int main() { ns::g = 7; return ns::g == 7 ? 42 : 50; }
```

`register_var_decl` made a second `Declaration` for the second
spelling, so every reference found two candidates. Reads and writes,
qualified and unqualified, either declaration order, the global
namespace — six shapes, all failing, all returning 42 in clang. Drop
the `extern` line and it passes.

The unqualified path's message was the honest one: it said
**"ambiguous or unresolved name"**, and lookup really was finding two
candidates and refusing to choose. The qualified path reached the same
two through a different door and called it "unresolved".

The fix is the merge the out-of-line static-member path at the top of
the *same function* already performs — find the existing Declaration,
re-point its `ast_node` — one declaration shape over.

This is `extern`'s entire reason to exist, and cpplet's own `src/` uses
it: skeleton.cpp includes skeleton_internal.h (`extern std::size_t
g_matches;`) and defines the three counters at the top of the same
file. Every reference in that TU was a Placeholder.

### The instrument, fixed twice — and the lesson finally taken

Wave 7's method note ended: *"Wave 4's method note said the cheapest
thing in that wave was fixing the instrument. This wave repeated the
lesson by ignoring it first."*

This wave did not. When #956 moved the rung and the next message came
back as

```
cpplet: cps-interp: FieldAccess parent is not a struct value
```

— no file, no line, nothing — the response was to stop and count:
`grep -c 'boom('` said **51**, `grep -c 'boom(.*loc_suffix'` said
**0**. #950 had fixed exactly three sites, all of them the "the lowerer
gave up" kind; the other 51, the "the program did something the machine
can't do" kind, were untouched. `enter_field_slot` has the `IrNode` in
its own parameter list and was not using it.

Fixed as #957, with a deliberate two-tier wording:

* `(at L:C)` — a site holding its own `IrNode` appends `loc_suffix(n)`.
  Exact.
* `(near L:C)` — the trampoline parks each node it steps on in a
  file-local cursor, which `boom` reads. For a trap raised inside a
  continuation's helper that is the node which *scheduled* it, not
  necessarily the one that failed.

The difference is visible to whoever reads the trap, so the weaker
claim cannot be mistaken for the stronger one.

Nine goldens gained the suffix and nothing else. Every coordinate was
checked against its own source line before blessing; all nine land on
the trapping line, and `constant_eval_throw_is_diagnosed` now names
line 10 (the `*p` inside `deref`) alongside the static_assert at line
11 — strictly more than it said before.

It paid for itself on the very next run, again:

```
cpplet: cps-interp: FieldAccess parent is not a struct value (at 122:10)
```

skeleton.cpp:122:10 is `r.replacement`, where `r = rule.apply(parent,
i)`. Located by reading one message instead of by a second 15-minute
traced run.

The virtual call turned out to be a red herring — four synthetic
repros of "virtual returning a move-only struct by value through a
`const Rule&`" all passed. What actually breaks is `TypeKeywordRule::
apply`'s last line, `return {end - i, std::move(rep)};`: a **braced
initialiser in a return statement** that leaves a move-only member for
value-initialisation. Five lines reproduce it:

```cpp
struct Res { unsigned long consumed = 0; std::unique_ptr<Node> p; };
static Res apply(int i) { return {(unsigned long)i}; }
```

The same initialiser bound to a LOCAL works; a named local plus
`return r;` works; leaving a COPYABLE member unfilled works. Filed as
#958.

The traced run was still worth it, but not for the location — for the
last forty entries, which are a complete `~Node` destruction cascade
ending immediately before the trap. The replacement Node the rule just
built is being destroyed before the caller reads it, which is the bug
regardless of what the FieldAccess then reports.

### What the three fixes had in common

The same thing wave 7 found, a third time: **none was architectural.**

* #952 — a switch covering 22 expression kinds and not the three
  `sizeof` ones, while four other layers in the codebase already
  answered `unsigned long` for that exact shape.
* #956 — a merge that the same function performs correctly one
  declaration shape higher up.
* #957 — a location the node was carrying and the message dropped.

### Neighbours filed rather than folded in

Four, all found while narrowing something else:

* **#953** — `sizeof...(pack)` folds to an `int` literal, not
  `size_t`. Found by writing #952's test, not by testing #952 (the
  same way #949 was found in wave 7).
* **#954** — a class-TEMPLATE member alias to `size_t` still reaches
  the traits unfolded, so `is_integral_v<vector<T>::size_type>` is
  false. #952 fixed the `infer_type` half; this is the other half.
* **#955** — an inline `decltype(...)` in a template-argument position
  does not lower at all, while the same `decltype` behind an alias is
  fine.
* **#957** itself started as a neighbour of #956 and was promoted
  because it was the instrument.

### The rung moved twice more: #958 and #959

`skeleton.cpp:122:10` is `r.replacement`, where `r = rule.apply(parent,
i)` — so the first guess was "a virtual call returning a move-only
struct by value". Four synthetic repros of exactly that all passed.
The virtual was a red herring.

What breaks is `TypeKeywordRule::apply`'s last line, `return {end - i,
std::move(rep)};` — and it split into two defects that looked like one
because they trapped with the same message.

**#958 — the arity gate.** `lower_return` routed a braced return
through `lower_class_construct` only when the list had TWO OR MORE
elements. One or zero fell through to the generic `lower_expr`, which
collapses `{i}` to `i` and `{}` to nothing, so the function RETURNED AN
INT where its caller expected a struct:

```
(Function apply
  (Returns (Struct Res))
  (Body (Block (Return (Convert (LValueToRValue (VarRef i)))))))
```

`return A{i};` (type named) and `return {i, j};` (two elements) both
worked, which is what kept it out of the corpus. The arity was never
the discriminator — `lower_class_construct` is the builder `T t{…}`
uses, and its own comment lists "a `return {…}`" among the six call
sites it was written for. Three golden lines moved, all in
`coroutine_template_promise`, and all three were the bug being
un-pinned: `(Return (null))` -> `(Return (Construct …))`.

**#959 — the expression builder is weaker than the statement one.**
Twice over, symmetrically:

* an UNFILLED member needing a default-ctor call — `Construct` carries
  one value per field and cannot say "run this member's ctor", so the
  builder declined. Correctly: the backend would have zero-filled the
  slot and skipped a user ctor body. But it declined by producing
  NOTHING, and the null trapped exactly like #958.
* a FILLED element needing a CONVERTING ctor — `nullptr` into a
  `unique_ptr<T>` slot. The block path runs
  `maybe_convert_arg_via_ctor` before its `Assign`;
  `lower_aggregate_element` ended with a bare `to_rvalue(lower_expr())`
  and did not.

Both fixed by making the two spellings agree. The first reuses
`emit_class_aggregate_assigns` — it takes an arbitrary base lvalue, so
a return materialises a temporary and runs the same field-by-field
sequence the LOCAL spelling has always run. No backend change.

### Measuring an advance instead of assuming one

After #958/#959 the rung stopped at skeleton.cpp:**114**, an EARLIER
line of the SAME function than the 122 it stopped at before. Read
naively that looks like a regression.

It is not, and the trace says so without any interpretation. Counting
`try_apply_at` entries against the previous run's saved log:

| | before | after |
|---|---|---|
| `try_apply_at` entries | 1 | **2** |
| trace lines | 4365 | 4578 |

The first rule now fires and commits; the second call fails on its
first field read. Line 114 is earlier in the function and later in the
run. Keeping the old trace file made this a one-command check instead
of an argument — worth doing on every rung run.

The new blocker is #960: after `commit_rule_result` installs a
replacement, the next iteration's `c->kind` reports "FieldAccess index
out of range" — the value has FEWER fields than `Node` has, which is
neither null nor non-struct (both distinct messages since #957). The
obvious synthetic sequence does not reproduce it, so something about
`ChildList`'s tombstones or `refresh_kind` is load-bearing. Filed with
the caveat that #958/#959 landed immediately before, so whether the
trap is newly CAUSED or merely newly REACHABLE is unverified.

### Ladder position after this wave

Phases 1–7 self-execute; phase 4 is byte-identical to the host build.
The parser rung is now inside `skel::try_apply_at` on its SECOND
call, on #960 — past the container-assignment blocker (#952), past the
extern-variable blocker (#956), past the braced-return pair (#958,
#959), and stopped on a real runtime trap rather than on a
Placeholder. One rule of cpplet's own parser now fires and commits
under cpplet's own interpreter. That category change matters: a Placeholder means the
lowerer gave up, a trap means the program is RUNNING and doing
something the machine rejects.

`@line:col` still does not name a FILE (#951), so the site above was
attributed by scanning line 122 of every candidate TU for a member
access at column 10.

## Measurement 2026-08-26 (5c401f0b, after the 27-commit bug run)

The day's run (28 issues, none ladder-selected) was re-measured on the
same two instruments, with the prior logs kept for the diff:

| instrument | 6d65bb9c / 960 log | 5c401f0b |
|---|---|---|
| parser rung (`sx-parse2.cpp` + parser TUs, traced) | trap at skeleton.cpp:114:34, `try_apply_at` ×2, 4578 trace lines | **same trap, same line**, `try_apply_at` ×2, 5149 lines |
| whole-program `--dump-tree-ir`, 191 TUs | rc=0, 1387 Placeholders, stderr empty | **rc=1 after 137 s, no IR** — 13× `undeclared identifier 'levels'` |

Both verdicts were then attributed rather than assumed:

* The rung's extra 571 trace lines are #755 alone (`push_back` now
  routes through `allocator_traits::construct`; 111 constructs replace
  110 `operator=`/`reset` pairs). No rung movement — expected, since
  nothing in the run targeted it.
* The ladder's rc=1 is the **corpus confound** the 08-24 method note
  predicted: `lower_collect.cpp:4074` (`std::vector<std::pair<
  std::size_t, std::vector<Sub>>> levels;`) was added TODAY by #764,
  and the session-start binary fails that TU identically. Filed as
  **#978** — a `ns::`-qualified template-id nested three deep at block
  scope is folded by `binary-op` before the composer reaches it (two
  deep, or the same spelling at namespace scope, is fine; `rule-probe`
  attribution, 3-line repro). Until it lands the ladder metric is
  blocked, so **re-run the ladder after every wave that touches src/**:
  a fix's own new lines are corpus.
* **#964's mechanism is now in a 15-line repro — #977.** The saved trace
  already contained it: 110 × `default_delete<Rule>::operator()` →
  `~Rule` right after `make_unique<RuleFixpointPhase, …>` and BEFORE
  the first `try_apply_at`, with neither the `RuleFixpointPhase` nor
  the `TreeRewriter` constructor anywhere in the log. A by-value
  parameter whose type is a class-template INSTANCE, initialised from an
  xvalue, is raw-copied — no move ctor — so every caller-side vector
  keeps owning the rules and destroys them. Non-template classes,
  prvalue arguments, direct move-construction and `return
  std::move(member)` all pass; through std/ it is every
  `f(std::move(unique_ptr))` / `f(std::move(vector<unique_ptr>))` sink.
  Rung position after the fix is unverified until the next run.

Baseline for the next sweep: 63 625 functions in the 6d65bb9c IR, 611
of them carrying the 1387 Placeholders (1021 in own code, 366 in std/
instances); phases 1–7 self-execute; the parser rung is on #977.
