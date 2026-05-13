#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `if (cond) then-stmt [else stmt]` → IfStmt. The condition is a
// `ParenExpr` after `paren-expr` lifts the surrounding ParenGroup.
class IfStmtRule : public Rule {
public:
    std::string_view name() const override { return "if-stmt"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* cond = peek(p, i + 1);
        const Node* then_s = peek(p, i + 2);
        if (!is_kw(k, KeywordId::If)) return {};
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};
        if (!then_s || !is_stmt_kind(then_s->kind)) return {};

        std::size_t consume = 3;
        const Node* maybe_else = peek(p, i + 3);
        const Node* else_s = peek(p, i + 4);
        if (is_kw(maybe_else, KeywordId::Else)
            && else_s && is_stmt_kind(else_s->kind)) {
            consume = 5;
        }

        auto rep = fresh(NodeKind::IfStmt, *k,
                         consume == 5 ? *peek(p, i + 4) : *then_s);
        rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        rep->children.push_back(std::move(p.children[i + 2]));
        if (consume == 5) {
            rep->children.push_back(std::move(p.children[i + 4]));
        }
        return {consume, std::move(rep)};
    }
};

}  // namespace

RulePtr make_if_stmt_rule() { return std::make_unique<IfStmtRule>(); }
