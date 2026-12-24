#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Detect a C++17 fold expression sitting inside a `ParenGroup`. The
// four legal shapes:
//   - `(pack op ...)`           unary right fold     int_value = 0
//   - `(... op pack)`           unary left  fold     int_value = 1
//   - `(pack op ... op init)`   binary right fold    int_value = 2
//   - `(init op ... op pack)`   binary left  fold    int_value = 3
//
// The rule fires inside the ParenGroup itself (post-order driver
// would otherwise let `unary-logical-sign` mangle the trailing
// `+ init` into `UnaryOp(+, init)` before we get a chance). On
// match we consume the ParenGroup's entire children list and
// emit a single FoldExpr child in its place; the wrapping
// ParenGroup is then lifted to a ParenExpr by `paren-expr`.
class FoldExprRule : public Rule {
public:
    std::string_view name() const override { return "fold-expr"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    // Fold-expr shapes always have Expr or `...` (TokenPunct) at idx 0
    // and a binary-op punctuator at idx 1. Surface to dispatcher.
    bool accepts_first_kind(NodeKind k) const override {
        return is_expr_kind(k) || k == NodeKind::TokenPunct;
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::TokenPunct;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i != 0) return {};
        // ParenGroup formation already disambiguated this group as
        // a function-declarator param-list shape (preceding
        // OperatorName / Type + Name). Don't fold — let param-list
        // claim it. CB-104.
        if (p.is_pack) return {};
        const auto& kids = p.children;

        auto at = [&](std::size_t idx) -> const Node* {
            return idx < kids.size() ? kids[idx].get() : nullptr;
        };
        auto is_op = [&](std::size_t idx, PunctuatorId& out) -> bool {
            const Node* x = at(idx);
            if (!x || x->kind != NodeKind::TokenPunct) return false;
            // The comma is a valid fold operator ([expr.prim.fold]) but
            // `op_precedence` returns 0 for it (it's parsed via the
            // dedicated comma-expr rule, not binary-op). Accept it here
            // explicitly so `(expr, ...)` / `(..., expr)` folds form.
            if (op_precedence(x->punct_id) <= 0
                && x->punct_id != PunctuatorId::Comma) return false;
            out = spelled_punct(x->punct_id);
            return true;
        };
        auto is_ellipsis = [&](std::size_t idx) -> bool {
            return is_punct(at(idx), PunctuatorId::Ellipsis);
        };

        // 3-element forms.
        if (kids.size() == 3) {
            PunctuatorId op;
            if (is_expr_kind(kids[0]->kind)
                && is_op(1, op)
                && is_ellipsis(2)) {
                auto rep = fresh(NodeKind::FoldExpr, *kids[0], *kids[2]);
                rep->punct_id = op;
                rep->int_value = 0;
                rep->children.push_back(std::move(p.children[0]));
                return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
            }
            if (is_ellipsis(0)
                && is_op(1, op)
                && is_expr_kind(kids[2]->kind)) {
                auto rep = fresh(NodeKind::FoldExpr, *kids[0], *kids[2]);
                rep->punct_id = op;
                rep->int_value = 1;
                rep->children.push_back(std::move(p.children[2]));
                return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
            }
        }

        // 5-element binary forms. We treat the left-fold form
        // (`init op ... op pack`) and right-fold form
        // (`pack op ... op init`) by inspecting which operand carries
        // a `PackExpansion`-shaped reference. Without that info we
        // default to right-fold; downstream semantics can re-tag if
        // it discovers otherwise. For most user code (`(args + ... + 0)`)
        // the right-fold default is the intended interpretation.
        if (kids.size() == 5) {
            PunctuatorId op1, op2;
            if (is_expr_kind(kids[0]->kind)
                && is_op(1, op1)
                && is_ellipsis(2)
                && is_op(3, op2)
                && is_expr_kind(kids[4]->kind)
                && op1 == op2) {
                auto rep = fresh(NodeKind::FoldExpr, *kids[0], *kids[4]);
                rep->punct_id = op1;
                rep->int_value = 2;   // binary right
                rep->children.push_back(std::move(p.children[0]));
                rep->children.push_back(std::move(p.children[4]));
                return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
            }
        }

        // 4-element rescue for the binary right fold: despite the
        // fire-inside-ParenGroup design, the trailing `op init` can
        // still reach us pre-mangled as `UnaryOp(op, init)` (seen in
        // ClassBody member initialisers — `(0 + ... + (int)
        // sizeof(Ts))`, #355 spec bodies). Un-mangle when the unary
        // op matches the fold op.
        if (kids.size() == 4) {
            PunctuatorId op1;
            if (is_expr_kind(kids[0]->kind)
                && is_op(1, op1)
                && is_ellipsis(2)
                && kids[3]
                && kids[3]->kind == NodeKind::UnaryOp
                && kids[3]->punct_id == op1
                && kids[3]->children.size() == 1) {
                auto rep = fresh(NodeKind::FoldExpr, *kids[0], *kids[3]);
                rep->punct_id = op1;
                rep->int_value = 2;   // binary right
                rep->children.push_back(std::move(p.children[0]));
                rep->children.push_back(std::move(p.children[3]->children[0]));
                return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep)};
            }
        }

        return {};
    }
};

}  // namespace

RulePtr make_fold_expr_rule() {
    return std::make_unique<FoldExprRule>();
}
