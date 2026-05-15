#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `noexcept ( expr )` operator → `NoexceptExpr(expr)`. Distinct from
// the `noexcept` function specifier (absorbed by func-decl /
// func-def / lambda-expr at declarator position). Fires only when
// the operand is in expression context — i.e. immediately followed
// by a ParenExpr or ParenGroup of a single Expr.
class NoexceptExprRule : public Rule {
public:
    std::string_view name() const override { return "noexcept-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Noexcept; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* arg = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Noexcept)) return {};
        if (!arg) return {};
        const Node* inner = nullptr;
        if (arg->kind == NodeKind::ParenExpr && !arg->children.empty()) {
            inner = arg->children[0].get();
        } else if (arg->kind == NodeKind::ParenGroup
                    && arg->children.size() == 1
                    && is_expr_kind(arg->children[0]->kind)) {
            inner = arg->children[0].get();
        } else {
            return {};
        }
        (void)inner;
        auto rep = fresh(NodeKind::NoexceptExpr, *k, *arg);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

// `typeid ( Type-or-Expr )` → `TypeidExpr(operand)`. Standard says
// the operand can be either a type-id or an expression. For parse-
// only we accept both via the same ParenExpr / ParenGroup machinery
// as `sizeof`.
class TypeidExprRule : public Rule {
public:
    std::string_view name() const override { return "typeid-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Typeid; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* arg = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Typeid)) return {};
        if (!arg) return {};
        const Node* inner = nullptr;
        if (arg->kind == NodeKind::ParenExpr && !arg->children.empty()) {
            inner = arg->children[0].get();
        } else if (arg->kind == NodeKind::ParenGroup
                    && arg->children.size() == 1) {
            const Node& only = *arg->children[0];
            if (is_type_kind(only.kind) || is_expr_kind(only.kind)) {
                inner = arg->children[0].get();
            }
        }
        if (!inner) return {};
        auto rep = fresh(NodeKind::TypeidExpr, *k, *arg);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_noexcept_expr_rule() { return std::make_unique<NoexceptExprRule>(); }
RulePtr make_typeid_expr_rule() { return std::make_unique<TypeidExprRule>(); }
