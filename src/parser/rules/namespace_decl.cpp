#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[namespace, NameRef-or-QualifiedName, Block]` → NamespaceDecl. When
// the name is a QualifiedName (C++17 `namespace a::b::c { … }`),
// this is the desugaring point: we synthesise the nested chain so the
// rest of the parser / lookup machinery only ever sees single-name
// namespaces. No terminating semicolon — `}` ends the declaration.
class NamespaceDeclRule : public Rule {
public:
    std::string_view name() const override { return "namespace-decl"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind)) return {};
        const Node* k = peek(p, i);
        const Node* nm = peek(p, i + 1);
        const Node* b = peek(p, i + 2);
        if (!is_kw(k, KeywordId::Namespace)) return {};
        if (!nm) return {};
        if (nm->kind != NodeKind::NameRef
            && nm->kind != NodeKind::QualifiedName) return {};
        if (!b || b->kind != NodeKind::Block) return {};

        // Move the Block's children into a fresh NamespaceBody — the
        // innermost namespace's body.
        auto inner_body = fresh(NodeKind::NamespaceBody, *b, *b);
        for (auto& c : p.children[i + 2]->children) {
            inner_body->children.push_back(std::move(c));
        }

        if (nm->kind == NodeKind::NameRef) {
            auto rep = fresh(NodeKind::NamespaceDecl, *k, *b);
            rep->children.push_back(std::move(p.children[i + 1]));
            rep->children.push_back(std::move(inner_body));
            return {3, std::move(rep)};
        }

        // QualifiedName: wrap from innermost out. parts[N-1] keeps the
        // real body; each outer part gets a NamespaceBody whose only
        // child is the next-inner NamespaceDecl.
        auto& parts = p.children[i + 1]->children;
        NodePtr nest;
        for (std::size_t idx = parts.size(); idx > 0; --idx) {
            auto& part = parts[idx - 1];
            auto body = (idx == parts.size())
                ? std::move(inner_body)
                : NodePtr{};
            if (!body) {
                body = fresh(NodeKind::NamespaceBody, *part, *part);
                body->children.push_back(std::move(nest));
            }
            auto decl = fresh(NodeKind::NamespaceDecl, *part, *b);
            decl->children.push_back(std::move(part));
            decl->children.push_back(std::move(body));
            nest = std::move(decl);
        }
        return {3, std::move(nest)};
    }
};

}  // namespace

RulePtr make_namespace_decl_rule() { return std::make_unique<NamespaceDeclRule>(); }
