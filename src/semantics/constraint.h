#pragma once

struct Node;
class SymbolTable;
struct Scope;

// Result of evaluating a constraint expression. `satisfied == true`
// means the candidate is admissible; `false` means the picker must
// drop it. `failed_at` points to the sub-expression that flipped the
// result to `false` — diagnostics-only, no semantic load.
struct ConstraintResult {
    bool satisfied = true;
    const Node* failed_at = nullptr;
};

// Evaluate a constraint expression that has already been substituted
// against the candidate's template-argument mapping. The picker calls
// this after deduction and substitution: the input tree should
// reference concrete types / values, not template parameters.
//
// Tier 2 recognises the atomic shapes: boolean literals, logical
// `&&` / `||` / `!`, and concept-ids (TemplateId of a NameRef that
// resolves to a `DeclKind::Concept` declaration in `scope`). Other
// shapes — requires-expressions, type-constraint expressions involving
// `sizeof`, etc. — default to `satisfied = true` with a TODO marker,
// to be filled in by Tier 3+.
//
// Substitution failure inside a nested concept-id body is treated as
// `satisfied = false` (SFINAE-style), not a hard error.
ConstraintResult evaluate_constraint(const Node& expr,
                                      SymbolTable& st,
                                      const Scope* scope);
