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
        if (!is_decl_scope_kind(p.kind)) return {};
        const Node* q = peek(p, i);
        const Node* colon = peek_alive_offset(p, i, 1);
        const Node* tilde = peek_alive_offset(p, i, 2);
        const Node* n = peek_alive_offset(p, i, 3);
        const Node* pg = peek_alive_offset(p, i, 4);
        const Node* b = peek_alive_offset(p, i, 5);
        if (!q || (q->kind != NodeKind::NameRef
                   && q->kind != NodeKind::QualifiedName)) return {};
        if (!is_punct(colon, PunctuatorId::ScopeResolution)) return {};
        if (!is_punct(tilde, PunctuatorId::Tilde)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};
        if (!b || b->kind != NodeKind::Block) return {};

        auto rep = fresh(NodeKind::OutOfLineDtorDef, *q, *b);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 5)]));
        return {index_alive_offset(p, i, 5) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_out_of_line_dtor_rule() {
    return std::make_unique<OutOfLineDtorDefRule>();
}
