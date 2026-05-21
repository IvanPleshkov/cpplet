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
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Namespace || kid == KeywordId::Inline;
    }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody; }
    std::size_t lookforward() const override { return 4; }
    // The fresh `NamespaceBody` we produce contains children that
    // were processed earlier under `parent_kind = Block`. Rules that
    // gate on `parent_kind = NamespaceBody` (template-decl, the
    // template-arg form of func-decl/var-decl when leading by
    // `template <…>`, …) never had a chance to fire there. Trigger
    // a recursive step on the new NamespaceDecl so its NamespaceBody
    // child gets its level-local fixpoint NOW (in the current pass)
    // instead of dragging the work into the next run() outer pass.
    bool produces_raw_container() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // Optional `inline` prefix → `inline namespace X { … }`. We
        // record the marker on the outermost NamespaceDecl via
        // `keyword_id = Inline`; semantics treats it as an open
        // export of its inner names into the surrounding scope.
        std::size_t cur = i;
        bool inlined = false;
        if (is_kw(peek(p, cur), KeywordId::Inline)) {
            inlined = true;
            ++cur;
        }
        const Node* k = peek(p, cur);
        const Node* nm = peek(p, cur + 1);
        const Node* b = peek(p, cur + 2);
        if (!is_kw(k, KeywordId::Namespace)) return {};
        if (!nm) return {};
        // Anonymous namespace `namespace { … }` — no name slot, nm is
        // already the Block body.
        if (nm->kind == NodeKind::Block) {
            auto inner_body = fresh(NodeKind::NamespaceBody, *nm, *nm);
            for (auto& c : p.children[cur + 1]->children) {
                inner_body->children.push_back(std::move(c));
            }
            auto rep = fresh(NodeKind::NamespaceDecl, *k, *nm);
            if (inlined) rep->keyword_id = KeywordId::Inline;
            rep->children.push_back(std::move(inner_body));
            return {cur + 2 - i, std::move(rep)};
        }
        // Namespace alias `namespace name = path ;`. Detected BEFORE
        // the strict NameRef/QualifiedName check on `nm` because
        // binary-op typically folds `name = path` into a
        // `BinaryOp(=)` before namespace-decl fires. Reuses
        // `UsingDirective` with `keyword_id = Namespace` and the
        // alias name carried on `text`.
        if (nm->kind == NodeKind::BinaryOp
            && nm->punct_id == PunctuatorId::Assign
            && nm->children.size() == 2
            && nm->children[0]->kind == NodeKind::NameRef
            && (nm->children[1]->kind == NodeKind::NameRef
                 || nm->children[1]->kind == NodeKind::QualifiedName)) {
            const Node* term = peek(p, cur + 2);
            if (!is_punct(term, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::UsingDirective, *k, *term);
            rep->keyword_id = KeywordId::Namespace;
            rep->text = nm->children[0]->text;
            rep->children.push_back(std::move(p.children[cur + 1]->children[1]));
            return {cur + 3 - i, std::move(rep)};
        }
        if (nm->kind != NodeKind::NameRef
            && nm->kind != NodeKind::QualifiedName) return {};
        // Raw `[NameRef, =, target, ;]` (when binary-op hasn't fired).
        if (b && is_punct(b, PunctuatorId::Assign)
            && nm->kind == NodeKind::NameRef) {
            const Node* target = peek(p, cur + 3);
            if (!target
                || (target->kind != NodeKind::NameRef
                     && target->kind != NodeKind::QualifiedName)) return {};
            const Node* term = peek(p, cur + 4);
            if (!is_punct(term, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::UsingDirective, *k, *term);
            rep->keyword_id = KeywordId::Namespace;
            rep->text = nm->text;
            rep->children.push_back(std::move(p.children[cur + 3]));
            return {cur + 5 - i, std::move(rep)};
        }
        if (!b || b->kind != NodeKind::Block) return {};

        // Move the Block's children into a fresh NamespaceBody — the
        // innermost namespace's body.
        auto inner_body = fresh(NodeKind::NamespaceBody, *b, *b);
        for (auto& c : p.children[cur + 2]->children) {
            inner_body->children.push_back(std::move(c));
        }

        if (nm->kind == NodeKind::NameRef) {
            auto rep = fresh(NodeKind::NamespaceDecl, *k, *b);
            if (inlined) rep->keyword_id = KeywordId::Inline;
            rep->children.push_back(std::move(p.children[cur + 1]));
            rep->children.push_back(std::move(inner_body));
            return {cur + 3 - i, std::move(rep)};
        }

        // QualifiedName: wrap from innermost out. parts[N-1] keeps the
        // real body; each outer part gets a NamespaceBody whose only
        // child is the next-inner NamespaceDecl.
        auto& parts = p.children[cur + 1]->children;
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
        // `inline` only applies to the outermost head of `inline a::b::c`.
        if (inlined && nest) nest->keyword_id = KeywordId::Inline;
        return {cur + 3 - i, std::move(nest)};
    }
};

}  // namespace

RulePtr make_namespace_decl_rule() { return std::make_unique<NamespaceDeclRule>(); }
