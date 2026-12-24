#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

#include <optional>
#include <vector>

using namespace rules;

// ============================================================================
// catch-clause — `[catch, ParenGroup, Block]` → CatchClause.
// ============================================================================
namespace catch_clause_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    const Node* pg = peek(p, i, 1);
    const Node* body = peek(p, i, 2);
    if (!is_kw(k, KeywordId::Catch)) return std::nullopt;
    if (!pg || (pg->kind != NodeKind::ParenGroup
                 && pg->kind != NodeKind::ParenExpr)) return std::nullopt;
    if (!body || body->kind != NodeKind::Block) return std::nullopt;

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

    // Disambiguation rescue for `catch (T& name)` / `catch (T&& name)` /
    // `catch (T* name)` where binary-op grabbed the `&`/`&&`/`*`. The
    // `*` form is the same `Name * Name` ambiguity the expression rules
    // always lose: inside a catch-paren there is no expression reading,
    // so the declarator interpretation is the only legal one. Without
    // this leg the whole try-stmt failed to fold and the handler param
    // never reached the scope builder — the corpus "use of undeclared
    // identifier 'ex'" diagnostic (#568 stage A2).
    NodePtr rescued_param;
    if (!catch_all) {
        auto build_decl_param = [&](NodeKind wrap, PunctuatorId spelling,
                                    NodePtr t_owned, NodePtr name_owned) {
            const Node& tn = *t_owned;
            const Node& nn = *name_owned;
            auto wrap_t = fresh(wrap, tn, nn);
            // A ReferenceType must carry its `&` / `&&` spelling —
            // unstamped reads as `&` everywhere downstream.
            if (wrap == NodeKind::ReferenceType) wrap_t->punct_id = spelling;
            wrap_t->children.push_back(std::move(t_owned));
            auto pd = fresh(NodeKind::ParamDecl, *wrap_t, nn);
            pd->children.push_back(std::move(wrap_t));
            pd->children.push_back(std::move(name_owned));
            return pd;
        };
        // `&`/`&&` build a ReferenceType, `*` a PointerType; anything
        // else is not a declarator operator and is left alone.
        auto wrap_kind_for = [](PunctuatorId pid) -> std::optional<NodeKind> {
            switch (pid) {
                case PunctuatorId::Amp:
                case PunctuatorId::LogicalAnd:
                    return NodeKind::ReferenceType;
                case PunctuatorId::Star:
                    return NodeKind::PointerType;
                default:
                    return std::nullopt;
            }
        };

        if (pg->kind == NodeKind::ParenGroup && pg->children.size() == 3) {
            const Node* t_n = pg->children[0].get();
            const Node* op = pg->children[1].get();
            const Node* nm_n = pg->children[2].get();
            if (t_n && t_n->kind == NodeKind::NameRef
                && op && op->kind == NodeKind::TokenPunct
                && nm_n && nm_n->kind == NodeKind::NameRef) {
                if (auto wk = wrap_kind_for(op->punct_id)) {
                    auto& pg_mut = *p.children[index_alive_offset(p, i, 1)];
                    rescued_param = build_decl_param(
                        *wk, op->punct_id,
                        std::move(pg_mut.children[0]),
                        std::move(pg_mut.children[2]));
                }
            }
        }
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
                && probe->children[0]
                && probe->children[0]->kind == NodeKind::NameRef
                && probe->children[1]
                && probe->children[1]->kind == NodeKind::NameRef) {
                if (auto wk = wrap_kind_for(probe->punct_id)) {
                    auto& outer = *p.children[index_alive_offset(p, i, 1)];
                    auto& bin = *outer.children[0];
                    rescued_param = build_decl_param(
                        *wk, probe->punct_id,
                        std::move(bin.children[0]),
                        std::move(bin.children[1]));
                }
            }
        }
    }

    const bool standard_typed_form =
        (pg->kind == NodeKind::ParenGroup && is_func_param_paren(pg));
    if (!catch_all && !rescued_param && !standard_typed_form) return std::nullopt;

    auto rep = fresh(NodeKind::CatchClause, *k, *body);
    if (catch_all) {
        rep->punct_id = PunctuatorId::Ellipsis;
    } else if (rescued_param) {
        rep->children.push_back(std::move(rescued_param));
    } else {
        auto pl = take_param_list_from(*p.children[index_alive_offset(p, i, 1)]);
        if (pl->kind == NodeKind::ParamList && !pl->children.empty()) {
            rep->children.push_back(std::move(pl->children.front()));
        }
    }
    rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
    return Match{std::move(rep), index_alive_offset(p, i, 2) + 1 - i};
}

}  // namespace catch_clause_logic

// ============================================================================
// try-stmt — `[try, [MemInitList]?, Block, CatchClause+]` → TryStmt.
// ============================================================================
namespace try_stmt_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    if (!is_kw(k, KeywordId::Try)) return std::nullopt;

    std::size_t cur_idx = index_alive_offset(p, i, 1);
    if (cur_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    std::size_t mil_idx = SIZE_MAX;
    const Node* maybe_mil = peek(p, cur_idx);
    if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) {
        mil_idx = cur_idx;
        cur_idx = index_alive_offset(p, cur_idx, 1);
        if (cur_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    const Node* body = peek(p, cur_idx);
    if (!body || body->kind != NodeKind::Block) return std::nullopt;
    std::size_t first_catch_idx = index_alive_offset(p, cur_idx, 1);
    if (first_catch_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    const Node* first_catch = peek(p, first_catch_idx);
    if (!first_catch || first_catch->kind != NodeKind::CatchClause) return std::nullopt;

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
    return Match{std::move(rep), last_idx + 1 - i};
}

}  // namespace try_stmt_logic

// ============================================================================
// throw-expr — `[throw, [Expr]?]` → ThrowExpr.
// ============================================================================
namespace throw_expr_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    if (!is_kw(k, KeywordId::Throw)) return std::nullopt;
    const Node* next = peek(p, i, 1);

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
        return Match{std::move(rep), 1};
    }
    if (!is_expr_kind(next->kind)) return std::nullopt;
    // `throw T{...}` — the operand is a brace-construct that has not
    // folded yet. Taking the bare name now produces
    // `ThrowExpr(NameRef T)` and orphans the brace group, which then
    // lowers to a Placeholder. Defer to a later fixpoint round so the
    // brace-construct rule can build the operand first. Nothing is
    // lost if it never does: the throw simply stays unfolded, the same
    // shape this rule would otherwise have wrecked.
    if ((next->kind == NodeKind::NameRef
          || next->kind == NodeKind::QualifiedName
          || next->kind == NodeKind::TemplateId)) {
        const Node* after = peek(p, i, 2);
        if (after && (after->kind == NodeKind::Block
                       || after->kind == NodeKind::InitList)) {
            return std::nullopt;
        }
    }
    if (assignment_expression_goes_on(peek(p, i, 2))) return std::nullopt;
    auto rep = fresh(NodeKind::ThrowExpr, *k, *next);
    rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
    return Match{std::move(rep), index_alive_offset(p, i, 1) + 1 - i};
}

}  // namespace throw_expr_logic

// ============================================================================
// Rule-engine wrappers
// ============================================================================
namespace {

class CatchClauseRule : public Rule {
public:
    std::string_view name() const override { return "catch-clause"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Catch; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = catch_clause_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

class TryStmtRule : public Rule {
public:
    std::string_view name() const override { return "try-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Try; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = try_stmt_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

class ThrowExprRule : public Rule {
public:
    std::string_view name() const override { return "throw-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Throw; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = throw_expr_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_catch_clause_rule() { return std::make_unique<CatchClauseRule>(); }
RulePtr make_try_stmt_rule()     { return std::make_unique<TryStmtRule>(); }
RulePtr make_throw_expr_rule()   { return std::make_unique<ThrowExprRule>(); }
