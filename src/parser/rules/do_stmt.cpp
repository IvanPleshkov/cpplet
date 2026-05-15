#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[do, body, while, ParenExpr, ;]` → DoStmt(body, cond).
class DoStmtRule : public Rule {
public:
    std::string_view name() const override { return "do-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Do; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Do)) return {};

        // Optional `[[likely]]` / `[[unlikely]]` attribute between
        // `do` and the body. Absorbed silently.
        std::size_t body_idx = i + 1;
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            ++body_idx;
        }
        const Node* body = peek(p, body_idx);
        const Node* wk = peek(p, body_idx + 1);
        const Node* cond = peek(p, body_idx + 2);
        const Node* s = peek(p, body_idx + 3);
        if (!body || !is_stmt_kind(body->kind)) return {};
        if (!is_kw(wk, KeywordId::While)) return {};
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::DoStmt, *k, *s);
        rep->children.push_back(std::move(p.children[body_idx]));
        rep->children.push_back(std::move(p.children[body_idx + 2]->children[0]));
        return {body_idx + 4 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_do_stmt_rule() { return std::make_unique<DoStmtRule>(); }
