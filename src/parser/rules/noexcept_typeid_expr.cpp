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
        const Node* arg = peek(p, i, 1);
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

// `NoexceptSpec(ParenGroup|ParenExpr(e))` → `NoexceptSpec(e)`. A
// declarator rule that absorbed `noexcept ( … )` before the contents of
// the parentheses had folded keeps the whole group as the condition
// (`absorb_exception_spec`, rule_helpers.h); once the fixpoint has
// folded the group down to one expression, this lifts it out, so every
// exception specification reaches semantics as ONE expression child,
// written exactly as in the source. A group that never folds to one
// expression stays as it is, and the condition is then undecidable,
// never a guessed value.
class NoexceptSpecConditionRule : public Rule {
public:
    std::string_view name() const override { return "noexcept-spec-condition"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr;
    }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::NoexceptSpec; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::NoexceptSpec) return {};
        Node* g = p.children[i].get();
        if (!g || (g->kind != NodeKind::ParenGroup && g->kind != NodeKind::ParenExpr)) {
            return {};
        }
        std::size_t only = static_cast<std::size_t>(-1);
        std::size_t live = 0;
        for (std::size_t k = 0; k < g->children.size(); ++k) {
            if (!g->children[k]) continue;
            ++live;
            only = k;
        }
        if (live != 1 || !is_expr_kind(g->children[only]->kind)) return {};
        // The group is the condition's own parentheses, not a
        // parenthesised expression: `noexcept((x))` keeps one ParenExpr.
        NodePtr inner = std::move(g->children[only]);
        return {1, std::move(inner)};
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
        const Node* arg = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Typeid)) return {};
        if (!arg) return {};
        // `typeid(void (int))`: a type and its parameters are no expression.
        const Node* const result = arg->kind == NodeKind::ParenGroup && !arg->children.empty() ? peek(*arg, 0) : nullptr;
        if (result && is_type_kind(result->kind) && result->kind != NodeKind::PackExpansion) {
            const Node* const params = peek(*arg, 0, 1);
            if (params && params->kind == NodeKind::ParenGroup && is_func_param_paren(params) && !peek(*arg, 0, 2)) {
                auto rep = fresh(NodeKind::TypeidExpr, *k, *arg);
                auto fn = fresh(NodeKind::FunctionType, *result, *params);
                Node& group = *p.children[index_alive_offset(p, i, 1)];
                NodePtr list = take_param_list_from(*group.children[index_alive_offset(group, 0, 1)]);
                fn->children.push_back(std::move(group.children[0]));
                fn->children.push_back(std::move(list));
                rep->children.push_back(std::move(fn));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
        }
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
RulePtr make_noexcept_spec_condition_rule() { return std::make_unique<NoexceptSpecConditionRule>(); }
RulePtr make_typeid_expr_rule() { return std::make_unique<TypeidExprRule>(); }
