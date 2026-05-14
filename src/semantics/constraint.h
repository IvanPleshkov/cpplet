#pragma once

#include "semantics/substitute.h"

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

// Evaluate a constraint expression against a candidate's template-
// argument mapping. The walker substitutes lazily — atoms that
// matter (concept-ids, requires-body simple requirements) get
// substituted in isolation, so a single failing sub-expression
// inside a logical disjunction doesn't take down the whole
// constraint.
//
// Tier 2 atoms: boolean literals, logical `&&` / `||` / `!`, and
// concept-ids (TemplateId whose name resolves to a `DeclKind::Concept`
// declaration in `scope`). Tier 3 adds `RequiresExpr`-body simple
// requirements: each `expr;` in the body is checked by substituting
// `expr` and piggy-backing on `SubstitutionResult.ok` (slice-6
// SFINAE substrate). Type requirements (`typename T::name;`) share
// the same path because the parser produces them as
// `ExprStmt(QualifiedName)` siblings of the `typename` keyword.
//
// Shapes not yet recognised (compound `{ expr } -> Concept;` and
// nested `requires bool-expr;` requirements, sizeof comparisons,
// arbitrary type traits) default to `satisfied = true` with a TODO
// marker, to be filled in by Tier 4+.
ConstraintResult evaluate_constraint(const Node& expr,
                                      const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st,
                                      const Scope* scope);

// Pragmatic subsumption tie-break (Tier 5, plan option 2). Returns
// true when candidate A is *strictly more constrained* than B —
// i.e. A's atomic conjuncts (collected by walking through top-level
// `&&` operators) form a strict superset of B's, with both sides
// substituted against their own deduced mappings before comparison.
//
// A null `constraint_a` represents an unconstrained candidate (empty
// atomic-set), so the rule "constrained beats unconstrained" falls
// out automatically. Equally-constrained or incomparable atom sets
// return false from both directions; the picker treats that as
// ambiguous and leaves the overload set unresolved.
//
// The check is intentionally structural — atoms are compared as AST
// subtrees post-substitution, not normalised to CNF/DNF. Strict
// standard subsumption (option 1) is deferred.
bool is_more_constrained(const Node* constraint_a,
                          const SubstitutionMap& mapping_a,
                          const SubstitutionPackMap& packs_a,
                          const Node* constraint_b,
                          const SubstitutionMap& mapping_b,
                          const SubstitutionPackMap& packs_b);
