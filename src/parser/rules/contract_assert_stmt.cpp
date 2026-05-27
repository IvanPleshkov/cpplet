#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// C++26 / P2900 — `contract_assert ( cond ) ;` body statement.
// Same shape as `static_assert` but single-arg only (no message);
// parent restricted to function-body Blocks ([dcl.contract.body]).
// Two folded forms after paren-expr has lifted the operand:
//   `[contract_assert, ParenExpr(cond), ;]`
//   `[contract_assert, ParenGroup{Expr}, ;]`  (single bare Expr)
class ContractAssertStmtRule : public Rule {
public:
    std::string_view name() const override { return "contract-assert-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::ContractAssert;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::ContractAssert)) return {};
        const Node* arg = peek(p, i, 1);
        const Node* term = peek(p, i, 2);
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};
        if (!arg) return {};

        auto rep = fresh(NodeKind::ContractAssertStmt, *k, *term);
        if (arg->kind == NodeKind::ParenExpr
            && arg->children.size() == 1
            && is_expr_kind(arg->children[0]->kind)) {
            rep->children.push_back(
                std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        if (arg->kind == NodeKind::ParenGroup
            && arg->children.size() == 1
            && is_expr_kind(arg->children[0]->kind)) {
            rep->children.push_back(
                std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_contract_assert_stmt_rule() {
    return std::make_unique<ContractAssertStmtRule>();
}
