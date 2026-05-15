#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `ParenGroup{single Expr}` → `ParenExpr`. Lifts a parenthesised
// expression to a first-class Expr so it can compose with binary ops,
// member access, etc. Only fires once cast-unary-ambig and cast-builtin
// have had their turn — those need the unlifted ParenGroup shape.
class ParenExprRule : public Rule {
public:
    std::string_view name() const override { return "paren-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* g = peek(p, i);
        if (!g || g->kind != NodeKind::ParenGroup) return {};
        if (g->children.size() != 1) return {};
        if (!is_expr_kind(g->children[0]->kind)) return {};
        auto rep = fresh(NodeKind::ParenExpr, *g, *g);
        rep->children.push_back(std::move(p.children[i]->children[0]));
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_paren_expr_rule() { return std::make_unique<ParenExprRule>(); }
