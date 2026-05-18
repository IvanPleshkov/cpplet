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
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Using; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            // In-function `using A = T;` — without this the
            // `using` / `=` / type sit as raw tokens inside the
            // function Block, and alias peeling fails for traits
            // that consult the in-body alias.
            || k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* n = peek(p, i, 1);
        const Node* eq = peek(p, i, 2);
        const Node* t = peek(p, i, 3);
        const Node* s = peek(p, i, 4);
        if (!is_kw(k, KeywordId::Using)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        // Dependent-name `typename` keyword: in `using Foo = typename
        // Cls<T>::type;`, the keyword is a parse-time hint to treat
        // the QualifiedName as a type. The using-alias rule swallows
        // it so the target slot still ends up holding the type node.
        std::size_t target_off = 3;
        if (is_kw(t, KeywordId::Typename)) {
            target_off = 4;
            t = peek(p, i, target_off);
            s = peek(p, i, target_off + 1);
        }
        if (!t) return {};

        // Post-`expr-stmt` shape — `[using, NameRef, =, ExprStmt(T)]`
        // with the `;` already absorbed into the ExprStmt. Fires
        // when the RHS is an Expr-kind type (TemplateId,
        // DecltypeExpr, etc.) and expr-stmt got to it first. Treat
        // the wrapped child as the target type when it's a
        // type-shaped node.
        if (t->kind == NodeKind::ExprStmt
            && t->children.size() == 1
            && t->children[0]
            && is_type_kind(t->children[0]->kind)) {
            Node& es =
                *p.children[index_alive_offset(p, i, target_off)];
            auto rep = fresh(NodeKind::UsingAliasDecl, *k, es);
            rep->children.push_back(
                std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(es.children[0]));
            return {index_alive_offset(p, i, target_off) + 1 - i, std::move(rep)};
        }

        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        NodePtr type_owned;
        if (is_type_kind(t->kind)) {
            type_owned = std::move(p.children[index_alive_offset(p, i, target_off)]);
        } else if (t->kind == NodeKind::SubscriptExpr
                    && t->children.size() == 2
                    && is_type_kind(t->children[0]->kind)
                    && is_expr_kind(t->children[1]->kind)) {
            // `using Arr = T[N];` — subscript-expr greedily folded
            // `T[N]` into a SubscriptExpr because subscript-expr
            // sees a NameRef left-of-brackets and we can't blanket-
            // defer (NameRef can be either). Rebuild as ArrayType
            // when we're sure we're in a type-alias slot.
            auto arr = fresh(NodeKind::ArrayType, *t, *t);
            arr->children.push_back(std::move(p.children[index_alive_offset(p, i, target_off)]->children[0]));
            arr->children.push_back(std::move(p.children[index_alive_offset(p, i, target_off)]->children[1]));
            type_owned = std::move(arr);
        } else {
            return {};
        }

        auto rep = fresh(NodeKind::UsingAliasDecl, *k, *s);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(std::move(type_owned));
        return {index_alive_offset(p, i, target_off + 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_using_alias_rule() { return std::make_unique<UsingAliasRule>(); }
