#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/layout_attributes.h"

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
            || k == NodeKind::Block
            || k == NodeKind::ParenGroup;   // `if (using I = int; I(z) > 0)`
    }
    std::size_t lookforward() const override { return 8; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* n = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Using)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        // #3237 — `using Q [[maybe_unused]] = int;`: an alias-declaration
        // takes an attribute-specifier-seq between its identifier and the
        // `=` ([dcl.pre]/1). It appertains to the alias and is consumed
        // with the declaration; GNU's `aligned` hangs on the alias's name.
        // Adjacent specifiers merge into one first, a pair per firing, so
        // the peek window stays bounded however many there are (#3294).
        std::size_t eq_off = 2;
        if (const Node* attr = peek(p, i, 2);
            attr && attr->kind == NodeKind::AttributeList) {
            const Node* more = peek(p, i, 3);
            if (more && more->kind == NodeKind::AttributeList) {
                auto merged = fresh(NodeKind::AttributeList, *attr, *more);
                for (std::size_t off = 2; off < 4; ++off) {
                    for (auto& a : p.children[index_alive_offset(p, i, off)]
                                       ->children) {
                        if (a) merged->children.push_back(std::move(a));
                    }
                }
                RuleResult r;
                r.consumed = index_alive_offset(p, i, 3) + 1 - i;
                r.trailing = std::move(p.children[index_alive_offset(p, i, 1)]);
                r.trailing_extra.push_back(std::move(merged));
                r.replacement = std::move(p.children[i]);
                return r;
            }
            eq_off = 3;
        }
        const Node* eq = peek(p, i, eq_off);
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        // Dependent-name `typename` keyword: in `using Foo = typename
        // Cls<T>::type;`, the keyword is a parse-time hint to treat
        // the QualifiedName as a type. The using-alias rule swallows
        // it so the target slot still ends up holding the type node.
        std::size_t target_off = eq_off + 1;
        const Node* t = peek(p, i, target_off);
        if (is_kw(t, KeywordId::Typename)) {
            ++target_off;
            t = peek(p, i, target_off);
        }
        const Node* s = peek(p, i, target_off + 1);
        if (!t) return {};
        // `using T = int __attribute__((aligned(16)));`: of the alias, as one before the `=`.
        if (s && s->kind == NodeKind::AttributeList && is_type_kind(t->kind)
            && is_punct(peek(p, i, target_off + 2), PunctuatorId::Semicolon)) {
            LayoutAttributes attributes;
            read_layout_attributes(*s, attributes);
            const std::size_t name_at = index_alive_offset(p, i, 1), type_at = index_alive_offset(p, i, target_off),
                              semicolon_at = index_alive_offset(p, i, target_off + 2);
            if (eq_off == 3) read_layout_attributes(*peek(p, i, 2), attributes);
            add_aligned_attributes(*p.children[name_at], attributes);
            auto rep = fresh(NodeKind::UsingAliasDecl, *k, *p.children[semicolon_at]);
            rep->children.push_back(std::move(p.children[name_at]));
            rep->children.push_back(std::move(p.children[type_at]));
            return {semicolon_at + 1 - i, std::move(rep)};
        }
        const auto take_name = [&]() -> NodePtr {
            NodePtr name = std::move(p.children[index_alive_offset(p, i, 1)]);
            if (eq_off == 3) {
                LayoutAttributes attributes;
                read_layout_attributes(*p.children[index_alive_offset(p, i, 2)], attributes);
                add_aligned_attributes(*name, attributes);
            }
            return name;
        };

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
            rep->children.push_back(take_name());
            rep->children.push_back(std::move(es.children[0]));
            return {index_alive_offset(p, i, target_off) + 1 - i, std::move(rep)};
        }

        // `using D = int(const S&(), int* [2]);`: a parameter that only its
        // place in the list made a type leaves the list beside its return type.
        std::size_t semi_off = target_off + 1;
        const bool function_type = is_type_kind(t->kind) && s && s->kind == NodeKind::ParenGroup
            && !(t->kind == NodeKind::NameRef && is_intrinsic_callee_name(t->text))
            && s->children.size() == 1 && s->children[0]
            && (s->children[0]->kind == NodeKind::ParamList || (!s->is_pack && is_type_kind(s->children[0]->kind)));
        if (function_type) s = peek(p, i, ++semi_off);
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        NodePtr type_owned;
        if (function_type) {
            type_owned = fresh(NodeKind::FunctionType, *t, *p.children[index_alive_offset(p, i, target_off + 1)]);
            type_owned->children.push_back(std::move(p.children[index_alive_offset(p, i, target_off)]));
            type_owned->children.push_back(
                take_param_list_from(*p.children[index_alive_offset(p, i, target_off + 1)]));
        } else if (is_type_kind(t->kind)) {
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
        } else if (t->kind == NodeKind::CallExpr && reads_as_type_id(t)) {
            // `using D = void(int());`, `using F = int(const T, T[2]);`:
            // read as functional casts, as no parameter has the shape of a
            // type alone.
            type_owned = take_type_id(std::move(p.children[index_alive_offset(p, i, target_off)]));
        } else {
            return {};
        }

        auto rep = fresh(NodeKind::UsingAliasDecl, *k, *s);
        rep->children.push_back(take_name());
        rep->children.push_back(std::move(type_owned));
        return {index_alive_offset(p, i, semi_off) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_using_alias_rule() { return std::make_unique<UsingAliasRule>(); }
