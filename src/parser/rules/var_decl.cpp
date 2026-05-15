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
    // Position +1 must be the declarator NameRef — narrow on second.
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    // Peeks up to `i+4` for the with-init / direct-init / brace-init
    // forms (`Type Name = Expr ;` is 5 children — pivot + 4 lookahead).
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind)
            && p.kind != NodeKind::Block
            && p.kind != NodeKind::ClassBody
            && p.kind != NodeKind::ParenGroup) return {};
        const Node* t = peek(p, i);
        const Node* n = peek_alive_offset(p, i, 1);
        const Node* third = peek_alive_offset(p, i, 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!third) return {};

        // No-init form: `Type Name ;`
        if (is_punct(third, PunctuatorId::Semicolon)) {
            auto rep = fresh(NodeKind::VarDecl, *t, *third);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // With-init form: `Type Name = Expr ;`
        if (is_punct(third, PunctuatorId::Assign)) {
            const Node* e = peek_alive_offset(p, i, 3);
            const Node* s = peek_alive_offset(p, i, 4);
            if (!e || !is_expr_kind(e->kind)) return {};
            if (!is_punct(s, PunctuatorId::Semicolon)) return {};
            auto rep = fresh(NodeKind::VarDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
            return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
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
            const Node* s = peek_alive_offset(p, i, 3);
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
            const Node* s = peek_alive_offset(p, i, 3);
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
            const Node* s = peek_alive_offset(p, i, 3);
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
