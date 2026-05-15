#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Expr ;` inside a Block → ExprStmt. Catches statement-form
// expressions like `f();` and `x = 1;`. Also accepts a leading
// `[[ … ]]` attribute as a stand-alone statement
// (`[[fallthrough]];`) — wrapped uniformly as ExprStmt(AttributeList)
// since we don't model attribute semantics today.
class ExprStmtRule : public Rule {
public:
    std::string_view name() const override { return "expr-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k) || k == NodeKind::AttributeList; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Semicolon; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block || k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 3; }
    // Fires in a function-body Block (normal statement context) and
    // inside a ParenGroup (for-loop header's init/cond slots also end
    // with `;`).
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* e = peek(p, i);
        const Node* s = peek(p, i, 1);
        if (!e) return {};
        if (!is_expr_kind(e->kind)
            && e->kind != NodeKind::AttributeList) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::ExprStmt, *e, *s);
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_expr_stmt_rule() { return std::make_unique<ExprStmtRule>(); }
