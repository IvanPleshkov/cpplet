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
        // `do` and the body. Absorbed silently. Advance via
        // index_alive_offset so we step over tombstones.
        std::size_t body_idx = index_alive_offset(p, i, 1);
        while (body_idx != static_cast<std::size_t>(-1)
               && p.children[body_idx]->kind == NodeKind::AttributeList) {
            body_idx = index_alive_offset(p, body_idx, 1);
        }
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        const std::size_t wk_idx = index_alive_offset(p, body_idx, 1);
        const std::size_t cond_idx = index_alive_offset(p, body_idx, 2);
        const std::size_t s_idx = index_alive_offset(p, body_idx, 3);
        const Node* body = p.children[body_idx].get();
        const Node* wk = (wk_idx == static_cast<std::size_t>(-1))
                          ? nullptr : p.children[wk_idx].get();
        const Node* cond = (cond_idx == static_cast<std::size_t>(-1))
                            ? nullptr : p.children[cond_idx].get();
        const Node* s = (s_idx == static_cast<std::size_t>(-1))
                          ? nullptr : p.children[s_idx].get();
        if (!body || !is_stmt_kind(body->kind)) return {};
        if (!is_kw(wk, KeywordId::While)) return {};
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::DoStmt, *k, *s);
        rep->children.push_back(std::move(p.children[body_idx]));
        rep->children.push_back(std::move(p.children[cond_idx]->children[0]));
        return {s_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_do_stmt_rule() { return std::make_unique<DoStmtRule>(); }
