# Code generation: a second backend (#303)

Status: **IN PROGRESS**, 2026-12-22. Steps 0 to 3 (§9) have landed; §9.1
to §9.3 have what steps 1 to 3 showed. §0 lists the
decisions: 1, 5 and 6 are made, the others are recommendations that everything
after §0 assumes. Line numbers are those of 873ab0a1.

## 0. Decisions

| # | Question | Recommendation |
|---|---|---|
| 1 | Does a code generator read the Tree IR directly? | **Decided by the owner, 2026-12-22: no.** A new low-level IR (**LIR**, §3) sits between them. All C++ semantics end in the Tree IR → LIR lowering; a code generator only translates machine-level operations. |
| 2 | First code generator | **C**, compiled by gcc or clang (C11 plus the GNU extensions both accept). WASM is not planned (2026-12-23); it could come from the same C through clang. A direct WASM or LLVM generator would read the same LIR. |
| 3 | Who evaluates constants? | **The interpreter, always.** `ir::Backend` splits into three interfaces (§2.2). A code generator never implements `evaluate_expr`. |
| 4 | Exceptions in generated C | **A pending-exception check after each call that may throw** (§6.1). Not `setjmp`. |
| 5 | The runtime library | **Decided by the owner, 2026-12-22: C++, built from the sources the interpreter already uses** (§5), so both backends format and compute alike by construction. |
| 6 | Threads | **Decided by the owner, 2026-12-22: generated code uses real OS threads.** Cooperative switching stays a property of the interpreter only (§6.3). |
| 7 | Unit of output | **The whole program**, as now. No separate compilation, no mangling, no linking against foreign C++. |

Decision 1 is the one that is expensive to change later.

## 1. Where we are

### 1.1 What is ready

- **Layout.** `CXXABI` answers record layout, vtable groups, construction
  vtables, member-pointer encoding, array cookies and the `type_info` layout,
  for three targets. A code generator needs no layout logic of its own.
- **Memory.** Since #2300 T7e every guest object is bytes in the target's
  layout. Generated code can use the same model without a translation step.
- **Typed IR.** The unit and std corpora pass `CPPLET_UNTYPED_STRICT=1`.
- **A finished module.** After `drop_unreferenced_instance_bodies`
  (compiler.cpp) nothing adds functions to the `ir::Module` any more.

The last point settles #288 (lowering calls back into semantics), which
docs/build-system.md used to call a hard prerequisite. It is a prerequisite for a clean
*front end*. A code generator starts from the finished module, after those
calls are over, so #288 does not block it.

### 1.2 What is missing: semantics that live in the interpreter

ir.h states the rule "ALL semantics expressible in IR, no interpreter-only
shortcuts". Exceptions follow it. Much else does not. These regions of
cps_interp.cpp, about 2,500 of its 11,564 lines, decide what a C++ program
*means*:

| Decision | Where |
|---|---|
| Which object a prvalue is built in: elision, NRVO, aggregate elements | `return_slot`, `collect_lends`, `in_place_init_var` (5032–5350) |
| Which default member initialisers run when storage is created | `member_nsdmi_mode`, `init_bytes_nsdmi` (2382–2510) |
| How an aggregate is assembled and what its missing elements get | `assemble_construct` (5352) |
| `new` / `delete`: allocation function, cookie, order, unwinding of a partly built array | 6315–6975 |
| Which scope cleanups are live on an exit, a backward `goto` included | `cleanup_live`, `block_order`, `cleanup_in_range` (4873–4990) |
| Virtual bases, vptr stores, thunks, `dynamic_cast` | 2541–2990 |
| Handler matching, exception object lifetime | 304–366, 6975–7150 |
| Coroutine resume, destroy and unhandled exceptions | 1255–1475 |
| Contract violation dispatch | 7168 |

A generator that read the Tree IR would implement this list a second time, and
a WASM or LLVM generator a third. That is the reason for LIR.

Three smaller leaks:

- **Facts read from the AST.** `is_deleted_function`, `is_explicitly_defaulted`,
  `class_lacks_default_ctor` and `Class::field_init_ast` reach `Node`s at run time.
- **Dispatch by name.** 66 `__cpplet_*` intrinsics; the coroutine resume
  function (`"__" + leaf + "_resume"`); `__cpp_contracts_invoke`;
  `__terminate_handler`; a first parameter called `this`.
- **Reflection at run time.** `try_dispatch_meta` queries the `SymbolTable`.

### 1.3 Why it is worth it

Sorting 3,000 `int`s through `std::sort` takes 5.1 s under `--execute`: about
2.3 s of compilation (the same file with the sort never called) and 2.8 s of
interpretation. The same algorithm built by g++ sorts **300,000** `int`s in
0.07 s at `-O0`. That is a factor of thousands, and it is why real programs
cannot be used as tests today.

## 2. Architecture

### 2.1 Layers

```
AST ──ir::Lowerer──▶ Tree IR (ir::Module) ──┬──▶ cps_interp: constants, --execute
                                            │
                                            └──lir::Builder──▶ LIR ──▶ verify, dump
                                                                │
                                                                ├──▶ C generator ──▶ .c ──cc──▶ program
                                                                └──▶ (later) WASM, LLVM
                                                                                     ▲
                    target::Target / CXXABI: asked by the Lowerer,                   │
                    the interpreter and lir::Builder; never by a generator    libcpplet_rt.a
```

| Directory | Contents | May include |
|---|---|---|
| src/ir/ | Tree IR, as now | as now |
| src/lir/ | `lir.h`, the builder (one file per area of §4), verifier, dump | ir/, target/ |
| src/backends/c/ | the C generator | lir/, target/ (scalar facts only), text_format.h (numbers to text) |
| src/backends/cps_interp/ | the interpreter, as now | as now, minus semantics/ after step 0 |
| src/rt/ | the runtime of generated programs | runtime/, ir/soft*, ir/wide.h, text_format.h, target/ |

**What each IR is for.** The Tree IR stays a C++ representation on purpose. It
is not a half-finished low-level IR, and making it simpler is not a goal.

| | Tree IR | LIR |
|---|---|---|
| Already decided | names, overloads, templates, types, conversions | also object placement, lifetimes, layout, evaluation order |
| Still visible | classes, objects and their lifetimes, references, constructors, scopes, source positions | registers, bytes, jumps, calls |
| Needed for | constant evaluation, undefined-behaviour traps, checks on the finished program, diagnostics | translation to a machine or to C |

A constant evaluation must say "this reads a member that was never initialised"
at a source position. That needs the left column. A code generator needs none
of it. So a new C++ feature adds to the Tree IR what the interpreter and the
checks need to see, and to the builder how it is carried out; LIR itself should
rarely change.

**Two boundaries, both checked by a script in CI:**

1. Nothing in src/lir/ or src/backends/c/ includes parser/ or semantics/.
2. src/backends/c/ does not include ir/ir.h. A generator that cannot name an
   `ir::Class` cannot take a C++ decision.

### 2.2 The `Backend` base class

`ir::Backend` mixes three jobs. Its users already need only one each: the
constant folds and `evaluate_static_asserts` call `evaluate_expr` and
`evaluate_to_string`; `Compiler::run_pipeline` calls `evaluate` and
`evaluate_main`, the second of which is not even virtual (#843). Split it:

```cpp
// src/ir/constant_evaluator.h — asked by the folds and static_assert.
class ConstantEvaluator {
public:
    virtual ~ConstantEvaluator() = default;
    virtual void load(const Module& m) = 0;                 // was compile_module
    virtual Value evaluate_expr(const IrNode& expr) = 0;
    virtual std::optional<std::string> evaluate_to_string(const IrNode& expr) = 0;
};

// src/backends/program_runner.h — `--execute`.
struct RunResult {
    int exit_code = 1;
    std::string failure;            // a trap's text; empty on a clean end
    ExecutionLiveness liveness;     // #906
};
class ProgramRunner {
public:
    virtual ~ProgramRunner() = default;
    virtual RunResult run(const ir::Module& m, const std::vector<std::string>& argv,
                          RuntimeHost& host) = 0;
};

// src/backends/code_generator.h — ahead-of-time output.
class CodeGenerator {
public:
    virtual ~CodeGenerator() = default;
    virtual bool generate(const lir::Module& m, const CodeGenOptions& opts,
                          OutputSink& out, Diagnostics& diag) = 0;
};
```

`CpsInterpBackend` implements the first two. The C generator implements the
third. "Build with `cc` and run" is a second `ProgramRunner` that owns a
`CodeGenerator`, so the test harness can switch runners without knowing which
one it has.

The comment in constexpr_eval.h that expects WASM and LLVM backends to answer
`evaluate_expr` through a JIT is retired. A constant evaluation must detect
undefined behaviour and work for a target the host cannot run; generated code
does neither.

### 2.3 Pipeline

`Compiler::run_pipeline` gets two stop points after `Stage::TreeIr`:
`Stage::Lir` (`--dump-lir`) and `Stage::EmitC` (`--emit-c`, to stdout or
`-o out.c`). Both run after the static asserts and every error gate, so a
rejected program never reaches the builder. `--execute` keeps meaning the
interpreter; `--execute --backend=c` builds and runs the generated program.

## 3. LIR

LIR is a control-flow graph over registers and bytes. It has no classes, no
references, no constructors, no scopes and no overloads.

**Types:** `i8 i16 i32 i64 i128`, `f16 bf16 f32 f64 f80 f128`, `ptr`. Integers
have no sign; operations do (`sdiv` / `udiv`), as in LLVM. `bool` is an `i8`
holding 0 or 1.

**Storage:** virtual *registers*, assignable more than once, and stack *slots*
(a size and an alignment). A scalar whose address is never taken lives in a
register, everything else in a slot. LIR is deliberately not SSA: C variables
and WASM locals are mutable, and LLVM builds SSA itself from stack slots.

**Operations:**

| Group | Operations |
|---|---|
| Memory | `load T`, `store T`, `copy n`, `move n`, `fill n`, `slot_addr`, `data_addr`, `func_addr` |
| Arithmetic | per width and format; signed overflow **wraps**, as the interpreter does at run time |
| Address | `ptr_add` in bytes. Offsets are already folded; there is no `field` operation |
| Conversion | `trunc sext zext fptosi fptoui sitofp uitofp fpconv ptrtoint inttoptr` |
| Calls | `call f(args)`, `call_ptr p : sig(args)`, `rt name(args)` |
| Exceptions | `exc_take`, `resume`; an optional `unwind bb` on every call |
| Atomic | `atomic_load`, `atomic_store`, `atomic_rmw`, `atomic_cas`, `fence`, with a memory order (§6.3) |
| Block ends | `br`, `cond_br`, `switch`, `ret`, `trap "text"`, `unreachable` |

A bit-field becomes load, shift, mask and store in the builder.

**Module:** functions; *data objects* (bytes, alignment, read-only flag, and
relocations of the form "pointer to X + n at offset k"); the target. String
literals, vtables and `type_info` objects are all data objects.

**Unwinding is an edge, not a mechanism.** A call that may throw names the
block to continue in. The C generator turns the edge into a check, an LLVM
generator into `invoke`, a WASM one into `try`. A call without the edge is one
the builder proved, or the language guarantees, not to throw.

**The verifier** runs after every build: operand types match, every register
is written before it is read on every path, blocks end once, call signatures
match, slots are accessed inside their size where the offset is constant.

Example, for `int f(int n) { S s = make(n); return s.v + g(s); }` where `S`
has a destructor:

```
func @f(%n: i32) -> i32
  slot $s size 4 align 4
bb0:
  %p = slot_addr $s
  call @make(%p, %n) unwind bb3        ; nothing to destroy yet
  %a = load i32 %p
  %b = call @g(%p) unwind bb2
  %r = add i32 %a, %b
  call @S.dtor(%p)                     ; noexcept: no edge
  ret %r
bb2:
  %e = exc_take
  call @S.dtor(%p)
  resume %e
bb3:
  resume                               ; still pending: leave it so
```

## 4. Lowering Tree IR to LIR

### 4.1 One answer per question

The danger of a second consumer is two answers to one question. The rule:

- **A fact goes on the Tree IR**, stamped once by the `Lowerer`: "this
  constructor is deleted", "this class owns its NSDMIs", "this function is
  intrinsic N".
- **A decision both consumers take goes into a shared function in src/ir/**,
  asked by the interpreter and the builder. `result_lend.h`,
  `member_ctor_owns_nsdmi`, `construct_calls_ctor` and `base_subobject_offset`
  already work this way.
- **The expansion of a decision into steps belongs to the builder.** The
  interpreter keeps its own expansion.

So each row of §1.2 is taken in two moves: extract the decision from the
interpreter with no change in behaviour (its suites prove it), then use it in
the builder.

### 4.2 The rows of §1.2

- **Result objects.** Every function returning a class takes the address of
  the result object as a hidden first parameter. `collect_lends` answers
  "which expression builds into this destination" at run time; the builder asks
  the same question once per site and passes the destination down.
- **Default member initialisers.** The three modes of `init_bytes_nsdmi`
  become a static walk that emits stores and calls. For an array it is a loop.
- **Aggregates.** Members are initialised in declaration order at the
  destination. `aggregate_child_slots` already maps children to slots.
- **`new` and `delete`.** Allocation, cookie, construction loop, and an unwind
  edge that destroys what was built and frees the storage.
- **Cleanups.** A cleanup whose object is certainly built, or certainly not, on
  an exit is decided statically. Otherwise a one-byte *live flag* register is
  set after construction and tested before destruction. Each scope emits its
  cleanup at most three times: in line where it ends, for the jumps out of it,
  and for unwinding, where a second exception means `std::terminate`. A register
  selects where to continue, so many `return`s do not multiply destructor calls.
- **Virtual dispatch.** Load the vptr, load the entry, call. Thunks become
  small functions, vtable groups data objects; both come from
  `Class::abi_vtables`. Virtual-base offsets are read from the vtable.
- **`dynamic_cast` and handler matching.** Runtime calls over the list of bases
  that follows each class's `type_info` (docs/maps/codegen.md).

**Evaluation order** is fixed here and nowhere else. The builder emits operands
in the order the interpreter evaluates them (arguments left to right, the right
side of an assignment first), one operation per statement. C's own unspecified
order never applies.

**Placeholders** become `trap "reason"`, so a program fails exactly where the
interpreter fails, and only if it gets there.

### 4.3 ABI: what is asked of the target layer

The builder uses the existing `CXXABI` questions and adds none. Two points:

- **The calling convention is private.** Both sides of every call are ours, so
  classes always travel by address, both as result and as parameter: by-address
  classes as the Tree IR already passes them (D2'), trivially copyable ones as a
  pointer to a copy the caller makes. The designed `CXXABI::class_passing` stays
  undeclared until `extern "C"` calls to foreign code need it.
- **Every pointer in a signature is `ptr`.** A virtual call through a base's
  signature then has the same type as the override. C requires that, and WASM
  traps without it.

### 4.4 Kept out of the first version

- **Reflection at run time** (`try_dispatch_meta`): the builder reports an
  error. What the folds resolve before lowering works.
- **`extern "C"` functions without a body**: an error. They belong to the
  C-interop session of docs/build-system.md, which was waiting for this backend.
- **A `main` with an `envp` parameter**: rejected, as today.

## 5. The C generator and its runtime

**Shape of the output.** One `.c` file: a target check, declarations, data,
functions. Registers are C locals, slots are aligned `unsigned char` arrays,
blocks are labels. The function of §3 becomes:

```c
static int32_t f12_f(int32_t r0) {
    _Alignas(4) unsigned char s0[4];
    int32_t r1, r2; void* e;
    f7_make(s0, r0);
    if (CPL_UNLIKELY(cpl_exc)) return 0;
    r1 = cpl_load_i32(s0);
    r2 = f9_g(s0);
    if (CPL_UNLIKELY(cpl_exc)) goto b2;
    r1 = (int32_t)((uint32_t)r1 + (uint32_t)r2);
    f3_S_dtor(s0);
    return r1;
b2: e = cpl_exc_take();
    f3_S_dtor(s0);
    cpl_exc = e;
    return 0;
}
```

This text was compiled by hand with gcc 13 and clang 18, at `-O0`, at `-O2` and
under the address and undefined-behaviour sanitizers, and gives the right
result on both paths. (`bb3` only takes and resumes, so it folds into the
early return.)

**The output must not contain C's undefined behaviour**, or the C compiler may
"optimise" a valid C++ program:

- Loads and stores go through `memcpy` helpers, so strict aliasing never applies.
- Signed arithmetic is done unsigned and converted back.
- Shift counts are masked; float-to-integer goes through a helper.
- Division tests for zero, which traps, and for `INT_MIN / -1`, which wraps, as the interpreter does.
- `-ffp-contract=off`; i386 uses SSE2, because LIR already states where the
  x87 excess format applies.
- Floating order is `__builtin_isless` and its kin, not `<`: this is a defect of
  GCC 15, not of the output. After `a < b`, `b < a` and `a == b` were all false
  (a NaN), it folds a later `a != b` to false (`-O1` and up).

**Function addresses must be even.** The Itanium encoding on x86 uses the low
bit of a member function pointer to mean "virtual". At `-Os` both compilers
place functions at odd addresses, and gcc ignores `-falign-functions=2` there.
Every function whose address is taken gets `__attribute__((aligned(2)))`,
which was checked to work with both.

**Names** are `f<number>_<leaf>`, numbered in module order, so the output is
deterministic and two outputs can be compared.

**The runtime, `libcpplet_rt.a`,** is the library every generated program links
with. It holds what a program needs at run time and the generated C does not
contain. It is written in C++ and called through `extern "C"` functions:

| Part | Source |
|---|---|
| Floating-point text, `<cmath>`, `f80` / `f128` arithmetic | the files the interpreter uses: `ir/softfloat.h`, `softmath`, `softtrans`, `text_format.h`, `wide.h` |
| Files, clock, environment, standard streams | the interpreter's `DefaultRuntimeHost` |
| Allocation, exceptions, `dynamic_cast`, exit order, OS threads | new; the interpreter does these in its own memory model |

std/ headers are not part of it: they are guest code, compiled with the program.

Sharing the first two rows means the last digit of `std::cout << 0.1` cannot
differ between the backends. The rejected alternative, a runtime in plain C, needs a
second implementation of about 4,100 lines of numeric code, or libc's versions,
which need not agree with ours. The price is that building the library takes a
C++ compiler and linking pulls in the C++ standard library. When cpplet can
compile its own runtime, that goes away.

## 6. The difficult features

### 6.1 Exceptions

Two functions deep, 200 million iterations with no throw, and 2 million that
always throw (gcc -O2, this machine):

| Scheme | No throw | Always throws |
|---|---|---|
| Pending-exception check | 0.58 s | < 0.01 s |
| `setjmp` / `longjmp` | 1.48 s | 0.03 s |
| g++'s tables, for reference | 0.54 s | 1.7 s |

The check costs almost nothing here. It also needs no `volatile` locals and no
platform support, so it works unchanged on WASM.

One rule makes it correct: **a cleanup runs with no exception pending.** An
unwind block first takes the exception out (`exc_take`), runs the destructors,
then puts it back (`resume`). Otherwise the first call inside a destructor
would look as if it had thrown.

The exception object, its reference count, the stack of active handlers and the
`uncaught_exceptions` count live in the runtime, with the semantics
`ExcObject` has today.

A throwing analysis keeps the checks down: `noexcept` functions, and functions
that contain no throw and call only such functions, need none. It runs on the
finished LIR (src/lir/unwind.cpp): the builder gives every call an edge, and
afterwards the edges nothing can take go, with the blocks behind them.

### 6.2 Coroutines

`lower_coroutines` already turns a coroutine into a frame class and a resume
function with a state switch, so a suspended coroutine needs no stack of its
own. What is left is what surrounds the body: finding the resume function, the
destroy and unwind entries, calling `unhandled_exception`.

- **Operations.** The first word of a frame is the address of two functions of
  its class, `enter_…` (resume) and `destroy_…`, set by the ramp through
  `__cpplet_coro_init(frame)`. They call the resume function; an exception out of
  it destroys the body's objects, goes to `unhandled_exception`, and the final
  await follows. The interpreter does the same and knows a frame by its address
  instead.
- **A handle is the frame's address.** The promise is at a fixed place behind the
  first two members, which depends on its alignment alone
  (`coroutine_frame::promise_offset`), so `from_promise` and `promise()` are
  arithmetic in both backends. The interpreter used to answer "the current
  frame".
- **Symmetric transfer nests no calls.** `await_suspend` returning a handle
  leaves it with `__cpplet_coro_transfer` and the coroutine returns; whoever
  resumed it resumes that one next.
- **The frame is freed** by the resume function itself, after the promise and the
  parameter copies ended: a coroutine may be destroyed inside its own
  `await_suspend`, so no caller touches the frame afterwards. In the interpreter
  a handle used later is now a use after free, as it is in C++.
- **`std::noop_coroutine()`** is a static frame without operations.

### 6.3 Threads

A guest `std::thread` is an OS thread. The interpreter keeps its cooperative
scheduler. Both run the same std/ headers, so whatever std/ takes for granted
about cooperative switching had to become explicit (step 5t):

| Assumed cooperative switching | Now |
|---|---|
| `std::atomic`: every operation was a plain read or write of `value_` | `__cpplet_atomic_*` intrinsics (load, store, exchange, compare-exchange, fetch-op) carrying the memory order |
| the reference counts of `shared_ptr`, `exception_ptr`, `stop_token` | the same atomic operations |
| `std::mutex`: a word the scheduler polls | keeps its word; generated code waits on it |
| `condition_variable`, semaphores, latches, barriers, `shared_mutex`, timed and recursive mutexes: `throw 0` stubs | plain C++ in std/ over `__cpplet_wait(address, expected, time)` and `__cpplet_wake(address, all)`, the same code for both backends |
| Function-local statics: the guard is set *before* the initialiser runs, so a second thread would use an object still being built | `cpl_guard_acquire` and `cpl_guard_set`: the others wait; a throw lets the next one try |

The interpreter implements the new intrinsics as ordinary operations: it
switches threads only at synchronisation points, so they are atomic there by
construction. A thread that waits does so in the scheduler, and time is virtual:
it passes when every thread waits, so a test with a timeout takes no time and
always ends the same way.

LIR has no atomic instruction. The operations are calls of `static inline`
functions of the C prelude over the `__atomic_*` builtins, which work on plain
bytes; written there and not in the runtime library, the thread sanitizer sees
them.

In generated code:

- The pending exception and the active handlers are per thread
  (`_Thread_local`). The benchmark of §6.1 gives the same times with a
  thread-local flag: 0.58 s with gcc, 0.50 s with clang.
- A guest `thread_local` is a `_Thread_local` block, initialised on first use;
  the runtime runs its destructors when the thread ends.
- The exit-time destructor list and the exception reference counts are guarded.

**Testing.** The interpreter's order of threads is one legal order, not the
expected one: one test depends on it and is listed in tests/backend-c.txt. The
threaded tests also run under `-fsanitize=thread`, which is what checks this
table (`CPPLET_CC="gcc -fsanitize=thread"`).

### 6.4 Globals and constants

Initialisation runs at startup in the interpreter's order
(`init_globals_eagerly`), as one generated function. Exit-time destructors are
registered as each object is completed.

A `constexpr` variable must be evaluated at compile time, because
`if consteval` can observe it. The interpreter evaluates it, and its result, an
`ObjectImage`, already has what a data object needs: bytes, plus the origin of
every pointer in them. Placing other constant-initialised globals the same way
is an optimisation for later.

## 7. Undefined behaviour

The interpreter traps on undefined behaviour: bounds, use after free, reads of
uninitialised memory. Generated code does not, and is not meant to. The two
backends therefore promise the same result only for programs that are defined.

- The end of a *defined* program must be identical: exit code, output, and the
  text for an uncaught exception, `std::terminate` or a contract violation.
- Guest objects are real C arrays and real heap blocks, so building the output
  with `-fsanitize=address,undefined` is a useful second check.

## 8. Testing

The corpora are the specification, and no golden is written for the second
backend. `./cpplet-test --backend=c` (and `CPPLET_BACKEND=c` for the bash
runners) compiles, builds and runs each behavioural test and compares it with
the same expectation.

Of the 4,885 `tree_interp` tests, 4,130 run to completion, about 500 are
rejected at compile time, so they never reach a code generator, and about 240
end in a trap or a termination. (Classified by expected exit code and text, so
approximate.) The last group splits: terminations the language defines must
match; traps on undefined behaviour are listed, each with its reason, in one
file the harness reads. A test on that list that starts to agree fails the
run, so the list cannot go stale.

Other checks:

- **Liveness.** The runtime reports entering `main`, and the text of a trap,
  through a pipe the runner opens (`CPPLET_REPORT_FD`), so "exit 0, never ran"
  is caught here too and a trap is told from a program that exits with 1.
- **Traps the program ends in** (division by zero, a Placeholder, a function
  without a body) must happen at the same point of the output. Their wording is
  not compared: the golden has the interpreter's, with its backtrace.
- **Both compilers**, `-O0` on every push; `-O2` and sanitizers nightly. A
  difference between `-O0` and `-O2` points to undefined behaviour in our C.
- **LIR goldens** for a few dozen small shapes, not for the whole corpus.
- **Bootstrap** (step 6): the C that native cpplet generates for cpplet must
  equal, byte for byte, the C the g++-built cpplet generates.

## 9. Steps

Each step is a landing or a short series, gated like any other. The unit suite
through the C backend counts up from step 1, and a passing test may not fail
again.

| Step | Content | Done when | Size |
|---|---|---|---|
| 0 | **Landed.** Preparation, no change in behaviour: split `Backend`; intrinsics as an enum on `Function`; AST-backed facts stamped on the Tree IR; direct links to the coroutine resume function; correct the #288 claim in build-system.md | all suites unchanged; cps_interp includes nothing from semantics/ except the reflection registry | M |
| 1 | **Landed.** LIR, verifier, dump; builder and C generator for scalars, pointers, control flow, calls, simple globals; minimal runtime; harness mode | tests without classes pass; time per test measured | L |
| 2 | **Landed.** Classes: layout, constructors, result objects, NSDMI, aggregates, cleanups, `new` / `delete`, statics | tests without virtual functions or exceptions pass | XL |
| 3 | **Landed.** Virtual functions and bases, RTTI, `dynamic_cast`, member pointers | same, with them | L |
| 4 | **Landed.** Exceptions | the tests that use `throw` pass | L |
| 5 | **Landed.** Coroutines, floating point, files, text | the std suite passes, threaded tests aside | L |
| 5t | **Landed.** Threads: the intrinsics and std/ changes of §6.3, OS threads | the threaded tests pass, also under `-fsanitize=thread` | M |
| 6 | **Landed.** cpplet compiled by cpplet, as a native program | its unit suite passes; the bootstrap comparison holds | L |
| 7 | **Landed.** i386 and aarch64 (under qemu): the std suite too, both in the gate. No WASM (decided 2026-12-23) | both corpora pass for both | S |
| 8 | **Decided 2026-12-24: no** (§9.9). Should the interpreter run LIR? | a decision with numbers | – |

Steps 1 and 2 carry the risk. **Stop and reconsider after step 1** if LIR needed
C++ concepts to work, or if a test takes too long to build.

Step 8 is worth asking because Miri, Rust's undefined-behaviour checker, runs
Rust's mid-level IR and not its syntax tree. If the interpreter ran LIR, the
2,500 lines of §1.2 would exist once. Against it: LIR would have to
carry lifetimes and provenance, and the interpreter is the oracle this work
depends on. §9.9 has the numbers and the decision.

### 9.1 What step 1 showed

- **LIR needed no C++ concept.** Its types are integers, floats and pointers;
  classes, references and constness end in the builder.
- **Every test without classes passes**: 498 of 527. 25 differ because they
  test undefined behaviour or the interpreter's own addresses, and 4 need
  threads or a dynamically initialised `thread_local` (step 5t). In the whole
  unit suite 1,475 tests pass, 31 differ for a listed reason, and about 3,480
  wait for later steps, most of them for destructors and class objects.
- **The C is clean**: the same result with gcc and clang from `-O0` to `-O3`
  and under the address and undefined-behaviour sanitizers.
- **Time per test**: 0.08 to 0.11 s, against 0.006 s in the interpreter; the
  difference is compiling and linking. No test of step 1 pulls in a container, so the
  cost of a large header (§11) is still open.
- **i386 and aarch64 already pass the same 498 tests**, the latter under qemu.
  Step 7 is smaller than planned.

### 9.2 What step 2 showed

- **Unit suite through C: 4,067 tests pass** (1,475 after step 1), 83 differ for
  a listed reason, 836 wait. **std suite: 694** (88), none differs, 511 wait. The
  numbers are the same with gcc `-O0` and clang `-O2`, for the unit suite also
  under the sanitizers; i386 has one fewer there, a test it skips.
- **What waits** is almost all in later steps: `throw` first (304 unit and 336
  std tests), then virtual functions and bases, pointers to members, coroutines.
  About 20 unit tests name something else, each once or twice: a class without a
  valid layout, a `constinit` class object at block scope, a constant class
  object whose value depends on `if consteval`, array `new` through a
  constructor whose default arguments the lowering leaves out.
- **Time per test with containers**: 0.1 s more than in the interpreter, where
  the test takes 1.1 to 2.3 s, nearly all of it in the front end. gcc needs 20 to
  50 ms for the C of such a program, because only reachable functions are
  emitted. The first risk of §11 did not come true.
- **Two bugs the goldens alone did not show**: a derived result built where a
  smaller base goes, and elements of `new T[n][2]{…}` left unzeroed. The
  sanitizers and garbage in fresh heap memory did; the harness now always asks
  the allocator for garbage (`MALLOC_PERTURB_`).
- **The Tree IR had two type errors the interpreter tolerated**: a defaulted
  `<=>` over a base returned a `partial_ordering` from a `strong_ordering`
  function (fixed), and the initialiser count of a brace-elided nested array
  `new` counts clauses, not elements (the builder does not rely on it).

### 9.3 What step 3 showed

- **Unit suite through C: 4,334 tests pass** (4,067 after step 2), 106 differ
  for a listed reason, 551 wait. **std suite: 725** (694), none differs,
  481 wait. i386, aarch64, clang `-O2` and the sanitizers agree.
- **What waits**: `throw` in 359 unit and about 400 std tests, coroutines in
  about 140, floating-point functions and text in about 60, threads, files. So
  step 4 opens the most tests by far.
- **LIR needed nothing new.** Vtables, RTTI objects and thunks are data and small
  functions; a virtual call is a load and a `call_ptr`.
- **No VTT.** A constructor of a class with virtual bases takes one pointer to a
  list of (vtable, vptr offset) pairs, null for a complete object. It replaces
  the hidden "most derived" flag of step 2 and the two constructor variants of
  the Itanium ABI. Nothing outside the program sees it, because the calling
  convention is private (§4.3); the layout of objects and vtables is still the
  ABI's.
- **Random class hierarchies** found what the goldens did not. A script writes a
  program with bases, virtual bases, covariant results, casts and pointers to
  members, and compares its output with g++. It found two bugs in the builder
  and one in the front end; the last 300 programs agree, on the three targets
  and under the sanitizers.
- **The builder refuses what the interpreter let pass.** An object initialised
  from one of an unrelated class with the same layout ran before. Refusing it
  exposed wrong code in the front end, now fixed: a `dynamic_cast` to the
  operand's own base searched the whole object; `f()` in a `const` member
  function had the type of the overload without `const`; `B b = A{};` as a member
  initializer or an array element skipped `A::operator B()`; an `auto` member of
  a class template could keep a type that names a parameter of another template.

### 9.4 What step 4 showed

- **Unit suite through C: 4,692 tests pass** (4,334 after step 3), 114 differ
  for a listed reason, 191 wait. **std suite: 1,115** (725), none differs,
  91 wait. i386 has one fewer, a test it skips; aarch64 has the same. The tests
  about exceptions also pass under the sanitizers.
- **What waits**: coroutines, threads, files, floating-point functions and text.
  About 15 unit tests name something else, most of them a class without a valid
  layout or an array `new` through a constructor whose default arguments the
  lowering leaves out.
- **LIR needed one edge and two operations**, as planned. The runtime holds the
  exception objects, the active handlers and the matching; which handler takes
  what is decided at build time by src/ir/exception_rules.h, which the
  interpreter asks too, and reaches the program as a table per handler.
- **Throwing at every point found what goldens did not.** A script writes a
  program full of objects, loops, handlers and calls, and runs it once for each
  place that can throw, against clang++ and g++. It found an old bug of the
  lowering, in both backends: a by-value argument was destroyed although its
  converting constructor had thrown. Since then 230 programs agree, some of them
  through gcc `-O2`, clang `-O2` and the interpreter.
- **One order is still wrong in both backends**: when an exception ends the
  initialisation of an aggregate, or the full-expression that initialises a
  variable, a temporary made after an earlier member, or before the variable, is
  not destroyed in its exact turn. Everything is destroyed once.

### 9.5 What step 5 showed

- **Unit suite through C: 4,844 tests pass** (4,692 after step 4), 118 differ
  for a listed reason, 37 wait. **std suite: 1,203** (1,115), none
  differs, 3 wait.
- **What waits**: threads (step 5t), and about 15 unit tests that name something
  else, as after step 4.
- **LIR needed nothing new.** A coroutine is two generated functions around the
  resume function; files, text and `<cmath>` are calls of the runtime, listed in
  one table (`kCalls`, src/lir/build_runtime.cpp). `<cmath>` and number text use
  the compiler's soft-float code, so both backends print and compute the same
  digits.
- **Three shortcuts of the interpreter went**, because compiled code cannot take
  them: "the current frame" behind `from_promise`, a nested call for every
  symmetric transfer, and frames that were never released. Seven tests had used
  a frame after its end and were corrected.
- **Random coroutines against clang++** found no difference that belongs to the
  C backend. They found three in the ramp, in both backends and older than this
  step: the promise is constructed before the parameter copies
  ([dcl.fct.def.coroutine]/13); an exception in the ramp neither destroys what it
  built nor frees the frame; an aggregate promise that takes the coroutine's
  parameters constructs a class member twice. All three are fixed (the ramp of
  docs/maps/coroutines-lambdas.md). A promise's own `operator new` is still
  ignored.
- **One bug of step 4**: a `goto` to a label inside the same handler ended the
  handler, so it was ended twice.

### 9.6 What step 5t showed

- **One implementation of every primitive** serves both backends: a mutex word,
  a wait and a wake are all the C runtime adds, about 170 lines.
- **Unit suite through C: 4,874 tests pass**, std suite: 1,226, all of them. No test waits for
  threads any more; the 15 that wait name something else, as after step 4.
- **The interpreter's nested runs needed the scheduler too.** A destructor that a
  `delete` runs, a coroutine and an initialiser execute inside a step of the
  thread that started them. There a `join` did nothing. Now such a run waits
  while the other threads go on. Two threads that wait for each other this way
  are refused by name: each sits on the host's stack, and only the last can go on.
- **Writing the headers as the standard has them found ten bugs of the front
  end**, two in class template argument deduction and two in
  `make_index_sequence`. Each has its own test.
- **What is left**: `std::async`, `future` and `packaged_task` are stubs still, as
  is `notify_all_at_thread_exit`.

### 9.7 What step 6 showed

- **`tools/self-native.sh` is the check**: cpplet writes the C of its own
  sources, `cc` makes a program of it, that program passes the unit suite and
  writes the same C again, byte for byte.
  At d9201552: 64 MB of C, 5,945 unit tests pass, and the two that fail start a
  C compiler. It took 17 minutes to write the C, 2.5 to compile it at `-O1` and
  10 for the suite, on a busy 16-core machine.
- **What stopped it were bugs, not missing features.** Most were in the front
  end and seen by neither suite, as they need many files or an unusual shape: a
  lambda's `this` took the class of the same name from another file's unnamed
  namespace; an assignment to a local that hides a parameter was bound to the
  parameter's class; `for (T** p = …; …)` was an expression; a conditional with
  a virtual call for an arm did not build its result in place; `i < 8 ? a : b >>
  (i)` compared `i` with the whole conditional. Each has its own test.
- **The library had to become real where cpplet uses it**: files and streams of
  `<cstdio>`, `std::optional`, the comparison of containers. `std::exit` and
  `std::atexit` were stubs too and are real now.
- **C variadic functions do not exist in either backend** (#2561), so neither
  does the printf family (#2197). cpplet's sources use src/text_format.h where
  the text matters. The traces behind `CPPLET_DBG_*` and `CPPLET_PHASE_TIMING`
  still print with `fprintf` and end a native cpplet with an "internal error".
- **Frames are large**: up to seven times g++'s, as every temporary has its own
  place (#3367). The runtime raises the stack limit to 64 MB, which covers the
  first thread.
- **Native cpplet refuses `--backend=c --execute`**, since std/ cannot start a
  process; `--emit-c` works.

### 9.8 What step 7 showed

- **The std suite passed for both targets at the first run**, all 1,237 tests,
  and the unit suite as before: 4,886 for i386, which skips one more, and 4,887
  for aarch64. The compiler did not change. Layout, scalar formats and calls
  come from src/target/, and the interpreter had already run both corpora for
  both targets.
- **One difference belongs to a target**: on aarch64 a test calls through bytes
  that are no pointer to member function, which C leaves undefined.
- **`__int128` on i386 was in the plan by mistake.** The type does not exist
  there. No bit-field needs it either: none crosses 64 bits without `packed`,
  which neither backend supports.
- **One known difference was a matter of chance**: the test that pins the
  interpreter's schedule of cooperative threads agrees in about 4% of the runs
  with OS threads, and a run that agreed failed as a stale line. Such a test is
  listed as `<test>.in?`.
- **`@passed <suite>@<triple>`** pins the count for each target in both runners.
  The nightly CI runs both suites for both targets.
- **qemu proves less than hardware**: on an x86_64 host it hides most of
  aarch64's weaker memory order, so a missing barrier in the threads of the
  runtime could pass. Nothing here has run on a real aarch64 machine.

### 9.9 What step 8 decided

**The interpreter keeps running the Tree IR.** Measured on ed2ffed76:

- **Two independent executions find bugs that one cannot.** Of the 567 valid
  programs in the open issues, 242 are right in both backends and 17 behave
  differently: 10 are right only as C, and in 7 one backend gives a wrong answer
  where the other refuses the program. Comparing the two finds these without
  another compiler. An interpreter of LIR would share the builder of src/lir/
  with the generated C, and every mistake made there.
- **It would not help with the rest.** 115 programs are silently wrong in both.
  Those come from the front end, above both backends.
- **The interpreter reports undefined behaviour.** 121 of the 126 known
  differences in tests/backend-c.txt are programs it stops with a diagnostic and
  C runs on. LIR has no lifetimes, no provenance and no classes, so each of these
  checks would need new LIR operations that the C generator then ignores.
- **The price of keeping both** is that a rule of §1.2 may exist twice. That is
  bounded: the decisions were moved to src/ir/ in steps 2 to 5, and every
  behavioural test runs in both backends.

Look at this again if the interpreter's speed becomes the limit of a gate, or
if rules start to be written twice.

## 10. Alternatives

- **C straight from the Tree IR.** A shorter way to the first demo. It repeats
  §1.2 in every generator, and evaluation order has to be fixed inside C
  expressions.
- **Make the Tree IR explicit in place, with no LIR.** One source of truth at
  once, but every step rewrites the IR the interpreter, the constant folds and
  the goldens depend on.
- **LLVM first.** Better code, but a very large dependency for a project whose
  README aims at a 5 MB binary. LIR keeps it open as a plugin.
- **WASM first.** The README's goal. It needs structured control flow rebuilt
  from `goto`, its own system interface and an engine to test in, all before
  the first class works. Through C we get it from clang.
- **Generate C++.** Exceptions would come free, but classes would then be laid
  out by the host compiler, not by `CXXABI`.

## 11. Risks and unknowns

- **Build time of tests.** The small sort above lowers to 1,477 functions.
  What gcc or clang needs for that, times 5,000 tests, is not measured. Step 1
  measures it. Ways out: emit only functions reachable from `main`, or a faster
  C compiler for the inner loop.
- **Size of the output for cpplet itself.** One file may be too much for the C
  compiler. Splitting by function is easy, since names are global and stable.
- **Hidden rules in the interpreter.** §1.2 comes from reading, not from a
  proof. The differential run will find what is missing; expect step 2 to file
  issues against the interpreter as well.
- **`__int128` on i386** is not a risk: the type does not exist there. cpplet
  rejects it for that target as g++ and clang do. #2518 is about the front end
  on the 64-bit targets.
