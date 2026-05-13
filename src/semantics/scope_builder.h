#pragma once

class SymbolTable;
struct Node;

// Walks the parser's AST and populates a SymbolTable: creates scopes for
// every namespace / function / class / block, registers every Variable /
// Function / Type / Namespace declaration in its enclosing scope, and
// indexes scope-introducing nodes so the resolver can find them later.
//
// Idempotent in the sense that the AST is not mutated — only read.
void build_scopes(SymbolTable& st, const Node& root);
