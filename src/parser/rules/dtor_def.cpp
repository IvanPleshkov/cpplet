#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[~, NameRef, ParenGroup, Block]` inside ClassBody → DtorDef.
class DtorDefRule : public Rule {
public:
    std::string_view name() const override { return "dtor-def"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Tilde; }
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!at_member_decl_start(p, i)) return {};
        const Node* tilde = peek(p, i);
        const Node* n = peek(p, i, 1);
        const Node* pg = peek(p, i, 2);
        if (!is_punct(tilde, PunctuatorId::Tilde)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};
        // Optional `noexcept` / `throw(...)` exception spec between
        // `)` and the body.
        std::size_t body_idx = index_alive_offset(p, i, 3);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        bool spec_noexcept = false;
        NodePtr exception_condition;
        body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept,
                                         &exception_condition);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        // `~B() override` / `~B() final` — a destructor overriding a
        // virtual base destructor may carry a virt-specifier-seq. Left
        // unabsorbed the whole member stays unfolded and the derived
        // destructor silently never runs (#684).
        bool dtor_is_final = false, dtor_is_override = false;
        body_idx = absorb_virt_specifiers(p, body_idx, &dtor_is_final, &dtor_is_override);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        // A prospective destructor's trailing requires-clause
        // ([class.dtor]/4, [dcl.decl.general]/1): `~P() requires C<T> {}`.
        // The rule used to stop at the keyword, so the destructor stayed
        // raw tokens and was silently dropped (#2910). Same scan / take
        // pair as func-def; the clause is attached last.
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_last_idx = SIZE_MAX;
        if (is_kw(p.children[body_idx].get(), KeywordId::Requires)) {
            const std::size_t last = scan_requires_clause(p, body_idx);
            if (last == static_cast<std::size_t>(-1)) return {};
            req_kw_idx = body_idx;
            req_last_idx = last;
            body_idx = index_alive_offset(p, last, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return {};
        }
        const Node* b = p.children[body_idx].get();
        // Function-try-block on a destructor.
        if (!b || (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt)) return {};

        auto rep = fresh(NodeKind::DtorDef, *tilde, *b);
        rep->is_noexcept = spec_noexcept;
        rep->is_final = dtor_is_final;
        rep->is_override = dtor_is_override;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(std::move(p.children[body_idx]));
        // After the body: consumers read the body at children[1].
        if (exception_condition) rep->children.push_back(std::move(exception_condition));
        if (req_kw_idx != SIZE_MAX) {
            rep->children.push_back(
                take_requires_clause(p, req_kw_idx, req_last_idx));
        }
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_dtor_def_rule() { return std::make_unique<DtorDefRule>(); }
