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
