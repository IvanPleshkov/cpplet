# Code generation — module map (2026-12-22)

Design and reasons: docs/design/codegen.md. State: step 1 (scalars, pointers,
control flow, calls, simple globals). A construct without a translation is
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
  contract checks.
- src/lir/verify.cpp — types, targets, definitions; a builder bug stops here.
- src/backends/c/c_prelude.h — the helpers every generated file starts with.
- src/rt/runtime.cpp — what a program needs at run time (`cpl_*`), built with
  the compiler's own soft-float code, so both backends compute alike.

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
