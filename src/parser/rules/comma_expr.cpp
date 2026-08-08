#include "parser/rules/all.h"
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
class CommaExprRule : public Rule {
public:
    std::string_view name() const override { return "comma-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind == NodeKind::ParenGroup && p.children.size() != 1) return {};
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
