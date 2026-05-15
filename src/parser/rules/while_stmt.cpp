#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `while (cond) body` → WhileStmt.
class WhileStmtRule : public Rule {
public:
    std::string_view name() const override { return "while-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::While; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* cond = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::While)) return {};
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};

        // Optional `[[likely]]` / `[[unlikely]]` attribute between the
        // condition and the body (C++20 attributed-statement). Absorbed
        // silently — we don't model branch-prediction hints.
        std::size_t body_idx = i + 2;
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            ++body_idx;
        }
        const Node* body = peek(p, body_idx);
        if (!body || !is_stmt_kind(body->kind)) return {};

        auto rep = fresh(NodeKind::WhileStmt, *k, *body);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_while_stmt_rule() { return std::make_unique<WhileStmtRule>(); }
