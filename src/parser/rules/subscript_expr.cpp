#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// Can `( n )` in front of another parenthesis only be a callee, `(*fp)(0)`? A
// name may be a type, and the parentheses a cast.
bool is_parenthesised_callee(const Node& n) {
    if (n.kind != NodeKind::ParenExpr || n.children.size() != 1 || !n.children[0]) return false;
    switch (n.children[0]->kind) {
        case NodeKind::UnaryOp: case NodeKind::BinaryOp: case NodeKind::TernaryExpr:
        case NodeKind::MemberAccess: case NodeKind::SubscriptExpr: case NodeKind::CallExpr:
        case NodeKind::LambdaExpr: case NodeKind::CommaExpr:
            return true;
        case NodeKind::ParenExpr:
            return is_parenthesised_callee(*n.children[0]);
        default:
            return false;
    }
}

// Is the parenthesised expression at `i` the argument list of what stands in
// front of it, which `func-call` has still to fold? An object expression there
// may have become one node in this pass only (`m . at`), and the scan reaches
// the parentheses before it comes back to the call.
bool is_argument_list(const Node& p, std::size_t i) {
    long off = -1;
    const Node* n = peek(p, i, off);
    // `f(a, b)(0)[1]`, `v[0](1)[1]`: groups that wait in front of this one.
    while (n && (n->kind == NodeKind::ParenGroup || n->kind == NodeKind::ParenExpr
                 || n->kind == NodeKind::BracketGroup)) {
        if (n->kind != NodeKind::BracketGroup && condition_keyword_before(p, i, off - 1))
            return false;   // `if (a) (b)[0] = 1;`
        const Node* before = peek(p, i, off - 1);
        if (!before || !(is_expr_kind(before->kind) || before->kind == NodeKind::ParenGroup
                         || before->kind == NodeKind::BracketGroup))
            return is_parenthesised_callee(*n);
        n = before;
        --off;
    }
    if (!n) return false;
    switch (n->kind) {
        case NodeKind::MemberAccess: case NodeKind::CallExpr: case NodeKind::SubscriptExpr:
        case NodeKind::LambdaExpr:
            return true;
        case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId:
        case NodeKind::OperatorName: {
            // `f(1).at(0)[1]`; without the dot it may be a declarator, `T (a)[1];`.
            const Node* dot = peek(p, i, off - 1);
            return off != -1 || is_punct(dot, PunctuatorId::Dot) || is_punct(dot, PunctuatorId::Arrow);
        }
        default:
            return false;
    }
}

// `[Expr, BracketGroup{single Expr}]` → `SubscriptExpr(callee, index)`.
// Restricted to source-sequence containers (same reasoning as
// `func-call`): inside expression-composition nodes the two children
// are operand slots, not adjacent source tokens.
//
// #692 — C++23 P2128 makes the comma inside `[ ]` an ARGUMENT
// SEPARATOR, so `m[r, c]` is a two-index subscript, not a comma
// expression. The group is folded the same way with one index child
// per operand; `lower_subscript_expr` picks the `operator[]` overload
// by that arity.
class SubscriptExprRule : public Rule {
public:
    std::string_view name() const override { return "subscript-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::BracketGroup; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // #3046 — in a class body only inside a member's initializer
        // (`int q = arr[1];`), the same context func-call admits; at a
        // member declarator `Name [N]` is an array declarator.
        if (!is_sequence_kind(p.kind) && !in_class_member_initializer(p, i))
            return {};
        const Node* callee = peek(p, i);
        const Node* tail = peek(p, i, 1);
        if (!callee || !is_expr_kind(callee->kind)) return {};
        if (!tail || tail->kind != NodeKind::BracketGroup) return {};
        if (left_is_new_type(p, i)) return {};
        // #3103 — nor the operand of a still-raw `decltype ( … )`: a
        // decltype-specifier is a type, so `new decltype(x)[n]{40, 2}`
        // holds an array bound, never a subscript of `(x)`.
        if (callee->kind == NodeKind::ParenExpr
            && is_kw(peek(p, i, -1), KeywordId::Decltype)) return {};
        // The index operands: `Expr` or `Expr , Expr [, Expr]*`. Walk
        // the alive slots only — the group may still carry tombstones
        // from an earlier firing in this step.
        std::vector<std::size_t> idx_at;
        {
            bool want_expr = true;
            for (std::size_t k = 0; k < tail->children.size(); ++k) {
                const Node* c = tail->children[k].get();
                if (!c) continue;
                if (want_expr) {
                    if (!is_expr_kind(c->kind)) return {};
                    idx_at.push_back(k);
                } else if (!is_punct(c, PunctuatorId::Comma)) {
                    return {};
                }
                want_expr = !want_expr;
            }
            // A trailing comma (`want_expr` still true after the last
            // slot) or an empty `[]` is not a subscript.
            if (idx_at.empty() || want_expr) return {};
        }
        // A Type-shaped sibling to our left means `Type Name [...]` is
        // an array declarator, not a subscript expression. Defer to
        // the array-decl rule. Null-check the look-behind: `peek` has
        // no alive sibling to return once every slot back to 0 is a
        // tombstone (#314) — see the same guard in func-call.
        const Node* left_of_sub = (i > 0) ? peek(p, i, -1) : nullptr;
        if (left_of_sub && is_type_kind(left_of_sub->kind)) return {};
        // `B<1 | 2> b[2], *p = b;`, `f<1 | 2>(3)[0]`.
        if (operand_waits_for_list(p, i) || declared_with_late_template_id(p, i)) return {};
        // #3103 — the same type still raw: `decltype(x) b[2] = {4, 5};`.
        if (left_of_sub
            && (left_of_sub->kind == NodeKind::ParenGroup
                || left_of_sub->kind == NodeKind::ParenExpr)
            && is_kw(peek(p, i, -2), KeywordId::Decltype)) return {};
        // #2173 — a still-unfolded class-specifier's `}` to our left
        // (a raw ClassBody sibling) means `Name [...]` is the first
        // init-declarator of `struct D : B { … } ds[2];`, never an
        // expression: [dcl.dcl]/1 — what follows a class-specifier up
        // to the `;` is its init-declarator-list. The skeleton splits
        // the specifier off before compose when it can read the head
        // (skeleton_decls.cpp split_specifiers_with_declarators); a
        // head it cannot read yet (a base-clause still raw) reaches
        // class-decl in the main fixpoint, which ranks below us. Same
        // defer as expr-stmt's for the `s ;` of `struct {…} s;`.
        if (left_of_sub && left_of_sub->kind == NodeKind::ClassBody) return {};
        // #3118 — nor after a decl-specifier keyword: no expression
        // follows `const` / `static` / …, so `} const fa[2] = …;` after
        // a class or enum body is an array declarator.
        if (is_declarator_specifier_kw(left_of_sub)) return {};
        // #763 — an UNFOLDED `.` / `->` immediately left means our
        // callee is the right-hand side of an in-flight member access:
        // `h.back()->kid[0]` is `(h.back()->kid)[0]`, so member-access
        // has to bind first. It cannot do so in the same pass whenever
        // its own left operand is still a ParenGroup awaiting func-call
        // — and by the next pass we have already folded `kid[0]`, which
        // is TERMINAL: member-access only accepts a NameRef on the
        // right, so the `->` is stranded as a loose token and the whole
        // enclosing declaration dissolves. Same defer that pointer-type
        // and reference-type apply at this silhouette.
        if (is_punct(left_of_sub, PunctuatorId::Dot)
            || is_punct(left_of_sub, PunctuatorId::Arrow)) return {};
        // `m.at(0)[1]` is `(m.at(0))[1]`: the call takes its arguments first.
        if (callee->kind == NodeKind::ParenExpr && is_argument_list(p, i)) return {};
        // #2646 — `int (*p)(), (*q)[3];`: a post-comma `(*q)[3]` of a
        // declaration is an array-pointer DECLARATOR. Folded, it
        // reaches the splitter that re-emits `int` in front of it as
        // `int SubscriptExpr`, which no declarator rule reads. Leave
        // the `ParenExpr [3]` run intact for `array-pointer-decl`
        // (`multi-decl` reads the intact run too, #567).
        if (callee->kind == NodeKind::ParenExpr
            && is_parenthesised_declarator(callee)
            && comma_continues_declaration(p, i)) return {};

        auto rep = fresh(NodeKind::SubscriptExpr, *callee, *tail);
        rep->children.push_back(std::move(p.children[i]));
        const std::size_t tail_idx = index_alive_offset(p, i, 1);
        for (std::size_t k : idx_at) {
            rep->children.push_back(
                std::move(p.children[tail_idx]->children[k]));
        }
        return {tail_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_subscript_expr_rule() { return std::make_unique<SubscriptExprRule>(); }
