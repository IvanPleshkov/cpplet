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

// Normal-form representation. For DNF, the outer vector is a
// disjunction and each inner Clause is a conjunction of atoms. For
// CNF the roles flip: outer = conjunction, inner = disjunction. Both
// share the same in-memory shape; only the interpretation differs at
// the subsumes() call site.
using Clause = std::vector<NodePtr>;
struct NormalForm {
    std::vector<Clause> clauses;
};

constexpr int kSubsumptionDepthLimit = 16;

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

// Substitute each entry of `args` against the outer mapping and
// build a fresh inner mapping keyed by the concept's parameter
// names. The owned, substituted arg trees are appended to `storage`
// so the inner mapping's borrowed pointers stay valid for the
// caller's lifetime.
bool build_concept_arg_mapping(const Declaration& concept_d,
                                 const Node& args,
                                 const SubstitutionMap& outer_mapping,
                                 const SubstitutionPackMap& outer_packs,
                                 std::vector<NodePtr>& storage,
                                 SubstitutionMap& inner_out) {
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
        inner_out[pn] = sub.tree.get();
        storage.push_back(std::move(sub.tree));
    }
    return true;
}

enum class NF { DNF, CNF };

NormalForm normalize(const Node& expr,
                      const SubstitutionMap& mapping,
                      const SubstitutionPackMap& packs,
                      SymbolTable& st, const Scope* scope,
                      NF mode, int depth);

// `lhs op rhs` where `op` follows DNF/CNF distribution depending on
// whether op-kind matches the surrounding mode. For DNF: `||`
// concatenates clause lists, `&&` distributes (Cartesian product of
// conjunctive clauses). For CNF the roles swap.
NormalForm combine(NormalForm lhs, NormalForm rhs, bool distribute) {
    if (!distribute) {
        // Concatenate.
        for (Clause& c : rhs.clauses) lhs.clauses.push_back(std::move(c));
        return lhs;
    }
    // Distribute: produce one merged clause for each (l, r) pair.
    NormalForm out;
    for (const Clause& cl : lhs.clauses) {
        for (const Clause& cr : rhs.clauses) {
            Clause merged;
            merged.reserve(cl.size() + cr.size());
            for (const NodePtr& a : cl) merged.push_back(deep_copy(*a));
            for (const NodePtr& a : cr) merged.push_back(deep_copy(*a));
            out.clauses.push_back(std::move(merged));
        }
    }
    return out;
}

NormalForm atomic_form(NodePtr atom) {
    NormalForm out;
    Clause c;
    c.push_back(std::move(atom));
    out.clauses.push_back(std::move(c));
    return out;
}

NormalForm normalize(const Node& expr,
                      const SubstitutionMap& mapping,
                      const SubstitutionPackMap& packs,
                      SymbolTable& st, const Scope* scope,
                      NF mode, int depth) {
    if (depth > kSubsumptionDepthLimit) {
        // Give up — treat as opaque atom to avoid runaway expansion
        // on pathological / recursive concept references.
        SubstitutionResult sub = substitute(expr, mapping, packs);
        NodePtr atom = (sub.ok && sub.tree) ? std::move(sub.tree)
                                              : deep_copy(expr);
        return atomic_form(std::move(atom));
    }
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1) {
        return normalize(*expr.children[0], mapping, packs, st, scope,
                          mode, depth);
    }
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2
        && (expr.punct_id == PunctuatorId::LogicalAnd
             || expr.punct_id == PunctuatorId::LogicalOr)) {
        NormalForm l = normalize(*expr.children[0], mapping, packs,
                                   st, scope, mode, depth + 1);
        NormalForm r = normalize(*expr.children[1], mapping, packs,
                                   st, scope, mode, depth + 1);
        const bool is_and = (expr.punct_id == PunctuatorId::LogicalAnd);
        // In DNF, `&&` distributes and `||` concatenates.
        // In CNF the roles swap.
        const bool distribute = (mode == NF::DNF) ? is_and : !is_and;
        return combine(std::move(l), std::move(r), distribute);
    }
    // Concept-ids are atoms for subsumption purposes. The standard
    // says to inline the concept's body and compare modulo each
    // atomic constraint's parameter mapping — but that mapping-
    // tagged identity is heavy machinery for marginal benefit. We
    // treat `C<args>` as an opaque atom keyed by (C, args), which
    // gives correct subsumption for the common cases (mixed concepts,
    // strict supersets, distinct concepts) and only deviates when
    // someone aliases one concept as another's body. Tier 5.5
    // standard-conformant inlining is parked for if/when a real
    // std-lib header forces our hand. Naïve inlining alone is
    // insufficient: two distinct bool-literal concepts (`A = true`
    // and `B = true`) would collapse into the same `true` atom,
    // breaking the discrimination Tier 5 relies on. A faithful
    // implementation needs source-expression provenance on each atom
    // so distinct sources of identical text compare as different.
    // Atomic: substitute (or copy verbatim on failure) and emit a
    // singleton clause.
    SubstitutionResult sub = substitute(expr, mapping, packs);
    NodePtr atom = (sub.ok && sub.tree) ? std::move(sub.tree)
                                          : deep_copy(expr);
    return atomic_form(std::move(atom));
}

// Returns true when every clause of `q` shares at least one atom
// with every clause of `p`. Used twice: once with (p_DNF, q_CNF) to
// check "p subsumes q", once swapped for the reverse direction.
bool p_subsumes_q(const NormalForm& p_dnf, const NormalForm& q_cnf) {
    for (const Clause& pi : p_dnf.clauses) {
        for (const Clause& qj : q_cnf.clauses) {
            bool shared = false;
            for (const NodePtr& pa : pi) {
                for (const NodePtr& qa : qj) {
                    if (nodes_equivalent(*pa, *qa)) { shared = true; break; }
                }
                if (shared) break;
            }
            if (!shared) return false;
        }
    }
    return true;
}

// Trivially-true constraint: DNF = {{}} (single empty conjunct),
// CNF = {} (no disjunctive clauses). Reusable helpers so the null-
// constraint case in `is_more_constrained` is symmetric.
NormalForm true_dnf() {
    NormalForm out;
    out.clauses.push_back(Clause{});
    return out;
}
NormalForm true_cnf() {
    return NormalForm{};
}

}  // namespace


bool is_more_constrained(const Node* constraint_a,
                          const SubstitutionMap& mapping_a,
                          const SubstitutionPackMap& packs_a,
                          const Node* constraint_b,
                          const SubstitutionMap& mapping_b,
                          const SubstitutionPackMap& packs_b,
                          SymbolTable& st,
                          const Scope* scope) {
    NormalForm a_dnf = constraint_a
        ? normalize(*constraint_a, mapping_a, packs_a, st, scope, NF::DNF, 0)
        : true_dnf();
    NormalForm a_cnf = constraint_a
        ? normalize(*constraint_a, mapping_a, packs_a, st, scope, NF::CNF, 0)
        : true_cnf();
    NormalForm b_dnf = constraint_b
        ? normalize(*constraint_b, mapping_b, packs_b, st, scope, NF::DNF, 0)
        : true_dnf();
    NormalForm b_cnf = constraint_b
        ? normalize(*constraint_b, mapping_b, packs_b, st, scope, NF::CNF, 0)
        : true_cnf();
    const bool a_subsumes_b = p_subsumes_q(a_dnf, b_cnf);
    const bool b_subsumes_a = p_subsumes_q(b_dnf, a_cnf);
    return a_subsumes_b && !b_subsumes_a;
}

namespace {

ConstraintResult eval_concept_id(const Node& tid,
                                   const SubstitutionMap& mapping,
                                   const SubstitutionPackMap& pack_mapping,
                                   SymbolTable& st, const Scope* scope) {
    if (tid.children.size() < 2) return {true, nullptr};
    const Declaration* cd = lookup_concept(*tid.children[0], scope);
    if (!cd || !cd->constraint_expr) return {true, nullptr};

    SubstitutionMap inner_mapping;
    std::vector<NodePtr> storage;   // keeps substituted args alive
    if (!build_concept_arg_mapping(*cd, *tid.children[1], mapping, pack_mapping,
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
