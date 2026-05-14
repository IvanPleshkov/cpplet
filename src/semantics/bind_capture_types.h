#pragma once

struct Node;
class SymbolTable;

// B1 Tier 4 — capture-type resolution. The lower-lambdas pass synth'd
// closure-class capture fields with `BuiltinType auto` as a
// placeholder type (or `ReferenceType(auto)` for by-ref captures).
// Plain captures `[x]` (no initializer) can't be resolved by M5's
// resolve_auto because there's no initializer to infer from.
//
// This pass walks the AST post-`build_scopes`, threading the
// enclosing scope through the traversal. For each `LambdaExpr` it
// finds the synthesised closure class (via the `text` tag set by
// lower_lambdas), iterates capture entries, and for plain
// (non-init-capture) ones looks up the captured name in the
// enclosing scope. The outer variable's type is then spliced into
// the capture field — preserving the `&` wrapper for by-ref
// captures.
//
// Init-captures (`[v = expr]`) are left for M5's resolve_auto to
// handle from the initializer.
void bind_capture_types(SymbolTable& st, Node& root);
