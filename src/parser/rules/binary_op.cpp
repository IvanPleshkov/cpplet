#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Expr <op> Expr` → BinaryOp. Single generic rule for every binary
// punctuator; precedence is honoured by deferring when the next
// sibling is a binary op of strictly higher precedence.
class BinaryOpRule : public Rule {
public:
    std::string_view name() const override { return "binary-op"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return op_precedence(pid) > 0; }
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* l = peek(p, i);
        const Node* o = peek_alive_offset(p, i, 1);
        const Node* r = peek_alive_offset(p, i, 2);
        if (!l || !is_expr_kind(l->kind)) return {};
        if (!o || o->kind != NodeKind::TokenPunct) return {};
        const int my_prec = op_precedence(o->punct_id);
        if (my_prec == 0) return {};
        if (!r || !is_expr_kind(r->kind)) return {};
        // `using Name = …` — defer to using-alias so RHS isn't
        // captured as a binary `=` chain when the RHS is an Expr-
        // kind that's actually a type-alias target (e.g.
        // SubscriptExpr from `T[N]`).
        if (o->punct_id == PunctuatorId::Assign
            && i >= 1
            && is_kw(peek_alive_offset(p, i, -1), KeywordId::Using)) {
            return {};
        }

        const Node* next = peek_alive_offset(p, i, 3);
        if (next && next->kind == NodeKind::TokenPunct
            && op_precedence(next->punct_id) > my_prec) {
            return {};
        }

        auto rep = fresh(NodeKind::BinaryOp, *l, *r);
        rep->punct_id = o->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_binary_op_rule() { return std::make_unique<BinaryOpRule>(); }
