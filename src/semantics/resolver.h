#pragma once

class SymbolTable;
struct Node;

// Walks the AST with a current-scope cursor and rewrites Ambiguous nodes
// in place when lookup finds enough information to commit to one of the
// alternatives. Lenient: unresolved names leave the Ambiguous untouched.
//
// The shape this resolver knows about is the one step 4 emits: an
// `Ambiguous` whose first child is `CastExpr(NameRef/QualifiedName, …)`
// and second child is `BinaryOp(*|&, ParenExpr(NameRef/QualifiedName), …)`.
// Other Ambiguous shapes (none today) need their own pattern entries.
void resolve_ambiguous(SymbolTable& st, Node& root);
