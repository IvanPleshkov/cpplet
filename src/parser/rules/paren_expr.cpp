#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// #728 — do the parens at `i` belong to a LAMBDA's declarator?
//
// When the single parameter is the #723 vexing shape (`[](N* p)` folds
// to `ParenGroup{BinaryOp(*, N, p)}`) paren-expr matches the group, and
// `lambda-expr` is not guaranteed to have claimed it first: lambda-expr
// defers a pass whenever the trailing return type is still more than
// one node (`-> unsigned long`, `-> ns::T`, `-> N*`), because
// `body_idx` then lands on a stray token instead of the body Block.
// The lift is terminal — the group can never become a ParamList again
// — and worse, `ParenExpr` IS an Expr, so `member-access` proceeds to
// eat the `->` as an arrow operator and the whole declaration
// disappears.
//
// A BracketGroup to our left means a lambda introducer UNLESS it is a
// subscript (an operand precedes it) or an array-new bound — the same
// two exclusions `lambda-expr` itself applies. A C++20 explicit
// template-parameter list (`[]<typename T>(N* p)`) sits between the
// two, still unfolded at this point, so step back over it first.
bool is_lambda_declarator_paren(const Node& p, std::size_t i) {
    long back = -1;
    const Node* before = peek(p, i, back);
    if (is_punct(before, PunctuatorId::Greater)) {
        int depth = 1;
        long j = back - 1;
        while (const Node* x = peek(p, i, j)) {
            if (is_punct(x, PunctuatorId::Greater)) ++depth;
            else if (is_punct(x, PunctuatorId::Less) && --depth == 0) break;
            --j;
        }
        if (depth != 0) return false;
        back = j - 1;
        before = peek(p, i, back);
    }
    if (!before || before->kind != NodeKind::BracketGroup) return false;
    // `auto [a, b](e);` — a structured binding's initializer (#2554).
    if (is_binding_identifier_list(p, index_alive_offset(p, i, back))) {
        return false;
    }
    const Node* head = peek(p, i, back - 1);
    if (is_kw(head, KeywordId::Delete)) return false;
    if (head && is_expr_kind(head->kind) && !opens_braceless_body(p, i, back - 1)) return false;   // subscript
    if (head && is_type_kind(head->kind)
        && is_kw(peek(p, i, back - 2), KeywordId::New)) return false;
    return true;
}

// The arguments of a lambda called where it is written, `[&]<std::size_t... I>(…) { … }(make<N>{});`,
// while the lambda waits for its template parameters. As a ParenExpr they were a statement of their own.
bool calls_waiting_lambda(const Node& p, std::size_t i) {
    const Node* const body = peek(p, i, -1);
    if (!body || body->kind != NodeKind::Block) return false;
    for (long off = -1; off > -16; --off) {     // the specifiers and `-> T`, the parameters
        const Node* const n = peek(p, i, off);
        if (!n || is_punct(n, PunctuatorId::Semicolon) || (off != -1 && n->kind == NodeKind::Block)) return false;
        if (is_lambda_declarator_paren(p, index_alive_offset(p, i, off))) return true;
    }
    return false;
}

// #2747 — `V (operator+)(V a, V b) {…}`, `int (C::f)() const {…}`, and `V (f)(V a);` in a class: at
// namespace or class scope only a declaration can stand, so the parentheses at `i` are around its
// declarator-id, between a type and a parameter list.
bool parenthesises_declarator_id(const Node& p, std::size_t i) {
    const Node* const type = peek_prev_alive(p, i);
    const Node* const tail = peek(p, i, 1);
    return (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody || p.kind == NodeKind::ClassBody)
        && tail && tail->kind == NodeKind::ParenGroup && type
        && (is_type_kind(type->kind) || type->kind == NodeKind::NameRef || type->kind == NodeKind::QualifiedName);
}

// `ParenGroup{single Expr}` → `ParenExpr`. Lifts a parenthesised
// expression to a first-class Expr so it can compose with binary ops,
// member access, etc. Only fires once cast-unary-ambig and cast-builtin
// have had their turn — those need the unlifted ParenGroup shape.
class ParenExprRule : public Rule {
public:
    std::string_view name() const override { return "paren-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* g = peek(p, i);
        if (!g || g->kind != NodeKind::ParenGroup) return {};
        if (g->children.size() != 1) return {};
        // #2659 — `(operator+)(a, b)`: a parenthesised operator-
        // function-id is the same callee as the bare one ([expr.prim.
        // paren]; the parentheses only turn ADL off). `operator-name`
        // spells the bare call as a NameRef (#655), but inside the
        // parentheses it sees no call tail, so the group held a lone
        // OperatorName and never lifted. Spell it here under the same
        // two pins: a call tail after the group, and a left anchor that
        // cannot open a declarator — `V (operator+)(V, V);` declares.
        if (g->children[0]
            && g->children[0]->kind == NodeKind::OperatorName) {
            const std::string_view sp =
                spell_operator_function_id(*g->children[0]);
            if (sp.empty()) return {};
            const Node* tail = peek(p, i, 1);
            if (!tail || (tail->kind != NodeKind::ParenGroup
                          && tail->kind != NodeKind::ParenExpr
                          && !is_punct(tail, PunctuatorId::LeftParen))) {
                // `f(operator+)`, `if (operator+)`: without a parameter list behind it nothing is
                // declared, and the operator-function-id is a name like any other.
                NodePtr group = std::move(p.children[i]);
                NodePtr name = fresh(NodeKind::NameRef, *group->children[0], *group->children[0]);
                name->text = sp;
                group->children[0] = std::move(name);
                return {1, std::move(group), {}, {}};
            }
            if (!explicit_call_pin(p, i)) {
                if (parenthesises_declarator_id(p, i)) return {1, std::move(p.children[i]->children[0]), {}, {}};
                return {};
            }
            auto nr = fresh(NodeKind::NameRef, *g->children[0], *g->children[0]);
            nr->text = sp;
            auto rep = fresh(NodeKind::ParenExpr, *g, *g);
            rep->children.push_back(std::move(nr));
            return {1, std::move(rep), {}, {}};
        }
        if (!is_expr_kind(g->children[0]->kind)) return {};
        if ((g->children[0]->kind == NodeKind::QualifiedName || g->children[0]->kind == NodeKind::NameRef)
            && parenthesises_declarator_id(p, i)) return {1, std::move(p.children[i]->children[0]), {}, {}};
        // The operand group of a `decltype` composed before its operand
        // folded (decltype_expr.cpp): the parentheses are the
        // specifier's, not the expression's ([dcl.type.decltype]/1).
        if (p.kind == NodeKind::DecltypeExpr && p.is_pack) {
            p.is_pack = false;
            return {1, std::move(p.children[i]->children[0]), {}, {}};
        }
        // #728 — a lambda's declarator parens are a param list, not an
        // expression; leave them for `lambda-expr` however many passes
        // it needs.
        if (is_lambda_declarator_paren(p, i) || calls_waiting_lambda(p, i)) return {};
        // #916 — `(Alias)f()`: the parens are a CAST type, not a value.
        // `cast-named-primary-ambig` outranks us but has deliberately
        // deferred, waiting for `func-call` (which we outrank) to fold
        // the operand's call tail first. Lifting now is terminal — the
        // rule only matches an unlifted ParenGroup — and the whole
        // enclosing declaration goes with it. Hold the group; the
        // deferral clears as soon as the call folds.
        if (cast_named_primary_defers_to_pending_call(p, i)) return {};
        // #1472 — `(T)-1` / `(T)~m` / `(T)++n`: the parens are a CAST
        // type and what follows is a PREFIX operator, not a binary one.
        // We outrank every rule that could fold that operator
        // (`unary-logical-sign`, `binary-op`) and every cast rule only
        // matches an unlifted ParenGroup, so lifting now is terminal.
        // Hold the group for the one pass the operand needs.
        if (cast_named_type_defers_to_pending_prefix_operand(p, i)) return {};
        auto rep = fresh(NodeKind::ParenExpr, *g, *g);
        rep->children.push_back(std::move(p.children[i]->children[0]));
        return {1, std::move(rep), {}, {}};
    }
};

}  // namespace

bool is_body_of_unfolded_lambda(const Node& p, std::size_t i) {
    const Node* const body = peek(p, i);
    if (!body || body->kind != NodeKind::Block) return false;
    if (is_lambda_declarator_paren(p, i)) return true;   // `[&] { … }`
    // Back over `mutable`, `noexcept(…)`, `-> T` to the parameters.
    for (long back = -1; back > -24; --back) {
        const Node* const x = peek(p, i, back);
        if (!x || x->kind == NodeKind::Block || x->kind == NodeKind::ExprStmt
            || is_punct(x, PunctuatorId::Semicolon)) return false;
        if ((x->kind == NodeKind::ParenGroup || x->kind == NodeKind::ParamList)
            && is_lambda_declarator_paren(p, index_alive_offset(p, i, back))) return true;
    }
    return false;
}

RulePtr make_paren_expr_rule() { return std::make_unique<ParenExprRule>(); }
