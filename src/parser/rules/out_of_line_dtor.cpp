#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef|QualifiedName, ::, ~, NameRef, ParenGroup, Block]` at decl
// scope → OutOfLineDtorDef. Children = (Qualifier, NameRef, Block).
//
// The `~` between the qualifier and the dtor name prevents the
// qualified-name rule from folding `Foo::~Foo` into a QualifiedName, and
// `func-def` won't match either because the head isn't a Type — it's a
// bare NameRef/QualifiedName followed by `::`, which is the
// out-of-line member shape.
class OutOfLineDtorDefRule : public Rule {
public:
    std::string_view name() const override { return "out-of-line-dtor-def"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* q = peek(p, i);
        const Node* colon = peek(p, i, 1);
        const Node* tilde = peek(p, i, 2);
        const Node* n = peek(p, i, 3);
        const Node* pg = peek(p, i, 4);
        if (!q || (q->kind != NodeKind::NameRef
                   && q->kind != NodeKind::QualifiedName)) return {};
        if (!is_punct(colon, PunctuatorId::ScopeResolution)) return {};
        if (!is_punct(tilde, PunctuatorId::Tilde)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};
        // Optional `noexcept` / `throw(...)` exception spec between
        // `)` and the body. Function-try-blocks are legal here too.
        std::size_t body_idx = index_alive_offset(p, i, 5);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        bool spec_noexcept = false;
        body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        const Node* b = p.children[body_idx].get();
        if (!b || (b->kind != NodeKind::Block
                    && b->kind != NodeKind::TryStmt)) return {};

        auto rep = fresh(NodeKind::OutOfLineDtorDef, *q, *b);
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_out_of_line_dtor_rule() {
    return std::make_unique<OutOfLineDtorDefRule>();
}
