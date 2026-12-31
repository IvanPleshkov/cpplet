#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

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
//
// Both comma-context predicates used below (`in_expression_paren`,
// `in_argument_slot`) live in angle_disambig.h next to the angle
// disambiguator's own comma judgement — see the COMMA CONTEXT note
// there for which question each one answers (#482).
class CommaExprRule : public Rule {
public:
    std::string_view name() const override { return "comma-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const bool in_paren = p.kind == NodeKind::ParenGroup;
        // CB-178 — a declarator's param list is never a call-arg list;
        // its `(a, b)` groups are param types, not comma expressions.
        // `in_expression_paren` is the shared spelling of that premise
        // (it is `ParenGroup && !is_pack`).
        // #3120 — except a group right after `=`: a default argument
        // is an initializer-clause ([dcl.fct.default]/1), so
        // `int f(int x = (1, 2))` holds the comma operator. Left as a
        // `ParenGroup{ArgList}`, param-list refused the slot and the
        // function was lost. (`operator=(a, b)` is a declarator.)
        const bool default_arg = in_paren && i >= 2
            && is_punct(peek(p, i, -1), PunctuatorId::Assign)
            && !is_kw(peek(p, i, -2), KeywordId::Operator);
        // `void g(F<T*(A, B)> f)` — nor are they one behind the `*` of a
        // template argument, which reads as a product until lookup has seen
        // `T`: what `F<T*(A, B)> f;` gets in a block.
        const Node* op = in_paren ? peek(p, i, -1) : nullptr;
        const bool operand_in_angle = op && op->kind == NodeKind::TokenPunct
            && (op->punct_id == PunctuatorId::Star || op->punct_id == PunctuatorId::Amp
                || op->punct_id == PunctuatorId::LogicalAnd)
            && angle::find_enclosing_angle(p, i, angle::kBackPointerTypeInTemplate).found;
        const bool in_list = in_paren && !default_arg && !operand_in_angle;
        if (in_list && !angle::in_expression_paren(p)) return {};
        if (in_list && p.children.size() != 1 && !angle::in_argument_slot(p, i)) return {};
        const Node* pg = peek(p, i);
        if (!pg || pg->kind != NodeKind::ParenGroup) return {};
        if (pg->children.size() != 1) return {};
        const Node* arg = pg->children[0].get();
        if (!arg || arg->kind != NodeKind::ArgList) return {};
        if (arg->children.size() < 2) return {};

        if (i > 0) {
            const Node* left = peek(p, i, -1);
            if (left && is_expr_kind(left->kind)) return {};
            // `int a[3](1, 2);`, `new int[3](1, 2)`: the initializer of an array; `delete[](++n, p);` has none.
            if (left && left->kind == NodeKind::BracketGroup && !is_kw(peek(p, i, -2), KeywordId::Delete)) return {};
            // `new (int[3])(1, 2)`, too.
            if (left && (left->kind == NodeKind::ParenGroup || left->kind == NodeKind::ParenExpr) && left->children.size() == 1
                && left->children[0] && left->children[0]->kind == NodeKind::ArrayType && is_kw(peek(p, i, -2), KeywordId::New)) return {};
            // `[]<class T, class U>(T, U) { … }(a, b) * 6`: the arguments of a lambda that is not folded yet.
            if (left && left->kind == NodeKind::Block && is_body_of_unfolded_lambda(p, index_alive_offset(p, i, -1)))
                return {};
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
        // `decltype(a, b)` composed before its operand folded: the
        // parentheses are the specifier's (see paren-expr).
        if (p.kind == NodeKind::DecltypeExpr && p.is_pack) {
            p.is_pack = false;
            return {1, std::move(comma)};
        }
        auto pe = fresh(NodeKind::ParenExpr, *pg, *pg);
        pe->children.push_back(std::move(comma));
        return {1, std::move(pe)};
    }
};

}  // namespace

RulePtr make_comma_expr_rule() { return std::make_unique<CommaExprRule>(); }
