#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[for, ParenGroup{header}, body]` → ForStmt(init, cond, iter, body).
// The header ParenGroup may contain empty slots: an empty init/cond
// slot shows up as a bare `;` TokenPunct (no Expr to its left, so
// expr-stmt never fired); a populated slot is the corresponding
// VarDecl/ExprStmt that consumed its own `;`. The iter slot, if
// present, is a bare Expr after the second separator. Missing slots
// are recorded as `EmptyStmt` nodes so downstream code can rely on
// always seeing four children.
class ForStmtRule : public Rule {
public:
    std::string_view name() const override { return "for-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::For; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        Node* pg_node = nullptr;
        if (i + 1 < p.children.size()) pg_node = p.children[index_alive_offset(p, i, 1)].get();
        if (!is_kw(k, KeywordId::For)) return {};
        if (!pg_node || pg_node->kind != NodeKind::ParenGroup) return {};

        // Optional `[[likely]]` / `[[unlikely]]` attribute between the
        // header and the body. Absorbed silently. Advance via
        // index_alive_offset to step over tombstones.
        std::size_t body_idx = index_alive_offset(p, i, 2);
        while (body_idx != static_cast<std::size_t>(-1)
               && p.children[body_idx]->kind == NodeKind::AttributeList) {
            body_idx = index_alive_offset(p, body_idx, 1);
        }
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        const Node* body = p.children[body_idx].get();
        if (!is_substatement(body)) return {};
        const std::size_t consume = body_idx + 1 - i;

        auto& hc = pg_node->children;
        // Range-based for: `[Type, NameRef, :, Expr]` inside the header.
        if (hc.size() == 4
            && is_type_kind(hc[0]->kind)
            && hc[1]->kind == NodeKind::NameRef
            && is_punct(hc[2].get(), PunctuatorId::Colon)
            && is_expr_kind(hc[3]->kind)) {
            auto rep = fresh(NodeKind::RangeForStmt, *k, *body);
            rep->children.push_back(std::move(hc[0]));
            rep->children.push_back(std::move(hc[1]));
            rep->children.push_back(std::move(hc[3]));
            rep->children.push_back(take_substatement(std::move(p.children[body_idx])));
            return {consume, std::move(rep)};
        }
        // Range-based for with a STRUCTURED BINDING declarator (#596):
        // `[Type, BracketGroup, :, Expr]`         — for (auto [x, y] : r)
        // `[Type, &|&&, BracketGroup, :, Expr]`   — for (auto& [x, y] : r)
        // The `&`/`&&` sits unfolded here because reference-type only
        // folds when a NameRef/OperatorName follows — wrap the type in
        // the ReferenceType it would have produced. The BracketGroup
        // must be a pure name list (NameRefs and commas) so an array-
        // ish shape can never be claimed by mistake.
        {
            std::size_t b = SIZE_MAX;
            if (hc.size() == 4
                && is_type_kind(hc[0]->kind)
                && hc[1]->kind == NodeKind::BracketGroup
                && is_punct(hc[2].get(), PunctuatorId::Colon)
                && is_expr_kind(hc[3]->kind)) {
                b = 1;
            } else if (hc.size() == 5
                && is_type_kind(hc[0]->kind)
                && (is_punct(hc[1].get(), PunctuatorId::Amp)
                    || is_punct(hc[1].get(), PunctuatorId::LogicalAnd))
                && hc[2]->kind == NodeKind::BracketGroup
                && is_punct(hc[3].get(), PunctuatorId::Colon)
                && is_expr_kind(hc[4]->kind)) {
                b = 2;
            }
            if (b != SIZE_MAX) {
                bool names_only = false;
                for (const auto& c : hc[b]->children) {
                    if (!c) { names_only = false; break; }
                    if (c->kind == NodeKind::NameRef) {
                        names_only = true;
                        continue;
                    }
                    if (is_punct(c.get(), PunctuatorId::Comma)) continue;
                    names_only = false;
                    break;
                }
                if (names_only) {
                    NodePtr type = std::move(hc[0]);
                    if (b == 2) {
                        auto ref = fresh(NodeKind::ReferenceType,
                                          *type, *hc[1]);
                        ref->punct_id = hc[1]->punct_id;
                        ref->children.push_back(std::move(type));
                        type = std::move(ref);
                    }
                    auto rep = fresh(NodeKind::RangeForStmt, *k, *body);
                    rep->children.push_back(std::move(type));
                    rep->children.push_back(std::move(hc[b]));
                    rep->children.push_back(std::move(hc[b + 2]));
                    rep->children.push_back(take_substatement(std::move(p.children[body_idx])));
                    return {consume, std::move(rep)};
                }
            }
        }
        // Walk the header RIGHT-TO-LEFT so multi-declarator init forms
        // (`for (int i = 0, j = 0; cond; iter)`) work: after multi-decl
        // / var-decl swallow the slot separators, the header is just a
        // flat list of N init declarations, the cond, and the iter,
        // with no `;` left to identify slot boundaries from the left.
        //
        //   iter:  a trailing bare Expr (NOT a VarDecl/ExprStmt).
        //   cond:  the last VarDecl/ExprStmt OR a bare `;` for empty.
        //   init:  everything left of cond — bare `;` (empty) or 1+
        //          VarDecls/ExprStmts (multi-declarator form).
        std::size_t end = hc.size();
        std::size_t iter_idx = SIZE_MAX;
        // Iter slot: trailing bare Expr (NOT VarDecl/ExprStmt). When
        // a comma-separated sequence of Exprs sits there
        // (`++i, ++j` — canonical post-iter in numeric algorithms),
        // collect every Expr-and-comma run and wrap them in a
        // CommaExpr so the for-stmt only carries ONE iter child.
        // Walk right-to-left, picking up `Expr (, Expr)*` until we
        // hit the cond's `;` or VarDecl/ExprStmt boundary.
        if (end > 0) {
            Node* last = hc[end - 1].get();
            if (last
                && last->kind != NodeKind::VarDecl
                && last->kind != NodeKind::ExprStmt
                && is_expr_kind(last->kind)) {
                std::size_t left = end - 1;
                while (left >= 2
                       && is_punct(hc[left - 1].get(),
                                    PunctuatorId::Comma)
                       && hc[left - 2]
                       && is_expr_kind(hc[left - 2]->kind)
                       && hc[left - 2]->kind != NodeKind::VarDecl
                       && hc[left - 2]->kind != NodeKind::ExprStmt) {
                    left -= 2;
                }
                if (left < end - 1) {
                    // Multi-expression iter — fold into a CommaExpr.
                    auto cx = fresh(NodeKind::CommaExpr,
                                     *hc[left], *hc[end - 1]);
                    for (std::size_t kk = left; kk < end; ++kk) {
                        if (kk > left
                            && is_punct(hc[kk].get(),
                                          PunctuatorId::Comma)) {
                            continue;
                        }
                        cx->children.push_back(std::move(hc[kk]));
                    }
                    // Drop the consumed iter trailing entries.
                    while (hc.size() > left) hc.pop_back();
                    hc.push_back(std::move(cx));
                }
                iter_idx = hc.size() - 1;
                end = iter_idx;
            }
        }
        std::size_t cond_idx = SIZE_MAX;
        bool cond_empty = false;
        if (end == 0) return {};
        {
            Node* c = hc[end - 1].get();
            if (is_punct(c, PunctuatorId::Semicolon)) {
                cond_empty = true;
                --end;
            } else if (c->kind == NodeKind::VarDecl
                        || c->kind == NodeKind::ExprStmt) {
                cond_idx = end - 1;
                --end;
            } else {
                return {};
            }
        }
        // Remaining hc[0..end) is the init slot. Either bare `;`
        // (empty) or one-or-more VarDecls/ExprStmts.
        bool init_empty = false;
        if (end == 0) return {};
        if (end == 1 && is_punct(hc[0].get(), PunctuatorId::Semicolon)) {
            init_empty = true;
        } else {
            for (std::size_t kk = 0; kk < end; ++kk) {
                Node* c = hc[kk].get();
                if (c->kind != NodeKind::VarDecl
                    && c->kind != NodeKind::ExprStmt
                    && !is_modified_var_decl(c)
                    && !(end == 1
                         && c->kind == NodeKind::StructuredBindingDecl))
                    return {};
            }
        }

        auto rep = fresh(NodeKind::ForStmt, *k, *body);
        // init
        if (init_empty) {
            rep->children.push_back(
                fresh(NodeKind::EmptyStmt, *pg_node, *pg_node));
        } else if (end == 1) {
            rep->children.push_back(take_init_statement(std::move(hc[0])));
        } else {
            // Multi-declarator init — wrap the N init decls in a Block
            // so ForStmt's children layout stays at 4.
            auto wrap = fresh(NodeKind::Block, *hc[0], *hc[end - 1]);
            for (std::size_t kk = 0; kk < end; ++kk) {
                wrap->children.push_back(std::move(hc[kk]));
            }
            rep->children.push_back(std::move(wrap));
        }
        // cond
        if (cond_empty) {
            rep->children.push_back(
                fresh(NodeKind::EmptyStmt, *pg_node, *pg_node));
        } else {
            rep->children.push_back(std::move(hc[cond_idx]));
        }
        // iter
        if (iter_idx == SIZE_MAX) {
            rep->children.push_back(
                fresh(NodeKind::EmptyStmt, *pg_node, *pg_node));
        } else {
            rep->children.push_back(std::move(hc[iter_idx]));
        }
        rep->children.push_back(take_substatement(std::move(p.children[body_idx])));
        return {consume, std::move(rep)};
    }
};

}  // namespace

RulePtr make_for_stmt_rule() { return std::make_unique<ForStmtRule>(); }
