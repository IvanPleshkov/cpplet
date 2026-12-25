#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Expr, ?, Expr, :, Expr]` → `TernaryExpr(cond, then, else)`. The
// `?` is the discriminator versus other uses of `:` (inheritance,
// mem-init-list, access-spec, case-label) — nothing else has `?` to
// the left of the colon.
//
// Right-associativity: when the third operand position is followed by
// another `?`, defer so the inner ternary forms first. Without this
// `a ? b : c ? d : e` would left-fold to `(a?b:c) ? d : e`.
class TernaryExprRule : public Rule {
public:
    std::string_view name() const override { return "ternary-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Question; }
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* cond = peek(p, i);
        const Node* q = peek(p, i, 1);
        const Node* then_e = peek(p, i, 2);
        const Node* colon = peek(p, i, 3);
        const Node* else_e = peek(p, i, 4);
        if (!cond || !is_expr_kind(cond->kind)) return {};
        if (!is_punct(q, PunctuatorId::Question)) return {};
        if (!then_e || !is_expr_kind(then_e->kind)) return {};
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        if (!else_e || !is_expr_kind(else_e->kind)) return {};

        // NOTE (#896): the half-folded prefix-unary chain that
        // binary-op defers on (`* UnaryOp(*,pp) ? a : b`) must NOT be
        // deferred here. Sitting out a pass hands `a : b` to
        // expr-stmt / label-stmt, and once the else operand is an
        // ExprStmt this rule can never fire again — the shape stops
        // parsing altogether instead of merely mis-associating.
        // `ternary-reassoc` below repairs it after the fact instead,
        // which is the same trade-off the rule's own header comment
        // records for the binary case.

        // Right-assoc: defer if another `?` follows the else operand.
        const Node* next = peek(p, i, 5);
        if (is_punct(next, PunctuatorId::Question)) return {};

        auto rep = fresh(NodeKind::TernaryExpr, *cond, *else_e);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 4)]));
        return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
    }
};

// `? E, E [,:]` → `? CommaExpr(E, E) [,:]`, a pair at a time: what stands
// between `?` and `:` is an expression ([expr.cond]/1), the comma operator
// included. No `,` behind a `?` separates anything else before the `:` comes.
class TernaryCommaRule : public Rule {
public:
    std::string_view name() const override { return "ternary-comma"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Comma; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* first = peek(p, i);
        const Node* second = peek(p, i, 2);
        const Node* after = peek(p, i, 3);
        if (!first || !is_expr_kind(first->kind) || !is_punct(peek(p, i, 1), PunctuatorId::Comma)
            || !second || !is_expr_kind(second->kind)
            || (!is_punct(after, PunctuatorId::Comma) && !is_punct(after, PunctuatorId::Colon))
            || i == 0 || !is_punct(peek(p, i, -1), PunctuatorId::Question)) return {};
        const std::size_t last = index_alive_offset(p, i, 2);
        auto rep = fresh(NodeKind::CommaExpr, *first, *second);
        if (first->kind == NodeKind::CommaExpr) {   // the pairs before; one in parentheses is a ParenExpr
            for (auto& c : p.children[i]->children) rep->children.push_back(std::move(c));
        } else {
            rep->children.push_back(std::move(p.children[i]));
        }
        rep->children.push_back(std::move(p.children[last]));
        return {last + 1 - i, std::move(rep)};
    }
};

// `BinaryOp(op, L, TernaryExpr(C, T, E))` → `TernaryExpr(BinaryOp(op,
// L, C), T, E)`, and the same rotation for a prefix
// `UnaryOp(op, TernaryExpr(C, T, E))` → `TernaryExpr(UnaryOp(op, C),
// T, E)` — a post-hoc re-association that repairs a ternary whose
// condition slot got only the TAIL of the real condition.
//
// The grammar makes the shape this matches unreachable in a correct
// parse: the right operand of every binary operator is at most a
// logical-or-expression, so a bare (unparenthesised — a ParenExpr
// wrapper stops us) TernaryExpr can never sit there. `x + (c ? a : b)`
// keeps its ParenExpr and is left alone.
//
// How the bad shape arises: ternary-expr fires as soon as the sibling
// immediately left of `?` is any Expr, and it usually loses the race
// to binary-op, so `p == 3 && q == 1 ? a : b` folds the `&&` first and
// comes out right. But anything that costs the left operand an extra
// rewriting pass — a `X::v` that qualified-name has to fold first —
// lets ternary-expr reach `?` while the `&&` is still loose, yielding
// `X::v == 3 && (q == 1 ? a : b)`, which silently evaluates the wrong
// branch. Rotating afterwards fixes it without perturbing the race
// (deferring ternary-expr instead just hands `a : b` to label-stmt /
// expr-stmt in the pass it sits out).
//
// Restricted to the unambiguous binary band. Assignment-tier operators
// are excluded because they genuinely bind looser than `?:` — `x = c ?
// a : b` is the correct tree and must not rotate. A `<` or `>` that may
// still be a delimiter is a token; here it is a BinaryOp already, so
// `i < 8 ? a : b >> (i)`, whose `<` waited for the `>>`, rotates too.
//
// The prefix-UnaryOp arm (#896) is the same repair for a stacked
// prefix chain: `**pp ? a : b`. binary-op can DEFER on that shape
// because a deferred binary operator survives the pass intact;
// ternary-expr cannot (see the note in its apply()), so the outer `*`
// folds around the whole ternary — `*((*pp) ? a : b)` — and is rotated
// back here. Soundness is the argument the binary case already makes:
// a unary-expression takes a cast-expression, so a BARE
// (unparenthesised) TernaryExpr can never legitimately be a prefix
// operator's operand. `*(c ? a : b)` keeps its ParenExpr wrapper and
// is left alone.
class TernaryReassocRule : public Rule {
public:
    std::string_view name() const override { return "ternary-reassoc"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::BinaryOp || k == NodeKind::UnaryOp;
    }
    std::size_t lookforward() const override { return 1; }
    RuleResult apply(Node& p, std::size_t i) const override {
        Node* bin = p.children[i].get();
        if (!bin) return {};
        if (bin->kind == NodeKind::UnaryOp) return apply_unary(p, i, *bin);
        if (bin->kind != NodeKind::BinaryOp) return {};
        if (bin->children.size() != 2) return {};
        if (!bin->children[0] || !bin->children[1]) return {};
        switch (bin->punct_id) {
            case PunctuatorId::Plus:
            case PunctuatorId::Minus:
            case PunctuatorId::Star:
            case PunctuatorId::Slash:
            case PunctuatorId::Percent:
            case PunctuatorId::Amp:
            case PunctuatorId::Pipe:
            case PunctuatorId::Caret:
            case PunctuatorId::LogicalAnd:
            case PunctuatorId::LogicalOr:
            case PunctuatorId::Equal:
            case PunctuatorId::NotEqual:
            case PunctuatorId::Less:
            case PunctuatorId::LessEqual:
            case PunctuatorId::Greater:
            case PunctuatorId::GreaterEqual:
            case PunctuatorId::LeftShift:
            case PunctuatorId::RightShift:
            case PunctuatorId::Spaceship:
                break;
            default:
                return {};
        }
        Node* tern = bin->children[1].get();
        if (tern->kind != NodeKind::TernaryExpr) return {};
        if (tern->children.size() != 3) return {};
        if (!tern->children[0] || !tern->children[1] || !tern->children[2]) {
            return {};
        }

        auto rep = fresh(NodeKind::TernaryExpr, *bin, *tern);
        NodePtr cond = std::move(tern->children[0]);
        NodePtr then_e = std::move(tern->children[1]);
        NodePtr else_e = std::move(tern->children[2]);
        // Reuse the BinaryOp node as the new condition: keep its
        // operator and left operand, swap the ternary out for the
        // ternary's own condition.
        NodePtr new_cond = std::move(p.children[i]);
        new_cond->children[1] = std::move(cond);
        new_cond->end_loc = new_cond->children[1]->end_loc;
        rep->children.push_back(std::move(new_cond));
        rep->children.push_back(std::move(then_e));
        rep->children.push_back(std::move(else_e));
        return {1, std::move(rep)};
    }

private:
    // `UnaryOp(prefix, TernaryExpr(C, T, E))` →
    // `TernaryExpr(UnaryOp(prefix, C), T, E)`. Every prefix unary
    // binds tighter than `?:`, so the rotation is unconditional on
    // the operator — unlike the binary arm, which has an
    // assignment-tier carve-out because `x = c ? a : b` is the
    // CORRECT tree.
    static RuleResult apply_unary(Node& p, std::size_t i, Node& un) {
        if (un.children.size() != 1 || !un.children[0]) return {};
        Node* tern = un.children[0].get();
        if (tern->kind != NodeKind::TernaryExpr) return {};
        if (tern->children.size() != 3) return {};
        if (!tern->children[0] || !tern->children[1] || !tern->children[2]) {
            return {};
        }

        auto rep = fresh(NodeKind::TernaryExpr, un, *tern);
        NodePtr cond = std::move(tern->children[0]);
        NodePtr then_e = std::move(tern->children[1]);
        NodePtr else_e = std::move(tern->children[2]);
        // Reuse the UnaryOp node as the new condition: keep its
        // operator, swap the ternary out for the ternary's own
        // condition.
        NodePtr new_cond = std::move(p.children[i]);
        new_cond->children[0] = std::move(cond);
        new_cond->end_loc = new_cond->children[0]->end_loc;
        rep->children.push_back(std::move(new_cond));
        rep->children.push_back(std::move(then_e));
        rep->children.push_back(std::move(else_e));
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ternary_expr_rule() { return std::make_unique<TernaryExprRule>(); }
RulePtr make_ternary_comma_rule() { return std::make_unique<TernaryCommaRule>(); }
RulePtr make_ternary_reassoc_rule() {
    return std::make_unique<TernaryReassocRule>();
}
