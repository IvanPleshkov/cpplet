#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

bool is_decl_modifier_kw(KeywordId k) {
    switch (k) {
        case KeywordId::Static:
        case KeywordId::Virtual:
        case KeywordId::Inline:
        case KeywordId::Extern:
        case KeywordId::Explicit:
        case KeywordId::Friend:
        case KeywordId::Constexpr:
        case KeywordId::Consteval:
        case KeywordId::Constinit:
        case KeywordId::Mutable:
            return true;
        default:
            return false;
    }
}

bool is_decl_kind(NodeKind k) {
    switch (k) {
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
        case NodeKind::VarDecl:
        case NodeKind::FieldDecl:
        case NodeKind::ClassDecl:
        case NodeKind::CtorDecl:
        case NodeKind::CtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::DeclModifierList:
            return true;
        default:
            return false;
    }
}

// `[Modifier-kw, Decl]` at file/namespace/class scope → DeclModifierList
// wrapping the decl with the modifier. Re-applies on the resulting node
// so chained modifiers (`static inline …`) stack inside one list.
class DeclModifierRule : public Rule {
public:
    std::string_view name() const override { return "decl-modifier"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return {};
        const Node* m = peek(p, i);
        const Node* d = peek(p, i + 1);
        if (!m || m->kind != NodeKind::TokenKw) return {};
        if (!is_decl_modifier_kw(m->keyword_id)) return {};
        if (!d || !is_decl_kind(d->kind)) return {};

        // If the existing decl is already a modifier list, prepend onto
        // its children rather than nesting.
        if (d->kind == NodeKind::DeclModifierList) {
            auto rep = fresh(NodeKind::DeclModifierList, *m, *d);
            rep->children.push_back(std::move(p.children[i]));
            for (auto& c : p.children[i + 1]->children) {
                rep->children.push_back(std::move(c));
            }
            return {2, std::move(rep)};
        }

        auto rep = fresh(NodeKind::DeclModifierList, *m, *d);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[i + 1]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_decl_modifier_rule() { return std::make_unique<DeclModifierRule>(); }
