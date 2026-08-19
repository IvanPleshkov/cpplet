#pragma once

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
