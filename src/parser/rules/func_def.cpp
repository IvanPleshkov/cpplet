#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// ============================================================================
// Reusable detection logic
// ============================================================================
//
// PILOT: extracting the func-def shape-recognition + builder into a pure
// callable, so a future hand-written recursive-descent parser can share
// the body without duplicating the trailing-context machinery (cv/ref-
// qualifiers, noexcept, override/final, trailing return type, requires
// clause, function-try-block body).
//
// Contract:
// - `parent` must contain the candidate slots at indices [start..start+11]
//   roughly. Children may be tombstoned in between (the function walks
//   alive-offset, same as the dispatcher firing path); the function
//   never touches children OUTSIDE the matched range.
// - On a successful match, the children in the matched range are
//   moved INTO the returned node. Caller must treat them as consumed.
// - On a non-match, `parent.children[...]` is untouched.
//
// This mirrors how the dispatcher calls `apply()`: parent is mutated
// in place, consumed children are moved out, dispatcher tombstones them
// at indices [start+1, start+consumed) afterwards.
namespace func_def_logic {

struct Match {
    NodePtr node;
    std::size_t consumed;
};

std::optional<Match> try_match(Node& p, std::size_t i) {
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
    // Ref-qualifier `&` or `&&` between the cv-qualifier and the
    // exception-spec ([dcl.fct]/1). Recorded on the FuncDef's
    // `punct_id` (Amp = lvalue-ref-qualified, LogicalAnd = rvalue-
    // ref-qualified, Invalid = unqualified) so value-category-aware
    // overload resolution can dispatch the 4-way `optional` /
    // `expected` monadic-op overload set (`foo() & / const& / && /
    // const&&`). CB-162 (was CB-108: the qualifier used to be
    // discarded, collapsing the four overloads into duplicate pairs).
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
    // C2 / P2900 — scan past `pre(...)` / `post(...)` / `post(r: ...)`
    // contract specifiers (non-mutating). Actual extraction happens
    // below, only once we know the FuncDef shape is going to commit.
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
    std::size_t req_kw_idx = SIZE_MAX;
    std::size_t req_last_idx = SIZE_MAX;
    if (is_kw(p.children[after_pg].get(), KeywordId::Requires)) {
        // #569 — the clause may be an unfolded `expr ((&&||) expr)*`
        // chain (binary-op's brace-init defer keeps a concept-id
        // followed by the function body unreduced); scan the whole
        // chain instead of demanding one pre-folded expression.
        const std::size_t last = scan_requires_clause(p, after_pg);
        if (last == static_cast<std::size_t>(-1)) return std::nullopt;
        req_kw_idx = after_pg;
        req_last_idx = last;
        after_pg = index_alive_offset(p, last, 1);
        if (after_pg == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    const Node* b = p.children[after_pg].get();
    if (!b || (b->kind != NodeKind::Block
                && b->kind != NodeKind::TryStmt)) return std::nullopt;

    auto rep = fresh(NodeKind::FuncDef, *t, *b);
    if (is_const) rep->keyword_id = KeywordId::Const;
    rep->is_volatile_method = is_volatile;
    rep->punct_id = ref_qualifier;
    rep->is_noexcept = spec_noexcept;
    rep->is_final = fn_is_final;
    rep->is_override = fn_is_override;
    if (trailing_ret_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[trailing_ret_idx]));
    } else {
        rep->children.push_back(std::move(p.children[i]));
    }
    rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
    rep->children.push_back(take_param_list_from(*p.children[index_alive_offset(p, i, 2)]));
    rep->children.push_back(std::move(p.children[after_pg]));
    if (exception_condition) rep->children.push_back(std::move(exception_condition));
    if (req_kw_idx != SIZE_MAX) {
        rep->children.push_back(
            take_requires_clause(p, req_kw_idx, req_last_idx));
    }
    // C2 / P2900 — now that we're committing, extract the contract
    // clauses (mutates `p`) and append them so the FuncDef child
    // layout stays predictable: type, name, params, body,
    // [requires], ContractClause*.
    std::vector<NodePtr> contract_clauses;
    take_contract_clauses(p, contract_begin, contract_end,
                          &contract_clauses);
    for (auto& cl : contract_clauses) {
        rep->children.push_back(std::move(cl));
    }
    return Match{std::move(rep), after_pg + 1 - i};
}

}  // namespace func_def_logic

// ============================================================================
// Rule-engine wrapper — thin adapter over the reusable logic.
// ============================================================================
namespace {

class FuncDefRule : public Rule {
public:
    std::string_view name() const override { return "func-def"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef || k == NodeKind::QualifiedName || k == NodeKind::OperatorName || k == NodeKind::TemplateId; }
    bool accepts_third_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr;
    }
    std::size_t lookforward() const override { return 12; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = func_def_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_func_def_rule() { return std::make_unique<FuncDefRule>(); }
