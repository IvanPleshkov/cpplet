#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Expr, ++|--]` → `PostfixUnaryOp(op, Expr)`. The expression is the
// left operand; the operator sits to its right. Distinct AST kind
// from `UnaryOp` so the dumper and lookup walkers can tell prefix
// from postfix without inspecting child positions.
class PostfixIncDecRule : public Rule {
public:
    std::string_view name() const override { return "postfix-inc-dec"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* operand = peek(p, i);
        const Node* op = peek(p, i + 1);
        if (!operand || !is_expr_kind(operand->kind)) return {};
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::PlusPlus
            && op->punct_id != PunctuatorId::MinusMinus) return {};
        auto rep = fresh(NodeKind::PostfixUnaryOp, *operand, *op);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_postfix_inc_dec_rule() { return std::make_unique<PostfixIncDecRule>(); }
