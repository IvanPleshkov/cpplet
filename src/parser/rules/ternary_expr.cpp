#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Expr, ?, Expr, :, Expr]` → `TernaryExpr(cond, then, else)`. The
// `?` is the discriminator versus other uses of `:` (inheritance,
// mem-init-list, access-spec, case-label) — nothing else has `?` to
// the left of the colon.
//
// Right-associativity: when the third operand position is followed by
// another `?`, defer so the inner ternary forms first. Without this
// `a ? b : c ? d : e` would left-fold to `(a?b:c) ? d : e`.
class TernaryExprRule : public Rule {
public:
    std::string_view name() const override { return "ternary-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Question; }
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* cond = peek(p, i);
        const Node* q = peek_alive_offset(p, i, 1);
        const Node* then_e = peek_alive_offset(p, i, 2);
        const Node* colon = peek_alive_offset(p, i, 3);
        const Node* else_e = peek_alive_offset(p, i, 4);
        if (!cond || !is_expr_kind(cond->kind)) return {};
        if (!is_punct(q, PunctuatorId::Question)) return {};
        if (!then_e || !is_expr_kind(then_e->kind)) return {};
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        if (!else_e || !is_expr_kind(else_e->kind)) return {};

        // Right-assoc: defer if another `?` follows the else operand.
        const Node* next = peek_alive_offset(p, i, 5);
        if (is_punct(next, PunctuatorId::Question)) return {};

        auto rep = fresh(NodeKind::TernaryExpr, *cond, *else_e);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 4)]));
        return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ternary_expr_rule() { return std::make_unique<TernaryExprRule>(); }
