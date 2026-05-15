#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Prefix unary `&` or `*` followed by an Expr. The "no Expr to the
// left" check is what disambiguates from multiplication / bitwise-and:
// a unary only fires when there's nothing left (start of children) or
// the left neighbour is not itself an expression.
class UnaryPrefixRule : public Rule {
public:
    std::string_view name() const override { return "unary-prefix"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Amp || pid == PunctuatorId::Star; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* op = peek(p, i);
        const Node* operand = peek_alive_offset(p, i, 1);
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::Amp
            && op->punct_id != PunctuatorId::Star) return {};
        if (!operand || !is_expr_kind(operand->kind)) return {};
        if (i > 0) {
            const Node* left = peek_alive_offset(p, i, -1);
            if (left && is_expr_kind(left->kind)) {
                // Exception: `while (cond) *p++;` — the ParenExpr is
                // a control-flow condition, not an Expr operand for
                // unary-prefix to multiply against. Look two slots
                // back; if it's `while`/`if`/`switch`, allow the
                // unary-prefix to fire on this `*`/`&`/`++`/`--`.
                if (left->kind == NodeKind::ParenExpr && i >= 2) {
                    const Node* prev2 = peek_alive_offset(p, i, -2);
                    if (is_kw(prev2, KeywordId::While)
                        || is_kw(prev2, KeywordId::If)
                        || is_kw(prev2, KeywordId::Switch)) {
                        // Fall through to fire.
                    } else {
                        return {};
                    }
                } else {
                    return {};
                }
            }
        }
        auto rep = fresh(NodeKind::UnaryOp, *op, *operand);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_unary_prefix_rule() { return std::make_unique<UnaryPrefixRule>(); }
