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
    std::size_t lookforward() const override { return 5; }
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
        body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        const Node* b = p.children[body_idx].get();
        // Function-try-block on a destructor.
        if (!b || (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt)) return {};

        auto rep = fresh(NodeKind::DtorDef, *tilde, *b);
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_dtor_def_rule() { return std::make_unique<DtorDefRule>(); }
