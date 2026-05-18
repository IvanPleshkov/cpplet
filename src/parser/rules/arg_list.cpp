#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// `Expr , Expr [, Expr]*` → ArgList. Requires at least one comma, so a
// solo expression inside `( )` remains a plain ParenGroup{Expr} —
// that shape is what `if`/`while`/`func-call` (single-arg) expect.
class ArgListRule : public Rule {
public:
    std::string_view name() const override { return "arg-list"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i != 0) return {};
        if (p.children.size() < 3) return {};
        const Node* first = peek(p, 0);
        // Type-trait intrinsics like `__is_trivially_constructible(T,
        // const T&)` take type arguments, not expressions. Accept
        // is_type_kind here too so the ParenGroup folds into an
        // ArgList; the call-expr rule and overload resolution sort
        // out whether the mixed shape is legitimate at semantics
        // time.
        auto is_arg_kind = [](NodeKind k) {
            return is_expr_kind(k) || is_type_kind(k);
        };
        if (!first || !is_arg_kind(first->kind)) return {};
        if (!is_punct(peek(p, 1), PunctuatorId::Comma)) return {};

        std::vector<std::size_t> expr_at;
        expr_at.push_back(0);
        std::size_t j = 1;
        while (j + 1 < p.children.size()) {
            if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
            const Node* e = peek(p, j, 1);
            if (!e || !is_arg_kind(e->kind)) break;
            expr_at.push_back(j + 1);
            j += 2;
        }
        if (expr_at.size() < 2) return {};
        const std::size_t consume = expr_at.back() + 1;
        if (consume != p.children.size()) return {};

        auto list = fresh(NodeKind::ArgList,
                          *p.children.front(),
                          *p.children[consume - 1]);
        for (std::size_t pi : expr_at) {
            list->children.push_back(std::move(p.children[pi]));
        }
        return {consume, std::move(list)};
    }
};

}  // namespace

RulePtr make_arg_list_rule() { return std::make_unique<ArgListRule>(); }
