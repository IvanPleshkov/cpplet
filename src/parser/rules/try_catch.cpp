#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[catch, ParenGroup, Block]` → CatchClause. The ParenGroup contents
// determine the handler shape:
//   - `(...)` (single Ellipsis token)        → catch-all; marked via
//                                              `punct_id = Ellipsis`,
//                                              no param child.
//   - `(Type)` / `(Type Name)` / `(const T&)`→ typed handler; produce
//                                              a ParamDecl child via
//                                              `take_param_list_from`
//                                              and pull the single
//                                              ParamDecl back out.
//
// Catch-clauses don't validate the order of `catch(...)` vs typed
// handlers — that's a semantic concern for later.
class CatchClauseRule : public Rule {
public:
    std::string_view name() const override { return "catch-clause"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Catch; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* pg = peek_alive_offset(p, i, 1);
        const Node* body = peek_alive_offset(p, i, 2);
        if (!is_kw(k, KeywordId::Catch)) return {};
        if (!pg || pg->kind != NodeKind::ParenGroup) return {};
        if (!body || body->kind != NodeKind::Block) return {};

        // catch-all `(...)`: the ParenGroup wraps the lone Ellipsis
        // punct. By the time we run, param-list has typically already
        // folded `(...)` into ParamList{VariadicEllipsis}, so we
        // accept both raw and folded forms.
        bool catch_all = false;
        if (pg->children.size() == 1) {
            const Node* only = pg->children[0].get();
            if (is_punct(only, PunctuatorId::Ellipsis)) {
                catch_all = true;
            } else if (only->kind == NodeKind::ParamList
                       && only->children.size() == 1
                       && only->children[0]->kind == NodeKind::VariadicEllipsis) {
                catch_all = true;
            }
        }
        // Typed handler: ParenGroup must be a function-param-shape, i.e.
        // a single Type / ParamList / empty. Empty `catch()` is not
        // legal C++ but harmless to accept syntactically.
        if (!catch_all && !is_func_param_paren(pg)) return {};

        auto rep = fresh(NodeKind::CatchClause, *k, *body);
        if (catch_all) {
            rep->punct_id = PunctuatorId::Ellipsis;
        } else {
            auto pl = take_param_list_from(*p.children[index_alive_offset(p, i, 1)]);
            // The handler always has exactly one param (or zero — degenerate
            // empty catch). Lift the single ParamDecl out of the ParamList
            // so CatchClause children are uniformly (ParamDecl?, Block).
            if (pl->kind == NodeKind::ParamList && !pl->children.empty()) {
                rep->children.push_back(std::move(pl->children.front()));
            }
        }
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

// `[try, [MemInitList]?, Block, CatchClause+]` → TryStmt(...). Fires
// in any stmt context — typically a function body Block. Also fires
// at the FuncDef / CtorDef body slot for function-try-block; those
// rules accept TryStmt there. The optional MemInitList only appears
// in the ctor function-try-block form (`Foo() try : x_(v) { … }
// catch …`) — the `try` keyword sits between the ParenGroup and the
// mem-init colon, and the resulting MemInitList is wrapped here as
// the TryStmt's first child so the structure stays compositional.
class TryStmtRule : public Rule {
public:
    std::string_view name() const override { return "try-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Try; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Try)) return {};

        std::size_t cur = i + 1;
        std::size_t mil_idx = SIZE_MAX;
        const Node* maybe_mil = peek(p, cur);
        if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) {
            mil_idx = cur;
            ++cur;
        }
        const Node* body = peek(p, cur);
        if (!body || body->kind != NodeKind::Block) return {};
        const Node* first_catch = peek(p, cur + 1);
        if (!first_catch || first_catch->kind != NodeKind::CatchClause) return {};

        // Greedy: absorb every contiguous CatchClause that follows.
        std::size_t end = cur + 1;
        while (peek(p, end) && peek(p, end)->kind == NodeKind::CatchClause) {
            ++end;
        }

        auto rep = fresh(NodeKind::TryStmt, *k, *peek(p, end - 1));
        if (mil_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[mil_idx]));
        }
        rep->children.push_back(std::move(p.children[cur]));
        for (std::size_t j = cur + 1; j < end; ++j) {
            rep->children.push_back(std::move(p.children[j]));
        }
        return {end - i, std::move(rep)};
    }
};

// `[throw, [Expr]?]` → ThrowExpr. Rethrow form `throw;` has no
// operand; the rule fires when the slot following `throw` is either
// an Expr (with-operand) OR a statement terminator (`;`, `:`, `,`,
// `)`) signalling rethrow. We don't consume the terminator — that
// stays for the enclosing expr-stmt / ternary / call rule to pick up.
class ThrowExprRule : public Rule {
public:
    std::string_view name() const override { return "throw-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Throw; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Throw)) return {};
        const Node* next = peek_alive_offset(p, i, 1);

        // Rethrow: nothing or a statement-terminator follows.
        bool rethrow = false;
        if (!next) {
            rethrow = true;
        } else if (next->kind == NodeKind::TokenPunct) {
            switch (next->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                case PunctuatorId::Colon:
                    rethrow = true;
                    break;
                default:
                    break;
            }
        }
        if (rethrow) {
            auto rep = fresh(NodeKind::ThrowExpr, *k, *k);
            return {1, std::move(rep)};
        }
        // With-operand: expect an Expr in the slot after `throw`.
        if (!is_expr_kind(next->kind)) return {};
        auto rep = fresh(NodeKind::ThrowExpr, *k, *next);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_catch_clause_rule() { return std::make_unique<CatchClauseRule>(); }
RulePtr make_try_stmt_rule()     { return std::make_unique<TryStmtRule>(); }
RulePtr make_throw_expr_rule()   { return std::make_unique<ThrowExprRule>(); }
