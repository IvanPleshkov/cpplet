#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[break, ;]` → BreakStmt and `[continue, ;]` → ContinueStmt, both
// inside a Block. Both are leaf statements with no children.
class BreakStmtRule : public Rule {
public:
    std::string_view name() const override { return "break-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Break; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* s = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Break)) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::BreakStmt, *k, *s);
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

class ContinueStmtRule : public Rule {
public:
    std::string_view name() const override { return "continue-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Continue; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* s = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Continue)) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::ContinueStmt, *k, *s);
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_break_stmt_rule() { return std::make_unique<BreakStmtRule>(); }
RulePtr make_continue_stmt_rule() { return std::make_unique<ContinueStmtRule>(); }
