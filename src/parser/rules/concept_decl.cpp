#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[concept, NameRef, =, Expr, ;]` → `ConceptDecl`. The constraint
// expression is stored unchanged as the second child; semantics
// doesn't yet evaluate it. The whole shape is normally wrapped by a
// preceding `TemplateDecl` (the standard C++20 form is
// `template<...> concept Name = constraint;`).
class ConceptDeclRule : public Rule {
public:
    std::string_view name() const override { return "concept-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Concept; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root || k == NodeKind::NamespaceBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Concept)) return {};
        const Node* nm = peek(p, i, 1);
        if (!nm) return {};

        // Raw shape — `[concept, NameRef, =, Expr, ;]`. Fires when
        // the operands haven't been pre-folded into a BinaryOp yet.
        if (nm->kind == NodeKind::NameRef) {
            const Node* eq = peek(p, i, 2);
            const Node* e = peek(p, i, 3);
            const Node* s = peek(p, i, 4);
            if (is_punct(eq, PunctuatorId::Assign)
                && e && is_expr_kind(e->kind)
                && is_punct(s, PunctuatorId::Semicolon)) {
                auto rep = fresh(NodeKind::ConceptDecl, *k, *s);
                rep->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 1)]));
                rep->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 3)]));
                return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
            }
            return {};
        }

        // Post-fold shape — `[concept, BinaryOp(=, NameRef, Expr), ;]`
        // when the generic binary-op rule got there first.
        if (nm->kind == NodeKind::BinaryOp
            && nm->punct_id == PunctuatorId::Assign
            && nm->children.size() == 2
            && nm->children[0]->kind == NodeKind::NameRef
            && is_expr_kind(nm->children[1]->kind)) {
            const Node* s = peek(p, i, 2);
            if (!is_punct(s, PunctuatorId::Semicolon)) return {};
            Node& bop =
                *p.children[index_alive_offset(p, i, 1)];
            auto rep = fresh(NodeKind::ConceptDecl, *k, *s);
            rep->children.push_back(std::move(bop.children[0]));
            rep->children.push_back(std::move(bop.children[1]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }

        // Final shape — `[concept, ExprStmt(BinaryOp(=, NameRef,
        // Expr))]` after expr-stmt rule wrapped the BinaryOp + `;`.
        if (nm->kind == NodeKind::ExprStmt
            && nm->children.size() == 1
            && nm->children[0]
            && nm->children[0]->kind == NodeKind::BinaryOp
            && nm->children[0]->punct_id == PunctuatorId::Assign
            && nm->children[0]->children.size() == 2
            && nm->children[0]->children[0]->kind == NodeKind::NameRef
            && is_expr_kind(nm->children[0]->children[1]->kind)) {
            Node& es =
                *p.children[index_alive_offset(p, i, 1)];
            Node& bop = *es.children[0];
            auto rep = fresh(NodeKind::ConceptDecl, *k, es);
            rep->children.push_back(std::move(bop.children[0]));
            rep->children.push_back(std::move(bop.children[1]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }

        return {};
    }
};

}  // namespace

RulePtr make_concept_decl_rule() {
    return std::make_unique<ConceptDeclRule>();
}
