#include "semantics/constraint.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "semantics/substitute.h"

#include <algorithm>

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

// Build a mapping from the concept's template parameters to the
// arguments at the use site. Returns an empty map (and signals
// shape-failure via the caller's check) when either side is malformed.
SubstitutionMap build_concept_mapping(const Declaration& concept_d,
                                       const Node& args) {
    SubstitutionMap mapping;
    if (!concept_d.template_decl_node) return mapping;
    const Node& td = *concept_d.template_decl_node;
    if (td.children.empty()) return mapping;
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return mapping;
    if (args.kind != NodeKind::TemplateArgList) return mapping;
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
        mapping[pn] = args.children[i].get();
    }
    return mapping;
}

ConstraintResult eval_concept_id(const Node& tid, SymbolTable& st,
                                   const Scope* scope) {
    if (tid.children.size() < 2) return {true, nullptr};
    const Declaration* cd = lookup_concept(*tid.children[0], scope);
    if (!cd || !cd->constraint_expr) return {true, nullptr};

    SubstitutionMap mapping = build_concept_mapping(*cd, *tid.children[1]);
    SubstitutionResult sub = substitute(*cd->constraint_expr, mapping);
    if (!sub.ok || !sub.tree) return {false, &tid};
    return evaluate_constraint(*sub.tree, st, scope);
}

}  // namespace

ConstraintResult evaluate_constraint(const Node& expr, SymbolTable& st,
                                      const Scope* scope) {
    if (expr.kind == NodeKind::BoolLit) {
        const bool v = (expr.keyword_id == KeywordId::True);
        return {v, v ? nullptr : &expr};
    }
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1) {
        return evaluate_constraint(*expr.children[0], st, scope);
    }
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2) {
        if (expr.punct_id == PunctuatorId::LogicalAnd) {
            auto l = evaluate_constraint(*expr.children[0], st, scope);
            if (!l.satisfied) return l;
            return evaluate_constraint(*expr.children[1], st, scope);
        }
        if (expr.punct_id == PunctuatorId::LogicalOr) {
            auto l = evaluate_constraint(*expr.children[0], st, scope);
            if (l.satisfied) return l;
            return evaluate_constraint(*expr.children[1], st, scope);
        }
    }
    if (expr.kind == NodeKind::UnaryOp
        && expr.punct_id == PunctuatorId::LogicalNot
        && expr.children.size() == 1) {
        auto r = evaluate_constraint(*expr.children[0], st, scope);
        return {!r.satisfied, r.failed_at};
    }
    if (expr.kind == NodeKind::TemplateId) {
        return eval_concept_id(expr, st, scope);
    }
    // Shapes not yet evaluated (RequiresExpr, sizeof comparison,
    // arbitrary type-traits) default to satisfied. Tier 3+ will
    // turn these on.
    return {true, nullptr};
}
