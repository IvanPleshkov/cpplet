#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[using, NameRef, =, Type, ;]` → UsingAliasDecl(NameRef, Type).
// Only handles type-aliases at this slice. `using Namespace::Name;`
// (using-declaration) shares the keyword but a different shape and is
// deferred until it appears in real code.
class UsingAliasRule : public Rule {
public:
    std::string_view name() const override { return "using-alias"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return {};
        const Node* k = peek(p, i);
        const Node* n = peek(p, i + 1);
        const Node* eq = peek(p, i + 2);
        const Node* t = peek(p, i + 3);
        const Node* s = peek(p, i + 4);
        if (!is_kw(k, KeywordId::Using)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        if (!t || !is_type_kind(t->kind)) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::UsingAliasDecl, *k, *s);
        rep->children.push_back(std::move(p.children[i + 1]));
        rep->children.push_back(std::move(p.children[i + 3]));
        return {5, std::move(rep)};
    }
};

}  // namespace

RulePtr make_using_alias_rule() { return std::make_unique<UsingAliasRule>(); }
