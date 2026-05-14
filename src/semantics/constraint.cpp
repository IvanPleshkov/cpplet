#include "semantics/constraint.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace {

// Structural equality on AST subtrees. Compares the kind plus all
// payload fields that matter for atomic constraints (text for
// NameRefs, keyword / punct identifiers, integer values), then
// recurses on children. Source-location and `is_dependent` flags
// are ignored — two atoms that differ only by where they were
// written or whether the original carried `T` vs `int` (after
// substitution) compare equal.
bool nodes_equivalent(const Node& a, const Node& b) {
    if (a.kind != b.kind) return false;
    if (a.text != b.text) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.int_value != b.int_value) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (!nodes_equivalent(*a.children[i], *b.children[i])) return false;
    }
    return true;
}

// Collect a constraint expression's top-level conjuncts. Walks
// through `BinaryOp(&&)` and `ParenExpr` wrappers — every other
// shape is treated as an atomic constraint and pushed verbatim.
// Tier 5 doesn't normalise further (no De Morgan flattening of
// `||` / `!`, no concept-id inlining).
void collect_conjuncts(const Node& expr, std::vector<const Node*>& out) {
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1) {
        collect_conjuncts(*expr.children[0], out);
        return;
    }
    if (expr.kind == NodeKind::BinaryOp
        && expr.punct_id == PunctuatorId::LogicalAnd
        && expr.children.size() == 2) {
        collect_conjuncts(*expr.children[0], out);
        collect_conjuncts(*expr.children[1], out);
        return;
    }
    out.push_back(&expr);
}

// Substitute every collected conjunct against the candidate's
// mapping and return the materialised list. Substitution failures
// drop the offending atom — its absence makes the candidate look
// *less* constrained, which is the conservative direction for a
// subsumption test.
std::vector<NodePtr> materialise_conjuncts(const Node* constraint,
                                             const SubstitutionMap& mapping,
                                             const SubstitutionPackMap& packs) {
    std::vector<NodePtr> out;
    if (!constraint) return out;
    std::vector<const Node*> raw;
    collect_conjuncts(*constraint, raw);
    out.reserve(raw.size());
    for (const Node* atom : raw) {
        SubstitutionResult sub = substitute(*atom, mapping, packs);
        if (!sub.ok || !sub.tree) continue;
        out.push_back(std::move(sub.tree));
    }
    return out;
}

// `A's atomics ⊇ B's atomics`: every B-atom must equal some A-atom.
bool atom_set_superset(const std::vector<NodePtr>& a,
                        const std::vector<NodePtr>& b) {
    for (const NodePtr& bn : b) {
        bool found = false;
        for (const NodePtr& an : a) {
            if (nodes_equivalent(*an, *bn)) { found = true; break; }
        }
        if (!found) return false;
    }
    return true;
}

}  // namespace

bool is_more_constrained(const Node* constraint_a,
                          const SubstitutionMap& mapping_a,
                          const SubstitutionPackMap& packs_a,
                          const Node* constraint_b,
                          const SubstitutionMap& mapping_b,
                          const SubstitutionPackMap& packs_b) {
    auto a_atoms = materialise_conjuncts(constraint_a, mapping_a, packs_a);
    auto b_atoms = materialise_conjuncts(constraint_b, mapping_b, packs_b);
    const bool a_covers_b = atom_set_superset(a_atoms, b_atoms);
    const bool b_covers_a = atom_set_superset(b_atoms, a_atoms);
    return a_covers_b && !b_covers_a;
}

namespace {

const Declaration* lookup_concept(const Node& name, const Scope* scope) {
    if (name.kind != NodeKind::NameRef) return nullptr;
    const std::string_view nm = name.text;
    for (const Scope* s = scope; s; s = s->parent) {
        const auto* hit = s->find_direct(nm);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d->kind == DeclKind::Concept) return d;
        }
    }
    return nullptr;
}

// Substitute the concept-id's argument list against the *outer*
// mapping (so a `Yes<T>` inside another constrained context picks up
// the candidate's deduced T), then build a fresh inner mapping from
// the concept's own template parameter names to the substituted args.
// Returns true on success; `inner_mapping_out` is empty on failure.
bool build_inner_mapping(const Declaration& concept_d,
                          const Node& args,
                          const SubstitutionMap& outer_mapping,
                          const SubstitutionPackMap& outer_packs,
                          std::vector<NodePtr>& storage,
                          SubstitutionMap& inner_mapping_out) {
    if (args.kind != NodeKind::TemplateArgList) return false;
    if (!concept_d.template_decl_node) return false;
    const Node& td = *concept_d.template_decl_node;
    if (td.children.empty()) return false;
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return false;

    const std::size_t n = std::min(params.children.size(),
                                    args.children.size());
    for (std::size_t i = 0; i < n; ++i) {
        const Node& p = *params.children[i];
        std::string_view pn;
        if (p.kind == NodeKind::TemplateTypeParam && !p.children.empty()
            && p.children[0]->kind == NodeKind::NameRef) {
            pn = p.children[0]->text;
        } else if (p.kind == NodeKind::TemplateNonTypeParam
                    && p.children.size() >= 2
                    && p.children[1]->kind == NodeKind::NameRef) {
            pn = p.children[1]->text;
        }
        if (pn.empty()) continue;
        SubstitutionResult sub = substitute(*args.children[i],
                                              outer_mapping, outer_packs);
        if (!sub.ok || !sub.tree) return false;
        inner_mapping_out[pn] = sub.tree.get();
        storage.push_back(std::move(sub.tree));
    }
    return true;
}

ConstraintResult eval_concept_id(const Node& tid,
                                   const SubstitutionMap& mapping,
                                   const SubstitutionPackMap& pack_mapping,
                                   SymbolTable& st, const Scope* scope) {
    if (tid.children.size() < 2) return {true, nullptr};
    const Declaration* cd = lookup_concept(*tid.children[0], scope);
    if (!cd || !cd->constraint_expr) return {true, nullptr};

    SubstitutionMap inner_mapping;
    std::vector<NodePtr> storage;   // keeps substituted args alive
    if (!build_inner_mapping(*cd, *tid.children[1], mapping, pack_mapping,
                              storage, inner_mapping)) {
        return {false, &tid};
    }
    return evaluate_constraint(*cd->constraint_expr, inner_mapping, {},
                                st, scope);
}

bool is_type_shaped(NodeKind k) {
    return k == NodeKind::BuiltinType
        || k == NodeKind::NameRef
        || k == NodeKind::QualifiedName
        || k == NodeKind::PointerType
        || k == NodeKind::MemberPointerType
        || k == NodeKind::ReferenceType
        || k == NodeKind::ArrayType
        || k == NodeKind::QualifiedType
        || k == NodeKind::TemplateId
        || k == NodeKind::DecltypeExpr;
}

// Walk a RequiresExpr's body. The body is a flat Block of sibling
// nodes; each requirement spans 1-3 consecutive siblings:
//
//   - `expr;`                  → single `ExprStmt(Expr)` sibling
//   - `typename Type;`         → `TokenKw(typename)` + `ExprStmt(Type)`
//   - `{ expr } -> Concept;`   → `Block(Expr)` + `TokenPunct(->)`
//                                  + `ExprStmt(Concept-id)`
//   - `requires <bool-expr>;`  → `TokenKw(requires)` + `ExprStmt(Expr)`
//
// The walker recognises each shape, substitutes its load-bearing
// sub-expressions via `substitute(..., mapping, pack_mapping)`, and
// uses the slice-6 `ok` flag as the well-formedness oracle. The
// trailing concept-check of compound requirements (verifying the
// expression's result type satisfies the concept) needs `infer_type`
// against the requires-expr's own parameter scope — deferred until
// the parameter-binding piece lands, see Tier 4 plan notes.
ConstraintResult eval_requires_expr(const Node& re,
                                      const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope) {
    if (re.children.empty()) return {true, nullptr};
    const Node& body = *re.children.back();
    if (body.kind != NodeKind::Block) return {true, nullptr};

    auto check_substitute_ok = [&](const Node& expr) -> bool {
        SubstitutionResult sub = substitute(expr, mapping, pack_mapping);
        return sub.ok && sub.tree != nullptr;
    };

    std::size_t i = 0;
    while (i < body.children.size()) {
        const Node* c = body.children[i].get();

        // `typename Type;` — type requirement. Substitute the type
        // expression; require both `ok` and a Type-shaped result. The
        // is-type-shape check guards against a template parameter
        // resolving to a non-type slot (e.g. `T::value_type` where T
        // is a function template).
        if (c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Typename) {
            ++i;
            if (i >= body.children.size()) return {false, c};
            const Node* next = body.children[i].get();
            if (next->kind == NodeKind::ExprStmt && !next->children.empty()) {
                const Node& type_expr = *next->children[0];
                SubstitutionResult sub = substitute(type_expr, mapping,
                                                      pack_mapping);
                if (!sub.ok || !sub.tree
                    || !is_type_shaped(sub.tree->kind)) {
                    return {false, next};
                }
            }
            ++i;
            continue;
        }

        // `requires <bool-expr>;` — nested requirement. Recurse into
        // the constraint evaluator on the inner expression.
        if (c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Requires) {
            ++i;
            if (i >= body.children.size()) return {false, c};
            const Node* next = body.children[i].get();
            if (next->kind == NodeKind::ExprStmt && !next->children.empty()) {
                ConstraintResult cr = evaluate_constraint(
                    *next->children[0], mapping, pack_mapping, st, scope);
                if (!cr.satisfied) return {false, next};
            }
            ++i;
            continue;
        }

        // `{ expr } -> Concept;` — compound requirement. The leading
        // `{ … }` parses as a bare Block-of-Expr (not classified as
        // an InitList because no enclosing Type context fires the
        // init-list rule). Substitute the expression for well-
        // formedness. Result-type-satisfies-Concept check is deferred
        // (needs a synthesised scope for the requires-expr's
        // parameters before `infer_type` can answer meaningfully).
        if (c->kind == NodeKind::Block) {
            if (!c->children.empty()) {
                if (!check_substitute_ok(*c->children[0])) {
                    return {false, c};
                }
            }
            ++i;
            // Skip the trailing `->` and `ExprStmt(Concept-id)` if
            // present. A bare `{ expr };` without an arrow falls
            // through here as a one-sibling compound-degenerate form.
            if (i < body.children.size()) {
                const Node* arrow = body.children[i].get();
                if (arrow->kind == NodeKind::TokenPunct
                    && arrow->punct_id == PunctuatorId::Arrow) {
                    ++i;
                    if (i < body.children.size()
                        && body.children[i]->kind == NodeKind::ExprStmt) {
                        ++i;
                    }
                }
            }
            continue;
        }

        // `expr;` — simple requirement.
        if (c->kind == NodeKind::ExprStmt) {
            if (!c->children.empty()) {
                if (!check_substitute_ok(*c->children[0])) {
                    return {false, c};
                }
            }
        }
        ++i;
    }
    return {true, nullptr};
}

}  // namespace

ConstraintResult evaluate_constraint(const Node& expr,
                                      const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st,
                                      const Scope* scope) {
    if (expr.kind == NodeKind::BoolLit) {
        const bool v = (expr.keyword_id == KeywordId::True);
        return {v, v ? nullptr : &expr};
    }
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1) {
        return evaluate_constraint(*expr.children[0], mapping, pack_mapping,
                                     st, scope);
    }
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2) {
        if (expr.punct_id == PunctuatorId::LogicalAnd) {
            auto l = evaluate_constraint(*expr.children[0], mapping,
                                           pack_mapping, st, scope);
            if (!l.satisfied) return l;
            return evaluate_constraint(*expr.children[1], mapping,
                                         pack_mapping, st, scope);
        }
        if (expr.punct_id == PunctuatorId::LogicalOr) {
            auto l = evaluate_constraint(*expr.children[0], mapping,
                                           pack_mapping, st, scope);
            if (l.satisfied) return l;
            return evaluate_constraint(*expr.children[1], mapping,
                                         pack_mapping, st, scope);
        }
    }
    if (expr.kind == NodeKind::UnaryOp
        && expr.punct_id == PunctuatorId::LogicalNot
        && expr.children.size() == 1) {
        auto r = evaluate_constraint(*expr.children[0], mapping,
                                       pack_mapping, st, scope);
        return {!r.satisfied, r.failed_at};
    }
    if (expr.kind == NodeKind::TemplateId) {
        return eval_concept_id(expr, mapping, pack_mapping, st, scope);
    }
    if (expr.kind == NodeKind::RequiresExpr) {
        return eval_requires_expr(expr, mapping, pack_mapping, st, scope);
    }
    // Unrecognised shape — default to satisfied. Tier 4+ will turn
    // compound / nested requirements and arbitrary trait-call shapes
    // on.
    return {true, nullptr};
}
