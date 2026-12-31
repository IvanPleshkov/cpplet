#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>
#include <vector>

using namespace rules;

// ============================================================================
// Reusable detection logic
// ============================================================================
//
// PILOT (2/?): same extraction pattern as func_def_logic. Note the
// significant overlap with func-def — the entire trailing-context
// chain (cv-qualifier, noexcept, override/final, trailing return,
// requires clause) is identical. A follow-up refactor could share
// a `trailing_func_qualifiers` helper between both `_logic`
// namespaces; for the pilot we keep the bodies parallel to verify
// extraction isn't blocked by symmetry pressure.
//
// func-decl differs from func-def only in the terminator:
//   - func-decl: optional `= 0`/`= default`/`= delete`, then `;`
//   - func-def : Block (or TryStmt for function-try-block)
namespace func_decl_logic {

struct Match {
    NodePtr node;
    std::size_t consumed;
};

// `list` admits a `,` after the declarator — `void set(int), reset();`
// ([dcl.decl.general]/1); the caller splits the list there.
std::optional<Match> try_match(Node& p, std::size_t i, bool list) {
    const Node* t = peek(p, i);
    const Node* n = peek(p, i, 1);
    const Node* pg = peek(p, i, 2);
    if (!t || !is_type_kind(t->kind)) return std::nullopt;
    if (!n || (n->kind != NodeKind::NameRef
               && n->kind != NodeKind::QualifiedName
               && n->kind != NodeKind::OperatorName
               && n->kind != NodeKind::TemplateId)) return std::nullopt;
    if (!is_func_param_paren(pg)) return std::nullopt;
    // #2010 — the "return type" is the last term of a template head's
    // requires-clause (`template<class U> requires C<U> S(U u);`): what
    // follows is a CONSTRUCTOR, which ctor-decl / ctor-def claim.
    if (i > 0 && ends_requires_clause(p, i)) return std::nullopt;

    auto advance = [&](std::size_t cur) -> std::size_t {
        return index_alive_offset(p, cur, 1);
    };
    std::size_t after_pg = index_alive_offset(p, i, 3);
    if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    // cv-qualifier-seq (`const` / `volatile`, either order) — #852.
    bool is_const = false;
    bool is_volatile = false;
    after_pg = absorb_cv_qualifier_seq(p, after_pg, &is_const, &is_volatile);
    if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    // Ref-qualifier `&` / `&&` between cv-qualifier and exception-
    // spec; same shape as func_def. CB-108.
    //
    // #944 — it used to be SKIPPED rather than recorded, so a body-less
    // declaration (`S& pick() &;`) came out indistinguishable from an
    // unqualified one, while `func_def` stamped it on `punct_id`. Every
    // consumer that compares a declaration against its out-of-line
    // definition — `collect_one_function`'s overload disambiguation
    // above all — then saw a mismatch it could not explain, and the
    // pair silently bound to nothing.
    PunctuatorId ref_qualifier = PunctuatorId::Invalid;
    if (is_punct(p.children[after_pg].get(), PunctuatorId::Amp)) {
        ref_qualifier = PunctuatorId::Amp;
        after_pg = advance(after_pg);
        if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    } else if (is_punct(p.children[after_pg].get(),
                        PunctuatorId::LogicalAnd)) {
        ref_qualifier = PunctuatorId::LogicalAnd;
        after_pg = advance(after_pg);
        if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    bool spec_noexcept = false;
    NodePtr exception_condition;
    after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept, &exception_condition);
    if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    bool fn_is_final = false, fn_is_override = false;
    while (true) {
        const Node* t2 = p.children[after_pg].get();
        if (t2 && t2->kind == NodeKind::NameRef
            && (t2->text == "override" || t2->text == "final")) {
            (t2->text == "final" ? fn_is_final : fn_is_override) = true;
            after_pg = advance(after_pg);
            if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
            continue;
        }
        break;
    }
    // C2 / P2900 — scan past contract clauses (non-mutating). The
    // actual extraction happens at commit time below.
    const std::size_t contract_begin = after_pg;
    after_pg = scan_contract_clauses(p, after_pg);
    if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    const std::size_t contract_end = after_pg;
    std::size_t trailing_ret_idx = SIZE_MAX;
    if (is_punct(p.children[after_pg].get(), PunctuatorId::Arrow)) {
        const Node* trail = peek(p, after_pg, 1);
        if (trail && is_type_kind(trail->kind)) {
            trailing_ret_idx = index_alive_offset(p, after_pg, 1);
            after_pg = index_alive_offset(p, after_pg, 2);
            // `auto f() -> int override` ([dcl.decl.general]/5).
            after_pg = absorb_virt_specifiers(p, after_pg, &fn_is_final, &fn_is_override);
            if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
        }
    }
    // The trailing requires-clause is part of the declarator, so it
    // comes BEFORE the `= 0` / `= default` / `= delete` function-body
    // ([dcl.decl.general]/1, [dcl.fct.def.general]/1):
    // `S& operator=(const S&) requires (!C<T>) = delete;`. It used to be
    // scanned after it, so that standard spelling never folded and the
    // declaration was silently dropped.
    std::size_t req_kw_idx = SIZE_MAX;
    std::size_t req_last_idx = SIZE_MAX;
    if (is_kw(p.children[after_pg].get(), KeywordId::Requires)) {
        // #569 — scan the whole (possibly unfolded) `expr ((&&||)
        // expr)*` chain; see func_def.cpp's twin leg.
        const std::size_t last = scan_requires_clause(p, after_pg);
        if (last == static_cast<std::size_t>(-1)) return std::nullopt;
        req_kw_idx = after_pg;
        req_last_idx = last;
        after_pg = index_alive_offset(p, last, 1);
        if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    bool is_defaulted = false;
    bool is_pure_virtual = false;
    bool is_deleted = false;
    std::string_view deleted_reason;
    if (is_punct(p.children[after_pg].get(), PunctuatorId::Assign)) {
        const Node* rhs = peek(p, after_pg, 1);
        if (rhs && rhs->kind == NodeKind::IntegerLit && rhs->int_value == 0) {
            is_pure_virtual = true;
            after_pg = index_alive_offset(p, after_pg, 2);
            if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
        } else if (is_kw(rhs, KeywordId::Default)
                   || is_kw(rhs, KeywordId::Delete)) {
            if (rhs->keyword_id == KeywordId::Default) is_defaulted = true;
            if (rhs->keyword_id == KeywordId::Delete) is_deleted = true;
            after_pg = index_alive_offset(p, after_pg, 2);
            if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
            // C9 / P2573 — `= delete("reason")`: optional explanatory
            // string-literal in parens after `delete`. cpplet's
            // lexer wraps `("…")` as a ParenGroup containing a
            // single StringLit child; absorb it into
            // `deleted_reason` and step past the slot.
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
                    after_pg = advance(after_pg);
                    if (after_pg == static_cast<std::size_t>(-1)) {
                        return std::nullopt;
                    }
                }
            }
        }
    }
    const Node* term = p.children[after_pg].get();
    const bool continues = list && trailing_ret_idx == SIZE_MAX
                           && is_punct(term, PunctuatorId::Comma);
    if (!continues && !is_punct(term, PunctuatorId::Semicolon)) {
        return std::nullopt;
    }

    auto rep = fresh(NodeKind::FuncDecl, *t, *term);
    rep->declaration_continues = continues;
    if (is_const) rep->keyword_id = KeywordId::Const;
    rep->is_volatile_method = is_volatile;
    rep->punct_id = ref_qualifier;
    if (is_defaulted) rep->is_defaulted = true;
    rep->is_noexcept = spec_noexcept;
    rep->is_final = fn_is_final;
    rep->is_override = fn_is_override;
    rep->is_pure_virtual = is_pure_virtual;
    rep->is_deleted = is_deleted;
    rep->deleted_reason = deleted_reason;
    if (trailing_ret_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[trailing_ret_idx]));
    } else {
        rep->children.push_back(std::move(p.children[i]));
    }
    rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
    rep->children.push_back(take_param_list_from(*p.children[index_alive_offset(p, i, 2)]));
    if (exception_condition) rep->children.push_back(std::move(exception_condition));
    if (req_kw_idx != SIZE_MAX) {
        rep->children.push_back(
            take_requires_clause(p, req_kw_idx, req_last_idx));
    }
    // C2 / P2900 — extract the clauses now that we're committing.
    std::vector<NodePtr> contract_clauses;
    take_contract_clauses(p, contract_begin, contract_end,
                          &contract_clauses);
    for (auto& cl : contract_clauses) {
        rep->children.push_back(std::move(cl));
    }
    return Match{std::move(rep), after_pg + 1 - i};
}

std::optional<Match> try_match(Node& p, std::size_t i) {
    return try_match(p, i, false);
}

}  // namespace func_decl_logic

// ============================================================================
// Rule-engine wrapper
// ============================================================================
namespace {

class FuncDeclRule : public Rule {
public:
    std::string_view name() const override { return "func-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef || k == NodeKind::QualifiedName || k == NodeKind::OperatorName || k == NodeKind::TemplateId; }
    bool accepts_third_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr;
    }
    std::size_t lookforward() const override { return 12; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind == NodeKind::Block) {
            // A block also permits direct initialization. Only claim a
            // declaration-shaped parameter group here, not `(value)`.
            const Node* pg = peek(p, i, 2);
            if (!pg || pg->kind != NodeKind::ParenGroup) return {};
            if (!pg->children.empty()
                && (pg->children.size() != 1 || !pg->children[0]
                    || (pg->children[0]->kind != NodeKind::ParamList
                        && !can_compose_late_type(p, pg->children[0].get())))) return {};
        }
        // A later declarator of the list gets the declaration's base type
        // and specifiers back in front of it, as `multi-decl` does.
        auto m = func_decl_logic::try_match(p, i, type_starts_statement(p, i));
        if (!m) return {};
        RuleResult r;
        r.consumed = m->consumed;
        r.replacement = std::move(m->node);
        if (r.replacement->declaration_continues) {
            emit_multi_decl_tail(
                r, p, i, i + r.consumed - 1,
                clone_leading_decl_modifiers(p, i),
                deep_copy(*peel_declarator_layers(
                    r.replacement->children[0].get())));
        }
        return r;
    }
};

}  // namespace

RulePtr make_func_decl_rule() { return std::make_unique<FuncDeclRule>(); }
