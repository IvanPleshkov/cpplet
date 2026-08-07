#pragma once

class Diagnostics;
struct Node;
class SymbolTable;

// B3 Tier 1 — synchronous coroutine body rewrite.
//
// Transforms every `Declaration::is_coroutine` function's body into a
// regular function body that uses only ordinary AST shapes. After
// the rewrite the function is no longer marked `is_coroutine` —
// downstream passes (overload resolution, IR lowering, interp) treat
// it as a plain function.
//
// What the rewrite produces for a coroutine `R f(args…)` whose
// promise type is `P`:
//
//   R f(args…) {
//       P __promise;                               // (Tier 1: default ctor; Tier 2 forwards args)
//       R __ret = __promise.get_return_object();
//
//       __promise.initial_suspend().await_resume(); // (Tier 1: assume sync; Tier 2 handles real suspends)
//
//       // ── original body, rewritten ─────────────
//       // `co_yield E;`   → `co_await __promise.yield_value(E);`
//       // `co_await E;`   → expand `as_awaiter(E).await_resume()` (sync path)
//       // `co_return;`    → `__promise.return_void(); goto __coro_final;`
//       // `co_return E;`  → `__promise.return_value(E); goto __coro_final;`
//       …
//
//   __coro_final: ;
//       __promise.final_suspend().await_resume();
//       return __ret;
//   }
//
// Side effects:
//   * Adds two `Variable` Declarations (`__promise`, `__ret`) to the
//     function's scope.
//   * Synthesises a `LabelStmt(__coro_final)` (label name interned
//     in the SymbolTable's string pool).
//   * Clears the `is_coroutine` flag on the function's Declaration.
//
// Pre-conditions:
//   * `resolve_coroutine_promise_types` has run, so each coroutine's
//     `promise_type_node` is populated. Functions whose promise
//     type couldn't be resolved are left alone (the rewrite would
//     produce non-compilable code); a diagnostic is emitted instead.
//
// Tier 1 limitations (called out in `coroutines.md`):
//   * An embedded `co_await` / `co_yield` (`int x = co_await E;`,
//     `y = co_await E;`, `f(co_await E)`) is hoisted: the suspend
//     protocol is spliced in front of the statement and the awaited
//     value (`<awaiter>.await_resume()`) replaces the co_* node. Only
//     inside a statement list, and only for VarDecl / ExprStmt /
//     ReturnStmt / CoReturnStmt — a co_* in a loop condition still
//     survives into IR lowering as a Placeholder.
//   * `await_ready()` is invoked for side effects but the suspend
//     branch is NOT emitted — assumes the awaiter always reports
//     ready. `suspend_never` works; `suspend_always` would loop
//     forever once Tier 2 lands.
//   * `unhandled_exception` wrapping is skipped — an uncaught
//     exception propagates through the dispatcher (correct
//     semantics, just no `promise.unhandled_exception()` callback).
void lower_coroutines(SymbolTable& st, Node& root, Diagnostics& diag);

// B3 Tier 2 — pre-scope frame-class synthesis.
//
// Runs BEFORE `build_scopes`. For each free-function FuncDef whose
// body contains any `co_*` construct (lambdas excluded), synthesises a
// top-level frame class right before the function:
//
//   struct __CoroFrame_<fn> {
//       int state;
//       R::promise_type promise;
//   };
//
// Where `R` is the function's declared return type (deep-copied from
// the FuncDef). The frame is later allocated on the heap by the
// `lower_coroutines` Tier 2 rewrite (`new __CoroFrame_<fn>`) so the
// promise outlives the ramp call — necessary for the standard
// `coroutine_handle::from_promise` pattern.
//
// Tier 2 scope notes (deferred to a later pass):
//   * Member-function coroutines, lambda coroutines, template
//     coroutines. Free functions only for now; the others need the
//     frame class to live in a different scope (enclosing class /
//     closure synth / per-instance).
//   * Parameter copies + spilled locals as frame fields. The frame
//     currently holds `state` and `promise` only.
//   * Overload disambiguation in the frame name (two `f()` overloads
//     would collide on `__CoroFrame_f`). One coroutine per name
//     suffices for the Tier 2 demos.
void synth_coroutine_frames(SymbolTable& st, Node& root);
