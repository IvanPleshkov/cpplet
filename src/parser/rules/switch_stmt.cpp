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
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* cond = peek(p, i + 1);
        const Node* body = peek(p, i + 2);
        if (!is_kw(k, KeywordId::Switch)) return {};
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};
        if (!body || body->kind != NodeKind::Block) return {};

        auto rep = fresh(NodeKind::SwitchStmt, *k, *body);
        rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        rep->children.push_back(std::move(p.children[i + 2]));
        return {3, std::move(rep)};
    }
};

}  // namespace

RulePtr make_switch_stmt_rule() { return std::make_unique<SwitchStmtRule>(); }
