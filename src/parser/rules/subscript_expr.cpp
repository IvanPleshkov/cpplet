#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Expr, BracketGroup{single Expr}]` → `SubscriptExpr(callee, index)`.
// Restricted to source-sequence containers (same reasoning as
// `func-call`): inside expression-composition nodes the two children
// are operand slots, not adjacent source tokens.
class SubscriptExprRule : public Rule {
public:
    std::string_view name() const override { return "subscript-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::BracketGroup; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_sequence_kind(p.kind)) return {};
        const Node* callee = peek(p, i);
        const Node* tail = peek_alive_offset(p, i, 1);
        if (!callee || !is_expr_kind(callee->kind)) return {};
        if (!tail || tail->kind != NodeKind::BracketGroup) return {};
        if (tail->children.size() != 1) return {};
        if (!is_expr_kind(tail->children[0]->kind)) return {};
        // A Type-shaped sibling to our left means `Type Name [...]` is
        // an array declarator, not a subscript expression. Defer to
        // the array-decl rule.
        if (i > 0 && is_type_kind(peek_alive_offset(p, i, -1)->kind)) return {};

        auto rep = fresh(NodeKind::SubscriptExpr, *callee, *tail);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_subscript_expr_rule() { return std::make_unique<SubscriptExprRule>(); }
