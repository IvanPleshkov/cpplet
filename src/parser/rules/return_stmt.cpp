#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `return [Expr] ;` → ReturnStmt. Two forms: void (`return;`) and
// value (`return Expr;`).
class ReturnStmtRule : public Rule {
public:
    std::string_view name() const override { return "return-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Return; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* second = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Return)) return {};
        if (is_punct(second, PunctuatorId::Semicolon)) {
            auto rep = fresh(NodeKind::ReturnStmt, *k, *second);
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        const Node* s = peek_alive_offset(p, i, 2);
        if (!second || !is_expr_kind(second->kind)) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::ReturnStmt, *k, *s);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_return_stmt_rule() { return std::make_unique<ReturnStmtRule>(); }
