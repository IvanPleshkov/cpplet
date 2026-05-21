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
        const Node* pg = peek(p, i, 1);
        const Node* body = peek(p, i, 2);
        if (!is_kw(k, KeywordId::Catch)) return {};
        // The argument-bracket is normally a ParenGroup, but the generic
        // expression-rule machinery may have already collapsed it into a
        // ParenExpr (most often when its contents look like a binary-op,
        // e.g. `(Err & caught)` reads as `(Err bit-and caught)` before
        // catch-clause fires). We accept both and reach into the
        // ParenExpr's wrapped expression below.
        if (!pg || (pg->kind != NodeKind::ParenGroup
                     && pg->kind != NodeKind::ParenExpr)) return {};
        if (!body || body->kind != NodeKind::Block) return {};

        // catch-all `(...)`: the ParenGroup wraps the lone Ellipsis
        // punct. By the time we run, param-list has typically already
        // folded `(...)` into ParamList{VariadicEllipsis}, so we
        // accept both raw and folded forms.
        bool catch_all = false;
        if (pg->kind == NodeKind::ParenGroup && pg->children.size() == 1) {
            const Node* only = pg->children[0].get();
            if (is_punct(only, PunctuatorId::Ellipsis)) {
                catch_all = true;
            } else if (only->kind == NodeKind::ParamList
                       && only->children.size() == 1
                       && only->children[0]->kind == NodeKind::VariadicEllipsis) {
                catch_all = true;
            }
        }

        // Disambiguation rescue: catch's `(...)` is *never* an
        // expression context, but the generic binary-op rule doesn't
        // know that — `(Err & caught)` ends up as a BinaryOp(&) or
        // raw `[NameRef, &, NameRef]` shape that `is_func_param_paren`
        // rejects. Synthesize the ParamDecl(ReferenceType(T), N)
        // manually here so non-const reference handlers parse.
        NodePtr rescued_param;
        if (!catch_all) {
            // Helper: build ParamDecl(ReferenceType(t_node), name_node).
            auto build_ref_param = [&](NodePtr t_owned, NodePtr name_owned) {
                const Node& tn = *t_owned;
                const Node& nn = *name_owned;
                auto ref_t = fresh(NodeKind::ReferenceType, tn, nn);
                ref_t->children.push_back(std::move(t_owned));
                auto pd = fresh(NodeKind::ParamDecl, *ref_t, nn);
                pd->children.push_back(std::move(ref_t));
                pd->children.push_back(std::move(name_owned));
                return pd;
            };

            // Case A: pre-binary-op-fold raw 3-child shape.
            //   `(NameRef T, & or &&, NameRef N)` → ParamDecl(Ref(T), N).
            if (pg->kind == NodeKind::ParenGroup
                && pg->children.size() == 3) {
                const Node* t_n = pg->children[0].get();
                const Node* op = pg->children[1].get();
                const Node* nm_n = pg->children[2].get();
                if (t_n && t_n->kind == NodeKind::NameRef
                    && (is_punct(op, PunctuatorId::Amp)
                         || is_punct(op, PunctuatorId::LogicalAnd))
                    && nm_n && nm_n->kind == NodeKind::NameRef) {
                    auto& pg_mut = *p.children[index_alive_offset(p, i, 1)];
                    rescued_param = build_ref_param(
                        std::move(pg_mut.children[0]),
                        std::move(pg_mut.children[2]));
                }
            }
            // Case B: post-binary-op-fold shape — either the ParenGroup
            // wraps a single BinaryOp(&) child, or the whole thing
            // collapsed into a ParenExpr around it.
            if (!rescued_param) {
                const Node* probe = nullptr;
                if (pg->kind == NodeKind::ParenGroup
                    && pg->children.size() == 1) {
                    probe = pg->children[0].get();
                } else if (pg->kind == NodeKind::ParenExpr
                           && pg->children.size() == 1) {
                    probe = pg->children[0].get();
                }
                if (probe && probe->kind == NodeKind::BinaryOp
                    && probe->children.size() == 2
                    && (probe->punct_id == PunctuatorId::Amp
                         || probe->punct_id == PunctuatorId::LogicalAnd)
                    && probe->children[0]
                    && probe->children[0]->kind == NodeKind::NameRef
                    && probe->children[1]
                    && probe->children[1]->kind == NodeKind::NameRef) {
                    auto& outer = *p.children[index_alive_offset(p, i, 1)];
                    auto& bin = *outer.children[0];
                    rescued_param = build_ref_param(
                        std::move(bin.children[0]),
                        std::move(bin.children[1]));
                }
            }
        }

        // Typed handler: ParenGroup must be a function-param-shape, i.e.
        // a single Type / ParamList / empty. Empty `catch()` is not
        // legal C++ but harmless to accept syntactically.
        const bool standard_typed_form =
            (pg->kind == NodeKind::ParenGroup && is_func_param_paren(pg));
        if (!catch_all && !rescued_param && !standard_typed_form) return {};

        auto rep = fresh(NodeKind::CatchClause, *k, *body);
        if (catch_all) {
            rep->punct_id = PunctuatorId::Ellipsis;
        } else if (rescued_param) {
            rep->children.push_back(std::move(rescued_param));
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

        // Walk alive positions only — pre-fold changed the tombstone
        // density between sibling CatchClauses (used to be many from
        // intervening block/paren-group firings; now only the 2 left
        // behind by catch-clause itself), so raw `peek(p, i+k)` would
        // partially-absorb (find CC0 immediately adjacent, hit tomb
        // before CC1, bail with a broken TryStmt). `peek(p, i, +k)`
        // walks alive offsets and skips tombstones.
        std::size_t cur_idx = index_alive_offset(p, i, 1);
        if (cur_idx == static_cast<std::size_t>(-1)) return {};
        std::size_t mil_idx = SIZE_MAX;
        const Node* maybe_mil = peek(p, cur_idx);
        if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) {
            mil_idx = cur_idx;
            cur_idx = index_alive_offset(p, cur_idx, 1);
            if (cur_idx == static_cast<std::size_t>(-1)) return {};
        }
        const Node* body = peek(p, cur_idx);
        if (!body || body->kind != NodeKind::Block) return {};
        std::size_t first_catch_idx = index_alive_offset(p, cur_idx, 1);
        if (first_catch_idx == static_cast<std::size_t>(-1)) return {};
        const Node* first_catch = peek(p, first_catch_idx);
        if (!first_catch || first_catch->kind != NodeKind::CatchClause) return {};

        // Greedy: absorb every contiguous (alive-offset) CatchClause.
        std::vector<std::size_t> catch_indices;
        catch_indices.push_back(first_catch_idx);
        std::size_t scan_idx = first_catch_idx;
        while (true) {
            std::size_t nxt = index_alive_offset(p, scan_idx, 1);
            if (nxt == static_cast<std::size_t>(-1)) break;
            const Node* n = peek(p, nxt);
            if (!n || n->kind != NodeKind::CatchClause) break;
            catch_indices.push_back(nxt);
            scan_idx = nxt;
        }
        const std::size_t last_idx = scan_idx;

        auto rep = fresh(NodeKind::TryStmt, *k, *peek(p, last_idx));
        if (mil_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[mil_idx]));
        }
        rep->children.push_back(std::move(p.children[cur_idx]));
        for (std::size_t ci : catch_indices) {
            rep->children.push_back(std::move(p.children[ci]));
        }
        return {last_idx + 1 - i, std::move(rep)};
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
        const Node* next = peek(p, i, 1);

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
