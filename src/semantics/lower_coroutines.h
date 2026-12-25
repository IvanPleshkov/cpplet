#pragma once

#include "parser/ast.h"

class Diagnostics;
struct Node;
class SymbolTable;

// Coroutine body rewrite — turns every `Declaration::is_coroutine`
// function into a heap-frame state machine spelled with ordinary AST
// shapes (`goto` + labels), so overload resolution, IR lowering and
// the interpreter can treat it as plain code. Runs LATE, after the
// resolve_overloads/resolve_auto chain and after
// `resolve_coroutine_promise_types`, and is therefore invisible to
// `--dump-ast` / `--dump-symbols` — the rewritten bodies first appear
// in `--dump-resolved-ast`. Subsystem map:
// docs/maps/coroutines-lambdas.md.
//
// This is the second of two passes: `synth_coroutine_frames` (below)
// has already spliced the frame class and an empty resume function
// into the AST before `build_scopes`. `lower_coroutines` fills them
// in. For a coroutine `<key>` (see the key rule below) it produces:
//
//   void __<key>_resume(__CoroFrame_<key>* __frame) {
//       if (__frame->state == 1) goto __coro_resume_1;   // dispatcher
//       …                                                 // one per slot
//       // the original body, flattened and rewritten:
//       //   `co_yield E;`  → the suspend protocol over
//       //                    `__frame->promise.yield_value(E)`
//       //   `co_await E;`  → await_ready / await_suspend /
//       //                    await_resume around a
//       //                    `state = K; return;` + `__coro_resume_K:`
//       //   `co_return E;` → `__frame->promise.return_value(E);
//       //                     goto __coro_final;`
//       __coro_final: ;
//       __frame->state = -1;
//       // final-suspend protocol
//   }
//
//   R f(args…) {                                    // the original
//       __CoroFrame_<key>* __frame = new __CoroFrame_<key>;
//       __cpplet_coro_init(__frame);
//       __frame->state = 0;
//       __frame->__this = this;                     // members only
//       __frame->arg_<p> = <p>;                     // one per param
//       R __ret = __frame->promise.get_return_object();
//       __cpplet_coro_resume(__frame);
//       return __ret;
//   }
//
// Locals that live across a suspend are spilled to `__local_<name>_<n>`
// frame fields and body references rewritten; awaiters are spilled to
// `__awaiter_<K>` fields so the awaited expression is evaluated ONCE.
// Control flow containing a `co_*` (`if` / `while` / `for` / `do` /
// `switch` / bare `Block`) is flattened into the resume function's
// statement list first, so the dispatcher's walk-up `goto` can reach
// every suspend label. On success the function's `is_coroutine` flag
// is cleared — the rewrite consumed it, and every later pass sees a
// plain function.
//
// Pre-conditions:
//   * `resolve_coroutine_promise_types` has run, so each coroutine's
//     `promise_type_node` is populated. A function whose promise type
//     didn't resolve is left alone and a diagnostic is emitted — its
//     `co_*` nodes then reach IR lowering as a Placeholder.
//
// Known gaps (each has an open issue; see the map's landmines):
//   * A `co_*` outside a statement slot the rewriter recognises
//     (a loop CONDITION, a nested non-`Block` slot) survives into IR
//     lowering as a Placeholder, with no diagnostic.
//   * A coroutine whose name child isn't a plain `NameRef` — a lambda
//     `operator()` (OperatorName) or an out-of-line member definition
//     (QualifiedName) — is skipped by BOTH passes, silently. In-class
//     member coroutines do work.
//   * A template return type (`generator<T>::promise_type`) fails
//     promise-class resolution and falls back to a 3-eval suspend
//     protocol: an effectful awaited expression runs three times
//     (#397).
//   * `unhandled_exception` wrapping is skipped — an uncaught
//     exception propagates through the dispatcher instead of
//     reaching `promise.unhandled_exception()`.
void lower_coroutines(SymbolTable& st, Node& root, Diagnostics& diag);

// Pre-scope frame-class synthesis — the FIRST of the two coroutine
// passes. Runs BEFORE `build_scopes` so everything it splices is seen
// by the scope builder as ordinary user code.
//
// Walks Root, namespace bodies and class bodies (a `ClassDecl` under a
// `TemplateDecl` is NOT reached), and for every `FuncDef` whose body
// contains a `co_*` construct splices, immediately before it:
//
//   struct __CoroFrame_<key> {
//       int state;
//       R::promise_type promise;
//       <Owner>* __this;          // member coroutines only
//       <type> arg_<name>;        // one per ramp parameter
//       …                         // spilled locals / awaiters, added
//                                 // later by lower_coroutines
//   };
//   void __<key>_resume(__CoroFrame_<key>* __frame) { }
//
// `<key>` is `<fn>` at namespace scope and `<Owner>_<fn>` for a
// member, because the IR module stores methods under their unqualified
// name and two classes with a same-named coroutine would otherwise
// share one resume function. A member's frame and resume land INSIDE
// the class body and the resume stays a non-static member. Both
// passes derive `<key>` independently through the same helper and must
// agree — `lower_coroutines` finds what this pass spliced purely by
// name.
//
// The frame is heap-allocated by the ramp so the promise outlives the
// ramp call, which is what makes `coroutine_handle::from_promise`
// work.
//
// Known gap: the frame name carries no overload disambiguation, so two
// overloads of a coroutine `f()` would collide on `__CoroFrame_f`.
void synth_coroutine_frames(SymbolTable& st, Node& root);

// #2993, #2769 — `co_await E`, `co_yield E` and `co_return E` (`co`, written in
// scope `at`) call `p.await_transform(E)`, `p.yield_value(E)` and
// `p.return_value(E)` of the promise `p` ([expr.await]/3.2, [expr.yield]/1,
// [stmt.return.coroutine]/2). When the promise class has a member TEMPLATE of
// that name, make the operand that call now, so that overload resolution
// selects and instantiates it; `lower_coroutines` then gives the call its
// object, the frame's promise. True when it did.
bool call_template_promise_member(SymbolTable& st, Node& co, const Scope* at);

// The type of `co_await E` (`co`, written in scope `at`) while names and
// overloads are being resolved, before `lower_coroutines` gives it a value
// expression: what `await_resume` of its awaiter returns, the awaiter found
// as the pass finds it ([expr.await]/3: `await_transform` of the enclosing
// coroutine's promise, then a member `operator co_await`). Null when any
// step is not decided, and inside the pass. `resume`, when given, receives
// the `await_resume` called, or null when it is a template or overloaded.
NodePtr awaited_value_type(SymbolTable& st, const Node& co, const Scope* at,
                           const Declaration** resume = nullptr);

// #3249, #3287 — when a user specialisation of `std::coroutine_traits`
// provably matches the signature `<R, P1, …, Pn>` of a coroutine (P1 of a
// non-static member function the type of its implicit object parameter),
// its frame's `promise` member is typed as `std::coroutine_traits<R, P1,
// …, Pn>::promise_type` ([dcl.fct.def.coroutine]/4); this returns that
// type for `fd` (a fresh node), once its frame class is built, so the
// promise type the resolution records is the frame's, and null for every
// other coroutine (`R::promise_type`).
NodePtr promise_type_via_traits(const Node& fd);
