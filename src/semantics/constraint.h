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

// Expression-SFINAE oracle for an ALREADY-SUBSTITUTED expression.
// Answers "could this expression appear in valid C++ at this point?"
// using the same one-sided walker that decides a requires-expression's
// simple requirements: a member access / member call whose receiver
// resolves to a concrete class that provably has no such member is
// ill-formed; every shape the walker can't introspect passes.
//
// Used by `rank_template_candidate` for a `-> decltype(expr)` trailing
// return type, where [temp.deduct]/8 makes such a failure remove the
// candidate from the overload set rather than raise a hard error
// (#681). SILENCE IS NOT VALIDITY here either — a `true` answer only
// means no provable failure was found.
// `param_list`, when non-null, is a ParamList whose types are already
// concrete; its named parameters are exposed to the walker as ordinary
// variables so the `-> decltype(t.mem(), int())` spelling (receiver =
// a function parameter) resolves the same as the `T().mem()` one.
bool expression_well_formed(const Node& expr, SymbolTable& st,
                             const Scope* scope,
                             const Node* param_list = nullptr);

// True when `tid` is a TemplateId whose head names a concept
// reachable from `scope`. Used by the IR lowerer to spot
// `std::integral<T>` style expressions and fold them to a
// `BoolLit` before tree-interp evaluation, sidestepping the
// "unsupported expression kind" placeholder for TemplateId.
bool is_concept_id_node(const Node& tid, const Scope* scope);

// Standard-conformant subsumption tie-break. Returns true when
// candidate A is *strictly more constrained* than B per the
// [temp.constr.order] rules: A subsumes B but B does not subsume A,
// where "P subsumes Q" iff for every disjunctive clause P_i in
// `P_DNF` and every conjunctive clause Q_j in `Q_CNF` there exists
// an atomic constraint that is present in both.
//
// Normalization expands top-level `&&` / `||` and inlines concept-ids
// (substitute args through the outer mapping, recurse on the
// concept's body). Everything else — including `!E`, requires-
// expressions, comparison ops — is treated as an atomic constraint
// and compared structurally after substitution.
//
// An atom inlined from a concept body additionally carries that
// body node's address as provenance, so two concepts with textually
// identical bodies stay distinct atoms (see `Atom` in constraint.cpp).
// Atoms written directly in a requires-clause carry no provenance and
// compare purely structurally.
//
// A null `constraint_*` represents an unconstrained candidate
// (trivially true); the standard rule then gives "constrained beats
// unconstrained" for free.
//
// `st` and `scope` are needed to look up concept-ids during expansion.
bool is_more_constrained(const Node* constraint_a,
                          const SubstitutionMap& mapping_a,
                          const SubstitutionPackMap& packs_a,
                          const Node* constraint_b,
                          const SubstitutionMap& mapping_b,
                          const SubstitutionPackMap& packs_b,
                          SymbolTable& st,
                          const Scope* scope);
