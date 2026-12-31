#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[~, NameRef, ParenGroup, ;]` inside ClassBody → DtorDecl. The
// destructor's name is the bare NameRef following `~`; semantics
// validates that it matches the enclosing class. The parens must be
// empty (no params for a destructor); we accept the func-param shape
// to keep the family uniform but real C++ requires `()`.
class DtorDeclRule : public Rule {
public:
    std::string_view name() const override { return "dtor-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Tilde; }
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!at_member_decl_start(p, i) || tilde_is_complement(p, i)) return {};
        const Node* tilde = peek(p, i);
        const Node* n = peek(p, i, 1);
        const Node* pg = peek(p, i, 2);
        if (!is_punct(tilde, PunctuatorId::Tilde)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};

        // Optional `= default` / `= delete` for defaulted / deleted
        // destructors (C++11+), `= 0` for a pure virtual one.
        std::size_t after_pg = index_alive_offset(p, i, 3);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        // Optional `noexcept` / `throw(...)` exception spec.
        bool spec_noexcept = false;
        NodePtr exception_condition;
        after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept,
                                         &exception_condition);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        // `~B() override;` / `~B() final = default;` — the virt-specifier
        // -seq sits between the exception-spec and the `= default` /
        // `;` terminator (#684).
        bool dtor_is_final = false, dtor_is_override = false;
        after_pg = absorb_virt_specifiers(p, after_pg, &dtor_is_final, &dtor_is_override);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        // A prospective destructor's trailing requires-clause before
        // `= default` / `= delete` / `;` ([class.dtor]/4):
        // `~optional() requires C<T> = default;` (#2910, dtor-def's twin).
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_last_idx = SIZE_MAX;
        if (is_kw(p.children[after_pg].get(), KeywordId::Requires)) {
            const std::size_t last = scan_requires_clause(p, after_pg);
            if (last == static_cast<std::size_t>(-1)) return {};
            req_kw_idx = after_pg;
            req_last_idx = last;
            after_pg = index_alive_offset(p, last, 1);
            if (after_pg == static_cast<std::size_t>(-1)) return {};
        }
        bool is_deleted = false;
        bool is_defaulted = false;
        bool is_pure_virtual = false;
        std::string_view deleted_reason;
        if (is_punct(p.children[after_pg].get(), PunctuatorId::Assign)) {
            const Node* rhs = peek(p, after_pg, 1);
            if (rhs && rhs->kind == NodeKind::IntegerLit && rhs->int_value == 0) {   // `virtual ~B() = 0;`
                is_pure_virtual = true;
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
            } else if (is_kw(rhs, KeywordId::Default)
                || is_kw(rhs, KeywordId::Delete)) {
                if (rhs->keyword_id == KeywordId::Default) is_defaulted = true;
                if (rhs->keyword_id == KeywordId::Delete) is_deleted = true;
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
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
                            return {};
                        }
                    }
                }
            }
        }
        const Node* term = p.children[after_pg].get();
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::DtorDecl, *tilde, *term);
        rep->is_noexcept = spec_noexcept;
        rep->is_final = dtor_is_final;
        rep->is_override = dtor_is_override;
        rep->is_defaulted = is_defaulted;
        rep->is_pure_virtual = is_pure_virtual;
        rep->is_deleted = is_deleted;
        rep->deleted_reason = deleted_reason;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        if (exception_condition) rep->children.push_back(std::move(exception_condition));
        if (req_kw_idx != SIZE_MAX) {
            rep->children.push_back(
                take_requires_clause(p, req_kw_idx, req_last_idx));
        }
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_dtor_decl_rule() { return std::make_unique<DtorDeclRule>(); }
