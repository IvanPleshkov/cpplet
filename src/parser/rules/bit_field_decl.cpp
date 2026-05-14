#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Type Name : WidthExpr ;` inside a ClassBody → BitFieldDecl.
// Sits next to var-decl in the priority order and must run before
// var-decl matches the `Type Name` prefix with the colon-bearing tail
// it doesn't understand. The width expression has already folded to a
// proper Expr by this point (a literal IntegerLit in nearly all
// real-world bit-field declarations).
class BitFieldDeclRule : public Rule {
public:
    std::string_view name() const override { return "bit-field-decl"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::ClassBody) return {};
        const Node* t = peek(p, i);
        const Node* n = peek(p, i + 1);
        const Node* c = peek(p, i + 2);
        const Node* w = peek(p, i + 3);
        const Node* s = peek(p, i + 4);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_punct(c, PunctuatorId::Colon)) return {};
        if (!w || !is_expr_kind(w->kind)) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::BitFieldDecl, *t, *s);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[i + 1]));
        rep->children.push_back(std::move(p.children[i + 3]));
        return {5, std::move(rep)};
    }
};

}  // namespace

RulePtr make_bit_field_decl_rule() {
    return std::make_unique<BitFieldDeclRule>();
}
