# Build system — stage-1 design record (2026-08-19)

Owner decisions from the design session of 2026-08-19. This document is
the reference for the build-system axis: cpplet gets its OWN build
system and source-based package manager, and the whole build runs in
ONE process — no object files, no external linker, no make/cmake
compatibility layer. The economics that motivate the axis: a header is
processed once per BUILD (whenever its macro environment matches a
previous pass), and a template instance exists once per PROGRAM, not
once per translation unit.

## Goals

Stage 1 ends when N `.cpp` files plus shared headers compile and run as
one program in one process. Everything in this document that is not on
that critical path is recorded as direction, not as stage-1 scope.

Today the driver is strictly single-input: the argv loop in `main.cpp`
treats the second positional argument as a hard error — the
`if (!input.empty())` check emits `multiple inputs not supported` and
exits 2 (main.cpp:133-137). Lifting that restriction (first with
independent per-input semantics, then with a `--program` whole-program
mode) is the first concrete step of the axis.

## Non-goals

Explicitly out of stage 1:

- registry networking (the package manager's remote side);
- incrementality of any kind;
- build parallelism;
- C++20 modules syntax;
- ABI work and native codegen (see "Backend contract & ABI" below for
  what stage 1 DOES pin down about them).

## Manifest

The manifest format is a TOML-compatible SUBSET: sections, `key=value`
pairs, string arrays — no nested tables, no dates. The first line is
`cpplet = 1` and is the format version. Dependencies are namespaced
`owner/name` from day one.

Version resolution is MVS — Go-style minimal version selection — and a
program links exactly ONE version of any package (ODR requires it; the
resolver never has to reconcile two). The lockfile records what was
selected; it never solves.

There are NO build scripts, ever: a build is a pure function of
(sources, manifest). Code generation happens in-language — `constexpr`
today, reflection later (#304) — never in a shell hook. In place of
Cargo-style features, a package declares typed `[options]` with
defaults, and ONLY the root project assigns values. That gives a single
resolution point, no cross-graph feature-unification problem, and makes
mutually-exclusive options legal. `cpplet build --plan` prints the
deterministic build plan.

### The `src` model

`src` is an ORDERED list of generators — files and directories. A
directory entry expands in place, governed by `[src."dir/"]` policies
(`depth`, `match`, `exclude`, `order`). Enumeration is NEVER in
filesystem order: entries sort by NFC-normalized path bytes
(`LC_ALL=C` semantics). Global-initialization order is the fully
expanded manifest order — deterministic, and deliberately a feature.
`order="unordered"` is an author contract meaning "no cross-TU
initialization dependencies", which is what later enables per-TU
parallelism and the diagnostics for violating it.

Edge rules: the same file reached via two entries is a hard error;
symlinks are not followed; everything is UTF-8; two names that collide
after NFC normalization are an error; names differing only by case are
a portability warning.

### Manifest v0 (F4, 2026-08-19)

The implemented slice: `cpplet build [dir]` (default `.`) reads
`<dir>/project.cpplet`, expands `src`, and feeds the TU list to exactly
the `--program` path — `--execute` when no mode flag accompanies
`build`, a pipeline dump when one does (a per-TU token/AST dump is
rejected by the existing `--program` check, exit 2). `cpplet build
--plan` prints the resolved TU list in build order, one per line, and
stops. The parser is `driver::load_manifest`
(src/driver/manifest.{h,cpp}), deliberately ignorant of the compilation
pipeline; main.cpp turns the result into the ordinary inputs +
include-path + `-std` state.

Subset recognized in v0: the `cpplet = 1` version line (anything else
is "unsupported manifest version", so a future format may change
everything after line 1), one `[project]` section with `name` (string,
informational), `std` (`"c++23"`/`"c++26"`; a CLI `-std` overrides it),
`src` (required non-empty ordered array: files and directories), and
`include` (array of dirs, project-relative, appended AFTER any CLI `-I`
so the command line can shadow project headers). Arrays may span lines;
`#` comments; unknown key/section, duplicate key, or a type mismatch is
a hard error → `cpplet:` tool error + exit 2, like every manifest
error.

**cpplet's own std/ is found without a flag (#2858).** The standard
library is not the project's: a manifest never names it. `driver::run`
(src/driver/run.cpp, `append_implicit_std_dir`) appends the `std/`
directory next to the running binary — located through the host
(`_NSGetExecutablePath` on macOS, `/proc/self/exe` on Linux), then
`canonical` — to the search path LAST, after every CLI `-I` and every
manifest `include`, so either can shadow a library header. It is added
only when that directory holds `version` and `string`, and not at all
when a search path already names it (compared canonically — `-I std`,
which every test passes, keeps its spelling and position, so no golden
moves). A host that cannot name the binary (cpplet run under cpplet on
a host without `/proc`, an unlisted platform) silently adds nothing.
The step is shared by every mode — single TU, N inputs, `--program`,
`build` — and `-nostdinc++` turns it off. Pinned by
tests/unit/build/implicit_std and tests/unit/driver/implicit_std_* /
nostdinc_drops_implicit_std.

Directory expansion implements the `src` model above minus the
`[src."dir/"]` policy tables: recursive walk, `*.cpp` only, sorted by
byte-wise relative path (`std::string` comparison is unsigned-char-wise
= `LC_ALL=C`), symlinks never followed (a symlinked src entry is an
error; the walk skips symlinked files and does not descend into
symlinked directories), duplicate file via two entries a hard error.
**NFC normalization and the case-collision warning are NOT in v0** —
paths compare as raw bytes; that plus `depth`/`match`/`exclude`/
`order`, `[options]`, dependencies, and the lockfile remain future
slices. Pinned by tests/unit/build/ (happy path, `--plan` ordering,
missing manifest / bad version / unknown key / duplicate-TU errors);
the test kind's `.args` carries the whole invocation and fixture
projects live under the kind directory.

## Multi-TU model

"Linking" is an in-process symbol merge:

- strong definitions must be unique — a duplicate is an ODR
  diagnostic, not a silent pick;
- inline and template entities dedup by canonical name;
- exactly one `main`;
- one merged IR module, one execution.

The dedup mechanism (F1, 2026-08-19; `semantics::ProgramMerger`,
src/semantics/merge_program.{h,cpp}, invoked from `run_pipeline`'s LINK
step): as each TU's parse tree is appended, every top-level definition
gets an **identity key** — enclosing namespace path + spelled modifier /
template-head prefix + kind tag + the definition's identity children
(name + parameter list for functions, head name for classes, declarator
for variables), spelled by a deterministic parse-subtree serializer over
kind + all parse-time payload fields (locations, `tu_order` and serials
excluded, since they differ between TUs by construction). Each key maps
to every distinct full-subtree spelling seen under it, plus one
occurrence record per (TU, spelling) — so the table stays about one TU
wide however many TUs include the same header, since a header-shared
entity spells identically in all of them. Note the key starts with the
**enclosing namespace path**, so same-named entities in different
namespaces never collide: std/'s `__reverse_fn` / `__transform_fn` /
`__iota_fn` exist twice each, but as `std::ranges::…` (the niebloid,
`<algorithm>` / `<numeric>`) and `std::ranges::views::…` (the range
adaptor, `<ranges>`) — different entities per the standard, and the
merge treats them as such.

The merge runs in three phases, and the split is what makes the verdict
independent of argv order (#800): every TU is *observed* (its entities
registered, its tree untouched), then the whole picture is judged at
once, then the non-first TUs are merged into the first TU's tree.

- **Verdict.** One key is consistent when every TU that defines it
  defines the same SET of spellings — the header-shared case, and the
  only shape that can be an accident of which headers a TU happens to
  include. A spelling missing from some participant's set is a real
  disagreement and is `redefinition of 'name'`, ONCE for the key
  whatever the argv order, reported where the divergent spelling is
  introduced: the first such introduction outside the key's own first
  TU ("the redefinition is the later one", which is what #481's
  `--diag-paths` attribution names), or in the first TU when all the
  divergence lives there. A TU is ONE participant contributing a SET,
  so a TU that itself holds two differing definitions of a key (F2 —
  partial specializations of one template share a key; before #799
  std/ itself supplied `unwrap_ref_decay` defined differently in
  `<type_traits>` and `<functional>`, since given one home) is not by
  itself a conflict — but a second TU that sees only one of the two
  now IS, in either order.
- **Merge.** A definition whose key an EARLIER TU already contributed
  is dropped, spelling-match or not, so downstream passes see a
  well-formed tree; a key this TU is the first to hold stays put. That
  is unchanged, and so is the merged tree.

What #800 replaced: the old walk seeded only TU 1's spellings and
judged each later TU against them as it merged. A mismatching spelling
was diagnosed but never registered, so ONE conflict re-fired once per
remaining TU (`src/lexer/*.cpp` printed `redefinition of
'unwrap_ref_decay'` six times) — and the same eight TUs with
`literal_escape_resolver.cpp` first exited 0, because the TU that
happened to be first had seeded BOTH spellings.

Consequences and deliberate edges:

- declarations (bodyless functions, forward classes, `extern` variables
  without initializers) never conflict and pass through untouched;
- TU-local entities — `static` definitions, anonymous-namespace
  contents, and a namespace-scope `const` / `constexpr` variable that is
  neither `extern` nor `inline` nor a template (internal linkage,
  [basic.link]/3.2; `ast_helpers::const_gives_internal_linkage`) —
  never participate: each TU keeps its own, and scope building tags
  each copy visible to its TU alone (`register_var_decl`), unless that
  TU already declared the name `extern` (then it is that external
  entity's definition);
- a merged tree is ONE scope tree, but name lookup stays per TU
  (#1779 / #1759): the initial scope build notes, for every name in a
  shared namespace scope, which TUs declare it
  (`Declaration::ns_name_tus`, filled by `SymbolTable::note_tu_declares`
  — `make_declaration` plus every scope_builder site that folds a
  redeclaration into an existing Declaration), and lookup hides a
  declaration from a TU that does not declare its name — another TU's
  `::k` is a link-time definition of a `k` the asker declares, never a
  declaration in the asker's scope. A definition this merge dropped
  still counts for its TU: the merger hands over the kept nodes of
  every deduplicated key, each with the TUs whose copy it dropped
  (`SharedNodeTus` — a name registered from a kept node is declared by
  the node's own TU and those TUs, never by a TU that did not contain
  the entity: a header's `enum { RED }` must not hijack the `RED` of a
  TU that never included it), and the dropped `<path>::<name>` pairs.
  A namespace-scope `using namespace` is
  stamped with its TU the same way (`Scope::using_directive_tus`).
  An enumerator is tracked per DECLARATION rather than per name
  (#1837): it cannot be redeclared, so an enumerator of an enum
  definition the merge did not share (no other TU's copy dropped for
  it) is visible to its own TU alone (`tu_local_index`) — two TUs'
  `static enum { RED = … }` each read their own `RED`. A typedef /
  alias name has no linkage and is tracked the same way: an alias the
  merge did not share is its own TU's (TU 1's `using T = int;` and TU
  2's `using T = long long;` are two names, not one ambiguous one); an
  alias TEMPLATE keeps its program-wide name. Namespace names are
  tracked per name like any other, so a header's `namespace hz = hq;`
  never meets another TU's own `namespace hz { }` — which also never
  re-opens through an alias (`register_namespace_decl`).
  Everything unstamped — single-TU runs, declarations synthesised after
  the scope build — stands down;
- named namespaces merge recursively (their members are the entities,
  keyed under the namespace path); the namespace node itself never
  conflicts;
- enums / alias-declarations / typedefs / concepts dedup only when
  token-identical (aliases: structurally equivalent to an earlier TU's
  alias of the same name — any one of them, not only the first) and
  never diagnose (the parse tree cannot reliably
  split their declaration from definition, e.g. `enum class E : int;`);
- a TU is never deduped against itself — only an EARLIER TU's key
  drops a definition — so single-TU semantics
  (`validate_redefinitions`) stay byte-identical, and that validator
  still owns same-TU duplicates;
- functions spelling the same signature differently (`unsigned` vs
  `unsigned int`) key apart and fall through to the downstream
  validators, exactly as before.

The order-independence pins are three argv-flipped pairs in
tests/unit/program/: `odr_conflict_once{,_flipped}` (one conflict, one
diagnostic, whichever TU is first — it used to re-fire once per
remaining TU), `odr_conflict_superset_tu_{first,second}` (a TU holding
both spellings first no longer hides the conflict — that order used to
exit 0 and RUN), and `dedup_identical_trio{,_flipped}` (three TUs
sharing one header still merge silently and run).

Global-initialization order (F3, 2026-08-19): for the current CLI the
"expanded manifest order" of the `src` model is simply TU argv order,
and the rule is already a consequence of the merge — TU children are
concatenated in argv order, `collect_globals` walks the merged tree in
document order, and the interpreter's `init_globals_eagerly` runs
`module_->globals` in collection order (#483). Dynamic initializers
therefore run in TU argv order, top-to-bottom within each TU,
regardless of which TU defines `main`; no code seam exists to get it
wrong from. Pinned by tests/unit/program/global_init_argv_order and
its argv-flipped twin (same TU bytes, flipped .args, flipped output).

The lifetime rule that makes this cheap: a **program arena** — every
TU's tokens and AST live until process end. IR nodes carry direct
back-pointers into the AST (`ast_back` on `IrNodePayload` and `IrNode`,
ir.h:501 and ir.h:591, and on `Variable`/`Function`/`Class` and the
module's globals, ir.h:762, ir.h:770, ir.h:903, ir.h:922; class
field initializers keep AST pointers too, `field_init_ast`,
ir.h:660). The arena rule defuses all of those at once instead of
rearchitecting the IR to own its inputs — which is also why #290
(backend reaching back through semantics into the parser AST) is not a
stage-1 prerequisite.

## Diagnostic file attribution (`--diag-paths`, G1 — #481 slice, 2026-08-20)

Diagnostics historically printed `<unknown>` where the file belongs,
which multi-TU builds cannot live with: an ODR "redefinition" must say
WHICH TU redefined. The chosen design threads paths at the two points
where the answer is actually known, rather than stamping a file id into
every node:

- **Single-TU pipelines** (`program_inputs_` empty): every diagnostic
  position refers to that TU's preprocessed stream, so `run_pipeline`
  registers the input path as the sink's *default file*
  (`Diagnostics::set_default_file`). At emission, a diagnostic that has
  a position (`line > 0`) but no file renders the default instead of
  `<unknown>`. The fallback is applied at emit time only — stored
  locations stay file-less, so `has_error_at`'s duplicate-suppression
  matching (#530) is unaffected.
- **Multi-TU (`--program`) pipelines**: a merged-tree position is
  ambiguous across TUs, so no default is set. Emitters that know their
  TU stamp `DiagnosticLocation::file` explicitly: the parser already
  carried per-TU paths (its fatals always printed real paths), and the
  `ProgramMerger` ODR diagnostics now carry the merging TU's path
  (threaded through `merge_into`), so a cross-TU redefinition names the
  later TU's file. Pinned by tests/unit/program/diag_paths_odr_names_tu
  (two aux TUs collide; the diagnostic names the second aux file, a
  path distinct from the primary input).

**The rendering is opt-in via `--diag-paths`** because ~50 existing
goldens (tree_interp negatives, the program/odr_* pair, and friends)
pin the `<unknown>` spelling, and goldens are never edited in this
protocol; flipping the default is a one-flag change plus a bless wave.
Honest limitations, deliberate: a position inside an `#include`d header
attributes to the including TU's path with the header's own line
numbers (`SourceLocation` has no file axis — the slice answers "which
TU", which is what the build axis needs); location-less diagnostics
(`line == 0`, e.g. the instantiation-depth error) keep `<unknown>`;
and post-merge validator diagnostics in a multi-TU run keep
`<unknown>` too — attributing those needs a per-node file id (or a
`tu_order`-range side table consulted by every validator's `loc_of`),
which is the natural next slice of #481.

## Header sharing

The cache key for a header pass is a fingerprint of the CONSUMED
macros, ccache-direct-mode style: the first pass through header H
records which macro queries occurred (including queries that answered
"undefined") plus the macro delta H exports. A later inclusion whose
environment gives the same answers is a hit, and the cached result is
spliced in.

### L0 implemented (G3, 2026-08-20) — `CPPLET_HEADER_CACHE=1`

The L0 token cache is in (`HeaderTokenCache`, src/preprocessor/
preprocessor.{h,cpp}), OFF by default behind `CPPLET_HEADER_CACHE=1`.
`run_pipeline` shares ONE cache across its per-TU Preprocessors (the
`--program` win: a header fingerprinted in TU 1 splices into TU 2..K
without being re-read or re-lexed); any Preprocessor constructed
without a shared cache falls back to a private one when the env var is
set, so single-TU runs and the token dump modes reuse within-TU
repeats of `#ifndef`-guarded headers (`#pragma once` repeats are
skipped before the cache and cost nothing either way).

**Fingerprint** (recorded per included file, into a stack of frames so
an enclosing file's fingerprint includes everything its nested
includes consumed): the PRE-TOUCH environment answer to every macro
query — expansion lookups, `#ifdef`/`#elifdef`, `defined()` and
`#if`-expression expansion, `#embed limit()`, rescan splices — where
"answer" is undefined-ness or the full definition (flags, parameters,
replacement tokens with spelling and spacing); plus every
`#pragma once` set probe made when resolving nested includes. A query
on a name (or path) the span itself already defined/undefined/marked
is span-internal and deliberately NOT recorded — that is what makes
the classic include-guard pattern converge to two entries (guard
undefined → full body; guard defined → empty). One resolved path holds
up to 4 entries, probed in insertion order.

**Entry payload**: the file's post-phase-4 token contribution (a
contiguous slice of the output, nested includes included), the macro
delta surviving to the file's end (final state per touched name, in
first-touch order), the `#pragma once` paths marked during the span,
and the maximum relative include depth reached (a replay needs that
much headroom under the depth limit). A hit splices the tokens,
applies the delta, re-marks the pragma-once paths, and propagates the
entry's fingerprint into any enclosing recording frame.

**Bypass conditions — correctness first, silence never cached
wrongly**: a span is dropped (processed normally, never stored) when
it emitted ANY diagnostic (a `#warning` header must re-warn on every
inclusion), when it left the conditional stack unbalanced (its effect
is not representable as tokens + delta), when its `#endif` closed a
conditional opened by an INCLUDER, when the include-depth limit fired
inside it, or on the defensive missing-EOF pop. `__DATE__`/`__TIME__`
need no special case: they are ordinary macro-table answers, so a span
that consumed them simply fingerprints on their values. `__LINE__` /
`__FILE__` / `_Pragma` expansions are per-file-deterministic and are
correctly absent from the fingerprint.

**Lifetime / invalidation**: entries hold `string_view`s into the
recording Preprocessor's buffers — the shared cache is valid exactly
as long as every contributing TU front end, which is the program-arena
rule `run_pipeline` already enforces; nothing escapes the process, so
no invalidation is needed (the VFS is fixed for a run). Process
purity (#291) is untouched: no process-global state, cache scope is
one pipeline.

**Knobs**: `CPPLET_HEADER_CACHE=1` enables; `CPPLET_HEADER_CACHE_STATS=1`
additionally prints `[header-cache] hits/misses/spliced_tokens` to
stderr after the front-end loop (separate knob because the golden
protocol asserts on combined stdout+stderr);
`CPPLET_HEADER_CACHE_DEBUG=1` attributes each miss to the first
mismatching fingerprint answer and each uncached span to its bypass
reason.

**Verified** (2026-08-20 feature-night container): full unit
(1556/1556) and std (845/845) suites green with the flag OFF and
byte-identical green with the flag ON; harness self-test holds both
ways. Measured, same container (load noise was high — the same-night
baseline re-measured ~2× the daytime table above, so only interleaved
off/on pairs are comparable):

- `make bench` corpus (K=20, M=5), mode (c), three interleaved pairs:
  off 3915/3891/3650 ms vs on 3816/3648/5150 ms — a WASH within
  noise, honestly reported. The corpus's headers are ~15 lines each
  and its cost is instantiation-dominated, so L0 engages fully
  (hits=95 misses=5, 18620 tokens spliced — every later TU splices
  all five headers) but has almost nothing to save. L0 is necessary
  for the economics headline, not sufficient — L2 is where this
  corpus's redundancy lives.
- std-heavy `--program` (10 TUs + driver, each including
  `<vector>`/`<string>`/`<algorithm>`), three interleaved pairs: off
  18595/17096/16488 ms vs on 17109/15456/11882 ms — medians 17.1 s vs
  15.5 s, a ~9% whole-run win (front end is a minority of this
  workload; the interpreter and instantiation dominate). Stats:
  hits=9 misses=26, 1 102 230 tokens spliced — each later TU's entire
  `<vector>` include tree (122 470 tokens) is one splice, and its
  `<string>`/`<algorithm>` includes are then pragma-once replays that
  never touch the disk.

**Residue / next slices**: modes (a)/(b) get no cross-process or
cross-Compiler sharing (each input builds a fresh Compiler; sharing
there needs entry serialization or a Compiler-spanning arena);
recording overhead is paid on every miss (per-identifier per-frame
hash probes — measured in the noise tonight, but unbounded include
depth multiplies it); the per-path entry cap (4) silently stops
caching context-polymorphic headers — `CPPLET_HEADER_CACHE_DEBUG`
makes that visible; no eviction.

Levels, in build order:

- **L0** — token-stream cache (post-preprocess splice) — landed, see
  above;
- **L2** — program-wide shared `InstanceRegistry`, so a template
  instance exists once per program (prerequisites: #405, #359, #291);
- **L1** — header AST cache, deliberately deferred until L0+L2 are
  measured. cpplet's parser needs no symbol context (the
  rule-rewriting fixpoint runs on tokens alone), so L1 is tractable —
  later.

## C dependencies

Three separate layers, with three separate answers:

1. **Language**: C idioms — varargs, `_Generic`, compound literals —
   are ordinary front-end work (#590, #595).
2. **Binary linking**: EXCLUDED from the base model permanently.
   Binary FFI breaks the pure-build guarantee, determinism, and the
   supply-chain story all at once, and it is the one exclusion that
   keeps "build = pure function of sources" true.
3. **OS surface**: interpreter intrinsics, growing by library class —
   compute, then file, then network. This is the existing
   `__cpplet_*` mechanism: bodyless stubs intercepted by name in
   `Machine::try_intrinsic` (cps_interp.cpp:1011), covering the
   cooperative-scheduler intrinsics (cps_interp.cpp:1058), the mutex
   intrinsics (cps_interp.cpp:1091), and the filesystem dispatch
   (`dispatch_fs_intrinsic`, cps_interp.cpp:1330), all routed through
   the process-wide `RuntimeHost` (one IO/FS view per guest process,
   `Shared::runtime_host`, cps_interp.cpp:387).

Later C support is a C MODE of the same front end (`-x c`), not a
separate product. Stage-1 packages are pure cpplet sources.

### C-interop design session, 2026-08-22 — resolved by deferral

The design session that the #603 revert demanded was held; its outcome
is a SEQUENCING decision, not a mechanism:

**All semantic C-interop is decided in ONE packaged session AFTER the
C-as-asm backend exists** — varargs model, `FILE*` identity, `errno`,
the byte-heap question, and the `-x c` front-end mode together, never
per-function (that is the mistake #603's revert named). Rationale: the
transpiler's C runtime turns every one of those designs from a paper
exercise into checkable code (its printf is a wrapper over libc
`vsnprintf`; its file layer maps handles onto libc `FILE*` one-to-one),
so deciding earlier means designing for a hypothetical consumer.
Until that session the C-hold stands, with one guardrail: no new
ad-hoc C surface in std/ in the meantime.

Recorded CANDIDATES for that session (arguments prepared, decisions
deliberately not taken):

- **Varargs = tagged slice as a first-class IR value.** Since binary
  FFI is excluded, both sides of every variadic call are ours — cpplet
  is free to define its varargs ABI as a `(count, tagged values)`
  slice, `va_list` = slice-cursor value, `va_arg` tag mismatch = loud
  trap instead of UB. IR-expressible (satisfies the stage-1 rule
  below), makes `vfprintf` and real cstdio layering possible, and the
  C emitter lowers it to `struct { int n; cpplet_val* v; }` trivially.
  The rejected alternatives: re-landing the frame-local `__cpplet_va_*`
  intrinsics as-is (dynamic scoping tied to the interpreter frame
  model, no `va_list` object, work does not carry to backend 2), and
  a native ABI va_list (needs bytes + calling convention + ABI, all
  three deliberately absent).
- **`FILE` = opaque guest wrapper over the SAME RuntimeHost file
  handle that backs `basic_filebuf`** (`fs_file_*`, runtime_host.h:114
  openmode bitmask): one capability layer, two thin unbuffered
  facades, so C/C++ output ordering is correct by construction,
  `setvbuf` a documented no-op, and the C emitter's runtime maps the
  handle onto libc `FILE*` as an identity. Rejected: guest `FILE` over
  fstream (C semantics inheriting C++ buffering/exceptions; every
  emitted-C `fopen` would drag the iostream hierarchy).
- The reverted #603 printf engine (guest-side %-formatter, byte-exact
  with g++) is preserved on the local branch `archive/603-printf-engine`
  (commit edbaead); its numeric core is reusable for #659 / std::format
  regardless of the varargs outcome.

**Ring 0 — the one point exception to the C-hold (owner-approved):**
the narrow host surface self-interpretation actually needs. #841 —
`__cpplet_time_now` + a guest `<ctime>` subset (unblocks
`__DATE__`/`__TIME__` in preprocessor.cpp, the last genuinely C-gated
TU); #842 — read-only `__cpplet_env_get` (guest setenv stays a local
overlay; a host may serve an empty environment); #843 — argv delivery
to guest `main` (compiler.cpp calls the entry with an empty arg list
today; convention: everything after `--`). Not C-interop but found by
the same recon: #840 (block-scope `namespace fs = ...;` never folds —
the real reason disk_file_system.cpp was misfiled as a C blocker).

Recon facts the packaged session should not re-derive: src/ uses zero
raw POSIX, zero malloc/free, zero exit(); its whole C surface is
env-gated `fprintf(stderr)` traces, 13 `CPPLET_*` getenv reads, two
snprintf specifiers (`%02x`, `%g`), memcpy punning, and the one time
block. Guest memory is Value cells, not bytes — the byte-heap question
(std/cstring:301) gates malloc-family and general C punning, and
nothing in ring 0 or ring 1 needs it. `std::print`/`println` are
already real (variadic templates, no C varargs) — the C++26-native
formatted-output path works today.

## Backend contract & ABI

The Tree IR plus the intrinsics surface form the named contract a
second backend implements; the design of that backend is
[design/codegen.md](design/codegen.md). What executes or consumes a
module sits behind two interfaces since step 0 of that design:
`ir::ConstantEvaluator` (src/ir/constant_evaluator.h) — constant
expressions, always the interpreter, whatever generates the code — and
`ProgramRunner` (src/backends/program_runner.h) — `--execute`. A code
generator gets an interface of its own: it produces files and runs
nothing. The compile-time half of the intrinsics surface (`__is_*`
traits and friends) folds away before IR, in
`semantics::fold_intrinsics` (src/semantics/intrinsics.cpp, invoked from
`run_pipeline`), so a backend only ever sees the runtime `__cpplet_*`
half described under "C dependencies".

Exception handling is the model case, and it is already structural in
the IR: `Throw`, `Try`, `Catch` (src/ir/ir.h), plus
the per-scope `cleanup` vectors. The contract comment block above those
kinds states the rule this axis generalizes: every EH
semantic is representable in the tree — handler order is child order,
matching is `Catch::type` + `Class::base_is_public`, slicing derives
from class layout, ctor function-try-block mem-inits are spliced into
the try body with a real appended rethrow `Throw` — and the CPS
interpreter's `Unwind` register and `FTry` frames are one backend's
private implementation detail. **The stage-1 rule is that comment,
applied everywhere: ALL semantics expressible in IR, no
interpreter-only shortcuts.** Adding a feature only the interpreter can
express is the one change to reject.

The LLVM backend is an optional plugin — the core stays
dependency-free. One program = one LLVM module = LTO by construction;
still no linker (ORC JIT under the same `--execute` UX, or embedded
LLD). It needs #290 first: a backend must not reach through
`Declaration` into the parser AST. #288 (lowering must consume a
finished semantic product instead of calling back into semantics) is
NOT a prerequisite: those calls happen while the Tree IR is built, and a
code generator starts from the finished module.

ABI is an abstract target descriptor with three consumer layers,
ordered by how deep into the compiler they reach:

1. **type widths** (LP64/LLP64, `wchar_t`) — visible to SEMANTICS;
2. **record layout** (bitfields, virtual bases, vtables,
   member-pointers);
3. **calling conventions** — emit-only.

Itanium is the first implementation, MSVC the second. Oracles:
clang/gcc for Itanium, clang-cl for MSVC, with differential
`sizeof`/`offsetof` goldens. Whole-program builds need no name
mangling at all.

## Prerequisite order (stage 1)

1. #291 — instantiation's process-global mutable state must reset per
   `Compiler` (it currently holds AST pointers across compilations);
2. #405 / #359 — canonical-name speller consolidation and registry
   keys through `alias_reduce_hook`, so instances cannot fragment by
   alias spelling (the precondition for sharing them across TUs);
3. multi-TU skeleton (the symbol merge of "Multi-TU model");
4. L0 header token cache;
5. L2 program-wide shared instances;
6. manifest + `cpplet build`.

## Process-state inventory (T4 sweep, 2026-08-19)

Prerequisite #291 asks that nothing mutable survive from one `Compiler`
to the next inside one process. After the instantiation-module reset
landed (`reset_instantiation_process_state`, src/semantics/
instantiate.cpp, called once per `Compiler` at the `run_pipeline`
head, src/compiler.cpp:653), this section records the FULL sweep of the
remaining namespace-scope and function-local `static` / `thread_local`
mutable state across src/. Verdict first: **no further resets are
needed** — everything below is either reset on a boundary inside a
single compilation, self-balancing, or monotonic by contract. The claim
is pinned empirically: three DIFFERENT std-heavy programs compiled by
one process are byte-identical to three separate processes in
`--execute` AND in all six semantic dump modes (--dump-ast / -symbols /
-resolved-ast / -instantiations / -instance-symbols / -tree-ir, ~16M
dump lines diffed when this section landed); the --execute slice is
pinned forever by tests/unit/multi_input/tri_distinct_std.in.

Classes: **(a)** immutable after initialization — leave; **(b)** mutable
but reset/overwritten before any cross-compilation read — leave,
reason documented; **(c)** state that had to be reset per `Compiler` —
all fixed under #291, listed for the record.

### (c) — was process-visible, now reset per Compiler (#291)

- src/semantics/instantiate_*.cpp — `default_filled_tids()` (keys;
  NodeKeys into the previous compilation's freed AST),
  `g_pack_closure_fresh_id` (closures; the `__lambda_X_<seq>` suffix
  counter that renamed run 2's synthesized closures), `g_member_specs`
  (materialize; borrowed `Node*`). All three cleared by
  `reset_instantiation_process_state`. This was the ONLY module whose
  process state changed observable output.

### (b) — mutable, but never readable across a Compiler boundary

- **Per-pass name counters, reset at their pass entry**:
  `pk_counter` (src/semantics/expand_structured_binding_packs.cpp:17,
  reset line 418), `tfor_counter` (src/semantics/
  expand_template_for.cpp:175, reset 544), `sb_counter`
  (src/semantics/desugar_tuple_like_bindings.cpp:15, reset 292),
  `range_for_counter` (src/semantics/desugar_range_for.cpp:16, reset
  509), and the anonymous-class / anonymous-enum sequences
  `g_anon_seq` / `g_anon_enum_seq` (src/parser/rules/class_decl.cpp:63,
  enum_decl.cpp:31; both rewound from `parse_tokens_spike`,
  src/parser/parser.cpp:794-795). Their backing `std::deque<std::string>`
  stores are deliberately never cleared (the AST holds `string_view`s
  into them), so a long multi-input run grows them monotonically —
  a bounded leak, not an output effect. The program-arena lifetime rule
  of the Multi-TU model will subsume this.
- **Per-function-body counters** (src/semantics/lower_coroutines.cpp):
  `co_await_counter` (line 421, reset per `process_funcdef` at 1977),
  `flatten_label_counter` (623, reset 1985), `yield_spill_field` (429,
  a `string_view` cleared after each walk at 2001).
- **Per-call scratch / caches, cleared at every entry**:
  `g_drop_fwd_cache` (src/semantics/overload_candidates.cpp, cleared at each
  `resolve_overloads` entry) and `resolve_overloads_change_count`
  (src/semantics/overload.cpp, zeroed there);
  the lookup result buffers `tls_union` / `tls_direct_nodtor`
  (src/semantics/lookup.cpp:629/648) — `thread_local` scratch
  overwritten by the next lookup before any read, per the documented
  "invalid after the next lookup" contract; the skeleton stats
  `g_matches` / `g_positions` / `g_canon` / `g_trace_level`
  (src/parser/skeleton.cpp:21-24), reset at every
  `run_skeleton_pass` head (349-357) and printed only under
  CPPLET_PARSER_STATS.
- **Self-balancing recursion guards**: `depth`
  (src/semantics/deduce_names.cpp, `read_auto_from_init`), `peel_depth`
  (src/semantics/overload_conversions.cpp), `g_udc_probe_depth`
  (src/ir/callable_select.cpp:124), and the RAII-guarded `depth`
  (src/ir/lower_type.cpp:187). The three manual ones bracket a single
  call with no early return in between; the only imbalance path is an
  exception unwinding through, which produces a nonzero exit — and the
  multi-input driver stops at the first nonzero exit, so a skewed
  guard can never see another input.
- **RAII-restored borrow**: `g_ns_templates`
  (src/semantics/instantiate_requests.cpp), saved/restored by
  `NsTemplateScope`, exception-safe by destructor.
- **Monotonic identity counters — must NOT be reset**: the CB-215 node
  serial (src/parser/ast.cpp:13) and the parser epoch
  (src/parser/driver.cpp:65). Their whole contract is process-lifetime
  uniqueness: fresh serials are what make a stale `NodeKey` from a
  previous compilation unmatchable, and a fresh epoch is what
  invalidates every node's `parse_clean_epoch` mark. Never printed.

### (a) — immutable after initialization

- `size_t_builtin_node()` (src/semantics/overload_types.cpp): one synthesized
  `BuiltinType` per integer KIND (the compilation target's `size_type`
  picks the slot, #2300 T2), each built once and read-only thereafter —
  the node depends on the kind only, so no target's answer leaks into
  another's. Keyword/dispatch tables throughout are `const` /
  `constexpr`.

The preprocessor, lexer, IR lowerer, and interpreter hold NO
namespace-scope or function-local mutable statics at all — their state
(macro tables, `pragma_once_paths_` at src/preprocessor/
preprocessor.h:234, the `TypeArena` at src/ir/ir.h:976, interpreter
heaps) lives in class instances owned per `Compiler` / per `Module` /
per `Machine`.

## Bench scaffold (baseline for the sharing stages)

`make bench` (or `bench/run.sh` directly) times the stage-1 baseline:
(a) K separate cpplet processes versus (b) one multi-input invocation
in the independent-semantics T2 mode versus (c) one `--program`
invocation, over a corpus generated by `bench/gen.sh` — K translation
units (default 20) sharing M synthetic headers (default 5) of
template-instantiation-heavy code. The corpus is deliberately
self-contained, with no std/ includes, so the numbers isolate compiler
cost (lex + parse + instantiate) rather than the std/ headers; it is
deterministic (same K and M produce a byte-identical corpus,
regenerated into the git-ignored `bench/generated/` on every run) and
self-checking (a miscompile surfaces as a nonzero value in the table's
exit column instead of a silently wrong timing).

The corpus comes in two variants of the same per-TU computation (G2,
2026-08-20): `tu_NNN.cpp` — each TU a standalone program whose `main`
verifies a checksum over the templates it instantiated — feeds modes
(a) and (b), which run every input as an independent compilation; and
`ptu_NNN.cpp` + `driver.cpp` — the same body as `int tu_entry_NNN()`
with no `main`, plus one driver TU whose `main` calls every entry and
sums the failures — together ONE program for mode (c).

Both scripts take `-k <num_tus> -m <num_headers> -o <outdir>`, and
`run.sh` honours a `CPPLET=` override for the binary. The run asserts
nothing and prints a three-row wall-clock table. Today (a) ≈ (b) is
the EXPECTED result — a fresh `Compiler` per input re-lexes every
header and re-creates every instance, so mode (b) saves only process
startup — and (c) losing to both is an expected possibility: it pays
the ProgramMerger walk + ODR dedup over K copies of every header's
definitions with no header/instance sharing yet. This table is the
baseline the L0 header-token cache and the L2 shared InstanceRegistry
must visibly beat.

Measured in the 2026-08-20 feature-night container (defaults K=20,
M=5; representative of two consecutive runs):

| mode | wall(ms) | exit |
|---|---|---|
| (a) 20 separate processes | 1585 | 0 |
| (b) one multi-input process | 1439 | 0 |
| (c) one --program run | 1697 | 0 |

(c) is ~7% slower than (a) and ~18% slower than (b) — the honest
merge-cost number L0/L2 must beat.
