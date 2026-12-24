#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// C++20 coroutine keywords. Parse-only rules — the real state-machine
// lowering (promise type, coroutine_handle, suspend points) lives
// under roadmap B3. For now we fold each keyword into a dedicated
// AST node so user code that uses coroutines doesn't choke the
// parser.

// `co_await <expr>` → CoAwaitExpr(expr). Treated as a unary-prefix
// operator; the operand is the immediately-following Expr.
class CoAwaitRule : public Rule {
public:
    std::string_view name() const override { return "co-await"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::CoAwait; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* e = peek(p, i, 1);
        if (!is_kw(k, KeywordId::CoAwait)) return {};
        if (!e || !is_expr_kind(e->kind)) return {};
        if (operand_goes_on(peek(p, i, 2))) return {};
        auto rep = fresh(NodeKind::CoAwaitExpr, *k, *e);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

// `co_yield <expr>` → CoYieldExpr(expr). Same shape as co_await.
class CoYieldRule : public Rule {
public:
    std::string_view name() const override { return "co-yield"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::CoYield; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* e = peek(p, i, 1);
        if (!is_kw(k, KeywordId::CoYield)) return {};
        if (!e || !is_expr_kind(e->kind)) return {};
        if (assignment_expression_goes_on(peek(p, i, 2))) return {};
        auto rep = fresh(NodeKind::CoYieldExpr, *k, *e);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

// `co_return [expr];` → CoReturnStmt[(expr)]. Parallels ReturnStmt.
// Two shapes:
//   `co_return ;`         — bare keyword + `;`
//   `co_return expr ;`    — keyword + Expr + `;`
class CoReturnRule : public Rule {
public:
    std::string_view name() const override { return "co-return"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::CoReturn; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::CoReturn)) return {};
        const Node* next = peek(p, i, 1);
        if (is_punct(next, PunctuatorId::Semicolon)) {
            auto rep = fresh(NodeKind::CoReturnStmt, *k, *next);
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if (!next || !is_expr_kind(next->kind)) return {};
        const Node* term = peek(p, i, 2);
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::CoReturnStmt, *k, *term);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_co_await_rule() { return std::make_unique<CoAwaitRule>(); }
RulePtr make_co_yield_rule() { return std::make_unique<CoYieldRule>(); }
RulePtr make_co_return_rule() { return std::make_unique<CoReturnRule>(); }
