# Code generation — module map (2026-12-23)

Design and reasons: docs/design/codegen.md. State: step 6 (cpplet
itself runs as generated C: `tools/self-native.sh`). A construct without a translation is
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
- src/lir/build_expr.cpp values, places, calls · build_scalar.cpp
  arithmetic and conversions · build_stmt.cpp statements, declarations,
  contract checks · build_object.cpp class and array objects: where a result is
  built, copies, aggregates, default member initialisers, constructors, `new`
  and `delete` · build_poly.cpp vtables, thunks, construction tables, RTTI,
  virtual calls, conversions to bases · build_member_ptr.cpp pointers to
  members · build_scope.cpp cleanups: what each way out of a scope destroys ·
  build_exception.cpp `throw`, handlers, landing pads · build_coroutine.cpp
  what surrounds a coroutine's body · build_runtime.cpp the operations std/
  leaves to the implementation, as calls of the runtime (`kCalls`: one line per
  operation, with the machine types the runtime function takes).
- src/lir/unwind.cpp — `settle`, after the building: which calls can throw, and
  what goes when they cannot.
- src/ir/object_init.h, allocation.h, result_lend.h, exception_rules.h — the decisions about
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
- **Cleanups.** A scope's cleanup exists at most three times: inline, as a chain
  of blocks that all jumps out share, and as another that exceptions share. A
  selector register says where a chain goes on. An object that may or may not exist (a temporary in one arm of `?:`)
  gets a flag register. A destructor that does nothing is neither called nor
  tracked.
- **Statics.** Constant initialisation is data. The rest runs in `init`, by
  position, except that a global not proven dynamic is initialised before the
  first initialiser that reads it. Destruction registers with `cpl_at_exit` or
  `cpl_at_thread_exit`; all namespace-scope `thread_local`s share one function,
  called before each use.
- **Threads.** Atomic operations, the mutex and the guard of a function-local
  static are `static inline` functions of the prelude (c_prelude.h), so that the
  thread sanitizer sees them; `cpl_wait` / `cpl_wake`, thread start, join and the
  clocks are in src/rt/runtime.cpp. A static's guard: `cpl_guard_acquire` says
  whether this thread initialises, `cpl_guard_set` 1 ends it and 0 gives it up.

## Virtual functions and bases

- **Vtables** are read-only data, one group per (complete class, base, offset),
  laid out by `Class::abi_vtables`: virtual-base and vcall offsets, offset to
  top, RTTI, entries. An entry that must adjust `this` or the result is its own
  small function (`thunk_…`, `destroy_…`, `delete_…`).
- **Construction table.** Constructors and destructors of a class with virtual
  bases take one more `ptr` after `this`. Null: the object is complete, so the
  function also builds or destroys the virtual bases, and uses its class's own
  table. Otherwise the object is a base, and the table lists the vtables of that
  base inside the complete class: first the tables to pass on to its own
  non-virtual bases, then pairs of vtable address and vptr offset, then null.
- **Vptrs are stored** where the Tree IR has `InitVPtrs`, and earlier in one
  case: an argument of a base's constructor names `this`, whose conversion to a
  virtual base reads the vptr ([class.cdtor]/3).
- **Where a virtual base is**: a constant offset when the object is known to be
  a complete one of that class, or in a call from its constructor or destructor
  to a base's; otherwise read from the vtable.
- **RTTI object**: a `std::type_info` followed by the number of bases and, for
  each, its RTTI object, its offset (or where the vtable keeps it) and flags
  (1 public, 2 virtual). `cpl_dynamic_cast` in src/rt/runtime.cpp walks it; keep
  `struct Rtti` there and `ModuleBuilder::rtti` in step.
- **Pointers to members** are the target's own encoding
  (`CXXABI::encode_member_pointer`). A pointer to data member is an integer with
  -1 for null, so zeroed storage is not null: `null_members` stores the -1s after
  every zeroing. A pointer to member function is two words and travels like a
  class object, by address.

## Exceptions

- **The edge.** `Inst::to` of a call is where an exception out of it continues.
  The callee has returned with the exception pending (`cpl_exc`, thread-local).
  `exc_take` picks it up; from then on nothing is pending, so a cleanup's calls
  are ordinary calls. `resume` makes it pending again and returns.
- **`unwinds_`** says who takes an exception here: the handlers of a `try`, the
  caller, or `std::terminate`. `landing()` makes the pad: it runs the exception
  chain of each scope up to there.
- **`contained`**: a destructor run by unwinding that throws ends the program.
  A destructor run by a normal exit does not: its scope is still open, so the
  rest of the scope is destroyed. During a `return` the result is destroyed as
  well (`result_exists`); a named result keeps its place among the locals.
- **`guarded(undo, body)`** is a scope only exceptions run: storage of `new`,
  elements built so far, a static's guard. A `Try` whose only `Catch` is
  `kUnwindCleanupCatch` is one too.
- **Each destruction is a step of its own** (`add_cleanup` opens blocks), because
  the next must run when it throws.
- **Handler tables** are filled when all functions are built, since they list
  every thrown type the program has. `struct ExcMatch` in src/rt/runtime.cpp and
  `fill_handlers` must agree.
- **Edges are optimistic.** The builder puts one on every call, and bookkeeping
  registers (`own_flag`) wherever a pad might ask. `settle` removes what is not
  needed; do not try to be clever earlier.

## Coroutines

- **`enter_…` and `destroy_…`** (`coroutine_operation`) are the two operations of
  a frame class, in a data object whose address is the frame's first word. Both
  end alike when the body throws; they read the frame's state after an exception
  but never after a normal return, when the frame may be gone.
- **`coro_resume` and `coro_destroy`** are one function each per program. They
  loop over `cpl_coro_next()`, the coroutine control was transferred to.
- The order of the first frame members and the state values are in
  src/ir/coroutine_frame_layout.h, for the lowering and both backends.

## Landmines

- A scope knows the statement it spans (`Scope::block`), which `go` searches for
  the label of a `goto`. A new kind of scope without one looks like a
  full-expression, and a jump inside it would end it.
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
- `emit()` of a call may open a landing pad, which appends blocks: take no
  reference into `f_.blocks` across it.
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
supported yet; DIFF, listed in tests/backend-c.txt with its reason (`<test>.in@<triple>`: for that target alone; `<test>.in?`: it may agree by chance). A listed
test that agrees FAILs. `@passed` there pins how many tests pass, `@passed <suite>@<triple>` for a target: raise it with
each landing.
