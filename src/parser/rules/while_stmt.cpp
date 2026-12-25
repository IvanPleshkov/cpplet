#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/rules/cond_decl.h"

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
        const Node* k = peek(p, i);
        const Node* cond = peek(p, i, 1);
        if (!is_kw(k, KeywordId::While)) return {};
        if (!cond) return {};
        // Condition-with-declaration: `while (T name = expr) body`
        // ([stmt.while]/2). No `;` inside the parens, so param-list
        // claims the declaration as a single-param ParamList — the
        // same shape if-stmt folds. Without this branch the statement
        // never folded at all: `while`, the ParenGroup and the body
        // stayed raw siblings and `name` reached no scope (#820).
        // `while` has no C++17 init-statement form, so this is the
        // only extra header shape.
        const bool decl_form = (cond->kind == NodeKind::ParenGroup
            && cond->children.size() == 1
            && cond->children[0]
            && cond->children[0]->kind == NodeKind::ParamList
            && cond->children[0]->children.size() == 1
            && cond->children[0]->children[0]
            && cond->children[0]->children[0]->kind == NodeKind::ParamDecl);
        // `while (constexpr T name = expr)` (#1801, cond_decl.h): the
        // keyword keeps param-list off the declaration. The braced
        // `while (T name{expr})` (#2686) is never param-list's either.
        // `while` takes no init-statement, so a match that has one is
        // refused.
        InitThenCondDecl cx_decl;
        const bool cx_decl_form = !decl_form
            && match_init_then_cond_decl(*cond, cx_decl)
            && cx_decl.init.empty();
        if (!decl_form && !cx_decl_form) {
            if (cond->kind != NodeKind::ParenExpr) return {};
            if (cond->children.size() != 1) return {};
        }

        // Optional `[[likely]]` / `[[unlikely]]` attribute between the
        // condition and the body (C++20 attributed-statement). Absorbed
        // silently — we don't model branch-prediction hints.
        std::size_t body_idx = i + 2;
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            ++body_idx;
        }
        const std::size_t body_end = substatement_end(p, body_idx);
        if (body_end == static_cast<std::size_t>(-1)) return {};

        auto rep = fresh(NodeKind::WhileStmt, *k, *peek(p, body_end));
        if (decl_form) {
            // Rebuild VarDecl(Type, Name, [Init]) from the ParamDecl,
            // the same synthetic node if-stmt/switch-stmt build, so
            // the condition slot has one shape for both header forms.
            auto& pd = *cond->children[0]->children[0];
            auto vd = fresh(NodeKind::VarDecl, pd, pd);
            for (auto& c : pd.children) {
                vd->children.push_back(std::move(c));
            }
            rep->children.push_back(std::move(vd));
        } else if (cx_decl_form) {
            rep->children.push_back(take_init_then_cond_decl(
                *p.children[index_alive_offset(p, i, 1)], cx_decl));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        }
        rep->children.push_back(take_substatement(p, body_idx, body_end));
        return {body_end + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_while_stmt_rule() { return std::make_unique<WhileStmtRule>(); }
