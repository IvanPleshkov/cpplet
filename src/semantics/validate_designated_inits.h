#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

// M6 — designated-initializer semantic validation. Walks the AST after
// build_scopes. For each VarDecl of the form `T x = { .field = … };`
// (or any InitList containing DesignatedInit children) it:
//   - resolves the target type to a class Declaration,
//   - verifies each `.field` names a real data member of that class,
//   - checks the designators appear in declaration order
//     (C++20 forbids reordering compared to plain C99 designators).
// Skips silently when the target type can't be resolved (dependent
// contexts, template parameters, etc.) — only emits diagnostics for
// concrete mismatches.
void validate_designated_inits(SymbolTable& st, Diagnostics& diag, Node& root);
