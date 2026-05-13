#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Prefix `!`, `-`, `+`, `++`, `--` followed by an Expr →
// `UnaryOp(op, Expr)`. The "no Expr to the left" check disambiguates
// `-` and `+` from their binary counterparts; `!`, `++`, `--` have no
// binary form so they don't strictly need the check, but we keep it
// uniform.
//
// `~` is intentionally NOT here: it shares its token with the
// destructor-prefix shape (`~ Name ( )` inside a ClassBody) and a
// separate rule handles that case.
class UnaryLogicalSignRule : public Rule {
public:
    std::string_view name() const override { return "unary-logical-sign"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* op = peek(p, i);
        const Node* operand = peek(p, i + 1);
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::LogicalNot
            && op->punct_id != PunctuatorId::Minus
            && op->punct_id != PunctuatorId::Plus
            && op->punct_id != PunctuatorId::PlusPlus
            && op->punct_id != PunctuatorId::MinusMinus) return {};
        if (!operand || !is_expr_kind(operand->kind)) return {};
        if (i > 0) {
            const Node* left = peek(p, i - 1);
            if (left && is_expr_kind(left->kind)) return {};
        }
        auto rep = fresh(NodeKind::UnaryOp, *op, *operand);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[i + 1]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_unary_logical_sign_rule() { return std::make_unique<UnaryLogicalSignRule>(); }
