#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef|QualifiedName, ::, NameRef]` → `QualifiedName`. Builds
// left-to-right: `a::b::c` reduces in two passes, first folding `a::b`
// into a QualifiedName, then appending `c`. The output is syntactic
// only — whether the parts name namespaces, types, values, or members
// is decided by lookup later.
class QualifiedNameRule : public Rule {
public:
    std::string_view name() const override { return "qualified-name"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef
            || k == NodeKind::QualifiedName
            // `Tmpl<args>::member` — a template-id appearing as the
            // nested-name-specifier's left side. Common in variable-
            // template initializers (`is_class<T>::value`) and
            // dependent member access (`Container<U>::iterator`).
            || k == NodeKind::TemplateId
            // C++26 reflection: `[: r :]::member` — splicer at the
            // head of a nested-name-specifier. `fold_splicer`
            // rewrites the inner SpliceExpr to a NameRef-of-entity
            // later, leaving the QualifiedName shape intact.
            || k == NodeKind::SpliceExpr;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::ScopeResolution; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* sep = peek(p, i, 1);
        const Node* rhs = peek(p, i, 2);
        if (!lhs) return {};
        if (lhs->kind != NodeKind::NameRef
            && lhs->kind != NodeKind::QualifiedName
            && lhs->kind != NodeKind::TemplateId
            && lhs->kind != NodeKind::SpliceExpr) return {};
        if (!is_punct(sep, PunctuatorId::ScopeResolution)) return {};
        if (!rhs || rhs->kind != NodeKind::NameRef) return {};

        auto rep = fresh(NodeKind::QualifiedName, *lhs, *rhs);
        if (lhs->kind == NodeKind::QualifiedName) {
            for (auto& part : p.children[i]->children) {
                rep->children.push_back(std::move(part));
            }
        } else {
            rep->children.push_back(std::move(p.children[i]));
        }
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_qualified_name_rule() { return std::make_unique<QualifiedNameRule>(); }
