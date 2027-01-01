#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// True when some comma-separated position inside `p` holds a node
// that no parameter-declaration can be. A parameter-declaration-clause
// never has one (see the #933 note in `apply`), so this is a proof that
// `p` is an argument list. A parameter-declaration begins with a
// decl-specifier (a type name, a keyword, an attribute `[[`), so a
// whole element that is a LITERAL (#933), a lambda-expression (its
// `[` introducer is never `[[` — #1873), a prefix / postfix operator
// applied to an operand (`&x`, `-1`, `x++`), a member access `a.b` or
// `this` is an expression, and so are a conditional one and a binary one
// whose operator stands in no parameter outside its default argument:
// `V v(a + b, e);`, `V v(a < b, e);`. A braced list, `V v({1, 2}, e);`,
// is an initializer: a parameter has one only behind an `=`. A variable or
// function template with its arguments, `V v(pi<int>, e);`, is a value. NOT a name,
// a call-shaped `U(u)`, a binary-operator shape `U * u` / `U & u` /
// `U && u` or an unnamed parameter with a default argument, `U = u`: each
// of those can still be a declarator ([dcl.ambig.res]) and needs the
// lookup this phase lacks.
bool any_non_parameter_at_arg_position(const Node& p) {
    auto is_literal = [](NodeKind k) {
        return k == NodeKind::IntegerLit || k == NodeKind::FloatLit
            || k == NodeKind::StringLit  || k == NodeKind::CharLit
            || k == NodeKind::BoolLit    || k == NodeKind::NullPtrLit
            || k == NodeKind::LambdaExpr || k == NodeKind::UnaryOp
            || k == NodeKind::PostfixUnaryOp
            || k == NodeKind::MemberAccess || k == NodeKind::ThisExpr
            || k == NodeKind::InitList;
    };
    auto computes = [](const Node& e) {
        return e.kind == NodeKind::TernaryExpr
            || (e.kind == NodeKind::BinaryOp
                && e.punct_id != PunctuatorId::Star
                && e.punct_id != PunctuatorId::Amp
                && e.punct_id != PunctuatorId::LogicalAnd
                && e.punct_id != PunctuatorId::Assign);
    };
    // Positions 0, 2, 4, … are the elements; the odd ones must be the
    // separating commas for this to be a comma chain at all.
    for (std::size_t k = 0; k < p.children.size(); k += 2) {
        const Node* e = p.children[k].get();
        if (!e) return false;
        if (is_literal(e->kind) || computes(*e) || is_value_template_id(e)) return true;
        if (k + 1 < p.children.size()
            && !is_punct(p.children[k + 1].get(), PunctuatorId::Comma)) {
            return false;
        }
    }
    return false;
}

// `Expr , Expr [, Expr]*` → ArgList. Requires at least one comma, so a
// solo expression inside `( )` remains a plain ParenGroup{Expr} —
// that shape is what `if`/`while`/`func-call` (single-arg) expect.
class ArgListRule : public Rule {
public:
    std::string_view name() const override { return "arg-list"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    // Body fires at i=0 only, requiring first to be expr/type and
    // second to be `,`. Surface to dispatcher so 99%-fail positions
    // get bitmap-filtered before apply runs.
    bool accepts_first_kind(NodeKind k) const override {
        return is_expr_kind(k) || is_type_kind(k);
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::TokenPunct;
    }
    bool accepts_second_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::Comma;
    }
    // No `lookforward()`: the rule reads the list up to its end, so the
    // last item to fold (`f(a, (b)) - 1`) is what makes it match.
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i != 0) return {};
        if (p.children.size() < 3) return {};
        // CB-178 — `p.is_pack` was set by `close_frame` when the
        // ParenGroup's left context is unambiguously a function
        // declarator (`Type Name (`). The contents are a param-list,
        // never a call-arg list — defer to `param-list` so bare-
        // NameRef-as-type params (`f(O, O)`) keep their declaration
        // interpretation.
        //
        // #933 — with ONE exception, and it is a proof rather than a
        // heuristic: a parameter-declaration-clause cannot have a
        // LITERAL where a parameter goes. `void f(int, int = 3)` puts
        // its 3 after an `=`, never at a comma-separated position, and
        // the scan below already refuses that shape (the `=` breaks
        // the comma chain, so `consume != children.size()`). So a
        // literal at an argument position settles [dcl.ambig.res]
        // outright: this is an initialiser, not a declarator.
        //
        // Without it, `V g(3, 7);` at NAMESPACE scope folded to
        // nothing at all — `arg-list` deferred, `param-list` could not
        // fire on literals, and the declaration was left as loose
        // tokens under Root (`use of undeclared name g` at the first
        // use). Block scope was unaffected because `close_frame` only
        // reads the declarator context where a declaration is what a
        // `Type Name (` prefix most likely means. One argument was
        // unaffected too, because `paren-expr` folds a solo expression
        // before `var-decl` looks.
        //
        // Deliberately NOT extended to a NAME argument: `V g(x, y);`
        // IS a function declaration per [dcl.ambig.res], and deciding
        // otherwise needs the lookup this phase does not have.
        if (p.is_pack && !any_non_parameter_at_arg_position(p)) return {};
        const Node* first = peek(p, 0);
        // Type-trait intrinsics like `__is_trivially_constructible(T,
        // const T&)` take type arguments, not expressions. Accept
        // is_type_kind here too so the ParenGroup folds into an
        // ArgList; the call-expr rule and overload resolution sort
        // out whether the mixed shape is legitimate at semantics
        // time.
        auto is_arg_kind = [](NodeKind k) {
            return is_expr_kind(k) || is_type_kind(k);
        };
        if (!first || !is_arg_kind(first->kind)) return {};
        if (!is_punct(peek(p, 1), PunctuatorId::Comma)) return {};

        std::vector<std::size_t> expr_at;
        expr_at.push_back(0);
        std::size_t j = 1;
        while (j + 1 < p.children.size()) {
            if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
            const Node* e = peek(p, j, 1);
            if (!e || !is_arg_kind(e->kind)) break;
            expr_at.push_back(j + 1);
            j += 2;
        }
        if (expr_at.size() < 2) return {};
        const std::size_t consume = expr_at.back() + 1;
        if (consume != p.children.size()) return {};

        auto list = fresh(NodeKind::ArgList,
                          *p.children.front(),
                          *p.children[consume - 1]);
        for (std::size_t pi : expr_at) {
            list->children.push_back(std::move(p.children[pi]));
        }
        return {consume, std::move(list)};
    }
};

}  // namespace

RulePtr make_arg_list_rule() { return std::make_unique<ArgListRule>(); }
