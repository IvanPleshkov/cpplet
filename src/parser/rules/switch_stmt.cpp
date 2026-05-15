#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[switch, ParenExpr, Block]` → SwitchStmt. The body is a plain
// Block; `case`/`default` labels live inside it as ordinary children
// (a flat layout — no nesting per case).
class SwitchStmtRule : public Rule {
public:
    std::string_view name() const override { return "switch-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Switch; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* cond = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Switch)) return {};
        if (!cond) return {};

        // C++17 init-statement: `switch (init-stmt; cond) { … }`.
        // Mirrors the if-stmt branch.
        const bool init_form = (cond->kind == NodeKind::ParenGroup
            && cond->children.size() == 2
            && is_stmt_kind(cond->children[0]->kind)
            && is_expr_kind(cond->children[1]->kind));
        const bool plain_form = (cond->kind == NodeKind::ParenExpr
            && cond->children.size() == 1);
        if (!init_form && !plain_form) return {};

        // Optional `[[…]]` attribute between the condition and the
        // body (C++20 attributed-statement). Absorbed silently.
        std::size_t body_idx = i + 2;
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            ++body_idx;
        }
        const Node* body = peek(p, body_idx);
        if (!body || body->kind != NodeKind::Block) return {};

        auto rep = fresh(NodeKind::SwitchStmt, *k, *body);
        if (init_form) {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[1]));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        }
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_switch_stmt_rule() { return std::make_unique<SwitchStmtRule>(); }
