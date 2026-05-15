#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// The `this` keyword as an expression. A pure leaf rule alongside
// id->nameref: turn a `TokenKw(this)` into a typed `ThisExpr` so
// MemberAccess, function calls, etc. compose with it normally.
class ThisExprRule : public Rule {
public:
    std::string_view name() const override { return "this-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenKw) return {};
        if (c->keyword_id != KeywordId::This) return {};
        auto rep = fresh(NodeKind::ThisExpr, *c, *c);
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_this_expr_rule() { return std::make_unique<ThisExprRule>(); }
