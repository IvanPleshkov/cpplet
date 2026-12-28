#pragma once

#include <memory>
#include <cstdint>
#include <string_view>

struct Node;
class SymbolTable;

// Closure-type synthesis. For every `LambdaExpr`, synthesise a unique
// closure `ClassDecl __lambda_N` as a sibling of the enclosing
// declaration and tag `LambdaExpr::text` with the synth class name so
// `infer_type` reports it as the lambda's value type. The original
// `LambdaExpr` node stays in the AST (as the VarDecl's initialiser);
// only its class is new. Subsystem map:
// docs/maps/coroutines-lambdas.md.
//
// Closure-class layout, in this order:
//   - one data member per `Capture`, in CaptureList order, so a
//     captured name in the body finds the member and a parameter of
//     the same name still shadows it. `[this]` synthesises a `__this`
//     member. Field TYPES are bare `auto` at this point;
//     `bind_capture_types` (post-`build_scopes`) splices the outer
//     variable's declared type in, and `sync_closure_init_resolutions`
//     re-syncs init-capture resolutions after the first
//     `resolve_overloads`.
//   - the synth `operator()`, holding a DEEP COPY of the lambda body
//     — the original body subtree stays live and is walked by every
//     later pass too, which is why the init-capture re-sync above
//     exists. Wrapped in a `TemplateDecl` for an explicit template
//     parameter list (`[]<typename T>(…)`), and in a
//     `DeclModifierList(static)` for a P1169 `static` call operator.
//     A C++23 explicit object parameter (`this auto&& self`) is
//     stripped from the ParamList and re-injected as a `self` VarDecl
//     at the head of the body, typed with the closure class.
//
// Walks bottom-up (children before parent) so a nested lambda is
// already tagged before an outer lambda deep-copies its body.
//
// Runs BEFORE `abbreviate_function_templates`, which then turns an
// `auto`-typed lambda parameter into a template parameter of the
// synthesised `operator()` like any other abbreviated template, and
// before `build_scopes`, so the scope builder picks the closure class
// up as an ordinary type.
void lower_lambdas(SymbolTable& st, Node& root);

// #3152 — file each `static` / `thread_local` VarDecl of a lambda's body
// `orig` against its counterpart in `copy`, a fresh deep copy of it made
// into the closure's `operator()` (`SymbolTable::lambda_static_copy`).
void record_lambda_static_copies(const Node& orig, const Node& copy,
                                 SymbolTable& st);

// The call operator of a lambda with an explicit template-parameter
// list (`[]<class U>(U u)`) is a member TEMPLATE of the closure
// ([expr.prim.lambda.closure]/4): wrap the synthesised `operator()` in
// a TemplateDecl over a deep copy of `tparams`, if there is one. A
// `static` lambda has a static call operator (/5), inside of the
// template head. ONE shape for both closure builders — the
// primary closure (`build_closure_class` here) and the per-instance
// closure of a lambda inside a template instance (instantiate_closures.cpp
// `synthesize_for_lambda`). `auto` parameters are not this helper's:
// they become template parameters through
// `abbreviate_function_templates` (the pass, for the primary) /
// `abbreviate_function_template` (one declaration, for the copy).
std::unique_ptr<Node> wrap_call_operator(std::unique_ptr<Node> op, const Node* tparams, const Node& le);

// The explicit object parameter of a lambda ([dcl.fct]/6), if `params` begins with one. `this auto&& self`
// stays a parameter; what comes back is the declaration `closure* __closure_object = &(closure&)self;`,
// through which the body reads the captures (null without any). Another type is taken out and comes
// back as `closure& self = *this;`. The body of the call operator begins with the declaration.
// `const_object`: the operator is const for it. Both closure builders ask.
std::unique_ptr<Node> take_explicit_object(Node& params, std::string_view closure,
                                           const Node& lambda, bool& const_object);

// [expr.prim.lambda.closure]: no lambda-capture and no explicit object
// parameter. Asked by both primary and per-instance closure builders.
enum class LambdaPointerConversion : std::uint8_t;
LambdaPointerConversion classify_lambda_pointer_conversion(const Node& lambda);

// #2904 — [expr.prim.lambda.closure]/13: does the hoisted closure class
// `cls` come from a lambda WITH a lambda-capture? Then it has no default
// constructor and a deleted copy assignment operator. A capture-default
// is a lambda-capture whether or not anything is captured, so the answer
// is the syntax `lambda_pointer_conversion` preserves, never the capture
// FIELDS (`[=] { return 0; }` has none). `has_fields` — the class holds
// a capture field — decides only a pack capture and an unstamped class.
// ONE predicate for the trait analysis (intrinsics.cpp
// `copyability_state`) and the lowering's synthesis (lower_collect.cpp).
bool closure_has_lambda_capture(const Node& cls, bool has_fields);

// Shared cv rule for primary and per-instance call operators.
bool lambda_call_operator_is_const(const Node& lambda);

// The closure's OWN object, as seen from `scope` inside a closure's
// `operator()`: is the call operator `const` there? Its two callers ask
// only about the nodes bind_capture_types synthesizes to reach a capture
// (a `ThisExpr` with the capture as its child, `int_value` 1, and the
// closure's own `this`, `int_value` 2), and those exist only in the
// HOISTED body, whose innermost function scope is the closure's
// `operator()` (`FuncDef`). A lambda's original body (its `LambdaExpr`
// scope) never holds one, so reaching a `LambdaExpr` scope first is an
// internal error, not a question with an answer (#2300 T7d-4 follow-up:
// the arm that answered it was reached by no test and no probe). False
// when `scope` is in no function. (A `[*this]` lambda's `this` is
// `const T*` when this answers true, [expr.prim.lambda.closure]/12 +
// [expr.prim.this]/2, or when the copy itself is const — see
// `star_this_capture_type`.)
struct Scope;
bool closure_object_is_const(const Scope* scope);
