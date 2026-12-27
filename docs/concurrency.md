# Concurrency simulation — explicit-stack interpreter + cooperative scheduler

Living tracking doc. Captures the design, the decision record, the
phased plan with status, and the differential-validation strategy for
turning cpplet's tree-walking interpreter into a **deterministic
concurrency oracle**.

**Status: phases 0-6 landed** (see the phased plan in §7). The CEK/CPS
interpreter [`cps_interp`](../src/backends/cps_interp/cps_interp.cpp)
is the sole backend — it drives both `--execute` and every compile-time
`constexpr` site — and it carries the suspend protocol plus the
cooperative round-robin scheduler. The `tree_interp` and `stack_interp`
backends this doc was written against are both gone; references to them
below are historical design record, not live code.

---

## 1. Why this, why now

The interpreter is cpplet's source of truth — it serves BOTH `--execute`
runtime and every compile-time `constexpr` site through one backend.
Making it model concurrency is more valuable than codegen for
correctness: it turns cpplet into a deterministic, reproducible
concurrency simulator (a built-in "loom"/CHESS) covering `std::thread`,
synchronization, honest coroutine testing, and ultimately
`std::execution`.

**The decisive constraint — why CPS / explicit stack and not OS threads
or fibers:** the end goal includes running the simulation **in the
browser** (WASM). Baseline WASM has no OS threads and no native fibers,
so a cooperative scheduler with deterministic interleaving is only
possible if the interpreter's execution stack is **heap data**, not the
host C++ call stack. Reifying the stack (CPS) is therefore not "the
clean-but-expensive option" — it is the *only* mechanism that works for
in-browser deterministic concurrency. The two non-portable options
(OS-thread + baton / GIL, and userspace fibers) are rejected on that
ground.

Secondary payoffs that fall out of the same reification:
- **Deadlock detection** — the cooperative scheduler sees "all threads
  blocked, none wakeable" directly.
- **Codegen readiness** — an explicit stack makes control-flow and
  data-flow explicit, the prerequisite for any codegen; the CEK machine
  later linearises into bytecode far more easily than a tree-walker.

The cheap recursive tree-walker was the right v1, but it has hit its
ceiling: you cannot suspend a deep host-C++ recursion portably.

---

## 2. Decision record

| Decision | Choice | Rationale |
|---|---|---|
| Suspension mechanism | **Explicit-stack (CPS / CEK over IR)** | Only portable-to-WASM way to suspend mid-evaluation. |
| Machine flavour | **Defunctionalised CEK over existing IR** (not a new bytecode) | Cleanest differential validation (same IR, same semantics, only control reified); fastest path to concurrency. Bytecode = later evolution for codegen, built on the now-explicit control flow. |
| Memory model | **Sequential consistency (v1)** | Exactly one thread runs at a time (cooperative) → all writes immediately visible. Relaxed / acquire-release reordering is a later modelling layer. |
| Migration | **Dual backends + differential validation** | New `stack_interp` built alongside `tree_interp`; the old one is the oracle. Flip default only at full parity on the test suite. |
| Scheduling | **Cooperative, deterministic**, switch points at sync ops only (v1) | Reproducible. Interleaving exploration (seeded / bounded-exhaustive) layered on after parity. |

Deferred / explicitly out of scope for v1: bytecode lowering, relaxed
memory model, data-race detection (vector clocks), heap-frame
deallocation, fairness/preemption at arbitrary instruction boundaries.

---

## 3. The machine model (CEK over IR)

No host recursion. Machine state = three heap registers per logical
thread:

- **Frame stack** — call activations. Carries `env` (Variable→Value),
  `this`, and the per-Block **cleanup lists** (RAII dtors to run on any
  exit). Generalises today's `frames_`.
- **Kont stack** — reified continuations: "where evaluation paused inside
  a node." Defunctionalised: one `Kont` variant per recursion point in
  the current `eval` (e.g. `BinOpRhs(op, lhs_val)`, `CallArg(i, …)`,
  `MemberBase(field)`, `AssignVal(place)`, `IfCond(then,else)`, …).
- **Value register** — the `Value`/`Place` currently being passed up.

Trampoline loop (no recursion):
- Work = *eval node N, phase P*: do the non-recursive part; to descend
  into a child, push a `Kont` ("resume N at P+1 with the child's
  result") and set Work = *eval child*.
- Work = *value V ready*: pop the top `Kont`, feed V in → produces new
  Work (descend into another child, or another value).

This is a CEK/SECD machine over the **existing IR** — semantics
unchanged, only control reified.

### State partition (grounded in `tree_interp.cpp`)

| Per-thread (lives in the Thread object) | Shared (lives in the Process/Machine) |
|---|---|
| frame stack (`frames_`) | heap (`heap_`, `heap_array_count_`) |
| exception rethrow stack (`active_exceptions_`) | globals (`globals_`) |
| caught-by-ref storage (`exception_storage_`) | function statics (`static_locals_`) |
| the coroutine transferred to (`coro_next_`) | string pool (`string_pool_*`) |

A **Thread** = {frame stack, kont stack, value reg, exception stacks,
coro cursor}. The **Process** owns shared memory. The scheduler runs one
Thread's trampoline at a time; shared memory is visible to all (SC).
This makes the "per-thread vs shared" refactor fall out of the new
backend's object layout from day one — no separate refactor pass.

---

## 4. Two hard sub-problems (designed in up front)

### 4.1 Exceptions move off the host C++ stack
Today `PendingException` is a real C++ `throw` that unwinds host
recursion; each Block's cleanup runs via host `try/catch`
([tree_ir.md] "Unified RAII cleanup"). In an explicit-stack machine
this is impossible — unwinding becomes **explicit**: on throw, pop
frames running each frame's cleanup list until a `Catch` frame's handler
type matches (reuse `catch_matches` — it survived the rewrite, now in
[`cps_interp.cpp`](../src/backends/cps_interp/cps_interp.cpp)).
The existing per-Block centralised cleanup model maps almost 1:1 onto
explicit frame-popping — this is the main reason the rewrite is
tractable. Significant work, but mechanical.

### 4.2 Coroutine synergy
Coroutines today are compile-time lowering (frame struct + state machine
+ goto). Once the interpreter has a
natively suspendable reified stack, **threads and coroutines can share
one suspend mechanism** — the complex coroutine lowering could
eventually be retired in favour of "save the CEK stack." v1: leave
coroutine lowering as-is (it runs unchanged on the new backend);
unification is a later, separate refactor. Flagged so we don't paint
ourselves into a corner.

---

## 5. Concurrency layer (on top of the explicit stack)

Design record — this is the target shape of the layer, not a claim that
all of it exists. What is built today is the §7 table: threads, mutexes
deadlock detection, the virtual clock and the whole synchronisation
library are live; interleaving exploration is not.

- **Thread** = a saved CEK machine state. Scheduler holds N; runs a
  ready one until it finishes or hits a **suspend** (a sync intrinsic
  returns a `Suspend` signal instead of a value); on suspend the
  trampoline returns to the scheduler with the Thread's state intact
  (it's all heap data).
- **Scheduler** — cooperative, deterministic. `ready` / `blocked`
  queues. Switch points: thread start/join/exit, `mutex` lock/unlock,
  `condition_variable` wait/notify, `atomic` ops, `this_thread::yield`,
  sleep.
- **Virtual clock** — `sleep_for`/timed waits don't really sleep; they
  advance a logical clock (jump to the earliest wake when all runnable
  threads are blocked). A yield and a reading of the clock take a
  microsecond each, so a timed wait also ends beside a thread that only
  yields. Deterministic and fast.
- **Deadlock detection** — all threads blocked with no wakeable → report.
- **Interleaving exploration (the testing superpower)** — seeded
  scheduler; a check mode runs the program across many schedules
  (bounded / exhaustive, loom/CHESS-style) to surface assertion
  failures / deadlocks / (later) races across interleavings.
- **Data-race detection** — later layer (happens-before via vector
  clocks over sync ops).

### Primitive mapping (intrinsics → scheduler)
`std::thread` / `jthread` (+ `stop_token`), `mutex` / `lock_guard` /
`unique_lock`, `condition_variable`, `atomic<T>` + `memory_order` (SC
first), `this_thread::*`, `latch` / `barrier` / `counting_semaphore`.
Magic-static thread-safe init ([stmt.dcl]/4) modelled on top of SC.

---

## 6. Migration & validation (how we land a rewrite this big)

Single backend entry point already exists → two backends can coexist.

1. Build new backend **`stack_interp`** implementing the same `Backend`
   interface (`evaluate_expr`, `evaluate_to_string`, `--execute`).
2. **Differential harness**: run the whole suite (~1655 tests:
   std + unit) through BOTH backends; diff exit code + stdout.
   `tree_interp` is the oracle. "Done for a phase" = byte-identical on
   that phase's covered subset.
3. Grow `stack_interp`'s IrKind coverage until **full parity**.
4. Flip default to `stack_interp`; keep `tree_interp` as a regression
   oracle for a while; retire later.
5. Concurrency (suspend + scheduler + intrinsics) is added **only** to
   `stack_interp` — impossible on the recursive one by construction.

---

## 7. Phased plan (status tracking)

| Phase | Scope | Status |
|---|---|---|
| 0 | Design + this doc; audit eval recursion points → enumerate `Kont` variants; `Machine`/`Frame`/`Kont` interfaces | ✅ |
| 1 | CEK core + full language coverage (expression trampoline; statements/calls/throw still on host stack) — transitional `stack_interp` backend, reached 402/402 | ✅ (retired — superseded by `cps`) |
| 2 | Classes / vtables / ctors / Place (lvalue) konts — reified on the explicit stack | ✅ **402/402** (`cps` backend) |
| 3 | **Explicit exception unwinding** (§4.1) — Throw/Try as `Unwind` mode, cleanup-during-unwind via `KResumeUnwind`, FTry/catch_matches/by-value slice | ✅ **402/402** (`cps` backend) |
| 4 | `cps` is the runtime `--execute` default; `stack_interp` retired | ✅ **flipped** |
| 5 | Unify: `cps` drives BOTH compile-time constexpr (`evaluate_expr` / `evaluate_to_string`) AND runtime; `tree_interp` retired entirely | ✅ **one interpreter, one source of truth** |
| 6 | Suspend protocol + cooperative scheduler + sync intrinsics (`__cpplet_thread_{yield,spawn,join}`, `__cpplet_mutex_{lock,try_lock,unlock}`) + deadlock detection; Process/Thread partition realised (Shared globals/heap, per-thread envs/ctrl/reg/mode); `<thread>`/`<mutex>` layered on top | ✅ **two threads, deterministic round-robin, 942/942 suite** |
| 7 | Rest of the sync surface: condition variables, timed, recursive and shared mutexes, semaphores, latches, barriers and stop callbacks, all plain C++ in std/ over `__cpplet_wait` / `__cpplet_wake`; a virtual clock for the timed waits and for `<chrono>`'s clocks: it moves to the earliest deadline when every thread waits, and by a microsecond per reading | ✅ (`future`, `async`: stubs) |
| 8 | Interleaving exploration (seeded / bounded-exhaustive) + reporting | ❌ |
| 9 | `std::execution` — schedulers on the simulated threads (issue #305) | ❌ |
| – | Generated C runs the same headers on OS threads ([design/codegen.md](design/codegen.md) §6.3) | ✅ |
| later | Relaxed memory model, data-race detector, coroutine/thread suspend unification | ❌ |

This table is the single source of truth for phase status; the numbering
is the one used throughout this document. `<atomic>` needs no phase of
its own: exactly one thread runs at a time, so its intrinsics
([`std/__atomic_ops`](../std/__atomic_ops)) are ordinary operations here and
give sequential consistency.

**A wait inside a nested run.** A destructor that a `delete` runs, a coroutine's
resumption and an initialiser execute on a nested `Machine`, inside a step of
their thread's own. When it waits, `Scheduler::wait_nested` runs the other
threads from there until it may go on. Threads that wait for each other this way
cannot both be served, because the lower one on the host's stack goes on only
after the upper; the scheduler says so instead of reporting a deadlock.

**Phase 1 — first slice (landed):** shared leaf-ops extracted to
[`interp_ops`](../src/backends/interp_ops.h) (`to_bool`/`to_int`/
`apply_bin_op`/`apply_unary_op`) so both backends compute identically.
New `stack_interp` backend (transitional, since retired): EXPRESSION
evaluation runs on the explicit-stack trampoline (CEK), STATEMENTS
recursive (return a `Flow`), CALLS re-enter — the
documented slice-1 simplification. Subset covered: int/bool/float
literals, var read/write, `BinaryOp` (incl. `&&`/`||` short-circuit and
unsigned-aware ops), unary `- ! ~` + `++`/`--`, `Assign`, `Ternary`,
`Convert`, direct `Call`, `if`/`while`/`for`/`return`/`VarDecl`/
`break`/`continue`. Selected via `CPPLET_BACKEND=stack`; default stays
TreeInterp so the suite is untouched (940/0).

**Phase 1 — second slice (landed):** differential harness
`tests/diff-backends.sh` (removed once the second backend went away)
ran the whole `--execute` corpus under both backends and categorised
MATCH / DIFF
(real divergence — must be 0) / UNSUP (coverage gap) / ERR. It drove
three convert/diagnostic DIFFs to fix (int-width masking +
sign-extension, `__builtin_bit_cast` IEEE-754 reinterpretation, P2795
`[[indeterminate]]` read trap) and gated the addition of: pointer
`AddrOf`/`Deref` rvalues, **references** (reference vars + params via
place auto-deref, plus reference-rvalue-into-non-reference-slot deref in
`VarDecl`/`Assign`), and **lazy-initialised globals** (`GlobalRef`
lvalue+rvalue; lazy so an unsupported global init doesn't fail programs
that never touch it). Corpus after this slice: MATCH 139 / DIFF 0.

**Phase 1 — third slice (aggregates + construction, landed):** the
harness gained a per-test wall-clock cap (`HANG` category) after a
pointer-`++` bug spun three runaway processes — `inc_dec` now does
pointer arithmetic (step one cell) like tree-interp. Then the aggregate
value model: recursive `default_value` (structs/arrays as `ValueList`
with base-subobject layout + default-member-initializers), `FieldAccess`
(direct index; reference-field auto-deref for `&x` lambda captures;
polymorphic base-through-derived deferred → UNSUP), `Subscript`
(array + pointer base), `Materialize` (temp slot), and Block `cleanup`
(RAII dtors on every scope-exit path). Object construction:
`Construct` (ctor-init / array / aggregate brace-init), `New`
(all 5 heap modes + a stable `heap_` block model), `Delete`
(`run_complete_destruction`, V1-leak), and `StringConst` (cached
char-cell block). `ir_kind_name` is now exported (precise UNSUP
diagnostics). Corpus after this slice: MATCH 310 / DIFF 0.

**Phase 1 — fourth slice (calls, control, exceptions, contracts — landed):**
function pointers (`FuncAddr` → `Function*`; indirect `Call` resolving the
fn-ptr from `children[0]`, incl. the captureless-lambda null-`this`
prepend), `VirtualCall` (vtable-slot dispatch + name-lookup fallback),
reference-returning `Call`/`VirtualCall` as lvalues. Intrinsic dispatch
(`try_intrinsic`): coroutine `init`/`transfer`/
`coro_done`/`coro_destroy`/`coro_resume` (incl. `promise.
unhandled_exception()` on a throwing body), I/O `write_stdout`/`stderr`/
`read_stdin_byte`, and `__cpplet_terminate`. `Goto`/`Label` (Block
resume-at-label, propagated through loops) — unblocks the coroutine state
machine. **Exceptions via host C++ exceptions** (statements are recursive
on the host stack, so this is the pragmatic path; explicit CEK unwinding
is deferred to Phase 3): `Throw`/`Try`/`Catch` with `catch_matches`
(exact/base/`...`), by-value slicing to the caught base subobject,
reference handlers via a stable storage cell, `active_exceptions_` for
bare `throw;`, Block cleanup on the unwind path, exception-safe frames
(`run_function`/field-init/globals), `NoexceptViolation`, and a top-level
terminate catch. `ContractCheck` (observe/enforce/quick_enforce +
`__cpp_contracts_invoke`), polymorphic `FieldAccess` translation
(`find_field_path_in`/`find_subobject_path_in`), `ExprBlock` (rvalue +
place), and comma-`Block` for-steps. Corpus after this slice: MATCH 399.

**Phase 1 — fifth slice (last three → FULL PARITY, landed):**
virtual-base diamond fixed by binding the ctor's `most_derived_local`
from the Call's `ctor_subobject_call` flag in `run_function` (the vbase
init block reads it to skip vbase init in subobject ctors). C++26
reflection runtime dispatch: `try_dispatch_meta` extracted to the shared
[`interp_ops`](../src/backends/interp_ops.cpp) (tree-interp keeps its own
copy — dedup deferred to the default flip) and called from the bodyless-
function path. The template-for-over-tuple `Placeholder` was a stale
measurement artifact (a broken `-I std` arg join in the ad-hoc tally),
not a real gap — it MATCHes. **FINAL STATUS: MATCH 402 / 402, DIFF 0,
UNSUP 0, HANG 0, ERR 0** — full differential parity with the tree-interp
oracle across the entire `--execute` corpus; default suite still 940/0.

Phase 1 is **done**: the explicit-stack backend (expression trampoline +
recursive statements + host-exception unwinding + re-entrant calls) is a
drop-in, behaviourally-identical alternative to tree-interp, selected via
`CPPLET_BACKEND=stack`.

**Phase 2/3 — fully reified CEK machine (landed):** new
[`cps_interp`](../src/backends/cps_interp/) backend selectable via
`CPPLET_BACKEND=cps`. Single unified control stack (continuations + frame
markers Activation/Scope/Loop/Try/Contract); per-thread state (env stack,
ctrl, reg, mode, coro frames, active exceptions) is heap-resident, with a
Process-shared `Shared` struct for globals/heap/string-pool (the §3
partition). **Calls are reified** — `enter_function` pushes an
ActivationFrame + the body's ExecStmt, the caller's continuation sits
below; on return the activation pops and the caller naturally consumes
`reg`. **All abnormal completion is one `Unwind` mode** (Return / Break /
Continue / Goto / Throw) that pops control entries until the matching
frame: ScopeFrames run their cleanup via `KResumeUnwind` (cleanup-during-
unwind, §4.1's hard part), Loop frames re-arm on Continue, Try frames
match handlers via `catch_matches` with by-value slicing through
`find_subobject_path`, Goto resumes at the labelled child of its Scope,
Activation pops env (and terminates on a noexcept-violation). Hot
constructs reified: `Construct` (ctor-init via the activation mechanism
with `KConstructFinish` yielding the temp), `New` (5 heap modes incl.
placement, with `KNew*` collecting args + the activation), `VirtualCall`
(vtable + `KVCallThis`), indirect calls via `KCallTarget`, polymorphic
`FieldAccess` translation, `ExprBlock`, `ContractCheck` with `FContract`
guard catching predicate throws (det_tag=2 path), `__cpplet_*` intrinsics
(coroutine + I/O + terminate), `coro_resume` with the standard
`promise.unhandled_exception()` catch via `run_entry_uncaught`. **Status:
402/402 MATCH, DIFF 0, UNSUP 0, HANG 0, ERR 0** — full parity with
tree-interp across the entire `--execute` corpus, with **nothing on the
host C++ stack** (statements, calls, exceptions all on the explicit CEK
stack). Default unit suite still 940/0. Selected via
`CPPLET_BACKEND=cps`; cps is slightly slower than `stack` (more bookkeep
per step — use `CAP=20` or higher on the differential harness).

This unblocks the actual goal: **the entire machine is suspendable**.
Cross-call suspension is now a matter of returning from the trampoline's
step loop with the (envs, ctrl, reg, mode, shared) tuple intact — that
was the next phase, and it landed: see phases 4-6 in the §7 table.

---

## 8. Open questions (resolve as we go)

- **Kont granularity**: full defunctionalisation of every recursion
  point vs. a coarser "statement/call frame + small expression
  sub-machine." Leaning full, since a sync op can sit arbitrarily deep
  in an expression (`if (m.try_lock() && …)`).
- **Place/lvalue threading** through the kont stack (assignment targets,
  member chains) — needs the same reification as values.
- **Switch-point granularity**: sync-ops-only (v1) vs. per-atomic-access
  (needed for thorough race exploration). Start coarse.
- **Frame memory**: N reified stacks in the heap; bound depth / pool
  allocation later if needed.

---

## Appendix A — eval-recursion audit & `Kont` catalog (Phase 0)

Audit of the then-current recursive interpreter (`tree_interp.cpp`,
retired — see the status note at the top of this doc). Every
point where evaluation descends into a child on the host C++ stack
becomes a reified continuation (`Kont`) on the explicit stack.

### The three dispatchers + the activation boundary

| Dispatcher | Role | ~line | Recurses via |
|---|---|---|---|
| `Place place_of(node)` | lvalue evaluator | 965 | `place_of`, `rvalue` |
| `Value rvalue(node)` | rvalue evaluator (+ helpers `eval_bin_op`/`_unary_op`/`_call`/`_virtual_call`/`_new`/`_delete`) | 1185 | `rvalue`, `place_of`, `run_stmt` |
| `FlowResult run_stmt(node)` | statement executor | 2167 | `run_stmt`, `rvalue`, `place_of` |
| `run_function` (push/pop `frames_`) | call/activation boundary | ~911 | runs callee body via `run_stmt`; wraps in host `try/catch(PendingException)` |

50 `IrKind` arms total across the three switches.

### `Kont` catalog (≈30 variants)

**Expression (`rvalue`)** — each row's sub-evals run left→right; each
non-terminal sub-eval needs a `Kont`:

| Node | Sub-evals (ordered) | Kont(s) |
|---|---|---|
| `Convert` | `rvalue(e)` | `ConvertK(target)` |
| `LValueToRValue` | `place_of(e)` / `rvalue(e)` | `LToRK` |
| `Assign` | `place_of(lhs)` → `rvalue(rhs)` → store | `AssignDestK(rhsNode)`, `AssignValK(destPlace)` |
| `Ternary` | `rvalue(cond)` → `rvalue(then\|else)` | `TernaryK(then,else)` |
| `BinaryOp` | `rvalue(lhs)` → `rvalue(rhs)` → combine | `BinLhsK(op,rhsNode)`, `BinRhsK(op,lhsVal)` |
| `BinaryOp &&`/`\|\|` | `rvalue(lhs)` → (short-circuit) `rvalue(rhs)` | `AndK(rhsNode)`, `OrK(rhsNode)` |
| `UnaryOp` `!~-+` | `rvalue(operand)` → apply | `UnaryValK(op)` |
| `UnaryOp` `++`/`--` | `place_of(operand)` → read-modify-write | `IncDecK(op)` |
| `UnaryOp` `&` | `place_of(operand)` → addr | `AddrOfK` |
| `UnaryOp` `*` (rvalue) | `rvalue(operand)` → load | `DerefValK` |
| `Call` (direct) | `rvalue(arg_i)`* → activation | `CallArgK(i,callee,acc)` |
| `Call` (indirect) | `rvalue(callee)` → `rvalue(arg_i)`* | `CallTargetK`, `CallArgK(…)` |
| `VirtualCall` | `rvalue(this)` → `rvalue(arg_i)`* → vtable dispatch | `VCallThisK`, `VCallArgK(i,acc)` |
| `Construct` | `rvalue(arg_i)`* → assemble ValueList | `ConstructArgK(i,classRef,acc)` |
| `New` (array) | `rvalue(count)` → alloc [→ `rvalue(ctorArg_i)`*] | `NewCountK`, `NewArgK(i)` |
| `New` (placement) | `rvalue(placeExpr)` [→ `rvalue(init)`] | `NewPlaceK` |
| `Delete` | `rvalue(ptr)` → run dtor(s) | `DeleteK(isArray)` |
| `ExprBlock` | `run_stmt(stmt_i)`* → `rvalue(final)` | `ExprBlockStmtK(i)`, `ExprBlockFinalK` |
| leaves | `IntConst`/`FloatConst`/`BoolConst`/`NullPtrConst`/`StringConst`/`VarRef`/`GlobalRef`/`FuncAddr` | — (no Kont) |

**Lvalue (`place_of`)**:

| Node | Sub-evals | Kont(s) |
|---|---|---|
| `FieldAccess` | `place_of(object)` → +field | `FieldBaseK(fieldIndex)` |
| `Subscript` | `rvalue(index)` → `place_of`/`rvalue(base)` → +idx | `SubIndexK(baseNode)`, `SubBaseK(idxVal)` |
| `Materialize` | `rvalue(e)` → stash → place | `MaterializePlaceK(var)` |
| `UnaryOp` `*` (lvalue) | `rvalue(operand)` | `DerefPlaceK` |
| `Call`/`VirtualCall` (lvalue) | `rvalue(n)` → materialize | `CallPlaceK` |
| `ExprBlock` (lvalue) | `run_stmt(stmt_i)`* → `place_of(final)` | `ExprBlockStmtK(i)`, `ExprBlockFinalPlaceK` |

**Statement (`run_stmt`)**:

| Node | Sub-evals | Kont(s) |
|---|---|---|
| `Block` | `run_stmt(child_i)`* + cleanup on exit | `BlockStmtK(i)` + ScopeFrame |
| `ExprStmt` | `rvalue(e)` → discard | `ExprStmtK` |
| `Return` | `rvalue(e?)` → unwind-to-activation | `ReturnValK` |
| `VarDecl` | `rvalue(init?)` → bind | `VarDeclInitK(var)` |
| `If` | `rvalue(cond)` → `run_stmt(branch)` | `IfCondK(then,else)` |
| `While` | `rvalue(cond)` → `run_stmt(body)` → loop | `WhileCondK(body)`, `WhileBodyK(cond,body)` |
| `For` | `run_stmt(init)` → `rvalue(cond)` → `run_stmt(body)` → `step` → loop | `ForInitK`, `ForCondK`, `ForBodyK`, `ForStepK` |
| `Throw` | `rvalue(operand?)` → begin unwind | `ThrowK` |
| `Try` | `run_stmt(body)` under handler scope → on match `run_stmt(handler)` | `TryBodyK(handlers)` + TryFrame |
| `ContractCheck` | `rvalue(cond)` → check | `ContractK` |
| `Label` | `run_stmt(body?)` | — (trivial) |
| `Break`/`Continue`/`Goto` | none — abnormal-completion signals | — |

### Frame types
`ActivationFrame{env, this, callerResumeKont, cleanup}` ·
`ScopeFrame{node, childIdx, cleanupList}` ·
`LoopFrame{kind, continueTarget, breakTarget}` ·
`TryFrame{handlers, cleanupList}`.

### Abnormal completion — the unification (replaces host throw + FlowResult)
Today `Return`/`Break`/`Continue`/`Goto` ride `FlowResult` return values
and `Throw` rides a host C++ `throw PendingException` (sites at ~2429 /
2515; caught at ~812 / 938 / 2204 / 2528). In the CEK machine all five
become one **`Unwinding{kind, payload, target}`** mode: pop frames,
running each frame's cleanup list, until the matching boundary —
- `Return` → nearest ActivationFrame (resume its `callerResumeKont` with the value),
- `Break`/`Continue` → nearest LoopFrame (break/continue target),
- `Goto` → frame owning the target Label,
- `Throw` → nearest TryFrame whose handler type matches (`catch_matches`); empty stack → terminate.

This is §4.1 and the single largest semantic re-expression. It maps
cleanly onto today's "cleanup runs on EVERY exit path" Block model — the
cleanup list just moves from a host `try/catch` finally onto the
ScopeFrame.

### Suspend hook
A sync intrinsic (reached via `Call`) returns a `Suspend` signal instead
of a `Value`; the trampoline exits to the scheduler with the whole
`Machine` intact (heap data). On resume, the waiting `CallArgK` /
`CallReturnK` receives the eventual value. Suspension is "the loop
stops" — free once the stack is explicit.

### Proposed interfaces (sketch — Phase 0 tail)
```cpp
struct Machine {                 // == one logical thread, fully heap-resident
    std::vector<Frame> frames;   // Activation / Scope / Loop / Try
    std::vector<Kont>  konts;    // continuation stack
    Value              reg;      // value (or Place) being passed up
    Mode               mode;     // Running | Unwinding{kind,payload,target} | Suspended
    // per-thread state lifted off Interpreter:
    std::vector<PendingException> active_exceptions;
};
// trampoline: run until mode != Running (done / suspended / unwinding-settled)
StepResult step(Machine&, Process& shared);   // one descend or one kont-feed
```
`Process` owns the shared memory (`heap_`, `globals_`, `static_locals_`,
`string_pool_*`) — see §3 partition.

**Effort read:** ~30 `Kont` variants + 4 Frame types + the unwinding
unification. Mechanical for §expressions/statements; §4.1 (explicit
unwinding) is the genuinely hard slice. Differential validation against
`tree_interp` (§6) gates every phase.
