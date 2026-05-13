#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[decltype, ParenGroup{Expr}] / [decltype, ParenExpr]` → DecltypeExpr.
// DecltypeExpr is a Type-shape node (is_type_kind) so it works in
// return-type, parameter-type, and trailing-return positions.
class DecltypeExprRule : public Rule {
public:
    std::string_view name() const override { return "decltype-expr"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        const Node* arg = peek(p, i + 1);
        if (!is_kw(kw, KeywordId::Decltype)) return {};
        if (!arg) return {};

        Node* inner = nullptr;
        if (arg->kind == NodeKind::ParenExpr && !arg->children.empty()) {
            inner = p.children[i + 1]->children[0].get();
        } else if (arg->kind == NodeKind::ParenGroup
                    && arg->children.size() == 1
                    && is_expr_kind(arg->children[0]->kind)) {
            inner = p.children[i + 1]->children[0].get();
        } else {
            return {};
        }
        (void)inner;

        auto rep = fresh(NodeKind::DecltypeExpr, *kw, *arg);
        if (arg->kind == NodeKind::ParenExpr) {
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        } else {
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        }
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_decltype_expr_rule() { return std::make_unique<DecltypeExprRule>(); }
