#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Type Name [= Expr] ;` → VarDecl. Fires at Root, NamespaceBody,
// Block (function body locals), or ClassBody (fields).
class VarDeclRule : public Rule {
public:
    std::string_view name() const override { return "var-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    // Position +1 carries the declarator. Accept NameRef (the
    // common case), QualifiedName (out-of-class static-member
    // definition — `inline constexpr X X::less{-1};` at namespace
    // scope) and TemplateId (variable-template specialisation —
    // `template<> constexpr bool is_ptr_v<T*> = true;`). The two
    // non-NameRef variants are gated by parent-kind below to
    // Root / NamespaceBody, where such declarators are legal.
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::NameRef
            || k == NodeKind::QualifiedName
            || k == NodeKind::TemplateId;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::Block
            || k == NodeKind::ClassBody
            || k == NodeKind::ParenGroup;
    }
    // Peeks up to `i+4` for the with-init / direct-init / brace-init
    // forms (`Type Name = Expr ;` is 5 children — pivot + 4 lookahead).
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* n = peek(p, i, 1);
        const Node* third = peek(p, i, 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!n) return {};
        // Out-of-class (`Type Cls::name`) and specialisation
        // (`Type name<args>`) declarators only make sense at
        // namespace / file scope. ClassBody fields and function-body
        // locals never carry one.
        const bool is_qualified_decl = (n->kind == NodeKind::QualifiedName);
        const bool is_spec_decl = (n->kind == NodeKind::TemplateId);
        if (n->kind != NodeKind::NameRef && !is_qualified_decl
            && !is_spec_decl) return {};
        if ((is_qualified_decl || is_spec_decl)
            && p.kind != NodeKind::Root
            && p.kind != NodeKind::NamespaceBody
            // [temp.expl.spec]/5 — `template <> static constexpr int k<int>
            // = 7;` may stand in the class that declares `k`, too (#3352).
            && !(is_spec_decl && p.kind == NodeKind::ClassBody
                 && under_folded_template_head(p, i))) return {};
        if (!third) return {};
        // `auto f() -> int override;` in a class.
        if (p.kind == NodeKind::ClassBody && (n->text == "override" || n->text == "final")
            && left_is_trailing_return_arrow(p, i)) return {};

        // No-init form: `Type Name ;`
        if (is_punct(third, PunctuatorId::Semicolon)) {
            auto rep = fresh(NodeKind::VarDecl, *t, *third);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // With-init form: `Type Name = Expr ;`
        if (is_punct(third, PunctuatorId::Assign)) {
            const Node* e = peek(p, i, 3);
            const Node* s = peek(p, i, 4);
            if (e && is_expr_kind(e->kind)
                && is_punct(s, PunctuatorId::Semicolon)) {
                auto rep = fresh(NodeKind::VarDecl, *t, *s);
                rep->children.push_back(std::move(p.children[i]));
                rep->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 1)]));
                rep->children.push_back(take_copy_initializer(
                    *rep->children[0], std::move(p.children[index_alive_offset(p, i, 3)])));
                return {index_alive_offset(p, i, 4) + 1 - i,
                        std::move(rep)};
            }
            // Functional-cast init inside ClassBody:
            // `Type Name = TypeName(args);` doesn't get its
            // `TypeName(args)` folded into a CallExpr because
            // `func-call` refuses to fire in ClassBody by design
            // (declarations there share the `Name (params)`
            // silhouette). Synthesise the CallExpr here when the
            // shape is unambiguous (single ParenExpr or
            // single-ArgList ParenGroup tail), then close the
            // VarDecl with a 6-slot consume.
            if (p.kind == NodeKind::ClassBody
                && e && e->kind == NodeKind::NameRef) {
                const Node* tail = peek(p, i, 4);
                bool tail_ok = false;
                if (tail && tail->kind == NodeKind::ParenExpr) {
                    tail_ok = true;
                } else if (tail && tail->kind == NodeKind::ParenGroup
                           && tail->children.empty()) {
                    tail_ok = true;
                } else if (tail && tail->kind == NodeKind::ParenGroup
                           && tail->children.size() == 1
                           && tail->children[0]
                           && tail->children[0]->kind == NodeKind::ArgList) {
                    tail_ok = true;
                }
                if (!tail_ok) return {};
                const Node* semi = peek(p, i, 5);
                if (!is_punct(semi, PunctuatorId::Semicolon)) return {};
                auto call = fresh(NodeKind::CallExpr, *e, *tail);
                call->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 3)]));
                if (tail->kind == NodeKind::ParenExpr) {
                    auto list = fresh(NodeKind::ArgList, *tail, *tail);
                    list->children.push_back(
                        std::move(p.children[index_alive_offset(p, i, 4)]
                                      ->children[0]));
                    call->children.push_back(std::move(list));
                } else if (tail->children.empty()) {
                    call->children.push_back(
                        fresh(NodeKind::ArgList, *tail, *tail));
                } else {
                    call->children.push_back(
                        std::move(p.children[index_alive_offset(p, i, 4)]
                                      ->children[0]));
                }
                auto rep = fresh(NodeKind::VarDecl, *t, *semi);
                rep->children.push_back(std::move(p.children[i]));
                rep->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 1)]));
                rep->children.push_back(std::move(call));
                return {index_alive_offset(p, i, 5) + 1 - i,
                        std::move(rep)};
            }
            return {};
        }
        // An array from a list in parentheses: `int a[3](1, 2);`.
        if (t->kind == NodeKind::ArrayType && is_parenthesized_initializer(third)) {
            const Node* s = peek(p, i, 3);
            if (p.kind == NodeKind::ClassBody || !is_punct(s, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::VarDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(list_from_parentheses(std::move(p.children[index_alive_offset(p, i, 2)])));
            return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep)};
        }
        // Direct-init form: `Type Name ( Expr ) ;` or
        // `Type Name ( a, b, … ) ;`. paren-expr lifts the single-Expr
        // case into a ParenExpr; arg-list folds the multi-arg case
        // into a ParenGroup{ArgList}. Either shape is unambiguously a
        // direct-init slot (func-decl wants a ParamList-style
        // ParenGroup which neither of these match).
        if (third->kind == NodeKind::ParenExpr
            && third->children.size() == 1
            && is_expr_kind(third->children[0]->kind)) {
            // #713 — `void f(Node& root);` / `int g(a * b);` reach us
            // with the parameter mis-folded into `ParenExpr(BinaryOp)`,
            // which is indistinguishable here from a direct-initialiser.
            // At declaration scope the declaration reading wins
            // ([dcl.ambig.res]) and `func-param-rescue` knows how to
            // rebuild the ParamList — defer to it rather than freezing
            // the function declaration into a variable. Block scope is
            // left alone: the rescue does not run there, so declining
            // would strand the shape unfolded.
            if ((p.kind == NodeKind::Root
                 || p.kind == NodeKind::NamespaceBody
                 || p.kind == NodeKind::ClassBody)
                && (n->kind == NodeKind::NameRef
                    || n->kind == NodeKind::QualifiedName
                    || n->kind == NodeKind::TemplateId)
                && (is_vexing_param_paren_expr(third)
                     || is_array_declarator_paren_expr(third)
                     || (p.kind == NodeKind::ClassBody
                         && (is_function_param_paren_expr(third) || is_unnamed_array_paren_expr(third)))
                     // Not marked yet (`func-param-rescue`).
                     || (p.kind != NodeKind::ClassBody && !third->is_pack && is_unnamed_array_paren_expr(third)))) return {};
            const Node* s = peek(p, i, 3);
            if (!is_punct(s, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::VarDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep)};
        }
        if (third->kind == NodeKind::ParenGroup
            && third->children.size() == 1
            && third->children[0]->kind == NodeKind::ArgList) {
            const Node* s = peek(p, i, 3);
            if (!is_punct(s, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::VarDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep)};
        }
        // Brace-init form: `Type Name {…} ;`. The brace block has
        // been re-classified to InitList by the init-list rule once
        // the var-decl shape was detectable. The whole InitList
        // becomes the var's init expression.
        if (third->kind == NodeKind::InitList) {
            const Node* s = peek(p, i, 3);
            if (!is_punct(s, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::VarDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_var_decl_rule() { return std::make_unique<VarDeclRule>(); }
