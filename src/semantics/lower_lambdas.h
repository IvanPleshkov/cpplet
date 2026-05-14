#pragma once

struct Node;
class SymbolTable;

// B1 Tier 2 — closure-type synthesis. For every `LambdaExpr` in the
// AST, synthesise a unique closure `ClassDecl` containing the
// lambda's `operator()` (its parameters and body), hoist that
// ClassDecl to file scope, and tag the `LambdaExpr` with the synth
// class name so `infer_type` returns it as the lambda's value type.
//
// Runs after `abbreviate_function_templates` (so any `auto`-typed
// lambda params are already lowered into template parameters of
// `operator()`) and before `build_scopes` (so scope-builder picks
// up the synth class as an ordinary type).
//
// Captures are not yet promoted to class members — Tier 2's goal is
// end-to-end call dispatch through `operator()`, not faithful
// closure-by-value/by-reference semantics. That ships under a later
// Tier 3.
void lower_lambdas(SymbolTable& st, Node& root);
