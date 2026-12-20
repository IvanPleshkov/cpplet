#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[NameRef, ParenGroup, ;]` inside ClassBody → CtorDecl.
namespace ctor_decl_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    if (!at_member_decl_start(p, i)) return std::nullopt;
    // #974 — `void set(int), reset();`: a later declarator, not a
    // constructor.
    if (is_punct(peek(p, i, -1), PunctuatorId::Comma)) return std::nullopt;
    // `struct N { … } (n);` — a member of the class defined right before.
    if (p.kind == NodeKind::ClassBody && only_a_declaration_fits(p, i)) {
        return std::nullopt;
    }
    const Node* n = peek(p, i);
    const Node* pg = peek(p, i, 1);
    if (!n || n->kind != NodeKind::NameRef) return std::nullopt;
    // Most-vexing-parse rescue for `ClassName(Type);` — paren-expr
    // has lifted the single Type-or-NameRef operand into a
    // ParenExpr. Inside a ctor head that's unambiguously a single
    // unnamed param.
    bool from_paren_expr = false;
    if (pg && pg->kind == NodeKind::ParenExpr
        && pg->children.size() == 1
        && is_type_kind(pg->children[0]->kind)) {
        from_paren_expr = true;
    } else if (!is_func_param_paren(pg)) {
        return std::nullopt;
    }

    std::size_t after_pg = index_alive_offset(p, i, 2);
    if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    bool spec_noexcept = false;
    NodePtr exception_condition;
    after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept, &exception_condition);
    if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    // Keep a trailing clause on the declaration. `template-decl`
    // hoists it for constructor templates; class-template members
    // retain it here, as in ctor-def (#2010, #2270).
    std::size_t req_kw_idx = static_cast<std::size_t>(-1);
    std::size_t req_last_idx = static_cast<std::size_t>(-1);
    if (is_kw(p.children[after_pg].get(), KeywordId::Requires)) {
        const std::size_t last = scan_requires_clause(p, after_pg);
        if (last == static_cast<std::size_t>(-1)) return std::nullopt;
        req_kw_idx = after_pg;
        req_last_idx = last;
        after_pg = index_alive_offset(p, last, 1);
        if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    bool is_deleted = false;
    bool is_defaulted = false;
    std::string_view deleted_reason;
    if (is_punct(p.children[after_pg].get(), PunctuatorId::Assign)) {
        const Node* rhs = peek(p, after_pg, 1);
        if (is_kw(rhs, KeywordId::Default)
            || is_kw(rhs, KeywordId::Delete)) {
            if (rhs->keyword_id == KeywordId::Default) is_defaulted = true;
            if (rhs->keyword_id == KeywordId::Delete) is_deleted = true;
            after_pg = index_alive_offset(p, after_pg, 2);
            if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
            // P2573 — optional `("reason")` after `delete`.
            if (is_deleted) {
                const Node* maybe_parens = p.children[after_pg].get();
                if (maybe_parens
                    && (maybe_parens->kind == NodeKind::ParenGroup
                        || maybe_parens->kind == NodeKind::ParenExpr)
                    && maybe_parens->children.size() == 1
                    && maybe_parens->children[0]
                    && maybe_parens->children[0]->kind
                            == NodeKind::StringLit) {
                    deleted_reason = maybe_parens->children[0]->text;
                    after_pg = index_alive_offset(p, after_pg, 1);
                    if (after_pg == static_cast<std::size_t>(-1)) {
                        return std::nullopt;
                    }
                }
            }
        }
    }
    const Node* term = p.children[after_pg].get();
    if (!is_punct(term, PunctuatorId::Semicolon)) return std::nullopt;

    auto rep = fresh(NodeKind::CtorDecl, *n, *term);
    rep->is_noexcept = spec_noexcept;
    rep->is_defaulted = is_defaulted;
    rep->is_deleted = is_deleted;
    rep->deleted_reason = deleted_reason;
    rep->children.push_back(std::move(p.children[i]));
    if (from_paren_expr) {
        auto& pe = *p.children[index_alive_offset(p, i, 1)];
        auto pl = fresh(NodeKind::ParamList, pe, pe);
        auto pd = fresh(NodeKind::ParamDecl,
                          *pe.children[0], *pe.children[0]);
        pd->children.push_back(std::move(pe.children[0]));
        pl->children.push_back(std::move(pd));
        rep->children.push_back(std::move(pl));
    } else {
        rep->children.push_back(
            take_param_list_from(*p.children[index_alive_offset(p, i, 1)]));
    }
    if (exception_condition) rep->children.push_back(std::move(exception_condition));
    if (req_kw_idx != static_cast<std::size_t>(-1)) {
        rep->children.push_back(
            take_requires_clause(p, req_kw_idx, req_last_idx));
    }
    return Match{std::move(rep), after_pg + 1 - i};
}

}  // namespace ctor_decl_logic

namespace {

class CtorDeclRule : public Rule {
public:
    std::string_view name() const override { return "ctor-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = ctor_decl_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_ctor_decl_rule() { return std::make_unique<CtorDeclRule>(); }
