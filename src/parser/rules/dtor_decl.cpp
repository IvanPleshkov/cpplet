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
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!at_member_decl_start(p, i)) return {};
        const Node* tilde = peek(p, i);
        const Node* n = peek(p, i, 1);
        const Node* pg = peek(p, i, 2);
        if (!is_punct(tilde, PunctuatorId::Tilde)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};

        // Optional `= default` / `= delete` for defaulted / deleted
        // destructors (C++11+).
        std::size_t after_pg = index_alive_offset(p, i, 3);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        // Optional `noexcept` / `throw(...)` exception spec.
        bool spec_noexcept = false;
        after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        if (is_punct(p.children[after_pg].get(), PunctuatorId::Assign)) {
            const Node* rhs = peek(p, after_pg, 1);
            if (is_kw(rhs, KeywordId::Default)
                || is_kw(rhs, KeywordId::Delete)) {
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
            }
        }
        const Node* term = p.children[after_pg].get();
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::DtorDecl, *tilde, *term);
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_dtor_decl_rule() { return std::make_unique<DtorDeclRule>(); }
