# Self-interpretation recon — status and method

What this measures: the distance between cpplet's front end and cpplet's own
sources — first "does it compile", then "does it RUN". §1 is the three
instruments and how to run them, §2 where they stand, §3 the method lessons
that cost time to learn.

Updated: **2026-09-28, tree 61f89bc2** (numbers from jobs 1440 @57fd4cc0 and
1450 @28762e9b, the two commits before it; §2 carries the live baselines of every
instrument — the consolidation milestone's closing numbers and the rules it
left behind are in `docs/design/consolidation.md`).
This file used to be a chronological log — 2113 lines, one prose section per
measurement pass since 2026-08-19. That narrative is preserved in git and is
the place to look for the reasoning behind any row below:
`git show cd53d3da:docs/self-interp-recon.md`.

---

## 1. Instruments

### 1.1 Per-TU sweep — `tools/self-interp-sweep.sh`

```
./tools/self-interp-sweep.sh -j4 > sweep.tsv      # ≈6 min at -j4, ≈20 min at -j1
./tools/self-interp-sweep.sh src/ir/lower_call.cpp  # one or more TUs
```

For every `src/**/*.cpp` (or the TUs given), runs `--dump-tree-ir`
(`-I std -I src`); a TU that lowers has passed every earlier stage, so
only a FAILING TU is re-run through `--dump-ast` → `--dump-symbols` →
`--dump-resolved-ast` to name the first failing stage (since 0f91e175;
the four-stages-always version took 28 min). One TSV line per TU, sorted:

```
<tu>    <first-bad-stage|ALL>    <exit|0>    <signature|clean>
```

`ALL 0 clean` = the TU reached Tree IR through every stage. The signature is
the first stderr line with all numbers normalized to `N`, so `line:col`
variants of one defect cluster together; rc 124 prints `TIMEOUT after 45s`.

This is a COMPILE-clean axis only, and silence is not validity: a TU that
reports `clean` can still lower to Placeholders, and a misparse can register a
function in the symbol table as a Variable without any diagnostic. Audit the
TU's own functions in `--dump-tree-ir` (a bare `#include <vector>` baseline
already carries ~322 Placeholders of std/ background noise).

### 1.1a Inner loop — `tools/self-interp-tu.sh`, `tools/placeholder-census.sh`

```
./tools/self-interp-tu.sh src/parser/skeleton.cpp            # 5–15 s
./tools/self-interp-tu.sh src/parser/skeleton.cpp --save pre # name a baseline
./tools/placeholder-census.sh run/local/ladder/ir.out -n 20  # any dump
```

`self-interp-tu.sh` lowers ONE TU, saves its Placeholder site list under
`run/local/ph/<tu-slug>/<tag>.sites` and prints the count plus the exact
sites added/removed against the previous run (`--vs <tag>` picks another
baseline). It is the confirmation step of a self-interp fix: seconds,
not the 20-minute whole-program run — which stays the once-per-batch
measurement (§1.2). Sites are `@line:col` in the TU, so compare runs on
the same source text (§3, "attribute deltas on one corpus").

`placeholder-census.sh` clusters the sites of any `--dump-tree-ir` dump
by reason, by reason+file, and prints example coordinates per reason;
the ladder prints it too. With #979 the reasons carry the callee /
receiver type / statement kind, so a cluster names the construct to fix.

**Read the PAIR, not the total (#1179) — and since #1201 `dependent`
reads 0.** Every instrument's headline is `placeholders=N concrete=A
dependent=B`. `dependent` used to be split off by a ` dependent-key`
token `--dump-tree-ir` stamped on the header of a Function belonging to
an instance whose registry KEY still contained a dependent argument
(`Instance::key_is_dependent`, decided once at instantiate_materialize.cpp's
`materialize_one`; nothing ever branched on it) — the decoy bodies clang
never instantiates: `reverse_iterator<iterator>`, `begin<C>`,
`__begin_fn::operator()<R&>` (#991 #1066 #1067 #992).

**#1201 retired the stamp.** The #854 gate's SCOPE 2 hatch (the "bare
renaming" `U -> T`) is gone, every site that RAISES an instantiation
request asks the gate's own predicate first, and the gate itself is an
ASSERTION — so no instance with a dependent key can be filed, and the
bucket is empty by construction. Proven before deleting: 0 stamped
instances over the whole unit (2 115) and std (872) corpora, both
spellers probes and four self-interp TUs. The `--counts` SHAPE is
unchanged (the ladder scripts parse it) and now always prints
`dependent=0`.

* `concrete` is the DEBT and is now the whole count; a step must not
  make it worse, compared BY FUNCTION per TU. A template PRIMARY has no
  key and was never stamped, so its sites sit here as a constant offset
  no key-moving step can shift.
* `dependent` is 0. A non-zero reading can only come from a binary
  older than #1201, where it meant NOISE that may only fall.

Judging a key-moving step on the total alone hides a real regression
inside the order-of-magnitude drop the step produces, and makes a step
that adds one decoy read as a regression. `placeholder-census.sh`'s
by-reason / by-file / example tables are the CONCRETE bucket only; the
dependent-key list at the end is empty against any post-#1201 binary. `--counts` prints just the
headline, and is the single code path the ladder and `self-interp-tu.sh`
both call, so the three instruments cannot drift apart.

### 1.2 Whole-program ladder — `tools/self-interp-ladder.sh`

```
./tools/self-interp-ladder.sh [outdir]      # default $TMPDIR/self-interp-ladder
```

Lowers ALL of cpplet's own sources to Tree IR in ONE process:

```
./cpplet --program --dump-tree-ir -I std -I src $(find src -name '*.cpp' | sort)
```

The TU list is derived, not frozen: `find src -name '*.cpp' | sort`, **195 TUs
at time of writing** (the 2026-08-2x waves used a frozen 191-entry list; the
four extra are `driver/command_line.cpp`, `driver/run.cpp`,
`semantics/aggregate.cpp`, `semantics/validate_aggregate_init.cpp`).

Metric, in order of usefulness:

| field | meaning |
|---|---|
| `rc` | 0 = the whole corpus reached Tree IR; 1 = a validator rejected it and there is **no IR to count** — read `errbytes` and the stderr head instead |
| `placeholders` | `(Placeholder …)` nodes, i.e. code the lowerer gave up on |
| histogram | Placeholders by message kind, `@line:col` stripped, top 12 |
| functions | how many IR functions carry at least one Placeholder (awk over `(Function ` — the dump indents them, so match the token, not a line start) |

The function cut is the one that separates our own code from unreached std/
templates; the raw count cannot. Read §3.2 before treating the count as
progress and §3.3 before comparing two runs. ~21 min / 72 MB of IR at the
first full measurement; 138 s to today's rc=1 rejection.

**Is a `concrete` site reached at all?** The bucket `dead` of the census knows a member that copies its own
parameter, not a helper behind it. The proof is the generated C, which holds only what is reached:

```
./cpplet --program --emit-c -I std -I src $(find src -name '*.cpp' -not -path 'src/rt/*' | sort) -o whole.c
grep -c 'cpl_trap("not supported' whole.c      # 0 = no Placeholder is reached
```

2026-12-28 (874c115b3, an hour, 92 MB of C): 0, with `concrete=7 dead=3` in the ladder against `concrete=0 dead=10`
of the landing before. The seven are `__node_source<…>::make<const pair<const K, unique_ptr<V>>>` of the hash table
that asks its allocator (3f6b6880e): the copy of a table whose elements cannot be copied, in a helper now
(`_add_elements<false>`), and in the copy constructor itself before. A program that does copy such a table has the
trap in its C, one that only moves it has not. Do not look for `(Call <full name>` in the dump instead: calls are
printed by the short name.

### 1.3 Execution ladder — `tools/self-interp-rung.sh`

```
./tools/self-interp-rung.sh <p1|p2|p3|p4|p5|p6|p7|parser|tparser|scopes|resolve|instantiate|lower|execute|driver> [outdir]
HOST=1 ./tools/self-interp-rung.sh execute     # host oracle first (#1938); HOST=only stops there
DRIVER_GUEST=prog.cpp ./tools/self-interp-rung.sh driver   # the driver rung on another guest
```

Runs ONE of cpplet's modules under cpplet's own CPS interpreter:

```
./cpplet --program --execute -I std -I src <probe> <module TUs...>
```

Each rung is a small driver program in `tools/self-interp/probes/` that calls
the module's real public entry point on in-memory data; the per-phase TU list
is encoded in the script. `p1`–`p7` are translation phases 1–7,
`parser` is the rule-rewriting fixpoint on hand-built tokens, `tparser` the
same on real lexed tokens, and `scopes` (#1014) chains phase 7 → parser →
`build_scopes` in ONE program and asserts on the scope tree (namespace +
variable, class + data member + method, function + parameter + block
local). The four rungs built on 2026-09-27 continue the pipeline: `resolve`
(the overload / instantiation fixpoints), `instantiate` (143 TUs),
`lower` (lower_to_ir over the whole front end, 157 TUs) and `execute` (the
CPS interpreter running a guest program — the last segment, 160 TUs). Since
57fd4cc0 (2026-09-28) all six pass in the full gate (parser 118 s, scopes
161 s, resolve / instantiate 172 s, lower 247 s, execute 270 s); the
mechanisms each one found are in §2. The seventh, `driver` (8e638bef,
2026-09-28), is no probe at all: cpplet's OWN `main()` — all 198 TUs through
an `@file` response file — compiling and running a guest `int main() {
return 42; }` (the outer exit code IS the inner cpplet's; the host oracle
is `./cpplet -I std --execute hello.cpp`). It passes since 8c9acbbc +
98e5c5be (mechanisms 12 #1971, 13 #1973): **milestone 1 of
self-interpretation — for one program, cpplet compiles and executes itself
executing it** (520 s and ~3.5 GB on the Mac). `DRIVER_GUEST=<file>` runs
the same rung on another guest; a guest that includes std/ headers is
milestone 2 and is rejected by the inner cpplet on this tree
(`redefinition of 'basic_istream'`, under recon).

A rung's TU list is the HOST **link closure** of its entry point, not a
curated set: build the probe with `c++ -std=c++17 -I src <probe> <TUs…>` and
add whatever the linker still calls undefined until it links. That is why
`scopes` carries most of `src/semantics` — `scope_builder` reaches
`infer_type` (deduce_expressions.cpp), which reaches the constraint evaluator, the
instantiator and the overload speller.

Exit-code convention (#901): **42** = the probe ran to the end and every
assert held; **50, 51, …** = a numbered assert failed; **1** = a cpplet
diagnostic or an interpreter trap. Every probe is first built and run on the
HOST, so its expected value is established independently of cpplet.

A probe is a program like any other and is subject to every bug the subject
is — see §3.6. `CPPLET_TRACE_CALLS=1` is inherited; keep the log (§3.5).

---

## 2. Status

| instrument | value | measured |
|---|---|---|
| unit suite (`./cpplet-test --suite tests/unit`, `CPPLET_UNTYPED_STRICT=1` since 2026-09-26) | **2783/0/4** | 28762e9b, 2026-09-28 (job 1450; 2419/0/4 at 7fc1c79f on 09-11) |
| FULL std (`./cpplet-test --suite tests/std -j 3`, STRICT) | **944/0/3** | 28762e9b, 2026-09-28 (job 1450; 896/0/2 at 7fc1c79f on 09-11) |
| per-TU sweep | **198/198 clean** — sixteen TIMEOUTs under load, each re-run alone with `tools/self-interp-tu.sh`, rc=0. A TIMEOUT is not a clean TU: twice on 2026-08-29 one hid a real rejection (#1089 `std::string += string_view`; #1095 `Preprocessor(…, cpp_standard_)` refused through a pre-picked ctor argument) | c7091e4c, 2026-09-10 (198/198 at every landing since 0a0a9e20, 2026-08-29) |
| whole-program ladder, 2026-12-28 | **rc=0, 7 concrete + 3 dead, none of them reached** (§1.2); 282 TUs, 86905 functions, no called function without a body; 63 min beside a full gate | 874c115b3 |
| whole-program ladder | **rc=0, 0 concrete + 5 dead** (57fd4cc0, job 1440, 2026-09-28 — the five are `pair<K, unique_ptr<…>>` bodies no one calls, [temp.inst]/3 noise; the last concrete site was #1929 on 09-27; ~7 min and ~3 GB since the 09-26 memory milestone). The #1938 `no-body-called` census reads 2 (`basic_streambuf::imbue` ×2, declared-only). Landing rule: `tools/ladder-judge.py` per function — no pre-existing function may gain a concrete Placeholder, no function may lose its body (view 1n). Previous: rc=0, 105 = 102 concrete + 3 dead, judged by function against job 990's 156 = 153 + 3 (5 functions gaining, every one C2 stage (b)'s designed refusal `reference to a type that did not lower: <BuiltinType>&` at a former half-typed `(Reference ?)`: `ArrayTypeRule::apply`, `ArrayPointerDeclRule::apply`, `ArrayPointerParamRule::apply`, `move<auto&>`, `probe_construct` — 0 regressions; closures 69 → 15 with no reason rising). On 09-10/11: 292 = 179 + 113 (c7091e4c) → 284 = 171 + 113 (job 970, C2 gaps 4a/4b) → 156 = 153 + 3 (job 980: #1398 (B) drops the never-called copy members instead of bucketing them — the dead bucket 113 → 3; gap 4c) → 105 = 102 + 3 (job 1020: gaps 4d–4i, C2 stages (b)(c)(d) — five functions GAIN by design, each a former half-typed `(Reference ?)` now refused loudly: `ArrayTypeRule::apply`, `ArrayPointerDeclRule::apply`, `ArrayPointerParamRule::apply`, `move<auto&>`, `probe_construct`) → 105 = 102 concrete + 3 dead. Since #1398 (A) the count splits REACHABLE debt (`concrete`) from `[temp.inst]/3-dead` bodies; since #1398 (B) those bodies are not lowered at all | 7fc1c79f, 2026-09-11, Linux (16 cores) |
| — previous good run | rc=0, 911 Placeholders; 65 988 functions / 608 with Placeholders | 9200749b (2026-08-28 dawn) |
| execution ladder p1–p7 | **42** — unchanged | 2026-08-27 evening, Linux (16 cores), #1004 tree |
| execution ladder `parser` / `tparser` | **42** — `parser` has passed at every landing since 2026-08-27 | 28762e9b, 2026-09-28, Linux (16 cores) |
| execution ladder `resolve` / `instantiate` (built 2026-09-27) | **42** — mechanism 9 = #1890 | 28762e9b, 2026-09-28, Linux (16 cores) |
| execution ladder `lower` (built 2026-09-27) | **42** — mechanism 10 = #1922 (an out-of-line member of a nested class inside a namespace, bound from the global scope and dropped silently; 8 bodies) | 28762e9b, 2026-09-28, Linux (16 cores) |
| execution ladder `execute` (built 2026-09-27, the last pipeline segment) | **42** — mechanism 11 = #1940 (functor-temporary pin + a poisoned ctor-template miss cache + a silent scalar → class drop), then #1941 (a by-value class return relocated, not deep-copied) and 57fd4cc0 (aggregate elements from ctor prvalues; a conditional with a call arm); first passed 57fd4cc0 (Mac 766 s, Linux 270 s) | 57fd4cc0, 2026-09-28, Linux (16 cores) |
| execution ladder `driver` (built 2026-09-28, cpplet's own `main()` on hello.cpp) | **42** — mechanisms 12 = #1971 (copy-init of a class from a non-class operand decided by AST shape: `std::string_view a = argv_in[i]` stored the raw pointer silently), 13 = #1973 (`fflush` a `throw 0` stub), 14 = #1973 (`cerr` still `__ostream`, decides only how a failure prints); 520 s / 198 TUs on the Mac, 354 s on Linux | 8e638bef, 2026-09-28, Linux (16 cores) |
| execution ladder `driver`, a STD guest (milestone 2: `<vector>` / `<string>` / `<algorithm>`, run/local/w7/guest_std.cpp) | **BLOCKED ON MEMORY (#2048)** — mechanisms 15 = #1976 (a closure captured a name its body declares), 16 = #1975 (the inner lexer's `std::strtod` read no exponent), 17 = cpplet's own `snprintf("D%p")` in a registry key reaching std/cstdio's `throw 0` stub (12eb31d4, src/text_format.h), 18 = #2017 (`set<pair<V*,size_t>>::insert({p, i})` picked `insert(initializer_list)`) all landed and a 4-line member-expansion guest PASSES (rc=42, 501 s); the std guest is OOM-killed on a 61 GB Linux machine at 2485 s / 63.4 GB RSS, and a VECTOR-ONLY guest (`#include <vector>` alone) at 2556 s / 63.7 GB — hello.cpp needs 3.4 GB; natively the same compile is ~700 MB, so the interpreter's `Value`-per-cell heap costs ≥ 100×. The fork (a design decision): a byte-addressed interpreter heap or a native backend. | 2026-09-29, Linux (16 cores) |
| execution ladder `scopes` (#1014) | **42** — it TRAPPED on the 2026-09-11 chain carrying #1409 r2 (job 1000: `commit_match<namespace_decl_logic::Match>` bound for a `func_decl_logic::Match` — a pre-existing SILENT wrong-instance bind, #1454, fixed the same day) and passes again with #1454; 42 since dee8d8ac (2026-09-07, mechanism 8 = #1243), mechanisms 6 #1140 and 7 #1231 before it; it also trapped once on the 2026-09-09 chain (#1381) | 28762e9b, 2026-09-28, Linux (16 cores) |
| `CPPLET_DBG_KEYS=1` `[key-stat]` | **280 instances / 280 keys** on `run/local/consolidation/spellers-probes/keys.in` (288/288 on 09-06, 404 on 09-04, 449 on 08-28); ONE `vector<…>` key on `run/local/1024-key3.cpp` | 65bced2d, unchanged through c7091e4c |
| `CPPLET_DBG_OWNERSHIP=1` census (114-file corpus, `bash run/local/1050-census.sh <bin> <out> run/local/b4/corpus.txt`) | `Call`/`VirtualCall`/`Construct`/`New`/`AggregateElement`/`NewInit`/`Discarded` bad = 0; `ReturnValue` bad 2, `VarDeclInit` bad 5, `MaterializeInit` bad 4 (+1 exempt dtor-only bitwise copy, by design), `AssignRhs` bad 216 with `exempt memberwise-ctor seed = 1269`, `ThrowObject` checked 3607 bad 0 funnel-issued 3607. The value-slot rows are the open bypasses of `docs/design/consolidation/ownership.md`; the parameter rows must stay at 0. `checked` is nondeterministic ±1 run to run. `CPPLET_DBG_UNTYPED=1` exempt / non-exempt totals byte-identical since C5 | last `run/local/b4/census-b7.txt`; rows as of the B8 (d) / #1173 landings |
| goldens | 57 dump goldens contain a `<` — a key-spelling change blesses per step and every diff is read (house rule) | standing |

Placeholder histogram at 0a0a9e20 (791 total), top 8 by reason (from /root/l8-ladder.census.txt; 19b0c2ad's 783 differs by `stderr` 166 → 167 and `method not found` 24 → 23):

| n | kind | issue |
|---:|---|---|
| 167 | ambiguous or unresolved name: stderr (no decl) | #877 (deferred with the C surface); +21 over the pass = the census / explainer `fprintf(stderr, …)` sites in src/ |
| 51 | member-call on non-class type: (Reference ?).begin / .end | #1066 — function-template instances keyed on a still-dependent argument (`begin<C>`, `__begin_fn::operator()<R&>`), the #854 family = C4; NOT an alias pin (#997 landed and did not move it) |
| 25 | compound-assign: child didn't lower | #991 |
| 23 | method not found | — |
| 19 | member-call on non-class type: <untyped>.push_back | C4/#1066 family |
| 18 | ambiguous or unresolved name: p_ (no decl) | #990 |
| 16 | unsupported statement kind: TokenPunct | std/ios, std/chrono |
| 24 | call target unresolved: __variant_detail::tget<…>::cat / ::at | #992 |

The 08-27 histogram (976 at 61ad168f), kept for the diff — `member is not a data field` 44 → 0 (#989/#1040/#1043), `unresolved name: N` 17 → below 11 (#1036), `subscript: base has no type: elems` 11 → 0 (#1036):

| n | kind | issue |
|---:|---|---|
| 146 | ambiguous or unresolved name: stderr (no decl) | #877 (deferred with the C surface) |
| 44 | member is not a data field | #989 (instance key ignores the argument's namespace) |
| 31 | compound-assign: child didn't lower | #991 (mostly downstream of #992) |
| 55 | member-call on non-class type: (Reference ?).begin / .end | #996 closed 14 of 71; rest #997 + unattributed |
| 24 | method not found | — |
| 39 | unsupported statement kind: TokenKw / TokenPunct | std/ios, std/chrono remainder after #988 |
| 35 | ambiguous or unresolved name: p_ / N | #990 (std/atomic circular bases) + uninstantiated primaries |
| 24 | call target unresolved: __variant_detail::tget<…>::cat / ::at | #992 (dead second instance) |

### Open blockers

* ~~#978~~ — fixed 2026-08-27 (53611725); the ladder metric is live again.
* ~~#964~~ — the parser rung PASSES as of 2026-08-27 evening. The trap's
  three stacked mechanisms, in the order they were peeled: #977/#965
  (by-value class parameters), #983 (bare `new` when an argument needs a
  converting ctor), #1004 (aggregate element from an xvalue stored as a
  bitwise image — the `RuleResult` return shape of every rule). Method
  note: the last one was found by instrumenting a scratch COPY of
  src/parser (`std::cerr` of node addresses at creation / `~Node` / phase
  boundaries) and running the rung against it with `-I <copy>/src` —
  three minimal repros of the suspected shapes had all passed, and
  `CPPLET_HEAP_POISON` was silent because the freed cell was already
  re-allocated.
* ~~#977 + #965~~ — landed 2026-08-27 as docs/design/by-value-param-ownership.md
  (D2': the caller builds the parameter object as a full-expression temp
  and passes it BY ADDRESS; `pass_arg` is the one funnel; census
  `CPPLET_DBG_OWNERSHIP=1` = 0 bypasses over 2040 files). Two review
  rounds, gate unit 1829/0/2 + full std 860/0/1. Follow-ups #1001–#1006.
* ~~#983~~ — closed 2026-08-27 (14d97a20). Its headline repro already
  passed after #977; the real mechanism was the converting SECOND
  argument (`string_view` ← literal) that made `lower_new_expr` fall
  through to a bare allocation. Follow-ups #1008–#1010.
* ~~#1004~~ — closed 2026-08-27; the remaining #964 mechanism (see above).
  Follow-ups #1011 (`return T{…}` destroys the returned object), #1012
  (block-route probe temps / array-member elements never destroyed).
* ~~#1041~~ — the `scopes` rung's FOURTH mechanism — closed 2026-08-30
  (d304a4e4): `peel_arith_operand_type` never peeled cv/reference
  wrappers, so a `const std::size_t` operand had no arithmetic rank and
  `std::min<T>` had nothing to deduce from (the issue's `resolve_auto`
  hypothesis was wrong). ~~**#1122**~~ — the FIFTH mechanism — closed 2026-08-30 (cb7efa8b): `auto x =
  std::move(vec_member[i])` was inferred as `remove_reference_t<…>` and the
  semantic side never reduced the alias, so the range-for's `__it` was
  untyped and `.first` trapped (driver.cpp:366); fix = the declaration-side
  twin of #818's reducer in `resolve_auto` (its sibling `auto block =
  paren_aggregate(…)` in lower_stmt.cpp is a different mechanism, #1134).
  **#1140** — the SIXTH mechanism: `vector<unique_ptr<Node>*>::push_back`
  runs `~unique_ptr<Node>` on a non-struct value via `allocator_traits::
  construct<unique_ptr<Node>*, …>` (rules/func_pointer.cpp:662) — an
  ownership shape (a pointer-to-class element read as the pointee class). **#1040** — the whole-program REGRESSION of #989
  (pointer / pair-nested namespaced arguments drift the member-template
  key; ~90 ladder sites) — FIXED at dawn (9200749b) with its alias-peel
  residue #1043 (e1de0c1b); the re-ladder went 1048 → 911.
* ~~#1031~~ — closed 2026-08-28 (58351a8e): a `[&]` capture of a nested-class
  reference parameter lost its type inside the closure (`pin_local_type_
  names` re-pinned function-local names only). Found by a Sonnet ddmin of
  driver.cpp against the oracle (35 min, 19-line std-only repro) after two
  hand-written shapes passed. Defence for the silent image: #1023 landed.
* ~~#1018~~ — closed 2026-08-28: two roots, #1024 + #1027 (see the table).
  Method that found them, in order: instrumented copy of src/parser
  (node addresses at `Node()`/`~Node()`/walk entries → the group's
  children were still owned by `top` after the move loop) → the
  instrumentation itself hit `member-call on non-class type: (Reference ?)
  .get` on the loop variable → whole-program Tree IR showed `move<auto&>`
  (21 sites) where the single-TU IR had `Construct unique_ptr<Node>` →
  TU-set bisection (`tools/…` ad hoc, halves on the Linux machine) → 2 TUs
  (`parser.cpp deduce.cpp`, that order) → `--dump-symbols` showed two
  `Decl Type NodePtr` → 15-line repro; then the second root from the
  #1024 agent's `[inst-add]` trace (CPPLET_DBG_CHAIN, now in CLAUDE.md).
  The rung itself landed as #1014 (9ae4f215); mechanism 1 was #1015
  (parser, five-line repro, 3099c245).
* Standing, not on the critical path but visible in the histogram: **#877**
  (unqualified `stderr` — 85 sites, deferred with the FILE\*/C surface),
  **#882** (no aggregate predicate anywhere), **#870**, **#883**, **#884**.

### Known walls

* **C-interop** — collapsed on 2026-08-22. `disk_file_system.cpp` was a parser
  bug (#840), not a C gap; `__cpplet_fs_*` + `RuntimeHost` already back
  std/filesystem and std/fstream; `__DATE__`/`__TIME__` (#841), env (#842) and
  guest `argv` (#843) all landed. Everything else C (printf/varargs, `FILE*`,
  byte heap, `-x c`) is deferred to one packaged session
  after the C-as-asm backend, and none of it is on this critical path.
* **Interpretation speed** — the real remaining wall. Front end ~4 s/TU; the
  phase-3 probe compiles and runs 191 KB of merged source in 7 s; the parser
  rung takes ~4.5 min (264 s traced, 274 s untraced, 2026-08-26); the first
  whole-program lowering was
  21 min for 72 MB of IR. Memory is the axis to watch: 5.7–6.5 GB resident
  for 191 front ends, because the program arena keeps every one alive —
  and **39 GB resident / 2910 s for 198 TUs at 11ee7134 (2026-09-03)**.
  Measured the same day at 56d497e0 (= cb7efa8b + docs, BEFORE B4/B5/B7)
  under `/usr/bin/time -v`: **39.3 GB max RSS, 45:05 wall, 787
  Placeholders** — so the growth from ~6 GB predates the consolidation
  pass (191 → 198 TUs and everything since 08-26), and the pass's
  ownership steps did not move it. Two ladders (39 GB) or a ladder and a
  rung (23 GB) do not fit the 61 GB box together. Fine
  for a milestone test, not for a suite.

---

## 3. Method

Every item below cost time at least once. The pass that taught it is named.

1. **Silence is not validity.** (2026-08-19, first 5-TU probe) Exit 0 through
   all four dump stages proves nothing. Audit the TU's OWN functions in
   `--dump-tree-ir` for Placeholders against the ~322-Placeholder std/ noise
   floor, and spot-check symbol KINDS: #713's silent variant was found by
   grepping for a known function name and finding it filed as a Variable.

2. **The Placeholder count is an upper bound on remaining work, not a distance
   to self-interpretation and not a correctness measure.** (waves 5–7,
   2026-08-23; execution ladder, 2026-08-25) A silent rebind removes a
   Placeholder exactly like a real fix does. Three of pass 7's four patches
   moved it by ZERO, two of them by construction — turning a wrong VALUE into
   the right one removes no unresolved node. Sharpest evidence: the phase-3
   slice carries 179 Placeholders and **all 179 are inside std/**, in 92
   unreached templates, with zero in cpplet's own lexer code — and that slice
   self-executes.

3. **Corpus confound: A/B two BINARIES on ONE corpus, and diff SITES, not
   counts.** (2026-08-24 note; confirmed 2026-08-26) A patch changes both the
   compiler and the corpus, so a count taken across two trees attributes
   nothing. Corollary: **re-run the ladder after every pass that touches
   `src/`** — on 2026-08-26 the ladder went rc=0 → rc=1 not from a regression
   but because #764's own new line is corpus (#978).

4. **A `cp`-swap A/B can silently measure nothing.** (pass 7, 2026-08-25)
   `cp baseline.cpp src/x.cpp && make` is the cheap alternative to a worktree
   baseline and it is unreliable: `cp` stamps the current time, and when the
   object file was written in the SAME second make says "Nothing to be done"
   and the OLD binary gets measured as the new one. Always `touch` first, and
   check the direction — the pre-fix run MUST fail — before believing either
   number.

5. **Keep every traced rung log; an earlier trap line can be an ADVANCE.**
   (pass 8, 2026-08-25) After #958/#959 the rung stopped at `skeleton.cpp:114`
   instead of `:122` — earlier in the function, later in the run. The trace
   said so with no interpretation needed: `try_apply_at` entries 1 → 2, trace
   lines 4365 → 4578. Counting against the saved previous log makes this a
   one-command check instead of an argument.

6. **A probe is a program too.** (execution ladder, 2026-08-25; pass 5) The
   parser rung's first trap was in the probe's OWN line —
   `t.payload = std::string_view(name)`, which is #926's shape — not in any
   parser code; that cost an hour. Pass 5 lost two more dead ends the same
   way (a `string_view` without `<string_view>`; a trace line that tripped
   #946). Re-run with the shape avoided before believing a module verdict.

7. **Fix the instrument BEFORE the next expensive run.** (waves 4, 7, 8) #752
   (`cout << std::string`) replaced two waves of "the macro is not expanded
   exactly once" with a fact in a single run. #950 and #957 put the node's own
   `placeholder_reason` and `(at L:C)` into the traps, replacing a 15-minute
   second traced run with reading one line — each paid for itself on the very
   next run. Related: read the Placeholder's `@line:col` out of the IR dump
   instead of guessing which statement after the last traced call is unbuilt.

8. **Record what a probe VARIED, not just what it showed.** (pass 1 → pass 2,
   2026-08-25) Five negative probes for #930 agreed with each other and all
   missed the variable that mattered: the trigger is a namespace-scope alias to
   a class-template specialisation reaching the ALLOCATOR argument, not
   `unique_ptr` and not `Node`. The conclusion drawn from the negatives, not
   the negatives, was the wrong part — and it aimed a whole session at the
   wrong subsystem.

9. **Issue titles are hypotheses. Read the repro, not the title.** (2026-08-22
   day pass; pass 2, 2026-08-25) Three of six issue reports in one pass named
   the wrong subsystem, in each case where the SYMPTOM surfaced: #929's
   "container" title, #934's own claim about phase 7, #832 which was the
   already-fixed #669. Bisect before believing. And re-run an open issue's own
   repro before reading any code — it cost seconds and closed #912 and #875
   outright.

10. **Run the sweep mid-run and at the end.** (run 2026-08-21/22) #803's
    correct-looking rewrite shipped a regression that every suite missed (all
    green throughout) and only the sweep caught, 189 → 187. The suites do not
    cover the compiler's own source shapes.

11. **Sweep and ladder on an IDLE machine only.** (2026-08-21 evening) A sweep
    run concurrently with other suites reports phantom 45 s timeouts on the
    eight big `src/ir` TUs, which take 26–40 s each when idle. A/B-timed
    identical before and after the pass — the timeouts were the machine, not a
    perf regression.

12. **Adversarial base-vs-patched probes with hand-computed expected values
    are the only thing that finds the silent half.** (waves 5, 6, 7) Five
    blocking defects across pass 7's four patches: **zero** found by the test
    suites (green with all five present), **zero** by the Placeholder count,
    all five by probes. For a POSITIONALLY filled structure, compare each
    SLOT's value — loudness that comes from a name failing to resolve, or from
    a displaced pointer landing in arithmetic, is an accident of the probe.
    And for an `if constexpr` fold, a `static_assert(always_false<T>::value)`
    in the discarded arm is what turns a vacuous test into a real one: five of
    pass 6's six new tests passed on the base binary until it was added.

13. **Read the saved trace before building a new instrument.** (2026-08-26)
    #964's mechanism (#977) was already in the kept trace and needed no new
    run: 110 × `default_delete<Rule>::operator()` → `~Rule` immediately after
    `make_unique<RuleFixpointPhase, …>` and BEFORE the first `try_apply_at`,
    with neither constructor anywhere in the log.

14. **None of the blockers has been architectural.** (waves 7 and 8, and #977)
    Every one was a missing LEG in a mechanism that already worked, and in
    most cases the correct rule was already written down elsewhere in the same
    file: four identity fields compared out of five; one of two silhouettes
    named; two of three canonical spellers applying a qualification; one
    overload arm missing the three retries its siblings carry. That is not a
    guarantee about the rungs above, but it is the best available signal that
    the machinery is in place and the holes are at its edges.

