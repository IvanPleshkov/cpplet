#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[do, body, while, ParenExpr, ;]` → DoStmt(body, cond).
class DoStmtRule : public Rule {
public:
    std::string_view name() const override { return "do-stmt"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* body = peek(p, i + 1);
        const Node* wk = peek(p, i + 2);
        const Node* cond = peek(p, i + 3);
        const Node* s = peek(p, i + 4);
        if (!is_kw(k, KeywordId::Do)) return {};
        if (!body || !is_stmt_kind(body->kind)) return {};
        if (!is_kw(wk, KeywordId::While)) return {};
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::DoStmt, *k, *s);
        rep->children.push_back(std::move(p.children[i + 1]));
        rep->children.push_back(std::move(p.children[i + 3]->children[0]));
        return {5, std::move(rep)};
    }
};

}  // namespace

RulePtr make_do_stmt_rule() { return std::make_unique<DoStmtRule>(); }
