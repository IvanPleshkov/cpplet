# The memory milestone (2026-09-26 →)

**Owner's framing (2026-09-26):** «clang'у нужно совсем немного, чтобы собрать
этот проект… закон Парето сработает на полную: срезать первые десятки
гигабайт будет нетрудно, а бороться за каждый последний мегабайт на данном
этапе не стоит.» The goal is not a small compiler; it is a compiler whose
whole-program self-compilation (`tools/self-interp-ladder.sh`, ~39 GB and
~50 min on the server on 2026-09-03) fits the 24 GB laptop, and whose
per-TU footprint is within an order of magnitude of clang's, so that the
self-interpretation rungs stop being bounded by memory before they are
bounded by correctness. Cut the tens of gigabytes; leave the megabytes.

## 1. Instruments

- **`CPPLET_PHASE_TIMING=1`** now prints, beside every pass's time,
  `rss=` (the process's resident set after the pass), `peak=` (the
  getrusage high-water mark) and `nodes=` (AST nodes alive — a one-byte
  `NodeLiveTicket` member of `Node` keeps the count exact). A pass whose
  `rss` jump the next pass does not give back is a pass that RETAINS;
  the `peak` column names the pass the run tops out in. The OS queries
  have no std/ counterpart and cpplet compiles its own src/, so they are
  guarded by the predefined macro **`__cpplet__`** (b03f7c64 — the first
  version broke the self-interpretation of compiler.cpp at the validate
  gate).
- **The `[nodes]` census** at the end of the pipeline (e615f352): what is
  alive, split into reachable-from-root / instance trees / instance args /
  retired / symbol-table synth / key-hook-owned / unaccounted, plus the top
  reachable kinds. "Alive minus reachable" is what caches and registries
  hold — the question a heap profiler cannot answer, because the OWNER of a
  retained allocation is not in its allocation stack.
- **heaptrack on the server** (installed 2026-09-26; `/root/mem-tree` is a
  clone of the hub built with `-O2 -g -fno-omit-frame-pointer`):
  `heaptrack ./cpplet --dump-tree-ir -I std -I src src/compiler.cpp`, then
  `heaptrack_print -F peak.flame --flamegraph-cost-type peak` and aggregate
  the stacks by the outermost pipeline entry and by the allocated object
  class (the one-off script is in run/local/cw/night-0924-log.md's entries
  for 09-26). The binary the gate builds (`make -j16`, no `-g`) profiles
  without symbols — useless.
- `sizeof` of the node structs: a five-line program compiled with
  `clang++ -std=c++17 -Isrc`.

## 2. The first measurement (main b03f7c64, one TU: src/compiler.cpp)

| | cpplet | clang -O0 |
|---|---|---|
| peak RSS | 6.9 GB | 177 MB |
| wall time | 34 s | 0.7 s |

Where the peak was (heaptrack, 5.06 GB heap peak): **91 % AST nodes**
(33.3 M `make_unique<Node>` calls, mostly `substitute::walk` instance
copies); IR nodes 179 MB; scopes / declarations 26 MB; tokens 32 MB.
By pipeline entry: 75 % allocated under `resolve_overloads`, 13 % under
`instantiate_all`, 6 % `lower_to_ir`, 4 % the parse.

By pass (`rss=` deltas): parse 436 MB; `instantiate_all` +836 MB; then SIX
`resolve_overloads` rounds (initial, #chain, #chain2, #chain3, #chain32,
#2) each ~4.6 s and each **+810 MB never released** = 4.9 of the 6.0 GB;
`lower_to_ir` +162 MB.

By count (the `[nodes]` census): **4 254 482 nodes alive, 185 595
reachable from the root**, 580 626 in 2 092 instance trees, 27 K instance
args — and **3 452 019 (81 %) in `InstanceLookupCtx::owned`**, the
`std::deque<NodePtr>` behind the canonical engine's `InstanceLookupScope`
callbacks in `run_pipeline`: every alias reduction asked for during a key
spelling was kept for the whole run so the `const Node*` handed back to the
speller stayed valid — 2.45 M entries, +547 K nodes per resolve round,
the same arguments reduced again in every round.

By size: `sizeof(Node)` = **1088** = `NodePayload` 168 + `ChildList` 896,
of which `std::array<std::uint32_t, 192> kind_count_` = 768 bytes in EVERY
node, leaves included — a per-child-list histogram of child kinds whose
only reader was the maintenance of the 24-byte `kind_present_` mask (the
parser driver's rule-skip filter) under removal.

## 3. The cuts

Each cut is one mechanism at its root, measured on the same TU with both
binaries, gated on byte-identical `--dump-ast` / `--dump-tree-ir` /
`--dump-symbols`, the unit suite, the touched std dirs, keys.in 338/338 and
the self-interpretation of the touched TUs; a lifetime change also runs
under ASAN. Landing rule for the milestone: **no dump byte changes** — a
memory cut that changes a dump is a semantic change in disguise and goes
back to its author.

| cut | mechanism | compiler.cpp peak | nodes alive | status |
|---|---|---|---|---|
| mem1 be44968e | `kind_count_` lazily allocated: built at the first removal from a list with > 64 children, a `memchr` re-check below; `sizeof(Node)` 1088 → **328** | 4223 → 1872 MB (fixer's paired run) | — | LANDED 09-26 (review: 1.2 M-op fuzz of the mask invariant, rule firing counts identical; the parser rung is the server gate's) |
| mem2 391dc38f | the engine's callbacks return OWNING trees; an RAII `SpellEntry` at `spell_impl` / `spell_arg_via_hook` releases everything pushed during the outermost entry; `release_instance_lookup_pass()` at every pass start takes the rest; `InstanceLookupCtx::owned` deleted | 6140 → **1629 MB**, resolve rounds flat | 4.25 M → **802 K** | LANDED 09-26 (review: no pointer outlives its release; ASAN clean on 150 alias-heavy tests with their .args) |
| **both** | | **6.9 GB → 696 MB** (`peak=` on src/compiler.cpp, main be44968e) — 10× | **804 K** | server job 1180: whole-program 38.1 → 19.9 GB |
| mem3 ab6844b4 | `--program`: each TU is merged as soon as it is parsed and its tree freed (the ODR verdict reads records, never trees; `merge_into` drops by "first observing TU"; the alias representative is moved, not dropped) — the 198 parse trees were the whole-program peak | 25 TUs: 2165 → 1533 MB; **198 TUs: 19.9 → 12.2 GB** (job 1200; peak now in lower_to_ir#2) | live nodes flat during the parse | LANDED 09-26 (review: 252 + 96 + 558 runs over 6 argv orders, 0 diffs, 0 ASAN) |
| mem5 3ea0a3b5 | a popped source's `PreprocessingToken` vector is freed at its EOF (`Preprocessor::all_sources_` is append-only for the BUFFERS the views point into; the tokens are read only through `top()` and every consumer that outlives the pop holds a copy) | 25 TUs: 793 → 393 MB; **198 TUs: 5.55 → 3.06 GB** (job 1220) | — | LANDED 09-26 (dumps byte-identical incl. under the header cache; ASAN 25 runs 0 reports) |
| mem4 8bd19d1a | each TU's four token VECTORS freed right after their consumer (the parser copies tokens into leaf nodes; only the three character owners stay) | 25 TUs: 1021 → 742 MB (fixer's paired run); the day's 25-TU peak 2361 → 775 MB; **198 TUs: 12.2 → 5.55 GB** (job 1210; peak still in lower_to_ir#2, i.e. the merged program itself now) | nodes alive 3.40 M unchanged | LANDED 09-26 (review: 11 modes, fatals, header cache; its ASAN pass exposed #1781, an older use-after-free in the c8 owner walk, fixed 27ca640e) |

A memo for the reductions (the same argument reduced once per pass) was
built and dropped: no measurable time gain (28.5 / 30.3 / 33.1 / 32.5 s
alternating), and its answer legitimately varies within a pass (the
`decltype` leg reads the registry, which grows; `AliasExpansionGuard`
makes answers depend on the open expansions). So the six resolve rounds'
~5 s each are NOT the reductions — that is the time milestone's first
question, not this one's.

## 3a. The time cuts (2026-09-26 afternoon, owner: «раунды resolve_overloads»)

The first memory measurement had shown the six `resolve_overloads` rounds
at ~4.6 s each on src/compiler.cpp, unchanged by the memory cuts. perf on
the server's `-g` build, then a whole-program bisection, found four
mechanisms; each landed with byte-identical dumps and the full unit suite.

| cut | mechanism | effect |
|---|---|---|
| time1 e5a32e8c | `Scope::find_direct_inline_children` scanned ALL of a scope's children for the inline-namespace flag on every lookup MISS — `std::` (inline `literals`) and the global scope (every TU's `namespace { }`) host thousands; 54 % self time of the whole compile. Now a registered `inline_namespace_children` list, remapped in `remap_scope_links`. | src/compiler.cpp 32.4 → 16.1 s; rounds 4.7 → 1.8 s |
| time3 8c1f9f5a | `drain_pending_instances` rebuilt the whole-root template index on every late drain from the lowerer (84 + 90 drains per lowering); `InstanceRegistry::RootTemplateIndex` cached beside `root_ast_`, dropped by `set_root_ast`, verified by a rebuild-and-compare over 2950 inputs (0 stale). | lower_to_ir −20…50 % |
| time2 2566831a | [over.match.oper]/1: a BinaryOp whose operands are provably neither class nor enum (through cv / ref / alias chains) needs no operator lookup — 24 K of 28 K BinaryOps per round were re-ranked against every visible user `operator@` (std/'s `decltype(sizeof …)` size_t made every size_t operand do it). The other half of the patch — skipping already-pinned sites — was REJECTED with a valid program: a hidden friend of an instance created by round 1's own pick joins ADL only in round 3 and must replace the pin (now tests/unit/tree_interp/adl_hidden_friend_late_instance_repin). | rounds −55 % |
| time4 0b988d13 | the whole-program regression: the server ladder went from ~50 min to 3 h 35 min (killed) with 97 % self time in `walk_chain` — c3 round 3's `append_denoted_entries` union loop allocated a vector per direct entry and scanned the union quadratically with a test that never matches; under `--program` every lookup reaching the global scope (the parser TUs' `using namespace rules;`) took that path. A gate `may_denote_other_entry` appends plain entries directly. The brief's premise (c7's directive closure O(D²)) was measured false — the merged global scope holds ONE deduplicated directive. | 25-TU `--program` rounds 2.65 → 1.72 s (pre-chain 0.73 s: the remaining 2.3× is being counted, time5) |

| time6 25b5873d | measured by perf on the server (single-TU compiler.cpp): the canonical speller inside overload RANKING — every candidate re-spelled the same argument nodes (65 % of top-level `spell` calls repeated one already spelled in the same `pick_best`), a hash probe per walked node in `scope_for`, linear TypeArena scans. A spelling MEMO per `pick_best` (keyed by serial, side-effect-free answers only, owning its reduced trees, `CPPLET_SPELL_MEMO_VERIFY=1` recomputes every hit), a bitset in front of `scope_for`, lookup maps in the arena. Every output byte-identical (12 TU dumps, keys, the CPPLET_DBG_CHAIN lines, MEMO_VERIFY over 2700 unit + 477 std tests, ASAN). | src/compiler.cpp resolve rounds 4.95 → 3.76 s (−24 %), lower_to_ir 1.96 → 1.17 s (−40 %); the 198-TU ladder 388 → 345 s (rounds 168 → 153 s, lower_to_ir 53 → 30 s), peak +50 MB (3.11 → 3.17 GB: the bitset and the maps) |
| time7 f2224854 | measured by perf on the server (time6's profile): the operator classifiers — `resolve_operator` and the walk's built-in precheck — each ran a full `infer_type` (lookup + deep copy) on the SAME operand, 5–8 infers per operand per operator per round, 15 % of the resolve samples. An operand-type MEMO per operator site (deduce.h `OperandTypeMemoScope`; keyed by serial + scope + registry, invalidated after every step that can instantiate or pin, suspended inside `pick_best` / `materialise_pick`, consulted only when the speller is quiescent; `CPPLET_INFER_MEMO_VERIFY=1` recomputes every hit). Every output byte-identical (10 probes, 13 std dirs + tree_interp + program under VERIFY + STRICT, ASAN). | src/compiler.cpp resolve rounds 2629 → 2400 ms (−8.7 %); the 198-TU ladder 341 → 323 s (rounds 150.8 → 134.1 s) |
| time5 3a29f06f | time1's own bug, found by COUNTING (an Opus task with the same counters on three binaries): the inline-namespace list was pushed on every RE-OPENING of `std`'s `inline namespace literals`, so `Scope::find_direct` ran 83.5 M times per round against 2.09 M before the chain — the one counter that grew; push once. | src/compiler.cpp 34.7 s (morning) → **9.1 s**, rounds 0.8 s; the 25-TU program's rounds below the pre-chain number; the server's parser rung 1238 → 270 s already on 0b988d13 |

Whole-program (the 198-TU ladder on the server), BEFORE the cuts: 38.1 GB
peak RSS (sampled during job 1171's ladder of 8bb0e6e2, killed at 3 h 35
min). AFTER (job 1180 on 0b988d13, `CPPLET_PHASE_TIMING=1` on the ladder):
**19.9 GB**, 43 min (pre-chain: ~50 min), placeholders 31 = 27 + 4 with 0
functions gaining; nodes alive 3.40 M = 1.72 M reachable + 1.57 M in 6 242
instance trees + 22 K unaccounted — the AST is honest now. What the trace
shows next: the peak is reached DURING THE PARSE — each of the 198 TUs
re-lexes and re-parses its std headers (+105 MB and +140 K nodes per TU,
198 times ≈ 20 GB and 28 M nodes) and all 198 trees are held until the
merger folds them into one root (3.4 M nodes left); the allocator keeps the
pages, so the RSS never comes back. That is the third mechanism, and it is
whole-program only: merge each TU as it is parsed (or share the headers'
tokens / declarations across TUs, docs/build-system.md "Header sharing")
so the peak is one TU's parse plus the merged root (mem3, in progress). With
time5 (job 1190 on 3a29f06f): the 198-TU ladder runs in **760 s = 12.7 min**
(pre-chain ~50 min; 3.5 h+ on 8bb0e6e2), the rungs parser 1238 → 135 s and
scopes 3876 → 262 s, placeholders 31 = 27 + 4 with 0 functions gaining and 0
new sites; unit and the FULL std suite pass under `CPPLET_UNTYPED_STRICT=1`.
With mem3 + mem4 (jobs 1200 / 1210 on ab6844b4 / 27ca640e): the whole-program
peak is **19.9 → 12.2 → 5.55 GB** (`peak=` on the traced ladder, reached in
lower_to_ir#2 — the merged program's own instances and IR, not the parse
any more), the ladder **423 s ≈ 7 min**, placeholders 31 = 27 + 4 with 0
functions gaining and 0 new sites on both jobs, rungs 115 / 176 s, sweep
198/198, unit 2679/0/4 and std 928/0/2 under STRICT. The 198-TU parse now
runs at a flat ~100–240 MB (one TU's tree plus the merged root). Day total:
one TU 6.9 GB → 696 MB and 34.7 → 9.1 s; whole-program **38.1 → 5.55 GB**
(6.9×) and ~50 min → 7 min. With mem5 (job 1220 on 9bcf4472): **3.06 GB**
(12.5× from the morning's 38.1), ladder 419 s, placeholders 31 = 27 + 4 with
0 functions gaining. The evening wave's four further server jobs (1220–1250,
main 9bcf4472 → 117f0493: the parser / lookup / IR fixes) held the peak at
**3.06 GB** and the ladder at ~419 s — a correctness landing is expected to
be memory-neutral, and the traced ladder now says so per job.

## 4. What is left after the cuts (to measure, not to guess)

- The whole-program ladder measured (jobs 1180 → 1210): the 39 GB WAS the
  198 parse trees (mem3) plus their token vectors (mem4). The remaining
  5.48 GB, by heaptrack on the 198-TU ladder (2026-09-26 evening, the
  `-g` build in /root/mem-tree, recorded through `@/root/mem/ladder.rsp` —
  the `@file` driver feature exists because heaptrack's record buffer is
  4 KB and the TU list is 6.6 KB; `/root/mem/ladder-g.zst`, the peak
  table in `ladder-g.summary.txt`):

  | bytes at the peak | share | what |
  |---|---|---|
  | 2.55 GB | 47 % | `PreprocessingTokenLexer::run()` from `process_include` — every header's token vector of every TU, kept by `all_sources_` (mem5 cut it) |
  | 1.12 GB | 20 % | `parse_tokens_spike` — the AST (3.40 M nodes × 328 B) |
  | 0.89 GB | 16 % | `Lowerer::make_node` — the IR |
  | 0.19 GB | 4 % | `LineSplicer::run` — the spliced source buffers (the views' owners) |
  | ~0.25 GB | 5 % | the symbol table (`make_declaration`, `SymbolTable()`), the lowerer's caches |
  | ~0.05 GB | 1 % | the merger's records, `ChildList` indexes, spellings |

  After mem5 the program's own structures (AST + IR ≈ 2 GB) are the
  peak; the next cuts are per-node (`NodePayload`'s strings, `IrNode`
  256 B) or per-entity (instance trees: 1.57 M nodes in 6 240 instances,
  half of the live AST — bodies the lowerer never reads could be dropped
  after their IR exists), each second-order against today's 6.9×.
- `NodePayload` 168 bytes × ~800 K live nodes on one TU: the strings in it
  (`std::string` is 24 bytes each, SSO) — a second-order item.
- The IR: 256 bytes per `IrNode`, 179 MB on one TU — third order.
- The interpreter's guest heap under the rungs (`scopes` at ~27 GB on the
  server) — a different milestone (the Value model), measured separately.
