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
        const Node* nm = peek(p, i, 1);
        const Node* eq = peek(p, i, 2);
        const Node* e = peek(p, i, 3);
        const Node* s = peek(p, i, 4);
        if (!is_kw(k, KeywordId::Concept)) return {};
        if (!nm || nm->kind != NodeKind::NameRef) return {};
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        if (!e || !is_expr_kind(e->kind)) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::ConceptDecl, *k, *s);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
        return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_concept_decl_rule() {
    return std::make_unique<ConceptDeclRule>();
}
