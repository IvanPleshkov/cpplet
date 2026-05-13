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
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_sequence_kind(p.kind)) return {};
        const Node* callee = peek(p, i);
        const Node* tail = peek(p, i + 1);
        if (!callee || !is_expr_kind(callee->kind)) return {};
        if (!tail || tail->kind != NodeKind::BracketGroup) return {};
        if (tail->children.size() != 1) return {};
        if (!is_expr_kind(tail->children[0]->kind)) return {};

        auto rep = fresh(NodeKind::SubscriptExpr, *callee, *tail);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_subscript_expr_rule() { return std::make_unique<SubscriptExprRule>(); }
