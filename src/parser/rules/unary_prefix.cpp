#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"
#include "parser/angle_disambig.h"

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
        // `int g(int u) & noexcept(true) { … }`: `noexcept(…)` is a prvalue
        // of type bool, which has no address, so this `&` is the
        // ref-qualifier of a declarator that folds later.
        if (operand->kind == NodeKind::NoexceptExpr) return {};
        // `int f() const & override;` — but `int* p = &override;` takes an address.
        const Node* const before = peek_prev_alive(p, i);
        if (p.kind == NodeKind::ClassBody && operand->kind == NodeKind::NameRef
            && (operand->text == "override" || operand->text == "final")
            && !(before && before->kind == NodeKind::TokenPunct)) return {};
        // `&Name<...>`, `*Name<&x>::get()` must wait for the template
        // choice, but an unmatched `<` is a comparison. Let the operator
        // bind first in that case (#905), so binary-op never receives a
        // bare Name.
        if (operand->kind == NodeKind::NameRef
            || operand->kind == NodeKind::QualifiedName) {
            const Node* maybe_lt = peek(p, i, 2);
            if (is_punct(maybe_lt, PunctuatorId::Less)
                && angle::prefix_operand_is_template_id(
                       p, index_alive_offset(p, i, 2))) return {};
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
        // `*s.g<1 | 2>()`: member-access waits for the template-id.
        if (is_punct(after, PunctuatorId::Dot)
            || is_punct(after, PunctuatorId::Arrow)) return {};
        // While a named cast is waiting for its postfix operand, keep
        // the operator available for both its cast and binary readings.
        const auto group_idx = index_alive_offset(p, i, -1);
        if (group_idx != static_cast<std::size_t>(-1)
            && cast_named_type_defers_to_pending_prefix_operand(p, group_idx)) return {};
        // An unfolded postfix `a++` to our left is an Expr in waiting —
        // `a++ * 2` is a multiplication, not a dereference (#668).
        if (left_is_pending_postfix(p, i)) return {};
        // The operator right after the `...` of a fold-expression is
        // the fold's BINARY operator: `(... + -a)`, `(... & *p)`. Since
        // a prefix chain folds within one pass (#2487), the operand's
        // own prefix folds before `fold-expr` sees the group, and this
        // rule must not take the fold operator for a prefix one.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Ellipsis)) {
            return {};
        }
        // `B<1 + 2> C::* p;`: the `*` of a pointer to member.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::ScopeResolution)) return {};
        // The list of a template-id that is not folded yet (angle_roles.h):
        // `vt<1 | 2> * n`, `B<1 | 2>& r`.
        if (follows_operand_with_raw_list(p, i) || follows_ptr_operator_of_late_type(p, i)) return {};
        // `B<1 | 2>* p;`, `B<N + 1>& f();`: the argument is still
        // unfolded, so the type in front is not there yet (#3242).
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Greater)) {
            const angle::Enclosing open = angle::find_enclosing_angle(
                p, index_alive_offset(p, i, -1), angle::kBackFuncCallDeclarator);
            if (open.found && angle::proven_argument_list(p, open.lt_idx)) return {};
        }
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
        // #3095 — also with the specifier's trailing cv-qualifiers in
        // between: `decltype(x) const * p`.
        if (i >= 2) {
            long k = -1;
            while (is_kw(peek(p, i, k), KeywordId::Const)
                   || is_kw(peek(p, i, k), KeywordId::Volatile)) {
                --k;
            }
            const Node* lparen = peek(p, i, k);
            if (lparen
                && (lparen->kind == NodeKind::ParenGroup
                    || lparen->kind == NodeKind::ParenExpr)
                && is_kw(peek(p, i, k - 1), KeywordId::Decltype)) {
                return {};
            }
        }
        if (i > 0) {
            const Node* left = peek(p, i, -1);
            if (left && is_expr_kind(left->kind)) {
                // Exception: `while (cond) *p++;` — the ParenExpr is
                // a control-flow condition, not an Expr operand for
                // unary-prefix to multiply against. If a control-flow
                // keyword sits behind it, allow the unary-prefix to
                // fire on this `*`/`&`.
                //
                // The walk starts at slot -2 because OUR `i` is the
                // operator, not the paren; `if constexpr (p) *p = 1;`
                // pushes the `if` out to -3, which the old fixed -2
                // peek missed — unary-prefix declined and a binary-mul
                // rule then ate `(p) * p`, the same stranded-keyword
                // trap as #1015's other half. Table and skip set are
                // shared with expr-stmt and cast-unary-ambig
                // (`condition_keyword_before`, rule_helpers.h) — this
                // site used to omit `for` from its own copy (#1017).
                if (left->kind == NodeKind::ParenExpr && i >= 2) {
                    if (!condition_keyword_before(p, i, -2)) return {};
                    // Fall through to fire.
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
