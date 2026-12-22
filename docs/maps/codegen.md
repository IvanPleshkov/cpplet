# Code generation — module map (2026-12-22)

Design and reasons: docs/design/codegen.md. State: step 2 (everything but
virtual functions and bases, RTTI, pointers to members, exceptions, coroutines,
threads and files). A construct without a translation is
refused by name, never approximated.

## Flow

`ir::Module` → `lir::build` (src/lir/builder.cpp) → `lir::verify` →
`CGenerator::generate` (src/backends/c/) → `NativeRunner::run`
(src/backends/native_runner.cpp): writes `program.c` to a temporary directory,
compiles it with `cc`, links `build/rt/<triple>/libcpplet_rt.a`, runs it.

| Entry | Does |
|---|---|
| `--dump-lir` | prints the LIR (`Stage::Lir`; goldens in tests/unit/lir/) |
| `--emit-c [-o f]` | prints the C (`Stage::EmitC`) |
| `--execute --backend=c` | builds and runs it |
| `make rt` | runtime library for i386 and aarch64 too (`make` builds x86_64) |

## Files

- src/lir/lir.h — the instruction set. Registers are typed and mutable; an
  integer has no sign, the operation carries it; a bool is an I8 of 0 or 1.
- src/lir/builder.cpp — module level: which functions and globals are reached
  (a job list from `main`; numbers are discovery order), data bytes and
  relocations, constants (through `ir::ConstantEvaluator`, the only evaluator),
  `init`.
- src/lir/build_expr.cpp values, places, calls, intrinsics · build_scalar.cpp
  arithmetic and conversions · build_stmt.cpp statements, declarations,
  contract checks · build_object.cpp class and array objects: where a result is
  built, copies, aggregates, default member initialisers, constructors, `new`
  and `delete` · build_scope.cpp cleanups: what each way out of a scope destroys.
- src/ir/object_init.h, allocation.h, result_lend.h — the decisions about
  objects that the interpreter and the builder must take alike. Both call them;
  change a rule there, never in one backend.
- src/lir/verify.cpp — types, targets, definitions; a builder bug stops here.
- src/backends/c/c_prelude.h — the helpers every generated file starts with.
- src/rt/runtime.cpp — what a program needs at run time (`cpl_*`), built with
  the compiler's own soft-float code, so both backends compute alike.

## Objects

- **Calls.** Scalars go in registers. A class object is always passed by the
  address of an object the caller owns. A class result is a hidden first `ptr`
  parameter, before `this`; the LIR function returns nothing.
- **`Place`** (builder_internal.h) is an lvalue: a register variable, an address
  plus an offset, a bit-field, or a choice between two of them (`c ? a : b` with
  a bit-field among them).
- **Result objects.** `build_object(place, node)` builds in place; `lend` maps
  the variables that stand for the result onto that place (`placed_`).
- **Zeroing.** `ZeroFill` does nothing where it stands: storage is zeroed before
  the constructor call, when `ModuleBuilder::wants_zero` says some constructor
  asks for it.
- **Cleanups.** A scope's cleanup exists at most twice: once inline, once as a
  chain of blocks that all jumps out share, with a selector register for where
  to go on. An object that may or may not exist (a temporary in one arm of `?:`)
  gets a flag register. A destructor that does nothing is neither called nor
  tracked.
- **Statics.** Constant initialisation is data. The rest runs in `init`, by
  position, except that a global not proven dynamic is initialised before the
  first initialiser that reads it. Destruction registers with `cpl_at_exit` or
  `cpl_at_thread_exit`; all namespace-scope `thread_local`s share one function,
  called before each use.

## Landmines

- Boundaries are checked by `tools/check-layers.sh` (CI): src/lir/ includes no
  parser/ or semantics/, src/backends/c/ no ir/.
- The generated C must hold no undefined behaviour of C: memory goes through
  `memcpy` helpers, signed arithmetic is unsigned, division and shifts are
  checked. The nightly sanitizer run is the check.
- A variable is a register unless `find_addressed` saw its address taken. A new
  expression kind that takes an address must be added there.
- `Unsupported` is reported once per construct; `NeverReached` ends the
  statement after a Placeholder's trap.
- An immediate invocation left as a `Call` is evaluated, not called: its body
  asks `if consteval`.
- `Try` is built as its body alone: a program with a reachable `throw` is
  refused, so no handler can run. Step 4 replaces both.
- Assigning to a reference member (`binds_member`) stores an address; test it
  before class assignment.
- src/rt/ is not part of the compiler: the Makefile keeps it out of `SRCS`.

## Debugging

`--dump-lir`, then `--emit-c`. `CPPLET_KEEP_C=<dir>` keeps `program.c` of a run;
`CPPLET_CC="clang -O2"` names the compiler with its flags. `CPPLET_REPORT_FD` is
set by the runner for the program: it reports `main`, then `trap <text>`.

## Tests

`./cpplet-test --backend=c <test>` or `--suite`, `CPPLET_BACKEND=c` for the bash
runners (tests/lib/backend.sh). Verdicts besides PASS and FAIL: TODO, not
supported yet; DIFF, listed in tests/backend-c.txt with its reason. A listed
test that agrees FAILs. `@passed` there pins how many tests pass: raise it with
each landing.
