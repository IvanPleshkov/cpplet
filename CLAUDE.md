# cpplet — agent guide

Self-hosting C++ compiler (~414K lines of C++17 in src/, own std/ headers).
Reality check: programs run in a CPS **interpreter** (`--execute`). A second
backend generates **C** (#303, docs/design/codegen.md;
`--execute --backend=c`), with real OS threads. WASM codegen does not
exist. Work queue lives in
**GitHub issues** (`gh issue list`); labels: `area:*`, `severity:*`, `size:*`.
`CB-NNN` references in code comments map to issues #1–226 (the old tracker
was migrated; `plan/` paths in comments are dead). The mapping is NOT
`CB-N` → `#N` — look the tag up in **docs/cb-index.md**, which also covers
the eleven CB-113…CB-123 tags that have no issue at all.

## Build & test

```
make -j8                 # full build, ~24s clean, incremental via -MMD;
                         # builds THREE binaries: cpplet, rule-probe
                         # (the per-rule parser probe, #322 — see below)
                         # and cpplet-test (the linked harness, #906),
                         # plus the x86_64 runtime library of generated
                         # programs; `make rt` builds the i386 and
                         # aarch64 ones too
                         # recipes are quiet (one CXX/LINK line each);
                         # `make V=1` shows the full commands
tests/run-one.sh <name>  # ONE test by name/path; --bless regenerates golden;
                         # --cmd prints the underlying cpplet command;
                         # TIMEOUT=N (default 20s), exit 124 on hang
./cpplet-test <name>     # SAME test, same protocol, but linked instead of
                         # spawned (#906/#907; design in #901). PREFER IT:
                         # it also reports whether the program ACTUALLY
                         # RAN, which no exit code can say, and it names
                         # the three things exit 1 conflates — a guest
                         # `return 1` PASSes with `[ran, N steps]` while a
                         # trap and a rejected compilation FAIL with
                         # distinct labels. `--bless` / `--cmd` / TIMEOUT
                         # as above; it refuses to bless a run that
                         # executed nothing.
./cpplet-test --suite <dir> [-j N]
                         # whole suite (a suite root like tests/unit, or
                         # one kind like tests/std/vector). Same protocol
                         # and same verdicts as the bash runners — the
                         # per-test A/B is byte-identical on both corpora
                         # — but ~1.8x faster (unit 27s vs 49s) because
                         # tests fork instead of spawning processes.
                         # It is CI's primary runner since #908; the
                         # driver surface linking bypasses is pinned by
                         # the `driver/` kind, which spawns the real
                         # binary.
tests/run-unit.sh        # ~8200 unit tests (minutes)
tests/run-harness-selftest.sh   # seconds; asserts BOTH runners' OWN
                         # verdict accounting (#293/#907) by pointing
                         # them at tests/harness-fixtures/ — a
                         # deliberately FAILING 6-case tree. Never "fix"
                         # those fixtures; each pins one invariant below.
                         # `dead_run.in` pins the liveness rule and needs
                         # CPPLET_TEST_SIMULATE_DEAD_RUN, because a
                         # HEALTHY compiler can never produce the
                         # "executed nothing" observation. That switch
                         # lives in the harness and must NEVER be added
                         # to cpplet: a "don't run the program" flag in
                         # the compiler is the exact failure this whole
                         # mechanism exists to catch.
tests/run-std.sh         # ~1800 std tests    (hours of one core! avoid full runs;
                         # takes NO directory/filter argument — a stray arg is
                         # silently ignored and the FULL suite runs)
```

Self-interpretation ("does cpplet compile and RUN cpplet") is measured by
three separate instruments, NOT by the suites: `tools/self-interp-sweep.sh
[-j N] [tu…]` (per-TU compile-clean; runs `--dump-tree-ir` first and the
earlier stages only on failure; ≈6 min at `-j4`), `tools/self-interp-ladder.sh`
(whole-program Tree IR + Placeholder census; ~45 min of one core and ~6 GB
resident as of 2026-12-27 — run it once per batch of landings,
on a machine with headroom) and `tools/self-interp-rung.sh <p1..p7|parser|tparser|scopes|resolve|instantiate|lower|execute> [outdir]`
(`--execute` a module under cpplet itself; `parser` passes since 2026-08-27,
`scopes` since 2026-09-07 — mechanisms 6 #1140, 7 #1231, 8 #1243 — and
since 2026-09-28 ALL SIX rungs pass (mechanisms 9 #1890, 10 #1922,
11 #1940 + #1941): the whole pipeline of cpplet, through the CPS
interpreter running a guest program, executes under cpplet; a rung that
regresses is a landing REJECT; the full pre-landing gate runs all of them. `HOST=1`
first builds and runs the probe on the host (#1938), `HOST=only` stops
there). The INNER loop of a
self-interp fix is `tools/self-interp-tu.sh <tu>` — one TU in seconds,
prints the Placeholder delta against the previous run of the same TU —
and `tools/placeholder-census.sh <dump>` clusters any dump's sites by
reason and by file so a batch of fixes is ordered by impact, not by first sighting.
`tools/untyped-ratchet.sh [-j N] [binary]` is the C6′ gate of
docs/design/consolidation.md §5: the `CPPLET_DBG_UNTYPED` census over every
src/ TU against the per-TU pins in `tools/untyped-baseline.txt` — a TU above
its pin FAILS with its new sites printed (≈5 min at `-j 4`; run it from the
tree whose std/ and src/ the binary belongs to).
All three report the #1179 PAIR — `placeholders=N concrete=A dependent=B`
— from one code path (`placeholder-census.sh --counts`). Since **#1201**
`dependent` reads **0 by construction** and the whole count is
`concrete`, the debt: the #854 gate is now an ASSERTION, so no instance
with a still-dependent registry key can be filed at all, and the
` dependent-key` token that used to split the two is retired
(`Instance::key_is_dependent`, `Function::key_is_dependent`,
`stamp_dependent_key_bodies` deleted). The PAIR's SHAPE is kept because
the ladder scripts parse it, and a non-zero `dependent` from an older
binary still means what it always meant: decoy bodies whose Placeholders
are noise, not debt. Judge a key-moving change on `concrete`, BY
FUNCTION per TU — never on a total that a decoy-removing step drops by
an order of magnitude with a real regression hidden inside the drop:
`tools/ladder-judge.py BASE/ir.out NEW/ir.out` over the two ladders is
the landing rule for a key / lookup / IR change — NO pre-existing
function may GAIN a concrete Placeholder (closures are judged by their
reason multiset, because `__lambda_N` renumbers when a decoy vanishes),
and every gain left is the patch's OWN code at a named pre-existing
gap, written into the commit message (#1192's first ladder fell by 52
with ten real regressions inside it — the rule's origin).
Status, method and history: **docs/self-interp-recon.md** — read §3
before trusting any number from them. Two rules learned the hard way on
2026-08-29: a sweep TIMEOUT (45 s per stage) is NOT a clean TU — re-run
every timed-out TU alone (`self-interp-tu.sh`) before reading a sweep as
green (two REJECTS-VALID of cpplet's own src/ hid behind the wall for
hours, #1089 #1095); and a WIDENING diagnostic needs the sweep in its
gate, because the unit suite and the full std suite both passed #1062.

**Per-target runs (#2300 T7e stage 4)**: `./cpplet-test --target=<triple>`
and `CPPLET_TARGET=<triple>` on run-unit.sh / run-std.sh / run-one.sh (not
`TARGET`: a generic name a make file or toolchain may leave set) prepend
`--target=<canonical>` to every cpplet invocation except the `driver/`,
`build/` and `rule_probe/` kinds; the default triple (or an alias of it)
is an ordinary default run. A golden that legitimately differs for a
target gets a `<name>.<triple>.expected` (or, behavioural kinds, `.exit`)
override next to the default — bless it with `--bless` under that target,
which writes the override only where the run differs and refuses when
the target run executed nothing while the default run does (a rejection
or a trap for that target only). `<name>.<triple>.skip` skips a test for
that target only (first line names the issue; counted as a skip). A stale
override (identical to the default) or a per-target skip beside a `.skip`,
one named by an empty suffix, an alias or the default triple, an `.exit`
override on a dump kind, or one on a kind that takes no target FAILs on
every run, as does a test of a kind that takes the target whose `.args`
names `--target` before its `--` line (#2559: it would pick its own
target and be counted for the suite's) — and test names may not contain a `.` (a file `<a>.<b>.<ext>`
beside a test `<a>.<b>.in` is that test's, however many dots). An `.exit`
file holds decimal digits alone (`042` is 42; 0..255): empty, `4 2`, `+42`
or `42 # why` FAILs the test in every runner. Protocol: tests/lib/target.sh;
pinned by run-harness-selftest.sh. Every mode runs for i386, `--execute`
included (T7e stage 4): CI runs the WHOLE unit suite for i386 and, since
T6 S7, aarch64 through both runners on every push and the std suite for
both nightly, all STRICT.
run-unit.sh's `UNIT_DIR` may name one kind directory and
run-std.sh's `STD_DIR` one header directory; a run that finds no test
FAILs. `tests/run-one.sh` reports a `.skip` test as SKIP without running
it, as the suites do — `--force` (or `CPPLET_FORCE=1`; `./cpplet-test <name>
--force` alike) runs a parked test anyway, to see whether its blocker is
gone.

**The C backend (#303)**: `./cpplet-test --backend=c` and `CPPLET_BACKEND=c` on
the bash runners run the behavioural kinds as generated C, against the same
goldens; the other kinds are left out. Two more verdicts: TODO (the generator
does not support something yet) and DIFF (listed in `tests/backend-c.txt` with
its reason; a listed test that agrees FAILs). `@passed` in that file pins how
many tests must pass: raise it with each landing, never lower it. Rules:
tests/lib/backend.sh, pinned by run-harness-selftest.sh. `CPPLET_CC="clang -O2"`
picks the C compiler, `CPPLET_KEEP_C=<dir>` keeps the generated file.
`tools/self-native.sh` builds cpplet itself this way, runs the unit suite with
that program and compares the C it writes for cpplet byte for byte (over an
hour; run it after a change of the lowering, src/lir/ or src/backends/c/;
`CPPLET=<binary>` makes tests/run-unit.sh test another binary). Map:
docs/maps/codegen.md; `tools/check-layers.sh` checks the include boundaries.

Both suites also honour `TIMEOUT=N` (default 60s per test; a hung test
FAILs with `(TIMEOUT after Ns)` and its process group is SIGKILLed, so
one infinite loop can neither stall the suite nor leak an orphan). The
wrapper is shared: `tests/lib/timeout.sh`.

**Coverage-based selection (#981)** answers "which tests could possibly
notice this diff": `tools/affected-tests.py` maps the old-side lines of
`git diff -U0 <map commit> -- src/` through `run/cov/map.pickle`
(test -> executed src/ lines) and prints the tests that execute them;
`--run [-j N]` hands the list to `./cpplet-test --list`. The map is built
by `make coverage && tools/coverage-map.sh [-j N] [dir…]` (clang-only;
`$LLVM_BIN` names the matching llvm-profdata/llvm-cov; 2665 tests in
648 s at `-j8` on a 16-core Linux machine, 24 MB) and refreshed by hand
after a big merge. `make coverage` stamps `build-cov/commit.txt`
and `coverage-map.sh` REFUSES to map with a binary from another commit.

Its **blind spots are large and are the reason it never replaces a suite
run**: llvm-cov only records lines that carry executable code in a TU it
compiled, so `src/*.h` is nearly absent (73 of 96 tracked headers have no
line at all), and data-only lines — a `constexpr` policy constant, a
table entry, a folded initialiser — are absent everywhere. #978 is the
worked example: it changed one constant in `src/parser/angle_disambig.h`,
altering every `<` parse, and an exact-hit lookup selected 0 of 2665
tests. `std/` headers are guest source and outside the map entirely; new,
deleted and untracked files have no old side; and a fix that makes a NEW
path reachable executes lines no test covered before. So the tool falls
back rather than answering zero: a changed line with no bit but whose
FILE has coverage selects every test touching that file (warned, with the
lines named); a file with no coverage at all is warned about and, under
`--run`, the FULL unit suite runs instead of nothing. It prints how many
tests came from exact hits versus fallback, and never exits 0 under
`--run` having run nothing. Treat it as a way to run MORE tests cheaply
(a minute of std instead of the whole suite), never as licence to skip the house
rule: the changed kind's directory plus the unit suite before every
commit.

**The cost of a compilation**: `tools/compile-cost.sh [-j N]` measures five small programs of
tests/compile-cost/ under valgrind, in instructions, so that a busy machine changes nothing. One that
costs over 3 % more than its pin in pins.txt FAILs. Run it before a landing (about a minute a program);
`--bless` writes new pins, lower ones after each gain. The pins hold for one host compiler (g++ 13), so CI
does not run it.

**The heap of the compiler**: blocks of at most 1024 bytes come from its own free lists (src/host_heap.cpp).
A build with a sanitizer (address, hwaddress, thread, memory) does not contain them and sees a use-after-free
as before; valgrind's memcheck replaces them; `CPPLET_SYSTEM_HEAP=1` turns them off in any build. Generated
programs (src/rt/) never have them.

**The memory of the compiler**: `tools/memory-check.sh [-j N] [dir…]` builds cpplet with the address sanitizer (`make asan`,
in build-asan/, beside the ordinary build) and runs the unit suite with it: a read of a freed node fails there and in no other
suite, because the bytes of a freed block are still there (#3549: 600 tests did it for months). It must report nothing. Run it
after a change of who owns a tree or an IR node; the gate and the nightly CI run it. A Declaration or a Scope names a node through
`NodeLink` (src/parser/node_link.h), never through a `const Node*`: the node then lives as long as the link.

**The differential tester**: `tools/diff-fuzz.py run --tip ./cpplet --base
OLD/cpplet --minutes 10 -j 6` compares generated programs with g++, clang++ and an
older cpplet (each binary with the `std/` beside it), reduces what it finds and
writes `run/diff-fuzz/<time>/report.md`. Run it before every landing of a change in
overload ranking, initialization, templates, requirements, traits, lifetimes,
lambdas or coroutines (`--families` names the ones it touches: ten minutes are thin
for all eight): green suites are no proof (d23). Exit 1 = a REGRESSION or
a LOUD->SILENT, 3 = nothing was compared. `--bisect DIR` (binaries
`<number>-<sha>/cpplet`) names the commit, `--backend interp,c` and `--target` work
as in the suites, `judge` / `reduce` take your own files. After a change of the tool:
`tools/diff-fuzz-selftest.sh` (under a minute). All of it: docs/diff-fuzz.md.

Prefer `run-one.sh` / a single directory over full suites. The std suite is
expensive because every test re-lexes and re-instantiates std/ headers.
CI (GitHub Actions): harness self-test, then the unit suite through
`cpplet-test` and again through `run-unit.sh`, on every push; std the
same way nightly. The bash run is a deliberate CROSS-CHECK, not
redundancy: `cpplet-test` links the same objects as the compiler, so a
defect in `driver::parse_command_line` or in a global initialiser
reaches the harness too, while the bash runner shares no code with the
subject. Delete that step only together with the bash runners.
`make compdb` regenerates compile_commands.json for clangd/LSP navigation
(prefer LSP go-to-def over Grep in the >2000-line files when available).
Test protocol: `<name>.in` + optional `.expected` + `.exit` (absent ≡ 0)
+ `.args` (extra CLI args, one per line; tokens before a bare `--` line
go before the input path, `--` and after go at the very end as the
guest program's argv — #843). The absent-`.expected` rule
differs by kind: behavioural tests (`tree_interp/`, std) treat it as
"assert empty output", dump kinds FAIL (bless the golden to enable
them — #294; a missing golden asserts nothing, so it is never a pass,
in `run-unit.sh` or in `run-one.sh`). The kind is the parent directory
name — a directory the runner doesn't map (`tests/unit/<kind>/`) is a
FAIL too. Two kinds carry their WHOLE invocation in `.args` and never
get the input path appended: `build/` (the `build` subcommand plus a
fixture project dir) and `driver/` (#908 — a whole invocation of the
real binary, pinning what linking bypasses: argv handling, the
`cpplet: ` driver diagnostics, the process exit-code boundary, the
`--` guest tail). Adding a kind means touching THREE places —
`run-unit.sh`'s `dump_flag_for` + its behavioural-kind list,
`run-one.sh`'s case table, and `cpplet-test`'s `build_spec` (which sets
its `takes_target`) — plus tests/lib/target.sh's `kind_takes_target` /
`kind_is_dump` when the kind takes no target or is behavioural. The ONLY way a test is allowed not to run is an explicit
`<name>.skip` file whose first line names the blocking issue (same
convention in all three runners); skips are counted and printed
separately, never as passes. Those three rules are pinned by
`run-harness-selftest.sh` — change one and it fails before the suite
does.
std tests are assert-chains (`if (!cond) return N;`) — exit code N tells you
which assert failed; read the numbered comment in the .in file.
**Exit 0 does NOT prove the program ran** (#901): a mutant cpplet whose
interpreter never enters `main` still PASSes 845/1088 tree_interp tests
and 123/123 sampled std tests, because "exit 0, no output" is also what
"executed nothing" looks like. So for **new or substantially rewritten**
behavioural tests: return **42** on success and number failing checks
from **50** upward (`return 50;` for the first, 51 for the second …).
Then 42 means "ran to the end and passed", 0 means "never ran", and 1
stays reserved for a cpplet diagnostic or trap. Keep every code in
2..123 — 124 is the runner's timeout sentinel and ≥128 reads as death
by signal. The existing corpus is deliberately NOT being converted; the
real fix is the harness redesign designed in #901 and now landing:
`./cpplet-test <name>` reads the interpreter's own step counter instead
of guessing from the exit code, so it FAILs a test whose program never
ran no matter what the golden says. On the same mutant it turns 136 of
150 sampled tree_interp passes into 4 (all four `*_diagnosed` tests,
which assert a REJECTION and legitimately never execute), and 40/40 std
passes into 0. Sweeping the healthy compiler through it found **no**
existing dead test (1133 pass / 1 skip / 0 liveness failures over the
unit behavioural corpus), so this is a regression detector, not a
cleanup job. Under the bash runners the blind spot is still there — they
are what CI runs until #908.

`tests/unit/rule_probe/` is the one kind whose binary is NOT cpplet: it
runs `./rule-probe` (#322), which parses with a chosen subset of the
grammar rules and prints one `[fire]` line per rule firing before the
tree. `rule-probe --list-rules` names the selectable rules;
`rule-probe --rule=<name> [--no-skeleton] <file>` isolates one. Use it
to attribute a mis-parse to a rule (or to prove a rule is NOT the one
folding a shape) without reading the other 106. Details:
src/parser/README.md. It is also the one kind `cpplet-test` cannot LINK:
it forks and `exec`s the probe instead, so that kind gets no liveness
claim — after `exec` the child's memory is replaced and no verdict record
can come back.

## CLI flags (main.cpp)

`--execute` · `-I <dir>` · `-nostdinc++` (#2858: without it the `std/`
next to the running binary is searched LAST, after every `-I` and
manifest `include`, unless a search path already names it — so `-I std`
behaves as before; src/driver/run.cpp `append_implicit_std_dir`) ·
`--emit-c` (the generated C, to `-o <file>` or stdout) ·
`--backend=interp|c` (what `--execute` runs the program with) ·
`--dump-pp-tokens` `--dump-preprocessed-tokens` `--dump-escape-resolved-tokens`
`--dump-concatenated-tokens` `--dump-tokens` `--dump-ast` `--dump-symbols`
`--dump-resolved-ast` `--dump-instantiations` `--dump-instance-symbols`
`--dump-tree-ir` `--dump-lir` · `--dump-after=<pass>` (dump the AST after a named
run_pipeline pass — e.g. `build_scopes`, `instantiate_all` — in any mode,
then stop) · `--max-instantiation-depth=N` ·
`--max-overload-hops=N` / `--max-resolve-rounds=N` (runaway backstops for
run_pipeline's two resolve fixpoints, default 32 / 24; reaching one is a hard
error, and lowering the flag is how a test reaches that path — #446) ·
`--max-parse-passes=N` (same idea one phase earlier: the parser's outer rule
fixpoint, default 100 — real input converges in 2–4 — and non-convergence is
now a parser fatal instead of a silent partially-reduced AST — #316) ·
`-std=c++23|c++26` · `-fcontracts=ignore|observe|enforce|quick_enforce` ·
`--target=<triple>` (#2300, src/target/: `x86_64-unknown-linux-gnu` default,
`i386-unknown-linux-gnu` the ILP32 leak detector,
`aarch64-unknown-linux-gnu` the third (T6 S5: unsigned `char` and
`wchar_t`, AAPCS64 bit-fields, ARM member-function pointers, and
`long double` = IEEE binary128, run by the soft engine); aliases at
`target::lookup`; unknown → exit 2, and so is a SECOND `--target`, even
the same triple — no last-one-wins, #2559. Every mode runs for every known
target, `--execute` / `--program` / `cpplet build` included, since T7e
stage 4 (docs/design/target-abi.md §7-§8; the T0-T7d driver gate
`compilation_supports` is gone). Still open for i386: #2539 (its one
per-target skip); #2548 (an enumeration and its underlying type shared
one IR type) closed in wave d17 — an enumeration is a tagged IR type
(`Type::enum_of`), one over `bool` included. Since T6 S6 the unit and std corpora pass for
aarch64 too (S6 added three per-target overrides and no skip; every expectation
measured with aarch64 g++ under qemu, docs/design/target-abi.md §8.1),
and CI runs them for aarch64 as it does for i386 (S7). `__float128` / `_Float128`
execute as binary128 on every target that has them) · `--dump-target` (the selected description as a
file of tagged static_asserts, no input) · `--dump-predefined-macros`
(T1: every predefined macro, `-dM -E` style, no input — the target's come
from `TargetInfo::predefine_macros`, and std/'s numeric headers derive
from them). `tools/target-oracle.sh [triple…]` checks both against
clang++ and g++ (it runs `tools/target-macro-oracle.py` and
`tools/target-corpus-oracle.sh`, the corpus being
`tests/unit/tree_interp/target_t*.in`) and must pass after any src/target/
or std/ numeric-header edit ·
`--diag-paths` (print real input paths in diagnostics instead of
`<unknown>` — opt-in because ~50 goldens pin the `<unknown>` spelling;
single-TU: whole-run default file, `--program`: per-TU stamp on the
ProgramMerger ODR diagnostics — #481 slice, docs/build-system.md) ·
`@file` (a response file: its whitespace-separated tokens replace the
argument, clang/gcc style, nested `@` allowed, everything after a `--` in it
copied verbatim as the guest tail — for TU lists longer than a tool's argv
buffer, e.g. the 198-TU ladder under heaptrack) ·
`-- <guest args>` (end of cpplet options; under `--execute` the rest
becomes the guest program's `argv[1..]`, with `argv[0]` = the primary
input path. `int main()` and `int main(int, char**)` both work; any
other arity — including a third `envp` — is a hard error. Marshalling
into guest memory lives in `CpsInterpBackend::run`, not
in the driver, because the characters must live in the guest's own memory —
#843. In a test's `.args` file a bare `--` line splits cpplet flags from the
guest tail, which run-one.sh / run-unit.sh append after the input path.)

Undocumented trace env vars: `CPPLET_PHASE_TIMING=1` (per-phase timing,
compiler.cpp), `CPPLET_DBG_CHAIN=1` (resolve-chain debug: CB-200 per-round
`round=N inst_created=M` trace (compiler.cpp) plus the per-call
`resolve_overloads pins=N inst_created=M` progress signal (overload.cpp) —
a `pins=0 inst_created>0` line is the #330 under-iteration shape — plus one
`materialize_one reject identity-key <key>` line per instance refused by
the #854 partially-concrete-key gate (its `dependent-key` arm is ARMED
since #1201: it is a loud internal-invariant error, not a trace line,
because every request site now asks `request_key_is_dependent` first —
the #1036 no-op mapping `T -> T`, whose "instance" is the primary
itself, is what the surviving line reports)
(instantiate_materialize.cpp), plus one
`[inst-add] depth=N key=<key>` line per registry add (InstanceRegistry::add)
— the go-to trace for a DECOY instance keyed through an unresolved alias
(`vector<NodePtr, allocator<NodePtr>>` next to the engine-spelled key,
#1024); silent
by default because the golden protocol asserts on combined stdout+stderr),
`CPPLET_DBG_KEYS=1` (instance-key miss explainer, #1049 A7: when a
registry lookup ladder ends WITHOUT an instance, re-spell the same node
under every other contract in the tree — engine `canonical::spell` ±the
CB-212 hook, overload_types.cpp's scope-walk `spell_tid_canonical` at both
`allow_ns_prefix` values plus its fill-defaults retry, deduce_types.cpp's
as-registered `spell_as_registered` — and print each with `HIT`/`miss`
plus the registered keys sharing that head; a `>>> DRIFT` line names the
speller that would have hit, which is the answer #989/#1024/#1027/#1040/
#1043 each cost a bisection to get. Quiet on a healthy run: dependent
keys and nodes no contract can spell are filtered, and a miss the retry
ladder recovers from is dropped — `=all` shows those too. Also prints one
`[key-stat] N instances, M distinct keys` line at teardown, the
key-count measure — the invariant is ONE instance per distinct key, and a
probe file where instances exceed keys names a decoy (the spellers probe
set reads 338/338 as of 2026-10-02; #1192 + #1201 refuse an unresolved
name in a key, #1228 refused the last `<expr>` decoy, #1241 merged the
`time_point` decoy and the `size_t` spelling),
`CPPLET_PARSER_STATS=1` (rule firing stats), `CPPLET_SKEL_TRACE=1` (skeleton
pass), `CPPLET_DISABLE_SUBIDX=1` (disable parser sub-indexing) ·
`CPPLET_DBG_PEEL=1` (alias-peel trace: every peel_alias_by_name hop plus
each resolve_class_decl_for_type key/structural verdict, deduce_types.cpp — the
go-to tool when a deduction bottoms out in an alias chain, #729) ·
`CPPLET_DBG_PICK=1` (member-call re-pick trace: one block per
`repick_method_by_score` call with each arg's AST kind / value
category / pre-lowered IR-type kind (`irtype=-1` = untyped, the blind
spot the scoring arms exist to cover) and every candidate's total —
the go-to tool for the "ambiguous member … multiple subobjects"
#530/#763 family, callable_select.cpp) ·
`CPPLET_DBG_SFINAE=1` (signature-SFINAE probe trace: one line per
qualified-member probe — leg, member, what the qualifier was bound to,
`PRUNE`/`keep` — the go-to tool when an `enable_if` / `typename T::x`
overload picks the wrong arm or resolves to nothing, overload_signature.cpp
`qualified_member_provably_missing`, #742) ·
`CPPLET_TRACE=1` (write `<input>.trace` parser step-trace next to the
input; off by default) ·
`CPPLET_TRACE_CALLS=1` (print every entered function to stderr — the
call sequence leading to a trap — plus one `[enter-main]` line when the
program body ran, after global initialisation: a trace for a HUMAN, since a
guest can print the same line; a guest use-after-free, out-of-bounds
or uninitialised read traps on its own, every object being bytes since
#2300 T7e: the old `CPPLET_HEAP_POISON` knob for host cells is gone) ·
`CPPLET_LIVENESS_FD=<n>` (#2560: the runtime host writes ONE
`[enter-main]` line to inherited descriptor n, n > 2, when the program
body ran, and closes it — the liveness fact run-one.sh's bless refusal
reads through `run_entered_main`, the same latch cpplet-test reads in
memory. The guest cannot forge it when n is a PIPE (what
`run_entered_main` uses): the variable is hidden from its `getenv`, and
its file API refuses the descriptor's object by identity under any
path, `/dev/fd/n` or `/proc/*/fd/*`. A regular file read back by PATH is
not sound — the guest can rename another file onto that path. A POSIX-host facility:
cpplet compiling itself has none) ·
`CPPLET_HEADER_CACHE=1` (L0 header token cache — splice a header's
phase-4 tokens on re-inclusion instead of re-reading it; off by
default; `_STATS=1` prints hit counters, `_DEBUG=1` attributes misses
and uncached spans — docs/build-system.md "Header sharing") ·
`CPPLET_DBG_OWNERSHIP=1` (the class-value ownership census, #1050 B1 —
per-`ConsumerKind` `checked=N bad=M` over BOTH invariants: an argument at
a by-address class parameter must be an ADDRESS, and a by-address class
value stored into an aggregate `Construct` child / `Assign` RHS /
`VarDecl` init / `Return` / `New` 2-5 init / `Materialize` must be an
object this lowering CONSTRUCTED, never a `to_rvalue` image; the value-slot
arms have a non-zero baseline by design — they measure the bypasses of
docs/design/consolidation/ownership.md — while `Call`/`VirtualCall`/
`Construct`/`New` must stay at bad=0; also prints `skipped untyped params`,
the count the `!param->type` early-out drops, lower_byval.cpp) ·
`CPPLET_DBG_UNTYPED=1` (the untyped-operand census, #1051 C0 — every
operand reaching a type-deciding consumer with no type or a half type
(`(Pointer ?)`/`(Reference ?)`), bucketed by consumer position and split
exempt (an uninstantiated-primary body scan — the STORED #1179
dependent-key stamp it used to be ORed with went with #1201, which made
that bucket empty by construction / under a Placeholder / discarded
value / `after-error` — the site's TU already holds a lowering-time error in
the Diagnostics sink, so a rejected program's sites are not C6 debt and the
strict knob never stacks a second error on a lowering-time first one — a failing `static_assert` is checked AFTER the census, so its error and the knob's can appear together) vs NON-EXEMPT, which is the debt of docs/design/consolidation/untyped.md;
a per-site line's `(node kind N)` is the operand's **IR** `IrKind` (ir.h —
6 VarRef, 11 Call, 21 LValueToRValue, 22 BinaryOp, 23 UnaryOp, 25 Ternary),
not the AST `NodeKind`;
measurement only, lower_byval.cpp; since C1 it also prints one
`require_typed refused <pos> = N` row per position the shared funnel of
`src/ir/require_typed.h` already turned into a Placeholder — those are
NOT in the counts above, because a Placeholder is skipped by the walk) ·
`CPPLET_UNTYPED_STRICT=1` (the C6 knob — OFF in a plain run, ON in every
gate since 2026-09-25: CI's unit + std steps set it; the
unit + std corpora pass under it, own-src reads 0 — the same
census walk, and every NON-EXEMPT site becomes a `Diagnostics` error at
its line:col — exit 1 at the lowering gate, the program never runs;
exempt sites stay silent by the census's own classifier. An env knob,
never an argv flag (#901); docs/design/consolidation.md §5 C6).

## Pipeline map (phase → code → dump flag)

| Phase | Code | Inspect with |
|---|---|---|
| lex phases 1–7 | src/lexer/, src/preprocessor/ | the 5 token dump flags |
| parse (rule-rewriting fixpoint) | src/parser/ (driver.cpp, skeleton.cpp, rules/*.cpp — 1 file per grammar rule, priority = registration order in spike_rules.cpp) | --dump-ast |
| scopes/lookup | src/semantics/scope_builder.cpp, lookup.cpp | --dump-symbols |
| resolve/overloads/templates | overload.cpp (the walk) + overload_*.cpp, deduce.cpp (template arguments) + deduce_*.cpp, instantiate.cpp (the passes) + instantiate_*.cpp (one subject each, docs/maps/resolve.md), constraint.cpp, apply_ctad.cpp, fold_variable_templates.cpp | --dump-resolved-ast, --dump-instantiations |
| coroutines/lambdas desugar | lower_coroutines.cpp, lower_lambdas.cpp, bind_capture_types.cpp | (resolved-ast) |
| AST → Tree IR | src/ir/ (Lowerer class spread over 9 files; lower_internal.h documents phase order A/B/C in `lower()`) | --dump-tree-ir |
| run | src/backends/cps_interp/ | --execute |
| Tree IR → LIR → C | src/lir/, src/backends/c/, src/backends/native_runner.cpp, runtime src/rt/ | --dump-lir, --emit-c |

The ~40-pass driver sequence now lives in **ONE** place —
`Compiler::run_pipeline(Stage stop)` in src/compiler.cpp (issues
#289/#445/#446). The six former copies (dump_symbols / dump_resolved_ast /
dump_instantiations / dump_instance_symbols / dump_tree_ir / execute) are now
one-line selectors that just name a `Stage` stop point. Each pass is wrapped
in a `STEP(name, expr)` macro that times it under `CPPLET_PHASE_TIMING`,
honours `--dump-after=<name>`, and stops at the mode's stage. Add/remove/
reorder a pass once, in `run_pipeline`; every mode stays in sync by
construction. Per-mode segment map + the drift this fixed:
docs/pipeline-inventory.md.

## Debugging protocol (instead of debug prints)

1. Minimize the repro first (target <30 lines, no std/ includes if
   possible).
2. Bisect by phase: run the dump flags in pipeline
   order on the repro; the first dump that looks wrong names the module.
3. Read that module's **docs/maps/*.md** (entry points, landmines, debug
   recipe, hotspots with file:line) BEFORE opening any source file.
4. Diagnostics are LIMITED but real since #257-#264: thirteen `validate_*`
   passes (compiler.cpp run_pipeline, PRE segment; one Diagnostics sink;
   error → exit 1 at the next segment gate, so no later phase — and never
   the program — runs on the rejected tree, #299) cover undeclared names/calls,
   void misuse, brace narrowing, unrelated pointer conversions, access
   control, const violations,
   ambiguous calls, redefinitions/case-labels/arity, unconsumed
   out-of-line member definitions, comma-subscript on a builtin
   array (#706), misplaced `[[fallthrough]]` (#496), brace-init arity vs
   non-aggregate ctors (#882) — each deliberately
   one-sided (fires only on provably-pinned shapes; SILENCE IS NOT
   VALIDITY). The parser emits only two fatals — the #298 depth one and
   the #316 fixpoint-non-convergence one, both meaning "the tree is
   unfinished" rather than "your code is wrong" (what no
   rule folded is refused between declarations — `validate_unparsed`,
   wave d30 — but inside a function body it stops only the run that
   reaches it: check --dump-ast for unfolded tokens); the
   interpreter throws bare `line:col` runtime_errors. Absence of an
   error message still means nothing.

## Landmines (violating these breaks distant code silently)

- **Canonical template names are string-matched across files, and there
  are THREE spelling contracts — all run in ONE engine** (`canonical::
  spell(node, Contract, out, Pos)`, canonical_name.cpp; #1049 A1/A2/A3
  — THREE contracts now, all one engine).
  `registry_key()` spells TYPE IDENTITY (peels ANY non-dependent alias;
  instantiate_*.cpp, lookup.cpp, lower_type.cpp, resolver.cpp);
  `scope_walk_path()` spells SCOPE-WALK PATH COMPONENTS (overload_types.cpp's
  `spell_tid_canonical` is a wrapper mapping its two flags onto `Pos`)
  and differs in exactly one datum, `Alias::PeelNamespaceScope`: a
  CLASS-scope alias stays literal because instance member keys use the
  alias name (cb105 — spelling the walk with `registry_key()` regressed
  it, a09d620). `as_registered()` spells INSTANCE KEYS AS FILED
  (`Alias::PeelNone` — #405: alias names included, and #946: no
  enclosing-class prefix on an alias; deduce_types.cpp's
  `spell_instance_key` is a six-line wrapper on it since A3, plus
  `Contract::Path` for the leaf-vs-full-path shape the registry used
  and `Defaults::Strip` for the default-filled args). There is no
  hand-rolled copy left. Registry keys must go through
  `alias_reduce_hook`. Never "fix" a spelling in one place; change a
  contract by changing its preset. The split is about ALIASES only: the
  enclosing-CLASS (#657) and enclosing-NAMESPACE (#989) qualification
  of a class/enum ARGUMENT is shared by all three spellers through
  `canonical::spell_owner_class_prefix`, and must stay shared — a key
  and the scope walk that reaches it have to spell the same string.
  Position decides it: ARG positions qualify, path components (a
  TemplateId head, a non-first QualifiedName component) never do.
- **Node fields split across TWO structs, and the split IS the copy
  contract (#472)**: `NodePayload` (ast.h) holds what every node copy
  must carry — all 4 copy sites share one `copy_node_payload` core, so
  a payload field added there propagates by construction; `Node` proper
  holds what a copy must NEVER carry (`serial`, `children`,
  `parse_clean*`, `skel_walked`). Adding a field = choosing the struct;
  put a payload field in `Node` by mistake and all four sites drop it
  silently. `resolved_decl` is the one site-dependent field
  (`CopyResolvedDecl::No` + walk()'s DeclKind re-pin policy).
  The same contract exists for IR nodes: `IrNodePayload` / `IrNode`
  (ir.h, #477) with `copy_ir_payload` as the one copier.
- **Node flags are overloaded per kind**: `is_pack` = variadic (params) /
  by-ref (captures) / array-form (delete) / placement (new); `int_value` on
  IR `New` encodes mode 0–6 and `bool_value` on it means "value-initialise"
  (#2300 T7a: an array new with any initializer, so `new int[3]` is
  indeterminate in the byte heap and `new int[3]()` zero); `punct_id`
  doubles as capture-default marker; `keyword_id` on a `NoexceptSpec`
  carries its condition's decided verdict (`True`/`False`, `Invalid` =
  undecided — fold_constants.h) and is copied with the payload.
  Check the consumer before reusing a flag.
- **`punct_id` on a `ReferenceType` node IS the `&` vs `&&`
  discriminator** (`Amp` / `LogicalAnd`) — there is no separate
  `RValueReference` node kind. It is load-bearing: deduction's
  forwarding-reference case, `decltype`'s value category, overload
  ranking, and the IR type's `Type::ref_is_rvalue` bit all read it,
  and on the IR side `TypeArena::reference_to` takes the form as a
  REQUIRED argument. **The two consumers default an UNSTAMPED node
  OPPOSITE ways**: `lower_type.cpp` tests `== LogicalAnd`, so
  unstamped reads `&`; `substitute.cpp`'s [dcl.ref]/6 collapser tests
  `== Amp`, so unstamped reads `&&`; `value_category::
  is_lvalue_ref_type` reads it as neither. So an unstamped node is
  not "defaulted", it is UNDEFINED — every site that builds a
  ReferenceType must stamp it. Since #1227 **every builder in src/
  does** (the parser rules `structured_binding_decl`, `func_pointer`
  ×2, `func_param_rescue`, `try_catch`; and the last four
  semantics-side holdouts — `scope_builder.cpp`
  `wrap_per_binding_type`, which now carries the binding's own
  `&`/`&&`, `lower_lambdas.cpp` and `bind_capture_types.cpp`, where a
  by-ref capture is `Amp`, and `resolve_auto.cpp`'s
  [dcl.type.decltype]/4 builder, which MEANS `T&`). What KEEPS it that
  way is the canonical speller: its `ReferenceType` arm spells `&&`
  for `LogicalAnd`, `&` for `Amp`, and REFUSES an unstamped node
  (returns false → the caller's no-identity path) instead of
  defaulting — before #1227 it appended `&` unconditionally and
  `bump<int&>` / `bump<int&&>` shared ONE registry key, ONE body and
  ONE static. A new refusal shows up as a `[unstamped-ref]` line under
  `CPPLET_DBG_KEYS=1`; the count is 0 on unit + std and must stay 0.
- **By-value class parameters are passed BY ADDRESS** (docs/design/
  by-value-param-ownership.md, D2'): for a class stamped
  `Class::passed_by_address` the caller builds the parameter object as a
  full-expression temporary and the `Call`/`Construct`/`New` child is
  `&temp` (Reference-typed); the callee's slot holds that `Value*` and
  the interpreter's `VarRef` arms deref it. EVERY argument child must be
  produced by `Lowerer::pass_arg(arg, FULL param type, ARG ast)`
  (lower_byval.cpp) — never `if (ref) bind_ref else to_rvalue`. A site
  that bypasses it silently reverts to a bitwise image the callee may
  move out of (a double free, #977). `CPPLET_DBG_OWNERSHIP=1
  --dump-tree-ir` prints every bypass; the PARAMETER kinds
  (`Call`/`VirtualCall`/`Construct`/`New`) must stay at bad=0. Since
  #1050 B1 it also walks the VALUE slots (aggregate `Construct` child,
  `Assign` RHS, `VarDecl` init, `Return`, `New` 2/5, `Materialize`),
  whose baseline is deliberately non-zero — those are the still-open
  bypasses, and each B-step drives its kind down. Aggregate
  `Construct` children (`callee == nullptr`) are field values, not
  parameters (#1004) — do not route them through `pass_arg`.
- `substitute()` fires only on NameRefs pre-marked `is_dependent`;
  instantiation **mutates the input AST** (appends default args in place);
  `lookup.cpp`'s internal `walk_chain` hands back a pointer into a
  caller-owned `WalkScratch` (#387 — it used to be a shared `thread_local`
  a nested lookup clear()ed mid-iteration), so a new caller must own the
  scratch for as long as it reads the candidates.
- std/ house rules: when a declaration can't compile yet, keep the signature
  as a `throw 0;` stub or a prose comment — **do not delete** it.
  Correctness first, no half-measures: never
  paper over a compiler bug inside std/ headers to make code pass — file
  the compiler issue and mark the std task BLOCKED on it instead. A
  temporary workaround that does land must cite its blocking issue at the
  site and be reverted when that issue closes (pattern: `__sv_t` in
  std/string vs #484).

## Token economy

**docs/maps/*.md** — per-subsystem maps (entry points, data structures,
landmines, debug recipe, hotspots with verified file:line). Read the map
first; open sources only at the file:line the map points to.
**docs/design/consolidation.md** — the consolidation milestone (one canonical
speller #1049, one ownership funnel #1050, loud untyped #1051, one predicate
per question #1052): what each contract is, the commits that landed it, the
landing rules it left behind and what is still open; the four family
inventories live under docs/design/consolidation/.
**src/parser/README.md** (#323) is the parser's orientation layer — phase
model, file layout, rule registration/priority, every trace knob, how to
add a rule; docs/maps/parser.md stays the deep reference.
Files >2000 lines — never read whole, use Grep/offsets, or send a subagent.
Over 5000: fold_constants.cpp 13171 · lower_collect.cpp 11896 ·
cps_interp.cpp 11864 · lower_class_init.cpp 11542 ·
fold_variable_templates.cpp 11046 · lower_internal.h 9573 · lower_call.cpp
9033 · lower_stmt.cpp 8622 · intrinsics.cpp 8443 · scope_builder.cpp 8392 ·
lower_coroutines.cpp 8391 · constraint.cpp 7054 · lower_expr.cpp 6311 ·
named_character_table_data.cpp 6302 · lower_operators.cpp 5915 ·
specialize.cpp 5617 · deduce_expressions.cpp 5558 · lower_byval.cpp 5408 ·
callable_select.cpp 5406 · overload_selection.cpp 5109 ·
overload_constructors.cpp 5018. Another 33 have 2000 to 5000 lines, among
them 9 of the overload resolver, 2 of type inference and deduction and 4 of
the instantiation engine (tables in
docs/maps/resolve.md).
Module header docs (.h) are frequently **stale or wrong** (overload.h,
constraint.h, apply_ctad.h, lower_coroutines.h) — trust code and
docs/audit-2026-07-06.md over headers.

`tools/gh-close.sh <issue> <commit>` closes an issue with the hash
resolved BEFORE the comment is built (a `$(git rev-parse …)` inside the
comment string posts literally). Scratch files belong under run/local/
(gitignored, survives a session) — prefix them with the issue number.

## Parallel agents in worktrees

- **NEVER use `git stash` from a worktree** — `refs/stash` is ONE global
  stack shared by every worktree of this repo. Concurrent agents stashing
  will pop each other's work (this has destroyed WIP twice, 2026-08-10).
  Park changes in a patch file (`git diff > x.patch`) instead.
- The session scratchpad is also shared between concurrent agents — prefix
  scratch files with your issue number.

## House rules

- Commit verified, logically complete fixes directly on main
  (policy since 2026-08-05); never push without an explicit ask.
  Don't commit broken or unverified state.
- Correctness before optimization; verify with a real `--execute` run, not
  just dumps.
- After a fix: `tests/run-one.sh <repro>` + the affected tests/unit/<kind>
  directory; full std suite only when std/ headers changed.
- New goldens: create via `run-one.sh --bless`, then eyeball the diff —
  never bless a golden you haven't read (blessed-garbage risk is real).
