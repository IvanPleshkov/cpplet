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

## Multi-TU model

"Linking" is an in-process symbol merge:

- strong definitions must be unique — a duplicate is an ODR
  diagnostic, not a silent pick;
- inline and template entities dedup by canonical name;
- exactly one `main`;
- one merged IR module, one execution.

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

## Header sharing

The cache key for a header pass is a fingerprint of the CONSUMED
macros, ccache-direct-mode style: the first pass through header H
records which macro queries occurred (including queries that answered
"undefined") plus the macro delta H exports. A later inclusion whose
environment gives the same answers is a hit, and the cached result is
spliced in.

Levels, in build order:

- **L0** — token-stream cache (post-preprocess splice);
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

## Backend contract & ABI

The Tree IR plus the intrinsics surface form the named contract a
second backend implements. The `Backend` interface already exists
(ir.h:1010): `compile_module` (ir.h:1017) ingests the module,
`evaluate` (ir.h:1023) runs one function call — both `--execute` and
the constexpr engine route through it — and `evaluate_expr`
(ir.h:1032) materializes standalone expressions. The compile-time half
of the intrinsics surface (`__is_*` traits and friends) folds away
before IR, in `semantics::fold_intrinsics`
(src/semantics/intrinsics.cpp, invoked from `run_pipeline`,
compiler.cpp:805), so a backend only ever sees the runtime
`__cpplet_*` half described under "C dependencies".

Exception handling is the model case, and it is already structural in
the IR: `Throw` (ir.h:423), `Try` (ir.h:432), `Catch` (ir.h:438), plus
the per-scope `cleanup` vectors. The contract comment block above those
kinds (ir.h:397-422) states the rule this axis generalizes: every EH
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
LLD). Its hard prerequisites are #288 (lowering must consume a
finished semantic product instead of calling back into semantics) and
#290 (the backend must stop reaching through `Declaration` into the
parser AST at execution time) — neither is stage-1 work.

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
