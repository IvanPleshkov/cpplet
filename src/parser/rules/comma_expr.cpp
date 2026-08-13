#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Punctuators after which a `(` can only open a parenthesised OPERAND —
// never a call's argument list, because a callee is an expression and
// none of these can end one. Deliberately an allowlist: `>` / `>>` are
// left out (they close an unfolded template-id, and `f<int>(1, 2)` IS a
// call), as are the member-access and postfix tokens.
bool operand_follows(PunctuatorId id) {
    switch (id) {
        case PunctuatorId::Question:
        case PunctuatorId::Colon:
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::Assign:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign:
        case PunctuatorId::Amp:
        case PunctuatorId::Pipe:
        case PunctuatorId::Caret:
        case PunctuatorId::Tilde:
        case PunctuatorId::LeftShift:
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
        case PunctuatorId::Less:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship:
        case PunctuatorId::LogicalNot:
        case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr:
            return true;
        default:
            return false;
    }
}

// True when slot `i` of a `ParenGroup` can only ever hold an argument:
// it is the first live slot, or the live slot before it is a `,` — or
// an operator token that no callee could ever end with (#634: the `:`
// arm of `(c ? 0 : (0, 1))`, the `+` of `(1 + (0, 1))`).
bool in_argument_slot(const Node& p, std::size_t i) {
    const Node* left = i > 0 ? peek(p, i, -1) : nullptr;
    if (!left) return is_punct(peek(p, i, 1), PunctuatorId::Comma);
    if (is_punct(left, PunctuatorId::Comma)) return true;
    return left->kind == NodeKind::TokenPunct && operand_follows(left->punct_id);
}

// `(a, b, c)` in expression position → ParenExpr(CommaExpr(a, b, c)).
// Disambiguated from a call's argument list by priority + position:
// arg-list builds an `ArgList` first; the rule below runs ONE LEVEL
// UP (the parent that contains the `ParenGroup{ArgList}`), so the
// depth-first driver has already given `func-call` its chance at the
// `[callee, ParenGroup{ArgList}]` shape before we look.
//
// The left-sibling guard is the final safeguard: if the slot before
// the ParenGroup is itself an Expr-shaped node (a callee that
// `func-call` would have consumed), we leave the ArgList alone for
// the next iteration. Otherwise we know this `(...)` can't be a call
// and rewrite it.
//
// The rule deliberately does NOT fire when the parent is itself a
// `ParenGroup` — there's an outer level still in play, and acting
// here too early would re-introduce the depth-first interference
// that this rule's positioning is designed to avoid.
//
// The one exception is a parent `ParenGroup` whose ONLY child is the
// `ParenGroup{ArgList}` we are looking at (`f((a, b))`, `((a, b))`).
// There is no callee slot at that level and never will be, so the
// "outer level still in play" never materialises: the outer
// `ParenGroup{ParenGroup{ArgList}}` shape matches neither func-call
// (which wants `ParenGroup{ArgList}` / `ParenExpr`) nor this rule one
// level further up (whose `pg->children[0]` is a ParenGroup, not an
// ArgList). Without the exception the whole statement never folds —
// `int r = f((g(), h()));` left `r` undeclared (#242).
//
// The same deadlock hits a comma expression that shares the argument
// list with other arguments — `f((1, 2), 3)`. There the outer
// `ParenGroup` has three children, so the size-1 exception above does
// not apply, and `arg-list` cannot fold either because its first slot
// is a bare `ParenGroup`, not an expression. Fire in that case too,
// but only when the inner group sits in an unambiguous ARGUMENT SLOT
// (index 0, or right after a `,`): a callee would occupy that slot
// otherwise, and shapes like `(f)(a, b)` / `int (*g)(int, int)` keep
// their `ParenGroup` left sibling and stay untouched (#274).
class CommaExprRule : public Rule {
public:
    std::string_view name() const override { return "comma-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const bool in_paren = p.kind == NodeKind::ParenGroup;
        // CB-178 — a declarator's param list is never a call-arg list;
        // its `(a, b)` groups are param types, not comma expressions.
        if (in_paren && p.is_pack) return {};
        if (in_paren && p.children.size() != 1 && !in_argument_slot(p, i)) return {};
        const Node* pg = peek(p, i);
        if (!pg || pg->kind != NodeKind::ParenGroup) return {};
        if (pg->children.size() != 1) return {};
        const Node* arg = pg->children[0].get();
        if (!arg || arg->kind != NodeKind::ArgList) return {};
        if (arg->children.size() < 2) return {};

        if (i > 0) {
            const Node* left = peek(p, i, -1);
            if (left && is_expr_kind(left->kind)) return {};
        }
        // A comma expression's operands are all expressions. A type in
        // any slot means this `(...)` is a parameter/type list that
        // some declarator rule still has to claim (`int (*)(int, int)`).
        if (in_paren && p.children.size() != 1) {
            for (const auto& c : arg->children) {
                if (!c || !is_expr_kind(c->kind)) return {};
            }
        }

        auto comma = fresh(NodeKind::CommaExpr, *arg, *arg);
        for (auto& c : p.children[i]->children[0]->children) {
            comma->children.push_back(std::move(c));
        }
        auto pe = fresh(NodeKind::ParenExpr, *pg, *pg);
        pe->children.push_back(std::move(comma));
        return {1, std::move(pe)};
    }
};

}  // namespace

RulePtr make_comma_expr_rule() { return std::make_unique<CommaExprRule>(); }
