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
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::PlusPlus || pid == PunctuatorId::MinusMinus; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* operand = peek(p, i);
        const Node* op = peek_alive_offset(p, i, 1);
        if (!operand || !is_expr_kind(operand->kind)) return {};
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::PlusPlus
            && op->punct_id != PunctuatorId::MinusMinus) return {};
        // Guard: `while (cond) ++x;` / `if (cond) --y;` — the body's
        // prefix-`++`/`--` would otherwise be eaten as a postfix
        // operator on the `(cond)` ParenExpr. Defer when our operand
        // is a ParenExpr whose immediate left sibling is `while`/
        // `if`/`switch` (with optional `else` in front of `if`) —
        // that pins the ParenExpr as a control-flow condition, not an
        // expression operand.
        if (operand->kind == NodeKind::ParenExpr && i > 0) {
            const Node* prev = peek_alive_offset(p, i, -1);
            if (is_kw(prev, KeywordId::While)
                || is_kw(prev, KeywordId::If)
                || is_kw(prev, KeywordId::Switch)) {
                return {};
            }
        }
        auto rep = fresh(NodeKind::PostfixUnaryOp, *operand, *op);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_postfix_inc_dec_rule() { return std::make_unique<PostfixIncDecRule>(); }
