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
        const Node* operand = peek(p, i, 1);
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::Amp
            && op->punct_id != PunctuatorId::Star) return {};
        if (!operand || !is_expr_kind(operand->kind)) return {};
        // CB-189(b) — defer unary `&`/`*` when operand is a NameRef
        // (or QualifiedName) followed by `<`. The trailing `<` may
        // open a TemplateId that template-id-typed should fold
        // first; otherwise the operand is a stale Name and the
        // template-id args dangle as raw tokens. If the shape is
        // actually a comparison (`&foo < x`), template-id-ambig
        // and downstream rules will resolve it on a later pass.
        if ((operand->kind == NodeKind::NameRef
             || operand->kind == NodeKind::QualifiedName)
            && op->punct_id == PunctuatorId::Amp) {
            const Node* maybe_lt = peek(p, i, 2);
            if (is_punct(maybe_lt, PunctuatorId::Less)) return {};
        }
        // Postfix `++`/`--` binds tighter than prefix `*`/`&` —
        // `*p++` is `*(p++)`, not `(*p)++` (#613). Defer when the
        // slot after `operand` is a `++`/`--` so postfix-inc-dec
        // folds the postfix chain first; unary fires on the
        // resulting Expr on the next pass. Same precedence rule
        // unary-logical-sign already applies to call/subscript
        // suffixes. postfix-inc-dec always fires here (its only
        // guard needs a control-flow keyword left of the operand,
        // and our `*`/`&` occupies that slot), so this cannot
        // deadlock into a mutual defer.
        const Node* after = peek(p, i, 2);
        if (is_punct(after, PunctuatorId::PlusPlus)
            || is_punct(after, PunctuatorId::MinusMinus)) {
            return {};
        }
        // An unfolded postfix `a++` to our left is an Expr in waiting —
        // `a++ * 2` is a multiplication, not a dereference (#668).
        if (left_is_pending_postfix(p, i)) return {};
        // #747 — an unfolded `decltype ( … )` to our left is a TYPE in
        // waiting, so `decltype(x) * p` / `decltype(x) & r` is always a
        // declarator, never a deref. `decltype-expr` sits at priority
        // 302, well below us, so on the first sweep the specifier is
        // still the two siblings `[TokenKw decltype, ParenGroup]` and
        // the generic "left is an Expr" guard above misses it (a raw
        // `ParenGroup` is not `is_expr_kind`). Firing here fused `* p`
        // into a `UnaryOp` before the `DecltypeExpr` existed, and the
        // `*` was then gone for good: nothing can re-split it, so
        // `param-list` refused the slot and the whole function
        // template stayed unfolded.
        if (i >= 2) {
            const Node* lparen = peek(p, i, -1);
            if (lparen
                && (lparen->kind == NodeKind::ParenGroup
                    || lparen->kind == NodeKind::ParenExpr)
                && is_kw(peek(p, i, -2), KeywordId::Decltype)) {
                return {};
            }
        }
        if (i > 0) {
            const Node* left = peek(p, i, -1);
            if (left && is_expr_kind(left->kind)) {
                // Exception: `while (cond) *p++;` — the ParenExpr is
                // a control-flow condition, not an Expr operand for
                // unary-prefix to multiply against. Look two slots
                // back; if it's `while`/`if`/`switch`, allow the
                // unary-prefix to fire on this `*`/`&`/`++`/`--`.
                if (left->kind == NodeKind::ParenExpr && i >= 2) {
                    // Walk back over what may sit between the keyword
                    // and its condition parens: `if constexpr (p) *p
                    // = 1;` puts the `if` at slot -3, so the fixed -2
                    // peek missed it, unary-prefix declined, and a
                    // binary-mul rule then ate `(p) * p` — the same
                    // stranded-keyword trap as #1015's other half.
                    // Same walk (and same skip set) as the twin guard
                    // in expr_stmt.cpp.
                    long back = -2;
                    const Node* prev2 = peek(p, i, back);
                    while (prev2
                           && (prev2->kind == NodeKind::AttributeList
                               || is_kw(prev2, KeywordId::Constexpr))) {
                        prev2 = peek(p, i, --back);
                    }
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
