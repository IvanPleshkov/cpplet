#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[for, ParenGroup{init, cond, iter}, body]` → ForStmt(init, cond,
// iter, body). Inside the header ParenGroup, var-decl and expr-stmt
// have been extended to fire so the init and cond slots arrive as
// fully-formed `VarDecl` or `ExprStmt` (they each consume their own
// trailing `;`). The iter slot is a bare Expr (no trailing `;`).
//
// This step handles only the fully-populated header. Empty init /
// cond / iter slots would need a sentinel; deferred until we hit
// real code that uses them.
class ForStmtRule : public Rule {
public:
    std::string_view name() const override { return "for-stmt"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* pg = peek(p, i + 1);
        const Node* body = peek(p, i + 2);
        if (!is_kw(k, KeywordId::For)) return {};
        if (!pg || pg->kind != NodeKind::ParenGroup) return {};
        if (pg->children.size() != 3) return {};
        const Node& init = *pg->children[0];
        const Node& cond = *pg->children[1];
        const Node& iter = *pg->children[2];
        const bool init_ok = init.kind == NodeKind::VarDecl
                          || init.kind == NodeKind::ExprStmt;
        const bool cond_ok = cond.kind == NodeKind::ExprStmt;
        const bool iter_ok = is_expr_kind(iter.kind);
        if (!init_ok || !cond_ok || !iter_ok) return {};
        if (!body || !is_stmt_kind(body->kind)) return {};

        auto rep = fresh(NodeKind::ForStmt, *k, *body);
        rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        rep->children.push_back(std::move(p.children[i + 1]->children[1]));
        rep->children.push_back(std::move(p.children[i + 1]->children[2]));
        rep->children.push_back(std::move(p.children[i + 2]));
        return {3, std::move(rep)};
    }
};

}  // namespace

RulePtr make_for_stmt_rule() { return std::make_unique<ForStmtRule>(); }
