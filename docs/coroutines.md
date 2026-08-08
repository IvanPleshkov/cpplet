# Coroutines — multi-tier plan (variant A, standards-conformant)

C++20 coroutines: `co_await` / `co_yield` / `co_return` with full
state-machine lowering. Roadmap entry **B3**. Variant A — a real
CFG split at suspend points, heap-allocated frame, locals spilled
across suspensions, resume/destroy entry points. Not a host-coroutine
cheat: we lower to plain IR that the tree-interp evaluates the same
way it evaluates ordinary functions, with one extra concept (the
frame's saved state index).

Why variant A: cpplet already speaks the constructs coroutines need
(templates, member-access, exceptions, RAII). The pieces we *don't*
have (frame allocation, suspend semantics, state dispatch) are
local, mechanical additions to lowering + interp — and the same
shapes will reuse straight when B7 codegen lands. A host-coroutine
shortcut would solve the interp but punt the real work; we just do
the work.

## Status (as of last update)

Marked **✅ Shipped** on the roadmap. Generator-shaped coroutines
(`co_yield`, `co_return`, `co_await` on stateless / stateful
awaiters, range-based-for iteration) work end-to-end. ~85% of the
C++20 standard surface is covered; documented gaps in the "Standard
gaps" section below are the remaining 15%.

**Tier coverage matrix**

| Tier | Topic | Status |
|------|-------|--------|
| 0 | Detection + `R::promise_type` resolution + `return`-in-coroutine gate | ✅ |
| 1 | Synchronous awaitable rewrite (statement-context) | ✅ |
| 2a | Heap-allocated `__CoroFrame_<fn>` | ✅ |
| 2b | Ramp / resume function split, param fields | ✅ |
| 2c | `coroutine_handle::resume / done / destroy / from_promise` via cpplet intrinsics | ✅ |
| 2d | Full state machine (real suspend on `!await_ready`, goto-dispatched resume) | ✅ |
| 2e | `<coroutine>` integration, `void*` arg + `coroutine_handle<>(void*)` ctor | ✅ |
| 3 | Implicit `unhandled_exception` wrapper + awaiter spilling (all forms) | ✅ |
| 4 | Control-flow flattening (`if` / `while` / `for` with `co_*`) + generic local spilling | ✅ |
| 5 | Range-based-for desugar + operator-overload dispatch | ✅ |

**17 end-to-end tests** under `tests/unit/tree_interp/coroutine_*`,
plus the Tier 0 symbol-dump golden.

## Standard gaps (the remaining ~15%)

Documented here because each is a separate piece of work, mostly
orthogonal to what's already shipped — picking any one off doesn't
disturb the existing tiers.

1. **`std::coroutine_traits<R, ArgTypes…>` specialization** — we
   take the direct `R::promise_type` path in
   `resolve_coroutine_promise_types`. A user specialisation of
   `coroutine_traits` is silently ignored. Fix scope: ~50 lines
   in the resolver to instantiate `coroutine_traits<R, Args…>`
   and follow `::promise_type`.

2. **`promise.await_transform(E)`** — the body's `co_await E` should
   probe `await_transform` on the promise type; if present, rewrite
   to `co_await promise.await_transform(E)`. Fix scope: ~30 lines in
   `lower_coroutines` (probe the promise class's scope, wrap the
   awaiter expr).

3. **`operator co_await` (member / non-member)** — class-typed
   awaiters can define `operator co_await()` returning the actual
   awaiter. We don't probe this. Fix scope: similar to (2).

4. **`await_suspend` return-type variants** — standard allows
   `void` (always suspend), `bool` (suspend iff true), or
   `coroutine_handle<>` (symmetric transfer — resume that handle).
   We treat every shape as `void`. `bool` returns ignored;
   `coroutine_handle<>` returns not dispatched. Fix scope: ~50 lines
   in `build_suspend_protocol` to inspect the picked
   `await_suspend`'s return type and emit the right post-call IR.

5. **`from_promise(p)` standard offsetof path** — `promise()` itself
   now works (#276): the std header calls `__cpplet_coro_promise(ptr_)`,
   which the interpreter answers with a pointer to the frame's
   `promise` slot, and derefs it into the returned `Promise&`. Only
   the reverse direction is still a shortcut — `from_promise` ignores
   its argument and reads `__cpplet_current_frame()` instead of doing
   `&p - offsetof(Frame, promise)`, so it is correct only when called
   from inside the coroutine (which is where `get_return_object`
   calls it).

6. **Member-function coroutines** (`struct S { Task f(); }`) — the
   synth pass plants the frame class at namespace scope, which
   breaks for methods (their return type / `this` access is
   class-scoped). Currently skipped at Tier 0. Fix scope: substantial
   — synth pass needs to either route through a helper class or
   inject into the enclosing class's `ClassBody`.

7. **Template coroutines** (`template<class T> Task<T> f()`) — each
   instantiation needs its own `__CoroFrame_<fn,T>` class. The
   synth pass runs pre-instantiate, so it only sees the primary.
   Fix scope: per-instance synthesis after `instantiate_all`, or
   defer the synth until each template-instance specialisation
   materializes.

8. **Coroutine lambdas** (`[](){ co_yield 1; }`) — `body_has_co`
   correctly returns false for the outer function but the lambda's
   own `operator()` is a method coroutine, which (6) doesn't yet
   support either. Fix: gated on (6).

9. **`std::generator<T>` end-to-end** — `std/generator` has a
   real implementation drives via cpplet intrinsics, but using
   `std::generator<int>` as a coroutine return type requires two
   separate cpplet improvements:
   - **Class-template-as-variable-type instantiation**: `Box<int>
     b;` doesn't trigger on-demand instantiation of `Box<int>` as
     a struct-lowering target. `Box<int>` member access then fails
     in the lowerer.
   - **Using-alias-of-template-id promise lookup**: `using IntGen =
     std::generator<int>;` followed by `IntGen counts()` — promise
     resolver doesn't follow through the alias to the underlying
     class's `promise_type` member.

10. **`std::generator`'s `ranges::elements_of`** — recursive yield
    (`co_yield ranges::elements_of(other_gen)`) for generator
    chaining. Out of scope.

11. **`get_return_object_on_allocation_failure`** — the no-throw
    allocation path: if defined on the promise type, call it
    instead of throwing on alloc failure. Cpplet's `new` doesn't
    fail (the interp's `std::vector` grows or aborts), so this is
    moot until B7 codegen.

12. **Allocator-aware promise** — `operator new(size, args…)` on the
    promise type for per-coroutine custom allocators. Same: moot
    pre-B7.

13. **Per-state destruction in `destroy()`** — standard says
    `destroy()` runs the dtors of locals live at the current
    suspension state. We set `state=-1` and stop; spilled-local
    fields stay in their last-written form. Fix: a per-state
    destructor table on the frame class (a `switch(state)` of
    `field~_<name>~_K.~T()` for each local live at state K).
    Today's interp doesn't run dtors on spilled fields at all,
    so this is a Tier-6 piece coupled with heap-frame free.

14. **Heap-frame deallocation** — cpplet's tree-interp doesn't free
    `new` allocations *at all* (heap blocks live for the run). So
    `destroy()` leaks; but every other `new T` in cpplet also leaks
    in the same way. Fixing this is a tree-interp-wide concern, not
    a coroutine concern.

15. **Symmetric transfer tail-call** — when `await_suspend` returns
    a `coroutine_handle<>`, the standard says to "resume that handle"
    via tail-call. Stacks must not grow. We just call `.resume()`
    recursively in (4), so the host stack grows linearly with await
    chain depth. Real fix: emit a loop in the dispatcher that
    walks the returned handle chain instead of recursing.

16. **`coroutine_handle<MyPromise>` (typed) implicit conversion** —
    only `coroutine_handle<void>(void*)` ctor is wired. A user
    awaiter typed `await_suspend(coroutine_handle<MyPromise>)` won't
    auto-convert from cpplet's raw void* arg. Fix: parallel ctor on
    the primary template.

17. **`co_await` in non-statement context** — `auto x = co_await E;`
    is documented as Tier-2 deferred. The protocol returns `void`
    today (after `await_resume`'s result is discarded). Tier-6
    polish: thread the `await_resume` result through as the value
    of the `co_await` expression so it can bind to user variables.

18. **`co_await` inside a ternary or other conditional expr** —
    statement-context only today. Same root cause as (17).

19. **`co_await` inside an active try-block crossing a suspend** —
    the catch handlers must re-establish on resume. Likely works
    because the goto re-enters the same IR Try block, but not
    tested extensively.

20. **Multiple `await_suspend` overloads per awaiter** — we route
    through a single match. Multi-overload awaiters (e.g. one
    accepting `coroutine_handle<>`, another `coroutine_handle<P>`)
    need richer pick logic.

**Scope assessment**: gaps (1)–(4) are the most impactful — they
unlock the task/coroutine + scheduler pattern (cppcoro-style
awaitable libraries). Gaps (6)–(8) cover member-function /
template / lambda coroutines. Gap (5) + (9) unlock `std::generator`.
The rest are either polish or coupled with heap-allocator support
(13–14) or codegen (11–12).

For the generator pattern alone (`for (auto x : g()) ...`),
coverage is ~95%: it works fully with user-defined generator
classes today.

## Scope

In scope:
- Free-function coroutines (`task f() { co_await …; co_return …; }`).
- Member-function coroutines (`*this` captured in frame).
- Generator pattern (`co_yield`).
- Task pattern (`co_await`) with the three `await_suspend` return
  shapes (`void` / `bool` / `coroutine_handle<>`).
- `await_transform` if the promise provides one.
- `operator co_await` member / non-member.
- `unhandled_exception` and the body's implicit `try { … } catch (...)`.
- `final_suspend`'s noexcept-or-terminate guarantee.
- `coroutine_handle<>` / `coroutine_handle<Promise>` runtime: `resume`,
  `destroy`, `done`, `address`, `from_address`, `from_promise`,
  `promise`.
- `suspend_never` / `suspend_always` end-to-end.
- `std/generator` smoke test (compile + iterate a few values).

Out of scope (deferred to a later pass — call out under "Deferred"):
- Coroutine lambdas (`[](){ co_yield 1; }`). Captured-frame lifetime is
  thorny and orthogonal.
- Symmetric transfer's tail-call optimization. We honour the calling
  convention semantically (resume the returned handle) but don't
  optimise the host stack.
- `get_return_object_on_allocation_failure` (no-throw allocation).
  We always go through throwing `operator new`.
- Allocator-aware promise (`operator new(size, args…)`). Plain
  `new`/`delete` only.
- Concept-constrained `awaitable` validation diagnostics. We accept
  any shape that follows the member-set; missing members surface as
  ordinary lookup errors at lowering time.
- `std::generator`'s `ranges::elements_of` integration. We compile
  the header but don't exercise the recursive-yield path.

## Prerequisites (all ✅)

- ✅ Templates / template-arg deduction (M-series) — needed for
  `coroutine_traits<R, Args…>::promise_type`.
- ✅ Member-access + method-call lowering — for `promise.foo(…)`,
  `awaiter.await_*()`.
- ✅ `noexcept` enforcement (B5) — `final_suspend()` must be marked
  `noexcept`; violations call `terminate`.
- ✅ Exceptions (B5) — implicit `try { body } catch (...) {
  promise.unhandled_exception(); }` wrapping. `PendingException`
  unwind through suspended frames (frame destroy path).
- ✅ RAII cleanup model (B5) — local destructors must run on the
  *destroy* path AND on the normal-completion path, but **must not**
  run when the coroutine merely suspends.
- ✅ `__builtin_coro_promise` synthetic builtin (B4.5) — `from_promise`
  back-converts `Promise*` to frame pointer; already a parser-side
  passthrough.
- ✅ `std/coroutine` parses (uses `coroutine_traits`,
  `coroutine_handle`, `suspend_never`, `suspend_always`).

## Architectural shape

A coroutine function becomes three things at IR time:

1. **The ramp** — what the caller actually invokes. Allocates the
   frame, runs the ctor for the promise (and ctor/move for spilled
   args), runs `get_return_object()` to obtain the return value, runs
   `co_await promise.initial_suspend()`, and then either returns the
   return-object (if `initial_suspend` actually suspends) or
   continues into the body inlined as state-0.
2. **The body** — the original function body, transformed:
   - Wrapped in `try { … } catch (...) { promise.unhandled_exception();
     goto __final; }`.
   - Each `co_await` / `co_yield` / `co_return` rewritten per the
     standard rules.
   - Locals whose live range crosses a suspend point are *spilled* —
     they become frame fields instead of `ir::Function::locals`.
3. **The resume / destroy entry points** — one function-shaped IR
   node each, parameterised by the frame pointer. `resume` does a
   `switch(state) { case 0: goto resume_0; case 1: goto resume_1; …
   }` and re-enters the body at the right label. `destroy` does a
   `switch(state) { case N: <run cleanup for state-N's live locals>;
   delete frame; }`.

The interp learns one new concept — the *coroutine frame* — and one
new IR shape (`IrKind::Suspend`). Everything else reuses existing
machinery: `Block`, `Label`, `Goto`, `Try`/`Catch`, `Call`,
`Materialize`, `Throw`.

### The frame

```
struct CoroFrame_<fn> {
    void (*resume)(void*);      // dispatcher
    void (*destroy)(void*);     // cleanup + delete
    int   state;                // 0 = initial, -1 = done, N = suspended at point N
    Promise promise;
    <copies of args>            // each by-value param copied; by-ref param's source pointer captured
    <spilled locals>            // any local whose live range crosses a suspend
};
```

State conventions:
- `state == 0` — never resumed yet (post-allocation, pre-body).
- `state == N` (N > 0) — suspended at suspend-point N; `resume()`
  jumps to `resume_label_N` after `await_resume()`.
- `state == -1` — final-suspended OR completed-and-destroyed. `done()`
  returns true.

`coroutine_handle::address()` returns the frame pointer; `from_address`
inverts. `coroutine_handle<Promise>::promise()` returns
`*(Promise*)(frame + offsetof(promise))`. `from_promise(p)` does the
reverse via `__builtin_coro_promise(&p, alignof(Promise), true)` —
which the intrinsics pass folds to a pointer-subtraction.

## Tier 0 — Detection & promise-type resolution

**Goal**: a function with `co_*` in its body is recognised as a
coroutine, its promise type is resolved, and a flag is set on the IR
function. No body transformation yet.

### Checklist

- [ ] **AST walker `body_has_co_construct(const Node& body)`** — scans
  for `CoAwaitExpr` / `CoYieldExpr` / `CoReturnStmt`, recurses through
  Blocks / IfStmts / TryStmts / etc. Returns true on first hit.
- [ ] **Declaration flag**: `Declaration::is_coroutine` (defaults
  false). Scope-builder sets it in `register_func_def` after the body
  is folded.
- [ ] **Promise-type cache**: `Declaration::promise_type_node` — owned
  `NodePtr` holding the resolved promise type (a TemplateId / NameRef
  / QualifiedName). Resolved via on-demand instantiation of
  `std::coroutine_traits<ReturnType, ParamTypes…>::promise_type`.
- [ ] **Resolution helper**: new `semantics::resolve_promise_type(decl,
  st)` — builds the `coroutine_traits<R, Args…>` TemplateId, runs the
  existing instantiation machinery, follows `::promise_type` (which is
  a using-alias on the trait spec). Returns nullptr on failure (will
  be a diagnostic).
- [ ] **`ir::Function::is_coroutine`** + `ir::Function::promise_class`
  — propagated by lowering when it sees `Declaration::is_coroutine`.
- [ ] **Co-construct validity gate**: emit error when `co_*` appears
  in a `constexpr` / `consteval` function, in a function with a
  variadic parameter pack already being expanded (the body's `co_*`
  vs a pack expansion mid-folding), in a coroutine returning `auto`
  without a trailing return type (deduced return is forbidden for
  coroutines).
- [ ] **Co-return / regular-return validity**: error when `return
  expr;` appears in a coroutine, and (separately) when `co_return`
  appears in a non-coroutine.

### Corner cases

- A function with only `CoReturnStmt` (no `co_await` / `co_yield`)
  is still a coroutine. Detection has to OR all three.
- A function whose body is a function-try-block (`func() try { … }
  catch (…) { … }`) — the body lives under a `TryStmt`. Walker must
  descend through it.
- `co_*` inside a nested lambda must NOT classify the enclosing
  function as a coroutine. Walker stops descent at `LambdaExpr`.
- `co_await` inside `decltype` / `noexcept(…)` operand: standard says
  unevaluated-operand `co_*` is ill-formed. Diagnose.
- `co_*` inside a default-argument expression: standard forbids.
  Diagnose at the parser-side scoping rules; resolution helper falls
  back to "not a coroutine" classification.
- Generic / abbreviated function-template coroutines: detection runs
  per-instance after substitution, since the body folds the same.
- A coroutine inside a member function of a class template: promise
  resolution needs the instance's substituted return type.

## Tier 1 — Awaitable lowering (no state machine yet)

**Goal**: simulate `co_await` synchronously when the awaiter is
`await_ready() == true`. No frame, no state. This isolates the
expression-level rewrite from the control-flow split.

The transformation per [expr.await]/3:

```
co_await E
```

becomes (where `__a` is a fresh temp):

```
{
    auto&& __awaitable = <get awaitable from E>;
    auto&& __awaiter   = <get awaiter from __awaitable>;
    if (!__awaiter.await_ready()) {
        // Tier 2 fills this branch in.
        <suspend>;
    }
    __awaiter.await_resume()
}
```

"Get awaitable from E":
1. If the promise type has `await_transform`, replace `E` with
   `promise.await_transform(E)`.
2. Otherwise, `E` itself is the awaitable.

"Get awaiter from awaitable":
1. If the awaitable has a member `operator co_await()`, call it.
2. Else if a non-member `operator co_await(awaitable)` exists, call it.
3. Else the awaitable IS the awaiter.

`co_yield E` → `co_await promise.yield_value(E)`. Straight rewrite.

### Checklist

- [ ] **AST rewrite pass**: new
  [`lower_coroutines`](../src/semantics/lower_coroutines.cpp) (planned
  filename) runs after `mark_dependent_names` + `instantiate_all` so
  the promise type is concrete. Walks coroutine FuncDefs and rewrites
  each `CoAwaitExpr` / `CoYieldExpr` per the above.
- [ ] **Awaitable resolution helper**: probes for
  `operator co_await` member then non-member via the overload picker;
  if neither, returns the awaitable as the awaiter.
- [ ] **`await_transform` probe**: checks promise class scope for a
  `await_transform` member. If present, wraps `E`.
- [ ] **Synchronous `await_ready==true` path**: if the awaiter's
  `await_ready` folds to constexpr true (e.g. `suspend_never`), the
  suspend branch is dropped at lowering time (no state assigned).
  This lets `co_await suspend_never{};` lower trivially and exercises
  the path before frames exist.
- [ ] **Test**: a coroutine that only does `co_await suspend_never{};`
  + `co_return;` and immediately completes. Verifies the rewrite +
  promise lifecycle wiring without touching state-machine code.

### Corner cases

- `co_await E` where `E` itself contains `co_await`: the inner
  rewrite must happen first (post-order). The outer rewrite then
  sees the inner's temp as its operand.
- `co_await E` where the awaitable is a prvalue: must be
  materialised (already handled by `IrKind::Materialize`) — the
  awaiter's `await_resume()` may return a reference to the awaitable
  state.
- `co_yield E` where `E` is itself the awaiter (uncommon, but
  `promise.yield_value(E)` returns an awaitable). The rewrite is
  uniform — `co_yield` always wraps through `yield_value`.
- `co_await E` where the value-category of `E` matters: `E` is bound
  per the usual reference rules — if the promise's `await_transform`
  takes `T&&` vs `const T&`, overload resolution disambiguates.
- `co_await` with no `await_transform` and no `operator co_await`
  but the type has `await_*` members directly — that's the
  "awaitable is its own awaiter" case.
- A class that defines BOTH `operator co_await` member AND
  `await_ready` directly. Per the standard the member `operator
  co_await` is preferred. Our overload-picker path naturally handles
  this; the awaitable-resolution helper just picks the operator if
  found and never looks at `await_ready` on the raw class.
- A non-member `operator co_await` brought in by ADL from the
  awaitable's namespace — uses the existing ADL machinery.
- `void`-returning `await_resume`: the `co_await` expression's type
  is `void`. Result must not bind to a name. Today's overload picker
  + member-call lowering returns void cleanly; this is a no-op for
  us.

## Tier 2 — Frame & state-machine lowering

Split across three sub-tiers to keep landings reviewable.

### Tier 2a — Heap-allocated frame (✅ shipped)

The promise no longer lives as a function-local on the ramp's stack;
it sits inside a synthesised `__CoroFrame_<fn>` heap object the
ramp allocates via `new`. Sub-tiers 2b/2c build on this foundation —
real suspension needs the frame to outlive any single resume call,
and `coroutine_handle::from_promise` needs a heap address it can
back-derive into a frame pointer.

**Implementation**:
- New pass [`synth_coroutine_frames`](../src/semantics/lower_coroutines.cpp)
  runs BEFORE `build_scopes` (alongside `lower_lambdas`). For each
  free-function FuncDef whose body holds any `co_*` (lambdas
  excluded), splices a `struct __CoroFrame_<fn> { int state;
  R::promise_type promise; };` AST node into the same root child
  list, right before the FuncDef. Scope-builder then registers it
  uniformly with user-written types.
- The Tier 1 [`lower_coroutines`](../src/semantics/lower_coroutines.cpp)
  rewrite is updated: `__promise` (a stack local of `P` type)
  becomes `__frame` (a stack local of `__CoroFrame_<fn>*` initialised
  by `new __CoroFrame_<fn>`). Every promise reference flows through
  `__frame->promise.X` via the `promise_ref` helper. `__frame->state
  = 0;` is emitted in the prologue.
- Side-fixes in [`src/ir/lower.cpp`](../src/ir/lower.cpp):
  `collect_classes` and `collect_functions` now recurse into nested
  ClassBody — previously `Task::promise_type` produced no `ir::Class`
  / no collected methods, so `Task::promise_type p;` lowered to a
  placeholder regardless of coroutines.

**Test**: [`coroutine_t2_promise_on_heap.in`](../tests/unit/tree_interp/coroutine_t2_promise_on_heap.in)
  — `Task` captures `&promise.current` in `get_return_object`;
  `yield_value(42)` runs during the body; after the ramp returns
  `*t.current_ptr` reads `42` (would dangle on Tier 1's stack
  promise).

**Groundwork for Tier 2c done semantic**: the epilogue sets
`__frame->state = -1;` right before `final_suspend()` runs. This
matches the standard `done()` answer (`true` once the coroutine
has reached final-suspend), and Tier 2c's `coroutine_handle::done()`
will read that field once handle wiring lands. Not user-observable
today because no API exposes the frame pointer.

### Tier 2b — Ramp / resume function split (✅ shipped)

The original FuncDef becomes a **ramp**; a separate synthesised
`void __<fn>_resume(__CoroFrame_<fn>* __frame)` holds the user's
body (with `co_*` rewrites). The synth pass that emitted the frame
class now also splices an empty `__<fn>_resume(...)` stub
declaration next to it so scope-builder registers both uniformly.
`lower_coroutines`:

1. Locates the synth resume function via name in the parent scope,
   finds its `__frame` parameter Declaration.
2. Rewrites `co_*` constructs in the user body, threading
   `__frame` through every promise reference.
3. Reroutes NameRef → ramp-param accesses to
   `__frame->arg_<name>` (the frame class grows one such field per
   parameter, so the resume function — which only knows
   `__frame` — can still read them).
4. Replaces the resume function's empty body with the rewritten
   prologue + body + epilogue.
5. Replaces the ramp's body with: allocate frame, set `state=0`,
   copy each parameter into `__frame->arg_<name>`, call
   `__cpplet_set_current_frame(__frame)`, evaluate
   `__frame->promise.get_return_object()` into `__ret`, call
   `__<fn>_resume(__frame)`, `return __ret`.

A small cleanup hygiene: `st.bind_node_scope(...)` is called for
both new bodies so stale `node_to_scope_` entries from the
destroyed empty body blocks (whose memory the allocator may reuse)
can't leak in via `scope_for`.

### Tier 2c — `coroutine_handle::resume()` / `done()` (✅ shipped)

Wired via cpplet-specific intrinsics rather than IR-level indirect
calls, to keep the IR + interp surface small:

| Intrinsic | Caller | Interp behaviour |
|-----------|--------|------------------|
| `__cpplet_set_current_frame(p)` | ramp before `get_return_object` | pushes `p` on a side-channel stack |
| `__cpplet_current_frame()` | `from_promise` body | returns the top of that stack |
| `__cpplet_coro_resume(p)` | `handle::resume()` | derives `__<fn>_resume` name from `p`'s frame class, calls it |
| `__cpplet_coro_done(p)` | `handle::done()` | reads `((Frame*)p)->state == -1` |

Each is injected by `inject_compiler_builtins` (synth FuncDecl at
root scope). `lower.cpp::register_cpplet_intrinsic_stubs` synth's
a matching `ir::Function*` for each so call resolution succeeds.
The interp's `Interpreter::call` checks `fn.name` against the four
intrinsic names BEFORE the no-body error, dispatching the
side-channel behaviour. `lower_call_expr` got a lookup-by-name
fallback so synth call sites without `resolved_decl` resolve too.

`std/coroutine` was updated: `resume()` / `done()` /
`from_promise()` for both `coroutine_handle<void>` and
`coroutine_handle<Promise>` call these intrinsics. `from_promise`
uses `__cpplet_current_frame()` instead of `__builtin_coro_promise`
— exact `&promise → frame` offset arithmetic is out of scope for
this tier (Place-model doesn't track field-to-frame back-pointers
yet); the pragma is "call `from_promise` from inside
`get_return_object` and you get a valid handle."

### Tier 2d — State machine (✅ shipped)

Real suspend / resume. A coroutine with N suspend points yields a
frame with state ∈ {0…N, -1}; the resume function's first
statements are an if-chain dispatcher that `goto`s into the right
post-suspend label on re-entry.

**Per-suspend-point expansion** (`build_suspend_protocol` in
[`lower_coroutines.cpp`](../src/semantics/lower_coroutines.cpp)):

```
// Before:                       // After:
co_await E;                      if (!E.await_ready()) {
                                     __frame->state = K;
                                     E.await_suspend();
                                     return;          // exit resume
                                 }
                                 __coro_resume_K: {}
                                 E.await_resume();
```

The 3-statement protocol is spliced as siblings at the parent
block's level, **not** wrapped in a new Block — cpplet's `Goto`
searches the current block's direct children for a matching
`Label` and propagates up if not found, but never descends into
nested blocks. So the dispatcher's `goto __coro_resume_K` must
find the label in the same scope; flat splicing makes that work.
The user body's children are spliced flat too: `build_resume_body`
unwraps `user_body->children` into the resume function's outer
block. (Suspends inside nested `if`/`for` blocks then work for
the run-through direction but won't re-enter cleanly — Tier 3
work.)

**State numbering**: `co_await_counter` starts at 0 per coroutine.
`++` to claim each state: 1 → initial_suspend, 2..M → user-body
suspends (assigned by the splicing walker), M+1 → final_suspend.
State -1 is set in the epilogue between `__coro_final:` and
`final_suspend`'s protocol — `handle.done()` returns true once
the epilogue is reached.

**Dispatcher** generated at the top of the resume body:

```
if (__frame->state == 1) goto __coro_resume_1;
if (__frame->state == 2) goto __coro_resume_2;
…
if (__frame->state == M+1) goto __coro_resume_{M+1};
// state == 0 falls through into initial_suspend
```

**Cleanup tolerance**: the suspend-point `return` may skip past a
materialise-temp's VarDecl on a particular call. The Block
evaluator's scope-exit cleanup loop now inspects each cleanup
statement's primary `VarRef`; if the target isn't in `env`, the
dtor call is skipped. Without this, the function-exit cleanup
crashes on uninitialised temps the suspend bypassed.

**Awaiter re-evaluation** (limitation): `E` is evaluated up to 3
times — once for `await_ready`, once for `await_suspend`, once
for `await_resume`. For stateless awaiters (`suspend_never`,
`suspend_always`, fresh `yield_value(N)`-prvalue) the three
evaluations are observationally identical. Spilling the awaiter
to a frame field for single-evaluation semantics is Tier 3 work.

### Tier 3+ — what remains (deferred)

**Goal**: full standards conformance and `std::generator`
end-to-end.

### Body transformation

For each `co_await __awaiter` (post-Tier-1 rewrite), assign a fresh
state index `K` and emit:

```
{
    auto&& __awaiter = …;  // already materialised
    if (!__awaiter.await_ready()) {
        __frame->state = K;
        // spill live locals into frame
        <variant: void / bool / handle>:
            ret_t r = __awaiter.await_suspend(coroutine_handle<P>::from_promise(__frame->promise));
            // void:   fall through to "return to caller"
            // bool:   if (r) goto __return; else goto __resume_K;
            // handle: r.resume(); goto __return;
        __return:
            return /* the ramp's return-object, already stored */;
    }
    __resume_K:
        ;  // (label; re-entry point from the resume dispatcher)
    auto __result = __awaiter.await_resume();
}
```

`__result` is then used as the value of the original `co_await`
expression.

### Frame allocation

Promise-class-aware:
1. If `Promise::operator new(size_t)` exists, use it.
2. Else use global `::operator new(size_t)`.
3. (Skipped: `get_return_object_on_allocation_failure`.)

Destruction (on `coroutine_handle::destroy()` or natural completion):
1. Run cleanup for whichever state the frame is in. State `K`'s
   cleanup destroys exactly the locals live at point K plus the
   promise plus the spilled args.
2. If `Promise::operator delete(void*, size_t)` exists, use it. Else
   `::operator delete`.

### Resume dispatcher

```
void resume_<fn>(void* fr_v) {
    auto* fr = (Frame*)fr_v;
    switch (fr->state) {
        case 0:  goto __body_start;
        case 1:  goto __resume_1;
        case 2:  goto __resume_2;
        …
    }
__body_start:
    try {
        <body, with co_await sites compiled per above>
        fr->promise.return_void();   // (or return_value(...) inserted by co_return rewrite)
    } catch (...) {
        fr->promise.unhandled_exception();
    }
__final:
    {
        auto&& __final_awaiter = fr->promise.final_suspend();
        if (!__final_awaiter.await_ready()) {
            fr->state = -1;
            __final_awaiter.await_suspend(handle_from(fr));
            return;
        }
        __final_awaiter.await_resume();
    }
    destroy_<fn>(fr);   // self-destroy on the no-final-suspend branch
}
```

### Destroy dispatcher

```
void destroy_<fn>(void* fr_v) {
    auto* fr = (Frame*)fr_v;
    switch (fr->state) {
        case 0:    /* nothing — body never started */          break;
        case 1:    <run dtors for locals live at resume_1>;     break;
        case 2:    <run dtors for locals live at resume_2>;     break;
        …
        case -1:   /* final-suspended; nothing live but promise */ break;
    }
    fr->promise.~Promise();
    <destruct each spilled-arg copy>;
    <call promise-class operator delete, or ::operator delete>;
}
```

### Local spilling

A local is "spilled" iff its live range crosses any suspend point.
Live range:
- *Defined at* its declaration (or assignment) point.
- *Used at* any read.
- *Killed at* its enclosing scope's exit.

Conservative-but-correct first pass: spill every local declared
before any suspend point in the same scope. Refinement (later):
proper liveness pass.

Spilled locals:
- Allocated as frame fields, not as `ir::Function::locals`.
- Their VarDecl IR node becomes a placement-construct into the
  frame slot.
- Their scope-exit dtor runs from the destroy dispatcher when the
  state matches.

### Args

By-value params: copied into frame slots at ramp time (move-construct
from the parameter into the frame field).
By-reference params: only the pointer is captured. The standard does
*not* extend the lifetime of the referent — if the caller passes a
temporary, behaviour is undefined. We emit the same code (capture
the pointer) and trust the user.
`this` in a member-function coroutine: capture as a `T*` field; uses
of `this` in the body load from that field.

### Checklist

- [ ] **New IR shapes**:
  - [ ] `IrKind::CoroFrame` — allocate-frame ramp head. Children:
    [args…]. Payload: target Function* (the resume dispatcher).
  - [ ] `IrKind::Suspend` — yield control to caller. Children:
    [await_suspend_call_expr]. Payload: state index + the
    `await_suspend` return shape (void/bool/handle).
  - [ ] `IrKind::CoroState` — set the frame's state field.
    Children: [int_const]. Or fold into Suspend.
  - [ ] `IrKind::CoroResume` — dispatcher head. Children:
    [switch_block, body_block]. (Or reuse Block + Goto + a
    state-dispatch If chain.)
- [ ] **Frame layout side table**: `ir::CoroutineFrame` owned by
  Module — for each coroutine Function, a Frame description (field
  list, offsets, promise type, destructor table indexed by state).
- [ ] **Lowering** (in [`lower_coroutines`](../src/semantics/lower_coroutines.cpp)):
  - [ ] Determine suspend points (post-Tier-1 the count is final).
  - [ ] Run conservative spill analysis.
  - [ ] Build the Frame layout.
  - [ ] Synthesise the ramp.
  - [ ] Synthesise the resume dispatcher.
  - [ ] Synthesise the destroy dispatcher.
  - [ ] Rewrite the original FuncDef into the ramp (its body becomes
    the resume body); register resume / destroy as sibling Functions.
- [ ] **`co_return`**:
  - [ ] `co_return E;` → `promise.return_value(E); goto __final;`.
  - [ ] `co_return;` → `promise.return_void(); goto __final;`.
  - [ ] If the promise type has neither `return_value` nor
    `return_void`, error at lowering time.
- [ ] **`co_yield E`** → already rewritten to `co_await
  promise.yield_value(E)` in Tier 1; no extra work here.
- [ ] **Implicit body try/catch**: wrap the body block in `IrKind::Try`
  with a single wildcard catch that calls `promise.unhandled_exception()`
  and jumps to `__final`. Note: this only protects the *body* — the
  promise ctor, `get_return_object()`, `initial_suspend()`, and
  `final_suspend()` are outside per [dcl.fct.def.coroutine]/15.

### Corner cases

- `co_await` inside `if` / `while` / `for` / `switch` / nested
  blocks. Spill analysis must include locals declared in the
  enclosing scopes that the suspend can see. The label / goto target
  is *inside* the same control-flow structure — when resuming into a
  loop, the loop's enclosing state (the implicit "where in the loop"
  variable, if any) needs to be on the frame.
- `co_await` inside `try`. The C++ standard does NOT forbid this.
  Suspend with an active `try` block means the catch handlers are
  still in effect on resume. Implementation: the `try`'s catch
  handlers re-establish on resume by the same Goto-into-state-K
  path; no special bookkeeping needed in the IR since we re-enter
  the body wrapped in the same IR Try node.
- `co_await` inside a `catch` block. Allowed; same treatment.
- `co_await` in an initializer of a local: `auto x = co_await e;`.
  The local IS the spilled binding; its `await_resume` result is
  what's stored.
- Multiple suspends in a single statement: `f(co_await a, co_await
  b);`. Each suspend gets its own state. Argument-evaluation order
  matters — the spill must preserve the partially-evaluated `a` while
  `b` is being awaited.
- Suspend inside an expression with RAII temporary: the standard
  extends the temporary's lifetime to the end of the full
  expression. If the suspend is inside that full expression, the
  temporary must live across the suspend — i.e. it's a *spilled*
  temporary, even though it has no name.
- A coroutine whose body never reaches a `co_return` and falls off
  the end: the standard says this is well-defined ONLY if the
  promise has `return_void()`. If the promise only has
  `return_value(T)`, falling off is UB. We surface a lowering
  diagnostic in the missing-`return_void` case.
- A `return-statement-with-expression` in a void-returning coroutine
  whose promise has `return_value` — forbidden per
  [stmt.return.coroutine]. We diagnose at Tier 0's validity gate.
- `goto` *into* a suspend point's "after" region: forbidden (would
  re-enter the resume label without running `await_resume`). Diagnose
  if a user-written `goto` targets a `Label` that lives inside a
  state-resume slice.
- `goto` *out of* a region that crosses a suspend: this implies the
  goto target lives in an earlier section. Standard makes this
  well-defined; cleanup of the live-at-source-state locals fires
  before the jump. Hooks into the existing unified-cleanup model — a
  goto running RAII for a spilled local actually destroys the
  *frame field*, not a stack slot, so the dtor IR has to address
  the frame.
- Pack-expanded `co_await` (`(co_await ...as)`) — defer; not common,
  treat as TODO once general `co_await` works.
- Coroutine that returns a class whose ctor allocates: the ramp must
  store the return object somewhere — typically in the frame — so
  that the caller's value-return picks it up after the ramp ends
  even if `initial_suspend` suspends. Sequencing: `get_return_object`
  is called BEFORE `initial_suspend`'s `await_suspend`, so the value
  is materialised on the frame and the ramp returns it.

## Tier 3 — `coroutine_handle` runtime semantics

`std/coroutine`'s handles currently `throw 0` everywhere — they were
sketched-only. We replace the bodies with real implementations
backed by the frame layout.

### Checklist

- [ ] **`coroutine_handle<>::resume()`** → calls the frame's resume
  function pointer.
- [ ] **`coroutine_handle<>::destroy()`** → calls the frame's
  destroy function pointer.
- [ ] **`coroutine_handle<>::done()`** → reads `frame->state == -1`.
- [ ] **`coroutine_handle<>::operator()()`** → alias for `resume`.
- [ ] **`coroutine_handle<>::address()`** → returns `frame`.
- [ ] **`coroutine_handle<>::from_address(p)`** → constructs a
  handle with `ptr_ = p`. Already in the header; no change.
- [ ] **`coroutine_handle<P>::from_promise(p)`** — uses
  `__builtin_coro_promise` to compute the frame pointer from
  `&promise`. The intrinsics pass already accepts the call shape;
  we just have to make it produce the right pointer arithmetic.
  Plan: a new intrinsic-fold path that, given a Promise type whose
  layout is known to lowering, replaces the call with
  `((char*)&promise) - offsetof(Frame, promise)`. (Offsetof IR:
  emit a literal `IntConst` of the offset; lowering knows the Frame
  layout per-coroutine but `from_promise` is called from generic
  code, so we resolve at instantiation time.)
- [x] **`coroutine_handle<P>::promise()`** (#276) — the interpreter
  intrinsic `__cpplet_coro_promise(frame)` finds the frame class's
  `promise` field by name and returns a pointer to that slot; the std
  header derefs it, so the reference aliases the live frame (writes
  through `h.promise().x` are visible to the coroutine body).
- [ ] **`noop_coroutine_handle`**: the standard's special handle
  whose resume / destroy are no-ops. Lower to a singleton frame
  with resume/destroy = no-op function pointers, state always 0.
- [ ] **Hash specialisation**: trivial — pointer hash. Already in the
  header stub.

### Corner cases

- `coroutine_handle<P>` converting to `coroutine_handle<void>`: the
  header already does the right thing structurally (it's a value
  conversion), but the resume/destroy *vtable* is at fixed offsets
  in the frame — so the conversion is a pure type-erasure. Test:
  cast a `coroutine_handle<MyPromise>` to `coroutine_handle<>`, call
  `resume` through it, the right dispatcher fires.
- `from_promise(p)` when `p` is NOT actually inside a frame
  (someone constructed a free-standing `Promise` object): UB. We
  don't diagnose; the offset arithmetic just produces a garbage
  pointer. Standard-conformant.
- Self-referential resume: `await_suspend(h)` calls `h.resume()`
  synchronously, which calls back into the same dispatcher. Stack
  depth limit aside, this is well-defined. Our dispatcher is plain
  iterative IR; no special handling needed.

## Tier 4 — Tree-interp runtime

The interp gains exactly one new concept: the coroutine frame.

### Checklist

- [ ] **`Interpreter::coro_frames_`** — owner pool of frames. Each
  frame is a `vector<Value>` indexed by the FrameLayout's field
  table. The frame's lifetime is from `CoroFrame` (allocation) until
  `destroy_<fn>` fires.
- [ ] **`IrKind::CoroFrame` evaluator**: allocate frame; fill in the
  resume / destroy function pointers (these are `Function*`-shaped
  values that `Call` can dispatch through); init state = 0; copy
  args into the args-slot fields; call promise ctor with args (per
  the rules: ctor-from-args if a matching one exists, else default
  ctor). Returns a pointer-shaped `Value` (the frame address).
- [ ] **`IrKind::Suspend` evaluator**: write the state index into the
  frame; evaluate the `await_suspend` call expression; based on its
  shape, either:
  - void: `return FlowStatus::Returned` from the dispatcher.
  - bool: branch — if true, return to caller; if false, jump back
    to the resume label.
  - handle: call `.resume()` on the returned handle, then return.
- [ ] **Suspended-state representation**: a `Value` whose kind is
  `Pointer` to the frame's storage. Interp's `Call` on a coroutine
  function returns this pointer wrapped per the Function's return
  type. The caller's IR (`auto t = some_coro();`) binds it as the
  return object; subsequent uses route through `coroutine_handle`'s
  member functions.
- [ ] **Resume / destroy as plain Functions**: each dispatcher is an
  `ir::Function` registered on the module. Calling them through a
  function-pointer goes through the existing indirect-call path
  (which already exists for `IrKind::Call` via `payload.callee`).
- [ ] **PendingException across resumes**: a `PendingException`
  thrown inside the body and caught by `unhandled_exception` is
  handled the same as any other catch (B5 machinery). What we have
  to be careful about: if the body's implicit `try` re-throws or
  the user's `try` doesn't handle, the exception escapes the
  dispatcher — the interp's `run_function` for the dispatcher then
  surfaces it to the caller of `handle.resume()`. Standard says this
  is well-defined ("if … exits via an exception, that exception
  propagates to the caller of resume").
- [ ] **noexcept enforcement on `final_suspend`**: the function-tagged
  `is_noexcept` check (B5) already fires when an exception escapes a
  noexcept function. We make sure the dispatcher's path through
  `final_suspend()` runs inside a host frame whose Function has
  `is_noexcept` set, so the existing terminate-on-violation kicks
  in — i.e. wrap the final-suspend section in a synthetic
  noexcept-marked Function or check explicitly at the IR site.

### Corner cases

- The tree-interp's `Value` model doesn't natively know about
  "function pointer". Today's `Call` dispatches through
  `payload.callee` (a static `Function*`). For the dispatchers, the
  frame's `resume`/`destroy` slots have to hold something `Call`
  knows how to invoke. Solution: model them as plain function
  pointers — `Value` kind `Pointer` whose pointee is a Function*.
  Add a `CallIndirect` IR (or extend `Call`'s payload to "either
  Function* or VarRef-loaded-Function*") so `handle.resume()`'s
  lowering can emit `Call(load(frame->resume))`.
- Multiple coroutines outstanding simultaneously (caller has two
  generators alive): each frame is independent, owned by its own
  pointer in `coro_frames_`. `coroutine_handle::destroy()` removes
  the frame from the pool.
- A coroutine that yields a reference to a frame-local: the
  reference is valid until the next resume / destroy. Standard
  semantics — no special interp action; the spill keeps the storage
  alive.
- Recursion through `resume`: the dispatcher calls into the body,
  which awaits another coroutine, which when resumed via
  `await_suspend(handle) { handle.resume(); }` recurses into the
  inner dispatcher. The interp's call stack grows linearly with
  await-chain depth (no symmetric-transfer optimization — out of
  scope).
- `destroy()` called while suspended at a state with live RAII
  locals: the destroy dispatcher runs those dtors. Test: a
  generator that's iterated once (leaving a local RAII guard live)
  and then dropped — guard's dtor fires through destroy.
- `destroy()` called on a `noop_coroutine_handle`: must be a no-op.
  The dispatcher slot is the no-op function pointer (Tier 3).
- `destroy()` called twice: UB per standard. We don't diagnose.

## Tier 5 — `std::generator` end-to-end

The acid test: write a coroutine that yields a few ints, iterate it
via `generator::iterator`, observe the values.

### Checklist

- [ ] Replace `throw 0` stubs in `std/generator`'s `iterator`,
  `begin()`, `end()`, and the promise's `yield_value` /
  `get_return_object` with implementations that compose against the
  Tier 3 / Tier 4 runtime.
- [ ] **Test `tree_interp/coroutine_generator_basic.in`**:
  ```cpp
  #include <coroutine>
  // Manual minimal generator — std::generator is heavy; ours is local.
  struct Gen {
      struct promise_type {
          int current;
          Gen get_return_object() { return Gen{handle::from_promise(*this)}; }
          suspend_always initial_suspend() noexcept { return {}; }
          suspend_always final_suspend() noexcept { return {}; }
          suspend_always yield_value(int v) { current = v; return {}; }
          void return_void() {}
          void unhandled_exception() {}
      };
      using handle = coroutine_handle<promise_type>;
      handle h;
      ~Gen() { if (h) h.destroy(); }
      int next() { h.resume(); return h.promise().current; }
  };
  Gen counts() {
      co_yield 1;
      co_yield 2;
      co_yield 3;
  }
  int main() {
      Gen g = counts();
      return g.next() + g.next() * 10 + g.next() * 100;  // 321
  }
  ```
- [ ] **Test `tree_interp/coroutine_task_basic.in`** — a coroutine
  with `co_await` on a custom awaiter whose `await_suspend` takes a
  `coroutine_handle<>` and synchronously calls `.resume()` on it
  (i.e. no real suspension, exercises the path without scheduling).
- [ ] **Test `tree_interp/coroutine_destroy_unwinds_locals.in`** —
  a coroutine with a RAII local declared before a `co_yield`; the
  test creates the coroutine, resumes once (suspending at the yield),
  destroys it, and checks that the local's dtor fired exactly once.
- [ ] **Test `tree_interp/coroutine_unhandled_exception.in`** — a
  coroutine that throws after `co_yield`; the resume call propagates
  the exception through `unhandled_exception`'s rethrow.
- [ ] **Test `tree_interp/coroutine_final_suspend_noexcept.in`** —
  a promise whose `final_suspend` is mistakenly thrown from triggers
  the B5 noexcept-violation path.

### Corner cases (test-level)

- A coroutine called but never resumed: only `initial_suspend`'s
  setup runs; `destroy` cleans the frame including the (default-
  constructed) promise.
- A coroutine resumed past `final_suspend`: standard says UB. We
  surface it as a dispatcher error (state already -1 — switch hits
  the default and we halt).
- A handle compared via `operator==`: pointer-equality. The header's
  `coroutine_handle` already implements it on `address()`.
- A `coroutine_handle<>` constructed from a non-coroutine address
  (`from_address` on a random `void*`): UB. No diagnostic.

## Test matrix (compact)

| Area | Test name | What it locks down |
|------|-----------|--------------------|
| Tier 0 | `coroutine_detect_minimal.in` | `is_coroutine` flag, promise resolution. |
| Tier 1 | `coroutine_await_sync.in` | `co_await suspend_never{};` round-trips synchronously. |
| Tier 2 | `coroutine_yield_then_resume.in` | Single suspend point, frame allocation, resume dispatcher. |
| Tier 2 | `coroutine_multiple_suspends.in` | State-machine dispatch across 3 states. |
| Tier 2 | `coroutine_co_return_value.in` | `return_value(int)` lifecycle. |
| Tier 2 | `coroutine_co_return_void.in` | `return_void()` + fall-through. |
| Tier 2 | `coroutine_unhandled_exception.in` | Body throws; promise.unhandled_exception fires. |
| Tier 2 | `coroutine_local_across_suspend.in` | Spilled local survives `co_yield`. |
| Tier 2 | `coroutine_await_in_loop.in` | `co_await` inside `for`; loop counter spilled. |
| Tier 2 | `coroutine_await_in_try.in` | `co_await` inside `try`; catch re-establishes on resume. |
| Tier 3 | `coroutine_handle_from_promise.in` | `from_promise` round-trips to the same frame. |
| Tier 3 | `coroutine_handle_done.in` | `done()` flips after `final_suspend`. |
| Tier 3 | `coroutine_handle_void_conversion.in` | `coroutine_handle<P> → coroutine_handle<>` and resume. |
| Tier 4 | `coroutine_destroy_unwinds_locals.in` | `destroy()` runs dtors of live locals at the suspended state. |
| Tier 4 | `coroutine_member_function.in` | Method coroutine; `this` captured. |
| Tier 4 | `coroutine_final_suspend_noexcept.in` | `final_suspend` throwing → terminate via B5. |
| Tier 5 | `coroutine_generator_pattern.in` | Custom Generator + `co_yield` × 3. |
| Tier 5 | `coroutine_task_pattern.in` | Custom Task + chained `co_await`. |

## Touchpoints by file

New:
- `src/semantics/lower_coroutines.cpp` + `.h` — the main rewrite pass.
- `src/semantics/coro_frame_layout.cpp` + `.h` — frame structure
  computation, spill analysis (Tier 2).
- `tests/unit/tree_interp/coroutine_*.in` + `.expected` — the matrix.

Extended:
- `src/parser/ast.h` — `Declaration::is_coroutine`,
  `Declaration::promise_type_node`. `Node::is_coroutine` if we mark
  on the AST instead.
- `src/semantics/scope_builder.cpp` — co-construct walker;
  `register_func_def` extension to call into the walker; promise
  resolution.
- `src/semantics/intrinsics.cpp` — `__builtin_coro_promise` actual
  fold (today it's an injected symbol but the call doesn't rewrite).
  Lower it to `Pointer arithmetic over the Frame layout`.
- `src/ir/ir.h` + `.cpp` — `Function::is_coroutine`,
  `Function::promise_class`, `Function::frame_layout`. New
  `IrKind::CoroFrame` / `IrKind::Suspend` / `IrKind::CoroDispatch`.
  `Module::coroutine_frames`.
- `src/ir/lower.cpp` — emit the ramp / dispatcher when
  `Declaration::is_coroutine`; rewrite `CoAwaitExpr` / `CoYieldExpr`
  / `CoReturnStmt` per Tier 1 + Tier 2.
- `src/backends/tree_interp/tree_interp.cpp` — Frame storage on the
  Interpreter; evaluators for the new IR kinds.
- `src/parser/rule_helpers.h` — `is_expr_kind(CoAwaitExpr)` is
  already true; verify `CoYieldExpr` is too (used as expression).
- `std/coroutine` — replace `throw 0` stubs with real bodies that
  compose against the frame layout.
- `std/generator` — replace `throw 0` stubs in the promise + iterator
  with composable bodies (Tier 5 only — gate on Tier 5 readiness).

## Sequencing & estimate

Honest scope for the full standards-conformant ride:
1. **Tier 0** (detect + promise resolution): half a day.
2. **Tier 1** (synchronous await rewrite): one day.
3. **Tier 2** (frame + state machine — the hard core): 3-5 days. The
   spill analysis is the trickiest sub-piece. Start conservative
   (spill every local before any suspend); refine if tests demand it.
4. **Tier 3** (coroutine_handle): one day. Mostly mechanical —
   replace stubs.
5. **Tier 4** (interp runtime): one day. The interp learns one new
   concept and three new IR kinds.
6. **Tier 5** (end-to-end tests + `std::generator` smoke): one day.

Total: about a week and a half of focused work. The "incrementally
shippable" cut points are between tiers — Tier 0+1 lands quietly
(no behaviour change for non-coroutine code, plus a few synchronous
`co_await suspend_never{}` test cases). Tier 2 is the big lift.

## Deferred (after the main ride lands)

- **Coroutine lambdas** — frame-in-closure lifetime requires a
  different ramp shape.
- **Symmetric transfer optimisation** — we honour the `coroutine_handle`-
  returning `await_suspend` contract, but call `.resume()` directly
  rather than tail-calling. Stack depth limit applies.
- **`get_return_object_on_allocation_failure`** — implies a
  no-throw allocation path; not wired.
- **Allocator-aware `operator new(size, args…)`** — promise's
  per-coroutine custom allocator. Skipped.
- **`std::generator`'s `ranges::elements_of` recursive yield** —
  needs a yield-of-generator awaitable; not on the critical path.
- **Diagnostic polish** — concept-style "this type doesn't satisfy
  the Awaitable requirements" messages. We'll emit raw lookup
  failures from the rewrite pass; better messages later.

## See also

- [`tree_ir.md`](tree_ir.md) — IR conventions, unified scope-exit
  cleanup. The destroy dispatcher's per-state cleanup follows the
  same model.
- [`intrinsics.md`](intrinsics.md) — `__builtin_coro_promise`
  injection (we extend it to fold to frame-pointer arithmetic).
- [B5 — Exceptions](roadmap.md#L189) — body's implicit `try`,
  PendingException propagation through dispatchers, noexcept
  enforcement on `final_suspend`.
- [B6 — Constexpr](roadmap.md#L190) — `await_ready` constant-fold
  path for the Tier 1 synchronous case.
