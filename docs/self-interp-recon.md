# Self-interpretation recon — status and method

What this measures: the distance between cpplet's front end and cpplet's own
sources — first "does it compile", then "does it RUN". §1 is the three
instruments and how to run them, §2 where they stand, §3 the method lessons
that cost time to learn, §4 a one-row-per-wave history.

Updated: **2026-09-28, tree 61f89bc2** (numbers from jobs 1440 @57fd4cc0 and
1450 @28762e9b, the two commits before it; §2 carries the live baselines of every
instrument — the consolidation milestone's closing numbers and the rules it
left behind are in `docs/design/consolidation.md`).
This file used to be a chronological log — 2113 lines, one prose section per
measurement wave since 2026-08-19. That narrative is preserved in git and is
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
not the 20-minute whole-program run — which stays the once-per-wave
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
(`Instance::key_is_dependent`, decided once at instantiate.cpp's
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
57fd4cc0 (2026-09-28) all six pass on the server gate (parser 118 s, scopes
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
`infer_type` (deduce.cpp), which reaches the constraint evaluator, the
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
| whole-program ladder | **rc=0, 0 concrete + 5 dead** (57fd4cc0, job 1440, 2026-09-28 — the five are `pair<K, unique_ptr<…>>` bodies no one calls, [temp.inst]/3 noise; the last concrete site was #1929 on 09-27; ~7 min and ~3 GB since the 09-26 memory milestone). The #1938 `no-body-called` census reads 2 (`basic_streambuf::imbue` ×2, declared-only). Landing rule: `tools/ladder-judge.py` per function — no pre-existing function may gain a concrete Placeholder, no function may lose its body (view 1n). Previous: rc=0, 105 = 102 concrete + 3 dead, judged by function against job 990's 156 = 153 + 3 (5 functions gaining, every one C2 stage (b)'s designed refusal `reference to a type that did not lower: <BuiltinType>&` at a former half-typed `(Reference ?)`: `ArrayTypeRule::apply`, `ArrayPointerDeclRule::apply`, `ArrayPointerParamRule::apply`, `move<auto&>`, `probe_construct` — 0 regressions; closures 69 → 15 with no reason rising). The night of 09-10/11: 292 = 179 + 113 (c7091e4c) → 284 = 171 + 113 (job 970, C2 gaps 4a/4b) → 156 = 153 + 3 (job 980: #1398 (B) drops the never-called copy members instead of bucketing them — the dead bucket 113 → 3; gap 4c) → 105 = 102 + 3 (job 1020: gaps 4d–4i, C2 stages (b)(c)(d) — five functions GAIN by design, each a former half-typed `(Reference ?)` now refused loudly: `ArrayTypeRule::apply`, `ArrayPointerDeclRule::apply`, `ArrayPointerParamRule::apply`, `move<auto&>`, `probe_construct`) → 105 = 102 concrete + 3 dead. Since #1398 (A) the count splits REACHABLE debt (`concrete`) from `[temp.inst]/3-dead` bodies; since #1398 (B) those bodies are not lowered at all | 7fc1c79f, 2026-09-11, Linux gate box (jobs 970 / 980 / 990 / 1020) |
| — previous good run | rc=0, 911 Placeholders; 65 988 functions / 608 with Placeholders | 9200749b (2026-08-28 dawn) |
| execution ladder p1–p7 | **42** — unchanged | 2026-08-27 evening, Linux gate box, #1004 tree |
| execution ladder `parser` / `tparser` | **42** — `parser` has passed at every landing since 2026-08-27 | 28762e9b, 2026-09-28 (job 1450), Linux gate box |
| execution ladder `resolve` / `instantiate` (built 2026-09-27) | **42** — mechanism 9 = #1890 | 28762e9b, 2026-09-28 (job 1450), Linux gate box |
| execution ladder `lower` (built 2026-09-27) | **42** — mechanism 10 = #1922 (an out-of-line member of a nested class inside a namespace, bound from the global scope and dropped silently; 8 bodies) | 28762e9b, 2026-09-28 (job 1450), Linux gate box |
| execution ladder `execute` (built 2026-09-27, the last pipeline segment) | **42** — mechanism 11 = #1940 (functor-temporary pin + a poisoned ctor-template miss cache + a silent scalar → class drop), then #1941 (a by-value class return relocated, not deep-copied) and 57fd4cc0 (aggregate elements from ctor prvalues; a conditional with a call arm); first passed 57fd4cc0 (Mac 766 s, server 270 s) | 57fd4cc0, 2026-09-28 (job 1440), Linux gate box |
| execution ladder `driver` (built 2026-09-28, cpplet's own `main()` on hello.cpp) | **42** — mechanisms 12 = #1971 (copy-init of a class from a non-class operand decided by AST shape: `std::string_view a = argv_in[i]` stored the raw pointer silently), 13 = #1973 (`fflush` a `throw 0` stub), 14 = #1973 (`cerr` still `__ostream`, decides only how a failure prints); 520 s / 198 TUs on the Mac, 354 s on the server | 8e638bef, 2026-09-28 (job 1470), Linux gate box |
| execution ladder `driver`, a STD guest (milestone 2: `<vector>` / `<string>` / `<algorithm>`, run/local/w7/guest_std.cpp) | **BLOCKED ON MEMORY (#2048)** — mechanisms 15 = #1976 (a closure captured a name its body declares), 16 = #1975 (the inner lexer's `std::strtod` read no exponent), 17 = cpplet's own `snprintf("D%p")` in a registry key reaching std/cstdio's `throw 0` stub (12eb31d4, src/text_format.h), 18 = #2017 (`set<pair<V*,size_t>>::insert({p, i})` picked `insert(initializer_list)`) all landed and a 4-line member-expansion guest PASSES (rc=42, 501 s); the std guest is OOM-killed on the 61 GB server at 2485 s / 63.4 GB RSS, and a VECTOR-ONLY guest (`#include <vector>` alone) at 2556 s / 63.7 GB — hello.cpp needs 3.4 GB; natively the same compile is ~700 MB, so the interpreter's `Value`-per-cell heap costs ≥ 100×. The fork (owner's decision): a byte-addressed interpreter heap or a native backend. | 2026-09-29 (jobs 1540, 1550), Linux gate box |
| execution ladder `scopes` (#1014) | **42** — it TRAPPED on the 2026-09-11 chain carrying #1409 r2 (job 1000: `commit_match<namespace_decl_logic::Match>` bound for a `func_decl_logic::Match` — a pre-existing SILENT wrong-instance bind, #1454, fixed the same night) and passes again with #1454; 42 since dee8d8ac (2026-09-07, mechanism 8 = #1243), mechanisms 6 #1140 and 7 #1231 before it; it also trapped once on the 2026-09-09 chain (#1381) | 28762e9b, 2026-09-28 (job 1450), Linux gate box |
| `CPPLET_DBG_KEYS=1` `[key-stat]` | **280 instances / 280 keys** on `run/local/consolidation/spellers-probes/keys.in` (288/288 on 09-06, 404 on 09-04, 449 on 08-28); ONE `vector<…>` key on `run/local/1024-key3.cpp` | 65bced2d, unchanged through c7091e4c |
| `CPPLET_DBG_OWNERSHIP=1` census (114-file corpus, `bash run/local/1050-census.sh <bin> <out> run/local/b4/corpus.txt`) | `Call`/`VirtualCall`/`Construct`/`New`/`AggregateElement`/`NewInit`/`Discarded` bad = 0; `ReturnValue` bad 2, `VarDeclInit` bad 5, `MaterializeInit` bad 4 (+1 exempt dtor-only bitwise copy, by design), `AssignRhs` bad 216 with `exempt memberwise-ctor seed = 1269`, `ThrowObject` checked 3607 bad 0 funnel-issued 3607. The value-slot rows are the open bypasses of `docs/design/consolidation/ownership.md`; the parameter rows must stay at 0. `checked` is nondeterministic ±1 run to run. `CPPLET_DBG_UNTYPED=1` exempt / non-exempt totals byte-identical since C5 | last `run/local/b4/census-b7.txt`; rows as of the B8 (d) / #1173 landings |
| goldens | 57 dump goldens contain a `<` — a key-spelling change blesses per step and every diff is read (house rule) | standing |

Placeholder histogram at 0a0a9e20 (791 total), top 8 by reason (from /root/l8-ladder.census.txt; 19b0c2ad's 783 differs by `stderr` 166 → 167 and `method not found` 24 → 23):

| n | kind | issue |
|---:|---|---|
| 167 | ambiguous or unresolved name: stderr (no decl) | #877 (deferred with the C surface); +21 over the night = the census / explainer `fprintf(stderr, …)` sites in src/ |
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
  TU-set bisection (`tools/…` ad hoc, halves on the server) → 2 TUs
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
  byte heap, `-x c`) is deferred by owner decision to one packaged session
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
  wave (191 → 198 TUs and everything since 08-26), and the wave's
  ownership steps did not move it. Two ladders (39 GB) or a ladder and a
  rung (23 GB) do not fit the 61 GB box together. Fine
  for a milestone test, not for a suite.

---

## 3. Method

Every item below cost time at least once. The wave that taught it is named.

1. **Silence is not validity.** (2026-08-19, first 5-TU probe) Exit 0 through
   all four dump stages proves nothing. Audit the TU's OWN functions in
   `--dump-tree-ir` for Placeholders against the ~322-Placeholder std/ noise
   floor, and spot-check symbol KINDS: #713's silent variant was found by
   grepping for a known function name and finding it filed as a Variable.

2. **The Placeholder count is an upper bound on remaining work, not a distance
   to self-interpretation and not a correctness measure.** (waves 5–7,
   2026-08-23; execution ladder, 2026-08-25) A silent rebind removes a
   Placeholder exactly like a real fix does. Three of wave 7's four patches
   moved it by ZERO, two of them by construction — turning a wrong VALUE into
   the right one removes no unresolved node. Sharpest evidence: the phase-3
   slice carries 179 Placeholders and **all 179 are inside std/**, in 92
   unreached templates, with zero in cpplet's own lexer code — and that slice
   self-executes.

3. **Corpus confound: A/B two BINARIES on ONE corpus, and diff SITES, not
   counts.** (2026-08-24 note; confirmed 2026-08-26) A patch changes both the
   compiler and the corpus, so a count taken across two trees attributes
   nothing. Corollary: **re-run the ladder after every wave that touches
   `src/`** — on 2026-08-26 the ladder went rc=0 → rc=1 not from a regression
   but because #764's own new line is corpus (#978).

4. **A `cp`-swap A/B can silently measure nothing.** (wave 7, 2026-08-25)
   `cp baseline.cpp src/x.cpp && make` is the cheap alternative to a worktree
   baseline and it is unreliable: `cp` stamps the current time, and when the
   object file was written in the SAME second make says "Nothing to be done"
   and the OLD binary gets measured as the new one. Always `touch` first, and
   check the direction — the pre-fix run MUST fail — before believing either
   number.

5. **Keep every traced rung log; an earlier trap line can be an ADVANCE.**
   (wave 8, 2026-08-25) After #958/#959 the rung stopped at `skeleton.cpp:114`
   instead of `:122` — earlier in the function, later in the run. The trace
   said so with no interpretation needed: `try_apply_at` entries 1 → 2, trace
   lines 4365 → 4578. Counting against the saved previous log makes this a
   one-command check instead of an argument.

6. **A probe is a program too.** (execution ladder, 2026-08-25; wave 5) The
   parser rung's first trap was in the probe's OWN line —
   `t.payload = std::string_view(name)`, which is #926's shape — not in any
   parser code; that cost an hour. Wave 5 lost two more dead ends the same
   way (a `string_view` without `<string_view>`; a trace line that tripped
   #946). Re-run with the shape avoided before believing a module verdict.

7. **Fix the instrument BEFORE the next expensive run.** (waves 4, 7, 8) #752
   (`cout << std::string`) replaced two waves of "the macro is not expanded
   exactly once" with a fact in a single run. #950 and #957 put the node's own
   `placeholder_reason` and `(at L:C)` into the traps, replacing a 15-minute
   second traced run with reading one line — each paid for itself on the very
   next run. Related: read the Placeholder's `@line:col` out of the IR dump
   instead of guessing which statement after the last traced call is unbuilt.

8. **Record what a probe VARIED, not just what it showed.** (wave 1 → wave 2,
   2026-08-25) Five negative probes for #930 agreed with each other and all
   missed the variable that mattered: the trigger is a namespace-scope alias to
   a class-template specialisation reaching the ALLOCATOR argument, not
   `unique_ptr` and not `Node`. The conclusion drawn from the negatives, not
   the negatives, was the wrong part — and it aimed a whole session at the
   wrong subsystem.

9. **Issue titles are hypotheses. Read the repro, not the title.** (2026-08-22
   day wave; wave 2, 2026-08-25) Three of six issue reports in one wave named
   the wrong subsystem, in each case where the SYMPTOM surfaced: #929's
   "container" title, #934's own claim about phase 7, #832 which was the
   already-fixed #669. Bisect before believing. And re-run an open issue's own
   repro before reading any code — it cost seconds and closed #912 and #875
   outright.

10. **Run the sweep mid-run and at the end.** (night run 2026-08-21/22) #803's
    correct-looking rewrite shipped a regression that every suite missed (all
    green throughout) and only the sweep caught, 189 → 187. The suites do not
    cover the compiler's own source shapes.

11. **Sweep and ladder on an IDLE machine only.** (2026-08-21 evening) A sweep
    run concurrently with other suites reports phantom 45 s timeouts on the
    eight big `src/ir` TUs, which take 26–40 s each when idle. A/B-timed
    identical before and after the wave — the timeouts were the machine, not a
    perf regression.

12. **Adversarial base-vs-patched probes with hand-computed expected values
    are the only thing that finds the silent half.** (waves 5, 6, 7) Five
    blocking defects across wave 7's four patches: **zero** found by the test
    suites (green with all five present), **zero** by the Placeholder count,
    all five by probes. For a POSITIONALLY filled structure, compare each
    SLOT's value — loudness that comes from a name failing to resolve, or from
    a displaced pointer landing in arithmetic, is an accident of the probe.
    And for an `if constexpr` fold, a `static_assert(always_false<T>::value)`
    in the discarded arm is what turns a vacuous test into a real one: five of
    wave 6's six new tests passed on the base binary until it was added.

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

---

## 4. History

One row per wave. Trees are commit prefixes (all verified present); the
narrative for any row is in `git show cd53d3da:docs/self-interp-recon.md`.
"WP" = whole-program ladder. "—" = not measured that wave.

| date | tree | sweep | WP rc / Placeholders | execution ladder | fixed | filed |
|---|---|---|---|---|---|---|
| 08-19 | — | 1/5 TUs clean (hand probe) | — | — | — | #713 #714 |
| 08-20 | — | 160/189 | — | — | — | #720 #721 #722 #723 #724 |
| 08-20 eve | — | 170/191 | — | — | #720–#726 #440 #717 #290 #299 #496 | #728 #729 |
| 08-21 | 6c8af629 cff0036b | — | — | — | #729 (range-for leg), #577 re-land | #731 |
| 08-21 | 33dbff13 | 180/191 | — | — | #729 (10/10) #731 | — |
| 08-21 eve | 6433e832 | 185/191 | — | — | #763 wave: 3de95c57 a12e0416 6c330bb8 6433e832 | — |
| 08-21 | — | — | all 191 FAIL at `--dump-symbols` | — | #799 | #798 #799 #800 #797 #801 #802 #803 #804 |
| 08-21 night | 4a82e9ac | 188/191 | — | — | ebf5bce1 15bfc4c4 4a82e9ac | — |
| 08-21 late | 7e9234a3 | **189/191** (then-ceiling) | — | — | lower_switch body scope | — |
| 08-21/22 | 4a3b588b | 189/191 | — | — | 23 commits: #798 #799 #800 #811 #801 #823 #797 #802 #803 #804 + 14 owner bugs | #830 |
| 08-22 | 1f911ace | 189/191 | — | — | #830 #795 #828g1 #819 #820 #825 #669 | #835 #836 #837 #838 #839 |
| 08-22 | — | — | **3116** (21m37s, 72 MB) | — | — | — |
| 08-22 | — | — | — | — | C-interop design session | #840 #841 #842 #843 |
| 08-22 | 9ab05ad8…6a6af185 | **191/191** (first) | — | — | #840 #841 #842 #843 #835 #836 | — |
| 08-22 eve | 73782a4e | 191/191 | 3116 → **1999** | — | #845 #776 #847 #844 #848 #849 | #846 #853 #854 |
| 08-22 w3 | 3028048f | 191/191 | 1999 → **1992** | — | #846 #826 #829 #850 #828 #851 #853 #852 | #855 #856 #857 #858 #859 #860 |
| 08-22 w4 | 07de9ee0 | 191/191 | **rc=0 first time**, → **1963** | — | #858 #855 #857 #856 #859 #860 #854 | #861–#874 |
| 08-23 w5 | de9ffb12 | 191/191 | rc=0, → **1714** | — | #861 | #875 |
| 08-23 w6 | 12dff2e0 | 191/191 | rc=0, → **1467** | — | #876 #865 | #877–#884 |
| 08-23 w7 | 8d38c17c | **191/191** | rc=0, → **1441** | — | #863 #765 #787 | #887 #889 #890 |
| 08-25 | — | — | — | **first `--execute`**: p1 p5 p6 = 42; p2 p3 p7 trap; p4 empty | — | #924 #925 #926 #927 #928 |
| 08-25 lw1 | 7e7aeae9 | — | — | p1 p2 p3 p5 p6 = 42 | #925 #924 #927 | #929 #930 |
| 08-25 lw2 | — | — | — | p4 stream non-empty; p7 `keyword_table()` works; parser rung deeper | #930 #928 #929 #933 | #931 #932 #933 |
| 08-25 lw3 | — | — | — | p4 rc=52; p7's blocker named (#926) | #932 #934 #935 | — |
| 08-25 lw4 | — | — | — | **p7 = 42** (6 of 7 phases) | #752 #926 #936 | #937 |
| 08-25 lw5 | — | — | — | **p4 executes**, host's answer at host offsets | #937 #938 #939 #940 #941 #942 #943 #944 #945 | #946 |
| 08-25 lw6 | — | — | — | **p4 byte-identical to host; all 7 phases** | #909 #946 #947 #912 #875 | — |
| 08-25 lw7 | — | — | — | parser rung: `assign` dispatches, dies at std/vector:259 | #902 #909 #921 #946 #947 #948 #949 | #950 #951 #952 |
| 08-25 lw8 | 6d65bb9c | — | rc=0, **1387** (6d65bb9c, 08-24) | parser rung at skeleton.cpp:114, `try_apply_at` ×2, 4578 trace lines | #952 #956 #957 #958 #959 | #953 #954 #955 #960 |
| 08-26 | 5c401f0b | 194/195 (#978) | **rc=1**, no IR (#978) | same trap, `try_apply_at` ×2, 5149 lines | 27-commit bug run, none ladder-selected | #977 #978 |
| 08-26/27 night | 435ad552 | **195/195** | **rc=0, 1054 → 962** | parser rung unchanged (#964 → #983) | #978 #981 #971 #975 #903 #987 #988 #996 | #983–#999 |
| 08-27 day | (by-value landing) | 195/195 | rc=0, 962 → 976 (+10 loud dead-code row, +4 drift) | p1–p7 = 42; parser rung unchanged, `RuleFixpointPhase` ctor now runs → #983 is the whole mechanism | #977 #965 (design doc D1–D6 + D2') | #1003–#1006 |
| 08-27 evening | 14d97a20 + #1004 | — | — | **parser rung = 42** (first pass), p1–p7 = 42; unit 1832/0/2, std 862/0/1 on the gate box | #983 (two review rounds) #1004 (one round, ACCEPT, 49 probes) | #1008–#1012 |
| 08-27 night-prep | 61ad168f → 3099c245 | 196/196 | rc=0, 976 (65 759 / 614) — pre-night baseline | **`scopes` rung built** (#1014, 9ae4f215): host 42; under cpplet mechanism 1 = #1015 (parser, fixed 3099c245; unit 1834/0/2, std 862/0/1), mechanism 2 = #1018 (open) | #1014 #1015 (Opus fix + Opus review, ACCEPT-WITH-NOTES) | #1016 #1017 #1018 |
| 08-28 night | 3099c245 → e1de0c1b (15 commits) | 196/196 | rc=0, **911** (65 988 / 608) at 9200749b — below the 976 / 614 start; the mid-night 1048 was #1040 (whole-program regression of #989), caught by the end-of-night ladder and fixed the same night | **`scopes` rung: mechanisms 2 (#1024 + #1027) and 3 (#1031) closed, now at mechanism 4 (#1041)**; unit 1867/0/2, full std 862/0/1 after every landing | #1007 #1011 #989 (2 rounds) #1024 #1012 (2 rounds) #1027 #1023 #1000 (2 rounds) #1006 #1031 #1013 #1040 #1043 — Opus fix + Opus review + server gate each (13 fixes, 29 Opus agents ≈ 0.5M output tokens, 2 Sonnet ddmins) | #1016–#1043 |
| 08-29/30 night (Opus, 8 h limit, consolidation first) | f14786ef → 394ff9e2 (16 commits + docs, 23:00 → 07:00) | 198/198 at every landing (every TIMEOUT TU re-run alone; up to 14 timeouts per sweep when three gate dirs ran at once) | rc=0, **799** (67 366 / 508) at f14786ef → 801 / 67 498 / 510 at 88ac8318 (+2 below the top-12 = the wave's own new code) → 796 (67 506 / 508) at d304a4e4 (`method not found` 23 → 21, #1041 −2) → **788** (67 636 / 503) at cb7efa8b with #1026's `$tu<N>::` keys and #1122 (`.begin/.end` −2); A3, A4, C5 ×4 ladder-neutral by census diff; −11 for the night | `parser` 42 at every A/B/C landing; **`scopes`: mechanisms 4 (#1041, d304a4e4) and 5 (#1122, cb7efa8b) closed in one night, now at mechanism 6 = #1140** (`~unique_ptr<Node>` on a non-struct value in `vector<unique_ptr<Node>*>::push_back`); unit 1963 → 1997, full std 869/0/1 at every landing (22 server gates on three dirs) | milestone #1: **A3** (deduce's speller → engine; found the wide-char `basic_string::append` HANG), **A4** (six fill/strip copies → engine; they disagreed on NINE axes → nine `Contract` data, A9 = delete them), **C5** all four files (guards on the `Yes` half; the class-operand arm of the built-in binary operator PARKED behind `kArmBuiltinOpOnClassOperand`, #1120 — the full std gate and the reviewer each caught it trapping 4 valid chrono/typeinfo programs), **B6** partial (mem-init fallback stored an ADDRESS in a value slot — 16 sites in lookup.cpp), **A8** 5/5 (#1029 #1030 #1021 #1025 #1026); bugs #1041 #1122 #1125 #1118 (a new parser rule `func-pointer-return-type` + `infer_type`'s QualifiedName function leg — `cout << endl` prints its newline). Every landing: Opus fix agent → Opus adversarial review (2 REJECTs with reproduced moved keys, both one-token; 3 round-2s via SendMessage) → gate → A/B | #1117–#1140 (24 filed, ~2/3 from reviewers): #1120 (the parked arm's six producers), #1121–#1124 #1127–#1129 #1131–#1137 |
| 08-30 day (Fable-only, owner: B4 → B5 → B7, fresh-Fable reviewers) | 56d497e0 → 3b131f4a (3 commits: B4 1fedd245, B5 d361c58a, B7 3b131f4a) | LOCAL only — the server refused port 22 from ~10:10: sweep 198/198 at each landing (12–14 TIMEOUTs under Mac load re-run alone, rc=0), the round-1 B4 gate was the last server run | **no ladder that day** (server down); measured 2026-09-03 on gate-c at 11ee7134: **rc=0, 788 / 67 842 / 503** — Placeholders and the census by reason+file identical to cb7efa8b, +206 functions; B4/B5/B7 are ladder-NEUTRAL | `parser` 42 at each landing (B5's round-2 binary trapped the HOST with the guest's `bad_variant_access` — `KVarBind` re-bound a declared object from the COPY its in-place `Construct` yielded, `variant::__active_` dangled; fixed in cps_interp with `in_place_init_var` + the `idx` flag, rung 42 after); `scopes` at mechanism 6 = #1140 on B4, B5 and B7 (unchanged) | milestone #1 B family: **B4** (return object → `own_into(.., ReturnValue, ElidedInto, cat)`; 3 review rounds, the derived-through-reference and derived-glvalue rows CLOSED), **B5** (declared object → `own_declared_object`, `into = v`; 3 rounds: ctor-progress mark, in-place binding, static retry), **B7** (`FullExprFrame` / `SpanFrame` = one lifetime authority; #1001 #1002 closed; 2 rounds). Census `ReturnValue bad 904 → 6`, `VarDeclInit bad 238 → 200`. C4 experiment parked (run/local/b4/c4-notes.md: the decoy keys go, but two std tests lived on decoy byproducts — needs per-instance alias decls + the ladder). B8 briefed for delegation. Closed #1019 #1123 #1001 #1002; filed #1141–#1146 | #1141 (out-of-line `= default` copy ctor), #1142 (virtual-base copy ctor), #1143 (comma + reference operand), #1144 (std allocator model vs #1002), #1145 (static list retry leak), #1146 (`~H` after a throwing il-ctor) |
| 09-03 day (owner: continue the wave, maximise Opus; Fable = orchestrator: briefs, verdicts, ladder deltas) | 11ee7134 → e747a602 (5 fixes + docs: #1127 dbf5cac6, A9 fd63b69e, B8 4df7cc34, #1128 609d2789, #1149 e747a602) | server back: every landing gated on the server (unit / FULL std / sweep with every TIMEOUT TU re-run alone / `parser` / `scopes`), 198/198 at each; the first run measured the OLD base because the gate dirs fetch the LOCAL hub `/root/cpplet-hub.git` (push there first — the scripts now fail with `FETCH-FAILED` / `BASE-MISMATCH`) | rc=0 at every landing: **788 / 67 842 / 503** at 11ee7134 (B4/B5/B7 measured at last: Placeholders AND the census by reason+file byte-identical to cb7efa8b) → 788 with #1127 + A9 laddered TOGETHER (disjoint files; census identical) → **789** at 4df7cc34 (B8, +1 = the census `fprintf`, #877) → **795 / 68 041 / 509** at 609d2789 (#1128, +6 = two new loud reasons in dead `pair` copy-init bodies) → **795 / 68 171 / 509** at e747a602 (#1149, histogram identical, +130 functions). Baseline at 56d497e0 under `time -v`: 787, **39.3 GB max RSS**, 45 min — the memory predates the wave; a ladder is 39 GB and a rung 23 GB, they do not fit together (the box swapped once) | `parser` 42 and `scopes` = #1140 (mechanism 6) at every landing, on the server | **#1127** (the late `collect_classes` route runs the two synthesis passes; 1 review round), **A9** (`Reach`, `qualified_name_per_component`, `fill_strips_nested` + dead `in_filled` retired: 0 diffs / 1480 unit + 306 std `KEYS=all` captures; 2 rounds), **B8** (`make_temp_slot`/`commit_temp` + `TempSpec`, `decay` refuses a by-address class at 9 built-in positions, memberwise seed exempt — `AssignRhs bad 1489 → 222`; 2 rounds: round 1 REJECT on the subscript-index arm trapping `Box<int>::operator[](const Key&)`), **#1128** (ctor selection models [over.ics.rank]/3.2.3 with the constraint gate through the one `evaluate_constraint`; B6's mem-init refusal gone; 2 rounds: round 1 REJECT — a constrained template crowned without its requires-clause). Every fix Opus (fix agent + reviewer with shape-targeted probes in the launch prompt), 2–3 concurrent at Mac load < 6 | #1147 #1148 (from the #1127 review), **#1149** LANDED (e747a602: `ConsumerKind::ThrowObject` through the funnel + ONE refcounted exception object per activation in the interpreter, destroyed at the last holder — the first fix agent died on an API 500 and a fresh one resumed from its diff; 2 review rounds, round 1 found the `exception_ptr` opt-out leak; 28 probes = clang; filed #1155 #1156 #1157), #1150 (conversion operators not applied at built-in positions), #1151 (`map<K, unique_ptr<V>>::operator[]` traps), #1152 (fail-open `evaluate_constraint`), #1153 (trailing requires-clause on a ctor template dropped by the parser), #1154 (no-ctor exit bare-initialises silently) |
| 09-04 night (owner: «ночной прогон, 8 часов»; Opus night mode: 3 fix slots at Mac load < 7, Opus reviewers with shape-targeted probes, the server as ONE job queue `/root/queue/*.job` run by `remote-runner.sh` — gate then ladder per job, never two heavy jobs at once) | 07c4d061 → HEAD (landed: #1155+#1156 f7d99a9f, A9b `DefaultsAt` e7f5c41d, the decline flip + #1158 #1160 #1161 a77a9883, #1157 5a17608a, A6 74fac384, #1129 6c189303) | every landing: unit / FULL std / sweep (compiler.cpp TIMEOUT re-run alone each time) / `parser` 42 / `scopes` = #1140 on the server; lessons: a hub push MID-JOB makes the next step `BASE-MISMATCH` (jobs now read `EXPECT` from the hub before EACH step and I push only between jobs), `pkill -f` self-kill again (a pattern that appears in the same command line — the kill of one job killed the next), a killed job leaves the runner to start the next one INSIDE the kill sequence (kill the job bash first, then its children, never `remote-(gate|ladder)` patterns while another job may start) | rc=0 at every landing: 795 / 68 198 / 509 at e7f5c41d (A9b: histogram identical, +27 functions = #1155's interpreter containers) → **851 / 68 200 / 564** at a77a9883 (the decline flip: +54 = ONE new loud reason `initializer of unique_ptr<…>: no callable copy constructor` in the 3 dead `const T&` bodies of `std::vector` × 18 move-only element types, +3 `call target unresolved` = the patch's own new lower_collect.cpp calls at the pre-existing self-interp gap, `<untyped>.push_back` −1) → **852 / 68 205 / 564** at 5a17608a (#1157: +1 = its own changed `pick_constructor_by_types` call, 4 → 5 args) | `parser` 42 and `scopes` = #1140 at every landing; rungs p1–p7 = 42 for A6 locally | **#1155 #1156** (holder count = the one lifetime authority; `bits_moved`/`HandlerExc`/`pending_rethrow_obj_` gone; 1 round ACCEPT), **A9b** (`DefaultsAt` retired at 0 diffs / 1492 unit + 230 std + a reviewer's disjoint 397-file std A/B with the retired gates re-instrumented to prove the 0 is not vacuous; `FillGap` measured and STOPPED per the owner's rule — 23 captures move, two real key moves that look like an improvement: an owner's call), **the decline flip** (`decline_unconstructible` retired; 3 rounds, each REJECT a valid program the wider synthesis trapped, each fixed at the ROOT: #1158 array-member copy without a default ctor, #1160 aggregate-ness ignores implicit ctors, #1161 a counted loop above the unroll bound; census `VarDeclInit bad 206 → 5`), **#1157** (`nullptr` binds a `nullptr_t`-alias ctor param on a null-constant BIT; the #801 explicit hatch dropped; 2 rounds), **A6 #1037** (74fac384: IR class names fully qualified through the one `spell_owner_class_prefix`; 121 `Class::name` reads audited, 18 migrated to identity / the new `Class::leaf`; 4 goldens re-blessed as pure qualification; 2 rounds — round 1 dropped a namespace-scoped base mem-init silently), **#1129** (6c189303: the mem-init entry passes the initializer expression; [expr.ref]/6 under a lowerer-supplied `MemberProof`; the const veto in both routes; `ir::Field::is_const`; 4 rounds). Pattern of the night: 13 review rounds over 6 patches, 6 REJECTs, every one a valid program (42 on clang AND on the prefix) that the widening trapped — the reviewers' shape-targeted probes are the gate, and every REJECT was fixed at the root, none parked | #1158 #1159 #1160 #1161 #1162 #1163 #1164 #1165 #1166 #1167 #1168 #1169 #1170 #1171 (14, all from reviews and agent reports; #1171 is a silent-corruption class: `is_const_qualified_type` does not peel a typedef'd const) |
| 09-05 night (owner: «только правильный вариант C», 10 h from 02:39; the dependent-declarations design `docs/design/consolidation/instance-aliases.md` written at the start: the 08-30 diagnosis was half wrong — instances own their alias decls, what was missing is `Declaration::is_dependent` flowing through declarations and pins crossing the template boundary; 3 Opus fix slots, Opus reviewers with shape probes, the server as one job queue, every step gated + laddered with the TWO-NUMBER ladder) | 9b9398d6 → 8eedc5f4 (+ C-3 pending) | 198/198 on every job (compiler.cpp's standing TIMEOUT re-run alone on two) | **866 = 797 concrete + 69 dependent** baseline (#1179, 68 328 / 573) → C-1a 840 = 801 + 39 (round 1 read 845 = 806 + 39 with 9 LOST lookups hidden inside falling per-TU totals — the #1182 guard fixed it; rule: compare the concrete bucket BY FUNCTION) → C-2 828 = 792 + 36 → C-1b + C-3b 829 = 793 + 36 (+1 = C-3b's own call at a pre-existing gap); #1173 neutral; whole-program, dependent-key bodies are 8 % of the ladder, not the ~93 % the C4 notes assumed | `parser` 42 on every job; `scopes` rc=1 at mechanism 6 (#1140) unchanged | #1179 #1067 #1182 #1066 #1186 #1173 (+ #1175 #1176 with C-3) | #1180 #1181 #1183 #1184 #1185 #1187 #1188 #1189 #1190 (#1181 a deleted dtor diagnosed nowhere; #1184 a Cleanup armed before construction — the #1174/#1163 mechanism; #1189 unfoldable per-instance initialisers file bare-name keys silently) |
| 09-05/06 night 3 (owner: «стартуем ночь сейчас, сервер доступен», 10 h from 23:12; the dependent-declarations family to its FLOOR: SCOPE 2 retired by measurement, the #854 gate an ARMED assertion) | e1f6092b → 08dc2c7a (6 commits: #1192 f3379b91, #1201 f2ca3ff6, #1191 4f62178c, C-5a 4e1df37e, a dead-code cleanup, docs) | 198/198 on the server at every landing | rc=0 at every landing; 822 = 786 concrete + 36 dependent at e1f6092b → 760 = 724 + 36 with #1192 (round 1 read 770 with TEN real gains hidden in the falling total — the per-function judge is the rule) → **720 = 720 + 0** with #1201 (`dependent` reads 0 by construction, 116 decoy bodies gone) → #1191 neutral → C-5a +5 own code → **725 = 725 + 0** (68 507 / 453) at 4e1df37e — concrete −61 over the night, `dependent` gone by construction | parser 42 at every landing; `scopes` rc=1 at #1140, unchanged since 08-30 — the queue now | #1191 #1192 #1201 (C-5a landed, #1193 open for C-5b) | #1201–#1214 (#1203 decltype args as `auto` HIGH; #1205 char[N] member from a literal HIGH; #1202 the arm masks an `is_dependent` gap) |
| 09-06 day (owner: «дневной прогон на 3 часа, сервер недоступен», 12:52 → 15:50; LOCAL gates, the Mac's 24 GB fit no rung/ladder) | dbe40cb3 → cbc2435d (4 commits: #1209 bcaf116f, #1205 b2c9d3f3, #1217 4e00cbdf, #1140 cbc2435d) | samples only (per patch 4–5 TUs, one overload.cpp TIMEOUT re-run alone clean) | — (UNLADDERED, all four) | — (the rung needs 23 GB; #1140 = its mechanism 6 reproduced in ONE TU and fixed at the receiver contracts — the next mechanism is unknown until the server runs it) | #1140 #1205 #1209 #1217 | #1215–#1223 (#1217 conversion op to a template-id HIGH — fixed same day; #1220 explicit conversion at copy-init; #1221 reference-returning conversion; #1223 the fourth conversion-name speller) |
| 09-06 wave (owner: «сделал пуш. сервер доступен. запускаем волну на 6 часов», 15:37 → ~21:40) | 42220136 → 5c6106a8 (#1202 5dbb909b (two scope-construction gaps; ladder 727 identical), #1215 1e87ee52 (a parser root: `T*&` outside parameter lists; round 2 for the for-header; ladder neutral), #1203 7c986fc8 (ONE `infer_decltype_type`; the `<expr>` collision behind it → #1228; ladder +1 own code), tools/ladder-judge.py 5c6106a8) | 198/198 at every landing | 727 = 727 + 0 at 42220136 (the day-run landings judged clean; +2 = the cleanup exposing #1235/#1238); The last laddered head is 7c986fc8's job: 728 = 728 + 0. #1231 (reviewed ACCEPT-WITH-NOTES) was REJECTED by its ladder — 716 = 716 + 0 but six Preprocessor functions gain `method not found` at every `synthetic_lexeme_storage_.emplace_back(…)` — and its server job advanced the `scopes` rung PAST mechanism 7 to teardown (mechanism 8: `~SymbolTable` → `~vector<const Declaration*>` `FieldAccess parent is not a struct value`). | parser 42; `scopes` PASSED mechanism 6 (#1140), now at mechanism 7 = #1231 (fixed, pending) | #1202 5dbb909b (two scope-construction gaps; ladder 727 identical), #1215 1e87ee52 (a parser root: `T*&` outside parameter lists; round 2 for the for-header; ladder neutral), #1203 7c986fc8 (ONE `infer_decltype_type`; the `<expr>` collision behind it → #1228; ladder +1 own code), tools/ladder-judge.py 5c6106a8 | #1225–#1242 (#1227 `T&&` keyed as `T&` HIGH; #1228 `<expr>` keys HIGH; #1235 qualified call through an unrelated twin HIGH; #1238 the by-name callee rescue HIGH; #1231 mechanism 7 HIGH) |
| 09-08 day (owner: «стартуем следующий прогон на 8 часов», 13:02 → 21:02, server UP, disk 100 % (root reserve)) | **342 → 336 (comboG) → 322 (comboH) → 324 = 324 + 0 (comboI, the +2 named) at 9297f7e1** (342 at the day's start, bb35592c); unit 2261/0/4, FULL std 889/0/2, sweep 198/198, parser 42, scopes 42 | **#1306 + #1307** 47ae4195 (Fable: the two speller DRIFTs were ONE contract gap — `peel_under` gated on `Pos`, cb105's literal rule is a PATH rule and an ARG position peels under every contract; the engine's `DecltypeExpr` arm spells `decltype(<lambda>)` from the closure name; two behavioural pins the review found — `h.template as<value_type>()` and `BL::sget()` through an alias of the instance), **#1311** 5fa99056 (`std::function<std::string()>` parsed as a CALL in a type slot — the resolver applies [temp.arg]/3 type-id-wins on a niladic call whose head is a type; the issue's local-class theory did not reproduce; lands the effect #1228 held back, the C5 hole being #1245), **#1303 + #1164** 3273880a (`alias_target_type` had no `decltype(nullptr)` terminator — `nullptr_t` overloads were never viable, `p == nullptr` on a unique_ptr was a built-in compare over `operator bool`), **#1302** 89bb950b (the member-template INSTANCE arms and the `DeclModifierList` free-function arm walk their bodies through #1292's ONE helper); ladder **342 → 336 = 336 + 0**, 0 non-lambda functions gaining, closures none higher; **#1300** 79c8265a (round 2: THREE registration-order walkers — `flatten_class_fields`, `flatten_class_methods`, `build_vtables` — on ONE `bases_first_order`; `dynamic_method_lookup` ties by owner ancestry; round 1 lost a middle-class virtual override), **#1259** ba612358 (the injected-class-name in TYPE positions answered from the instance's class scope — C2 gap 1 of #1283, `(Returns (Reference ?))` → `(Reference (Struct V<double>))`), **#1245** 2da974c6 (the C5 base-slot gate asks the RIGHT type: ONE predicate at both consumers, a hard refusal; the hole was pre-existing with any typed unrelated class; round 2 reads conversion-function templates off `ast_back`), **#1251** a8f294e3 (round 2: the NSDMI il leg per object through the block-scope builder; `at_global_scope` retired from `select_il_ctor` and two builder gates), **#1290 + #1285** 7a23b4e3 (ONE `build_brace_list_for_param` lifted from `lower_call_args`, asked by the operator-call arms and the aggregate-LHS `Assign` arm); ladder **336 → 322 = 322 + 0**, 0 non-lambda functions gaining, closures 108 → 100; comboI = **#1321** eb269463 (parser: `InitListRule`'s look-behind accepted only `=` — now the one `is_assign_punct` list, so `p += {10, 20}` folds), **#1312** bbcf35c3 (`lower_type_impl`'s alias chase never set `req.tu`, so two TUs' same-named unnamed-namespace aliases resolved to the FIRST TU's — `Box<__lambda_1>` built with `(Field f (Struct __lambda_0))`; ONE statement), **#1309** 092967a2 (five review rounds: two source-order picks — `try_instantiate_ctor_template` pass 1 and the #1238 by-name rescue's first-viable — now an [over.ics.rank]/3.2.3 stable sort whose +1 is an ALLOWLIST of provably non-const rvalues, and the rescue's multi-viable set through `repick_method_by_score`), **#1314** 0f56c017 (`nullptr_t` → `Pointer(Void)`; `ctor_param_score`'s nullptr_t recognition hoisted out of the `!pt` fallback), **#1316** 1da854d2 (a C-cast over a braced functional cast `(void)L{}` — `brace-construct-expr`'s `ok_prev` arm for a pending C-cast prefix, guarded for placement new; the shared predicate `paren_group_may_start_cast` deduplicated from two copies; the headline `(void)f();` never reproduced), and the std/atomic `__atomic_ref_arith` restore 9297f7e1 (the #1300 follow-up); ladder **322 → 324 = 324 + 0** — the +2 are #1309's OWN comparator lambda taking the local `Pass1Candidate` by reference (`(Reference ?).score`, the pre-existing #1296 gap), 0 pre-existing functions gaining. | the speller DRIFTs (#1306/#1307) fixed at the contract level; #1311's root was a parser/resolver gap (`std::function<std::string()>` parsed as a call); grandparent template-base members (#1300, three registration-order walkers); `p == nullptr` on a unique_ptr (#1303); C5 base-slot refusal (#1245); NSDMI il per object (#1251); brace lists at assignment (#1290/#1285); injected-class-name type positions (#1259, C2 gap 1) |
| 09-09/10 night (crashed at 1 h) + 09-10 day run (5 h; owner: «запускаем прогон на 5 часов, сервер доступен») | 2dc67335 → c7091e4c (#1391, #1392, #1397, #1380 half, #1390, #1398 (A), #1394 — one chain, jobs 950 / 960) | 198/198 at both jobs (sixteen load TIMEOUTs on job 950 re-run alone by the gate under the owner's LLM job) | ladder **304 → 291 = 291 + 0** (job 950, five fixes, 0 pre-existing functions gaining, closures 83 → 70) → **292 = 179 concrete + 113 dead at c7091e4c** (job 960: #1398 (A)'s `[temp.inst]/3-dead` bucket now splits the never-called copy members of move-only instances from REACHABLE debt; +1 closure = #1394's own lambda); unit 2362/0/4, FULL std 895/0/2 | parser / scopes 42 at both jobs (parser 1072 s on job 950 under load, 337 s on 960) | seven fixes each through Opus review rounds (six REJECTs fixed at the root: a crutch validator, an eager-instantiation false verdict, a by-value copy assignment, a functional-cast fold, a comma / prefix-`++` category, a body-index that was not a fact); the judge's name parse fixed — stricter | #1399–#1411 |
| 09-10/11 night (owner: «поручаем opus … полностью закрыть консолидацию и удалить временный файл с трекингом», 10 h from 22:10; commits allowed, no GitHub push) | c970e31b → 7fc1c79f (18 commits: C2 gaps 4a 4b 4c 4d 4e-pins 4g 4h 4i + stages (b)(c)(d), #1398 (B), #1401, #1362 lower_type half, #1420, #1421, #1411, #1396, #1403+#1407, #1428 — one landing chain, jobs 970 / 980 / 990 / 1020; a fallback chain without #1409 r2 built by cherry-pick when job 1000 trapped) | 198/198 at every job (load TIMEOUTs re-run alone) | ladder **292 = 179 + 113 → 105 = 102 concrete + 3 dead** (5 functions gaining, every one C2 stage (b)'s designed refusal `reference to a type that did not lower: <BuiltinType>&` at a former half-typed `(Reference ?)`: `ArrayTypeRule::apply`, `ArrayPointerDeclRule::apply`, `ArrayPointerParamRule::apply`, `move<auto&>`, `probe_construct` — 0 regressions; closures 69 → 15 with no reason rising; the dead bucket 113 → 3 by #1398 (B); five designed loud refusals at former half-types) | `parser` 42, `scopes` 42 at the landing — the rung TRAPPED on the chain with #1409 r2 (job 1000): #1454, a same-leaf wrong-instance bind, silent on main | C2 CLOSED as a design (docs/design/consolidation.md replaces consolidation-wave.md); #1409 r2 + #1454 parked; reviewed-ready for the next landing: #1459, #1395, #1438-half (the last two on the chain tip) | #1412–#1464 (53) |
| 09-11 day (owner: «запускаем! но без сервера», 7 h; then «запускай с использованием сервера» — one job) | 02526d88 → 22e923ad (24 commits: the night's reviewed-ready #1447 #1438-half #1454 #1459 #1395 #1442, then the C6 families B A C+D F+H G E I J R L+M K + #1472 #1495 #1494 #1481 + two docs) | 198/198 (job 1050) | **105 → 77 = 74 + 3** judged by function: one pre-existing function gaining (`fs_dir_open`, a silent `std::move(<untyped it>)` made loud — #1498, the `it` is `(Local it ?)` on both ladders); closures 15 → 14 | `parser` 42, `scopes` 42 | the untyped census on own src 8033 → 12 (5 of 198 TUs, each site an issue: #1476 #1487 #1493 #1488); the corpus census (33/903 std, 27/1673 unit — #1496) is now C6's stated precondition; every fix Opus fixer + adversarial reviewer, 7 REJECTs fixed at the root; two measurement traps (#1486; a chain binary measured with main's std/) | #1468–#1498 |
| 09-11 evening + night → 09-12 (owner: «возвращаемся к самоинтерпретации, багофикс на 2 часа» + two more waves; server jobs 1060 / 1070 / 1080 / 1100 / 1110) | 2b2ad2f9 → 8126052d (13 commits: #1467-half #1355 #1136 #1498 #1171 C6′-ratchet #1059 #1158 #1008 #1098-pin #1500 #984 #1506) | 198/198 (load TIMEOUTs re-run alone) | **77 → 57 = 54 + 3** judged by function; one named gain (`fs_dir_open`, #1502) + #1158's own closures at the #1487 gap; job 1070 (with #1409 r2 on top) 160 = 157 + 3 → #1467 REOPENED (instance identity across TUs), #1409 parked | `parser` 42, `scopes` 42 at every job | every fix an Opus fixer + adversarial reviewer with hard clocks; 4 REJECTs fixed at the root (#1059 r1, #1494 r1, #1506 r1, K2); the C6′ ratchet (`tools/untyped-ratchet.sh`) lands as the census gate | #1499–#1512 |
| 09-27 → 09-28 waves 3–6 (owner: four waves of «движение к самоинтерпретации», 4 + 6 + 4 + 9 h; server jobs 1310–1450; every fix an Opus fixer + adversarial reviewer, up to 5 rounds) | c9c58d07 → 61f89bc2 (41 commits) | 198/198 at every job | **33 → 21 → 6 → 0 = 0 concrete + 5 dead** at 57fd4cc0 (job 1440), judged by function at every landing; the #1938 `no-body-called` census 3 → 2 | **`resolve` / `instantiate` / `tparser` (wave 4, mechanism 9 #1890), `lower` (wave 5, mechanism 10 #1922), `execute` (wave 6, mechanism 11 #1940 + #1941 + 57fd4cc0) built and PASSING — six rungs, the whole pipeline under cpplet since 57fd4cc0** | #1861 #1862 #1889 #1887 #1542 #1890 #1873 #1922 #1929 #1938 #1939 #1940 #1943 + the basic_ostream hierarchy running (#1515 progress) + 21 wave-3 issues | #1847–#1970 |
| 09-16 day (owner: «сервер недоступен — погнали без него»; LOCAL gates, Opus fixer + reviewer per fix) → 09-23 (owner: «сервер свободен»; server job 1120) | 986b78eb → 36c0d9cc (6 commits: #1319-pin #1505-pin #1124 #1405 #1325 #1516) | 198/198 (no TIMEOUT) | **57 → 47 = 44 + 3** judged by function; 0 pre-existing gaining, 15 sites gone (#1516's lower_collect.cpp closures = the `Node` half of #1467); one named gain = #1516's own sort comparator at the parser gap #1528 | `parser` 42, `scopes` 42 | #1467 attributed to three single-TU roots (#1513 decoy key, #1515 iostream design, #1516) — none cross-TU; #1513 REJECTED by the C6′ ratchet after two accepted reviews (parked branch); #1523 parked (two stalled agents); ratchet 12 → 11 | #1513–#1528 |
| 09-23/24 night (owner: «поручаем opus 5.5 … закрыть консолидацию … 8–9 часов»; no server; 2–3 fixers + reviewers; branch `night-0923-chain`) | d375714f → ada1b00b + docs 7fc6e660 (12 commits, LANDED as main 7fc6e660 on 09-24 after server job 1130: D1052 + its regression fix, #1476, B1050 (+ std/list, forward_list, deque construct in place), #1493 + the namespace-twin pick, #1223 + #1488, #1487, Dtpd (`template_param_*`), #1528, the C6 knob `CPPLET_UNTYPED_STRICT`, c6f1 (regex 1205 → 43, keys 278 → 338 = the pmr correction)) | 198/198 (lower_collect.cpp TIMEOUT 45 s under load, clean alone) | rc=0, **47 → 31 = 28 + 3** (job 1130, judged by function vs the 09-16 ladder: 0 pre-existing functions gaining, 21 sites gone, closures 9 → 3; the five "new sites" = the same reason in the same function at a shifted line) | parser 42 (261 s), scopes 42 (591 s); unit 2556/0/4, FULL std 916/0/2 | own-src NON-EXEMPT untyped **11 → 0** (`tools/untyped-baseline.txt` EMPTY); A / B / D closeout items landed (#1049 #1050 #1052 close at landing); corpus: format family root found (patch parked behind the closure-hoist root #1431), regex 43 left = a parser root; 12 review REJECT/round-2s all fixed at the root or parked; lessons: background Bash SIGTERM at ~10 min truncates a ratchet (nohup only), kill by PID, a shared value-category predicate needs std ranges/algorithm in its gate | #1529–#1578 (50) + the c6f1/c6f2/c6knob follow-ups to file |
| 09-24 day (owner: «сервер твой — добиваем консолидацию»; the night chain landed 09:30 via job 1130, then the C6 corpus wave on `day-0924-chain`, 2–3 Opus fixers + reviewers; 23:36 «вливаем в main … сервер доступен не будет») | 3e8f279b → 18f4296a (11 commits: c6f3, chr #1361, c6f2, c6f4, the c6f1p stack #1079, c6f5, c6f4b + #1619, c6knob2, c6f6 #1606, c6f7) — LANDED on LOCAL gates, then server-gated with the night chain on 09-25 (job 1150 on `3e8f279b..768a8097`) | 198/198 (2 TIMEOUT under load, clean alone) | 32 = 27 + 5 (from 31 = 28 + 3; 0 pre-existing functions gaining; the one gain = a decoy seeded by c6f7 R9, #1714) | corpus census 3523 / 70 → 36 / 19 tests, own-src 0; unit 2617/0/4, 25 std dirs, keys 338/338; 12 REJECTs fixed at the root; lessons: a stalled agent's deliverables are on disk (salvage from the worktree, never resume the fixer), absolute paths in worktree gate scripts | #1579–#1635 (57) |
| 09-24/25 night (owner: «вливаем в main и начинаем ночной прогон багофиксов — 6 часов. сервер доступен не будет»; 2–3 Opus fixers + up to 3 reviewers, branch `night-0924-chain`) | fc2dd80e → 83265bda (6 commits: n2 lambda residue #1649, n3 #1624 #1601 `lookup_visible_at`, n4 #1635 `<=>` class model, n5 #1625 #1612 #1613 #1617 #1633, n1 #1607 enum roots, n6 #1618 deferred request door; n7 #870 landed after the morning's round 3 as b40e17f4) — LANDED on LOCAL gates, then server-gated 09-25 morning: job 1150 (`3e8f279b..768a8097`, with the day chain) + job 1160 (`768a8097..b40e17f4`, n7) | 198/198 both (compiler.cpp + lower_collect.cpp TIMEOUT under load, clean alone) | 32 = 27 + 5 (job 1150: concrete 28 → 27, one attributed decoy gain #1714; job 1160: 27 = 27, 0 gaining); parser 42, scopes 42 | unit 2645/0/4, keys 338/338, ratchet 0 = 0 on the tip; corpus residue 36 → 20 sites; 15 review rounds, 8 REJECTs fixed at the root | #1636–#1659 (24) + the reviews' lists to file |
| 09-25/26 day+night (owner: «как я понимаю — консолидацию мы не закрыли =)» → «давай — пока локально без сервера, поручаем opus всё что можно»; server unavailable; branch `c6close-chain`) | 07dc0091 (c1 #1620, c3 #657-residue, c2 #782, c6 #1657, c4 diagnostics, c5 #1648, c3b std/atomic) → e138773e (c9 #1680, c7 #1716, the C6 ARMING commit f6b59793, c8 #1735 in seven rounds) — LANDED on LOCAL gates; the server job over `cf90d0f8..e138773e` with the ladder + rungs is OWED (c3 +45 keys, c1 speller arm, c5 enum names, c7 lookup, c8 the body-drop walker) | 198/198 (compiler.cpp + lower_collect.cpp TIMEOUT under load, clean alone 8 / 3) | not laddered (owed) | unit 2677/0/4 plain AND under CPPLET_UNTYPED_STRICT=1, FULL std 928/0/2 both ways, keys 338/338, ratchet 0 = 0, the 19 corpus residue rows all 0 → **C6 ARMED**; 27 review rounds, 14 REJECTs fixed at the root | #1714–#1772 (59) + 5 comments |
| 09-08/09 night (owner: «тогда стартуем… лимит по времени — 10 часов», 21:47 → 07:47, the server mine from ~00:47; "finish the consolidation": two batches — job 900 on main, then a LANDING CHAIN of reviewed commits gated as jobs 920 / 940) | 34ceca71 → bce84095 (#1313 79a5cc7f, C-5b a 4d7c248d, #992 33e3467d, #991 797d70b8, #1058+#1315 3594d894, #1228 ffe84749, A9e 303581f0, #1283 gap 2 7530c0f3, #1296 aa048f52, #1339 bce84095) → 7f247f20 (the chain: #1337+#1338, #1147, #1350, C-5b b, #1341, #1346, #1368, #1375, #1347, #1367, #1381, #1385, #1370+#1384) | 198/198 at both jobs (every TIMEOUT re-run alone; job 910's two REFUSALS were real — #1368's operator report on a mis-pinned deleted `operator=`, #1380 — parked) | ladder **324 → 254 = 254 + 0 at bce84095** (job 900, 0 pre-existing functions gaining; closures +3 = #1313's own environment lambdas) → **305 = 305 + 0 on the chain** (job 920: 24 pre-existing functions GAIN, all `no callable copy constructor` in never-called copy members of move-only instances = #1337's designed silent → loud conversion at #1398's eager-instantiation gap; closures +7 = #1337's own lambda at #1397) → **304 = 304 + 0 at 7f247f20** (job 940: one gain = #1385's own `same_canonical_type`); unit 2286/0/4 → 2321/0/4 at 7f247f20, FULL std 890/0/2 → 894/0/2 at 7f247f20 | parser 42 and scopes 42 at jobs 900, 920, 940; the scopes rung TRAPPED on the chain at job 910 (`try_match` → `optional<Match>`, #1381 — fixed in 48 min: the rung caught a regression no suite showed) | the interim assessment's residue list worked as fixes; C2 (b)(c)(d) measured and PARKED (#1283); the B assignment leg designed (ownership.md step 9) and its three holes closed (#1337 #1338 #1339) | #1337–#1398 |
| 09-07/08 night (owner: «можно запускать ночной прогон. лимит по времени 8 часов», 22:08 → 06:08, server UP but shared with the owner's jobs from ~01:00; three combined jobs D / E / F) | e1697715 → 65bced2d (C2a 84739f3c, #877 61b279af, #1241p1 f7ccecd0, #1278 4a532168, #1265 a1edbfd0, #1282 58f15ad4, #1280 a4052fae, #1292 42aad70c, #1284 3d64c2a4, #1246 map 3376f3c7, #1279+#1270 65bced2d) | 198/198 at every landing (every TIMEOUT re-run alone; 13 TIMEOUTs on comboE = the shared server) | ladder **360 → 342 = 342 + 0 at 65bced2d** (610 at the night's start; comboD 424, comboE 360, comboF 342), 0 pre-existing functions gaining; the +1 is `DumpGuard::~DumpGuard`, a local class's destructor #1292 collects for the FIRST time, at the pre-existing gap "a local class's member body cannot see a file-scope global" (#1311); closures by reason multiset none higher; unit 2210/0/4, FULL std 888/0/2, sweep 198/198 (every TIMEOUT re-run alone), parser 42, scopes 42 | parser 42 and scopes 42 at every job (the parser rung 634 s on comboE = load) | the residue census of the 610 attributed to roots before briefing: `stderr` 180 → #877, `unsupported statement kind` 51 → #1282, `(Reference ?).begin/.end` 18 + `std::move(cd)` 11 → #1280, `p_` 18 → #1284; #1281 (header sites attributed to the TU); the C2 experiment → #1283 | #1280–#1310 |
| 09-07 night (owner: «стартуем ночь - 8 часов лимит», 00:44 → 08:44, server UP; the queue drained with COMBINED jobs, four waves of Opus fixes) | b6ef6559 → 7c66733a (15 issues landed; the `scopes` rung PASSED — mechanism 8 = #1243 an NSDMI brace list skipping [over.match.list] phase 1; unit 2191/0/4, FULL std 878/0/2, sweep 198/198, parser 42, scopes 42 on comboC's gate = the final main) | FINAL measurement = comboC's ladder at 0f240008 + comboC' = the landed main 7c66733a: **610 = 610 + 0 / 69 422 functions / 387 with Placeholders** (728 at #1203's ladder the night began from; the chain 728 → 646 (#1235 alone) / 673 (#1238 alone) / 727 (#1225 alone) → 622 (comboA) → 636 (comboB, no comboA) → 610), every gain of every combination attributed by function: #1227's and #1228's own traces at the `stderr` gap, #1228's refusals (`std::move(g_frame_dump)` over a `std::function`, a variant visitor lambda), #1227's `construct<path, string&>` filed apart over a pre-existing gap, #1231 r2's two `unordered_map<…, unique_ptr>` instances (gone with #1246), #1241's `[rescue-stat]` trace, and #1271's loud refusal on five of cpplet's own one-element brace lists (`{sv}` on `string_view` / `vector<string_view>` in preprocessor.cpp:1722, adl.cpp:34, overload.cpp:161/244, resolver.cpp:30 — lowered positionally and silently before; #1278). Gates of the final main: unit 2191/0/4, FULL std 878/0/2, sweep 198/198, parser rung 42, **scopes rung 42**. |
| 08-29 day run (Fable-only, sequential) | e339c28b → aef526c6 (13 commits incl. 3 docs, 09:26 → 13:08, 6 h limit) | 198/198 at every landing (sweep + timed-out TUs re-run alone: compiler.cpp, bind_callsites.cpp, lower_class_init.cpp each hit the 45 s wall once and were clean alone) | rc=0, **791** (67 282 / 504) after A2 — neutral; **796** (67 287 / 505) at 48433187 after #1092 #1101 #1089 #1095 — +5, no new reason (`TokenPunct` 16 → 17, the rest below the top 12); no `declared but not defined` ctor in whole-program mode, as #1095 claimed | rungs not re-run (no key/ownership step besides A2, whose ladder was neutral); unit 1932 → 1939, full std 868 → 869, green at every landing (5 server gates on gate-b, ladders on gate-c) | **A2** of #1049 (the scope-walk speller IS the engine under `scope_walk_path()`, −262 LOC, byte-identical on 118 dump tests / 1288 of 1289 tree_interp / 187 std / 9 TUs); #1092 r2 (the ONE ctor selector for globals/NSDMIs, the #1095 guard inside it); **#1101** (`new T(x)` with a body-less `= default` copy ctor copied nothing — `vector<string_view>::push_back` stored empty views; found while chasing #1089); **#1089** (the callsite-binding pass memoised a BLIND operator pick — round 2 after a REJECT that found the #788 same-class branch bitwise-assigning `std::string`); **#1095** (a declared-only cross-TU ctor sent the var-decl into the aggregate route, which assigned arguments to fields POSITIONALLY — the "decoy" was never a key). Every landing: fresh-Fable adversarial review (7 rounds, 2 REJECTs) + gate + sweep | #1098–#1109 (12 filed, 9 from reviewers); #1104 landed as the qualified-type validator only — the object-of-incomplete-class half was REJECTED twice (a bare-named primary through a class-scope alias with a defaulted template arg; a member class of a class template defined out of line) and is #1109; the argument-route explicit-ctor report is RE-ARMED (#1107): with #1089 and #1095 fixed, the fully armed sweep on a4d09141+#1095 was 198/198 clean, the mechanism (`explicit_report_suppressed_` + 8 operator-path guards) is deleted and the 3 pins run again; #1104 (the reviewer's `out += sv` trap) turned out to be an UNDECLARED qualified type (`std::string_view` without `<string_view>`) and an object of an incomplete class, both undiagnosed — two one-sided validators added |
| 08-29 evening run (+2 h, same mode) | 1242fc2f → 7f6f1a2f (7 fixes + docs, 20:10 → 21:30 by `date`) | 198/198 (r3 sweep 198; r4 sweep 197 + compiler.cpp re-run alone: rc=0, 308 Placeholders, +0/−0) | not re-laddered: every landing is a diagnostic on a shape whole-program lowering never sees (definitions merged) and the sweeps are clean | rungs not re-run | **#1106 routes 3–4** (ed6a33b0: ONE `ctor_is_declared_only` predicate + reason speller in callable_select replaces three hand-rolled copies; `lower_class_construct` and the ctor mem-init prologue report a declared-only ctor instead of positional field writes; `hard_placeholder` (`int_value == 1`) survives the two zero-fill drop sites — without it the NSDMI route went from positional to SILENT ZERO); **#1102** (72dcf322: `start_new_ctor` traps on a declared-only callee — unreachable on the healthy compiler, proven on a mutant with both route-2 guards off); **#1111** (d697e35b: the FIFTH route, a declared-only BASE ctor in the mem-init prologue — found by the routes 3–4 review); **#1112** (ce9f2276: a base mem-initializer spelled with the injected-class-name `TB(5, 6)` or a qualified name `ns::B(3, 4)` was never matched and silently DROPPED on VALID programs — found by the #1111 review); **#1113 route 1** (5de36840: a declared-only delegation target) and its DELETED twin (7f6f1a2f: a deleted ctor picked by a delegating / base mem-initializer, incl. an implicitly reached deleted default base ctor — no std class hits it). Reviews: fresh Fable, ACCEPT-WITH-NOTES twice (r3 finding: a ctor-TEMPLATE instance defined out of line read as declared-only — its reason now names #1110; r4 note: hedge that text for a never-defined template) | #1110 (ctor-template out-of-line definition never binds to the instance — mem-init SEGFAULTed on the pre-#1106 binary), #1111 (fixed the same evening), #1112 (a base mem-initializer spelled with the injected-class-name of a template base or a qualified name is NOT matched and silently dropped on VALID programs), #1113 (delegating-target — fixed — / inherited-ctor / base-ctor-template / ctor-template-target / deleted-target routes still silent), #1114 (`A<int>::A(12)` and a class-nested template base still unmatched; `TB(1, 2)` under a dependent base is a new leniency), #1115 (a field named like a type alias traps on member access), #1116 (`pick_constructor` ranks a deleted copy ctor above a forwarding ctor template for an lvalue — a REJECTS-VALID at the C8 route). Lesson: a scripted edit landing in the same second as a build left `lower_call.o` stale — `touch` after scripted edits, and A/B a worktree binary against main's when a probe disagrees |
| 08-28/29 consolidation night | 8ca77ba8 → f65eb386 (45 commits incl. 4 docs, 19:00 → 05:55, 12 h limit) | 198/198 (2 new TUs) | rc=0, **791** (67 281 / 504) at 0a0a9e20 — from 895 / 594 at the start; the big step is #1036 (identity-mapping instances refused, −130 at 19b0c2ad); the instruments added +15 `stderr` (corpus growth), the ownership/selector fixes added nothing; two intermediate ladders aborted on the #1089/#1095 self-interp rejections | `parser` = 42 and `scopes` at #1041 after every A/B/C step (4 measurements each); unit 1867 → 1902 tests, full std 862 → 868, green at every landing (28 server gates on three gate dirs) | milestone #1 steps: B1+C0 A7 D5+D2 A1 D1 C1 B2 D8 D4 A5 (instruments + hoists, all byte-identical by an adversarial reviewer on a true same-base prefix); bypass/gap issues #1044 #1045 #1046 #1047 #1048 #1039 #1042 #1017(=D6) #1054 #1057 #1053; C3 #997 #1036 #1032; selector #1062 #1071 #1086 #1091 #1069(gap 1); parser #1055 #1064 #1075 #1016; semantics #1063 #1065; two self-interp REJECTS-VALID found by the sweep and mitigated the same night (#1056 B1's own TU, #1089 + #1095 the #1062/#1071 explicit report) — 26 issues closed (+#1085) | #1053–#1097 (45 filed; #1056 #1057 #1058 #1066 #1067 #1079 #1089 #1090 #1095 attached to the milestone); parked with handoffs: #1092 (REJECT r1), #1069 gap 2 (#1087 #1088) |

**Root-cause families.** Four recur across the whole history, and none of them
is "a missing feature".
*Parser gaps masquerading as semantics bugs* — #927 (a pure-specifier let
`binary-op` fold `(N& r) = 0` into an expression, making the entire rule
pipeline unreachable), #933 (`static vector<int> g(3,7);` fell between
`arg-list` and `param-list`), #947 (`int f(int (&a)[3]);` froze into a
VarDecl, turning a member function into a data member), #978. The symptom
always surfaced two phases downstream.
*Sticky decisions on late class-template instances* — instances born after the
pass that would have resolved them: #854 (a merge-only PHANTOM instance with
an un-substituted `Iter`), #855 (instances created at lowering time never got
a resolve pass), #876 (`evaluate_if_constexpr` ran only in the INST segment),
#926 (a callee qualified by a specialization bound to itself).
*Brace-form flattening* — every spelling of list-initialisation that did not
route through `select_il_ctor`: #865, #932, #872, #958/#959, and the two
silent ones #881 and #882 that no gate the project runs can see.
*CB-era workarounds outliving their reason* — CB-178's `is_pack` marker
(#933), CB-49's `ctor_param_score` "different classes" rule (#937/#940),
CB-183.d's un-peeled reference gate (#936), CB-56's rescue branch (#947).
A fifth, method rather than mechanism: **one predicate, N hand-written
copies** — #924 (four), #928 (seven), #932 (three), #934 (one arm of several),
#946 (the third canonical speller) — where a fix to one copy is invisible to
the rest.
