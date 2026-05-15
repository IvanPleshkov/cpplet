#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `TokenKw(true)` / `TokenKw(false)` → `BoolLit`. The keyword_id
// payload carries which one. Treated as an Expr by `is_expr_kind`.
class BoolLiteralRule : public Rule {
public:
    std::string_view name() const override { return "bool->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenKw) return {};
        if (c->keyword_id != KeywordId::True
            && c->keyword_id != KeywordId::False) return {};
        auto rep = fresh(NodeKind::BoolLit, *c, *c);
        rep->keyword_id = c->keyword_id;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_bool_literal_rule() { return std::make_unique<BoolLiteralRule>(); }
