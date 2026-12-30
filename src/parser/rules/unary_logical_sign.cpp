#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Prefix `!`, `-`, `+`, `++`, `--`, `~` followed by an Expr →
// `UnaryOp(op, Expr)`. The "no Expr to the left" check disambiguates
// `-` / `+` from their binary counterparts; the others are
// uniformly unary.
//
// `~` is special: it also serves as the destructor prefix (`~Foo()`).
// To avoid stealing the dtor shape, we refuse the unary form when
// the immediate followers look like `NameRef ParenGroup` — that's
// the dtor signature, and the dedicated dtor rules should pick it up.
class UnaryLogicalSignRule : public Rule {
public:
    std::string_view name() const override { return "unary-logical-sign"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::LogicalNot || pid == PunctuatorId::Minus
            || pid == PunctuatorId::Plus || pid == PunctuatorId::PlusPlus
            || pid == PunctuatorId::MinusMinus || pid == PunctuatorId::Tilde;
    }
    bool accepts_second_kind(NodeKind k) const override { return is_expr_kind(k); }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* op = peek(p, i);
        const Node* operand = peek(p, i, 1);
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::LogicalNot
            && op->punct_id != PunctuatorId::Minus
            && op->punct_id != PunctuatorId::Plus
            && op->punct_id != PunctuatorId::PlusPlus
            && op->punct_id != PunctuatorId::MinusMinus
            && op->punct_id != PunctuatorId::Tilde) return {};
        if (!operand || !is_expr_kind(operand->kind)) return {};
        // Postfix binds tighter than unary prefix — `!fn(args)` is
        // `!(fn(args))`, not `(!fn)(args)`. When the slot after
        // `operand` is a ParenGroup / ParenExpr (call / paren) or a
        // BracketGroup (subscript), defer so func-call / subscript
        // can fold the postfix chain first; unary fires on the
        // resulting Expr on the next pass. Same precedence rule that
        // `cast-builtin` applies (CB-2). Without it, the AST for
        // `!eq(arr[0], 0)` shape-up as `CallExpr(UnaryOp(!, eq), …)`
        // because unary-logical-sign fired before func-call could
        // assemble its `ArgList` and claim the call.
        // A trailing `++`/`--` is the same story: `-x++` is `-(x++)`
        // (#613). Deferring is safe — postfix-inc-dec's only guard
        // needs a control-flow keyword immediately left of its
        // operand, and our prefix operator occupies that slot.
        const Node* after = peek(p, i, 2);
        // A late-folding template argument (notably decltype) must
        // finish before the prefix consumes the qualified operand.
        if (operand->kind == NodeKind::NameRef
            || operand->kind == NodeKind::QualifiedName
            || operand->kind == NodeKind::TemplateId) {
            if (is_punct(after, PunctuatorId::ScopeResolution)
                || (is_punct(after, PunctuatorId::Less)
                    && angle::prefix_operand_is_template_id(
                           p, index_alive_offset(p, i, 2)))) return {};
        }
        if (after && (after->kind == NodeKind::ParenGroup
                       || after->kind == NodeKind::ParenExpr
                       || after->kind == NodeKind::BracketGroup)) {
            return {};
        }
        if (is_punct(after, PunctuatorId::PlusPlus)
            || is_punct(after, PunctuatorId::MinusMinus)) {
            return {};
        }
        // `-s.g<1 | 2>()`: member-access waits for the template-id.
        if (is_punct(after, PunctuatorId::Dot)
            || is_punct(after, PunctuatorId::Arrow)) return {};
        // An unfolded postfix `a++` to our left is an Expr in waiting —
        // `a++ - 2` is a subtraction, not a unary minus (#668).
        if (left_is_pending_postfix(p, i)) return {};
        // #1472 — an unfolded `( Name )` cast prefix to our left is a
        // CAST in waiting: `cast-unary-ambig` folds `(T) - x` into the
        // two readings as one unit and must get the operand intact, so
        // that the binary reading keeps its association. Only `-` / `+`
        // are held; the unary-only operators fold here as they always
        // did (that is how THEIR deferral clears).
        if (prefix_sign_defers_to_pending_named_cast(p, i)) return {};
        // `vt<1 | 4> + 1`: the template-id in front is not folded yet.
        if (follows_operand_with_raw_list(p, i)) return {};
        // The operator right after the `...` of a fold-expression is
        // the fold's BINARY operator: `(... + -a)`, `(... & *p)`. Since
        // a prefix chain folds within one pass (#2487), the operand's
        // own prefix folds before `fold-expr` sees the group, and this
        // rule must not take the fold operator for a prefix one.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Ellipsis)) {
            return {};
        }
        if (i > 0) {
            const Node* left = peek(p, i, -1);
            if (left && is_expr_kind(left->kind)) {
                // Same `while (cond) ++x;` exception as unary-prefix:
                // a ParenExpr preceded by a control-flow keyword is a
                // condition, not an Expr operand. One shared table and
                // one shared walk (`condition_keyword_before`,
                // rule_helpers.h, #1017) — this copy used to test a
                // FIXED slot -2 against `while`/`if`/`switch` only, so
                // `if constexpr (c) -x;` missed the keyword and the
                // rule declined.
                if (left->kind == NodeKind::ParenExpr && i >= 2) {
                    if (!condition_keyword_before(p, i, -2)) return {};
                    // Fall through to fire.
                } else {
                    return {};
                }
            }
        }
        // Dtor-shape guard for `~`: when followed by `NameRef
        // ParenGroup`, defer to dtor-decl / dtor-def. The unary
        // interpretation needs the operand to NOT be the first
        // child of a call shape.
        if (op->punct_id == PunctuatorId::Tilde) {
            const Node* third = peek(p, i, 2);
            if (third && third->kind == NodeKind::ParenGroup) return {};
        }
        if (!op->text.empty()) {   // `__real__ x` (parser/ast.cpp)
            auto call = fresh(NodeKind::CallExpr, *op, *operand);
            auto name = fresh(NodeKind::NameRef, *op, *op);
            name->text = op->text;
            auto args = fresh(NodeKind::ArgList, *operand, *operand);
            args->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            call->children.push_back(std::move(name));
            call->children.push_back(std::move(args));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(call)};
        }
        auto rep = fresh(NodeKind::UnaryOp, *op, *operand);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_unary_logical_sign_rule() { return std::make_unique<UnaryLogicalSignRule>(); }
