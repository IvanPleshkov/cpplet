#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Is `inner` the kind of node a typedef-name cast type can be spelled
// as? A bare name is the whole reason this rule exists — it is
// indistinguishable from a parenthesised value until lookup runs.
bool is_named_type_spelling(NodeKind k) {
    return k == NodeKind::NameRef
        || k == NodeKind::QualifiedName
        || k == NodeKind::TemplateId;
}


// A keyword that an operand begins with, no operator that could stand behind a value.
bool begins_unary_expression(const Node& n) {
    return is_kw(&n, KeywordId::Sizeof) || is_kw(&n, KeywordId::Alignof) || is_kw(&n, KeywordId::Noexcept)
        || is_kw(&n, KeywordId::New) || is_kw(&n, KeywordId::Typeid) || is_kw(&n, KeywordId::CoAwait)
        || is_kw(&n, KeywordId::StaticCast) || is_kw(&n, KeywordId::ConstCast)
        || is_kw(&n, KeywordId::ReinterpretCast) || is_kw(&n, KeywordId::DynamicCast)
        || is_kw(&n, KeywordId::Requires) || is_kw(&n, KeywordId::Typename) || is_kw(&n, KeywordId::Decltype)
        || is_kw(&n, KeywordId::Operator);
}

// Every guard the rule below applies, as ONE predicate: "is this
// position a `(Name) operand` the rule will fold?". Extracted so
// `cast_named_primary_defers_to_pending_call` can ask the same question
// paren-expr needs answered — the rule outranks paren-expr, so paren-expr
// must never lift a group the rule is entitled to.
//
// #1282 — that could happen because rules are applied RULE-major: this
// rule walks every position, then the later rules do. In
// `(u64)(uint)x` the outer `(u64)` is visited while its operand is
// still the unfolded `(uint)` ParenGroup (declined here), the INNER cast
// then folds at a later position of the SAME rule pass, and by the time
// anything looks at the outer group again it is paren-expr's turn — the
// cast reading was lost and `return` plus the whole expression reached
// the lowerer as loose tokens.
bool rule_would_match(const Node& p, std::size_t i) {
    const Node* lhs = peek(p, i);
    const Node* rhs = peek(p, i, 1);
    if (!lhs || lhs->kind != NodeKind::ParenGroup) return false;
    if (lhs->children.size() != 1 || !lhs->children[0]) return false;
    if (!is_named_type_spelling(lhs->children[0]->kind)) return false;
    if (!rhs || !is_expr_kind(rhs->kind)) return false;

    // `(a)(b)` is genuinely call-vs-cast ambiguous (a might be a
    // callable value); leave a parenthesised operand to func-call /
    // named-cast handling. Braced operands aren't cast operands.
    if (rhs->kind == NodeKind::ParenExpr
        || rhs->kind == NodeKind::InitList
        || rhs->kind == NodeKind::DesignatedInit) {
        return false;
    }

    // CB-192 — defer when `rhs` is followed by a member-access
    // punctuator (`.` / `->`). The cast operand under
    // [expr.cast] is a unary-expression, and `a.b` / `a->b` is
    // a postfix-expression (= a unary-expression) — the cast
    // should bind to the WHOLE `id.v`, not just `id`. Without
    // this guard the rule eagerly forms `(size_t)id` and the
    // trailing `.v` ends up wrapped as
    // `MemberAccess(Ambiguous(CastExpr…), v)` whose left side
    // is a non-class CastExpr result → "member-access on non-
    // class type" placeholder. Same logic applies to subscript
    // (`[`) but `cast-named-primary-ambig` doesn't reach those
    // shapes (rhs is already folded to a SubscriptExpr by the
    // time we run).
    const Node* after_rhs = peek(p, i, 2);
    if (after_rhs && after_rhs->kind == NodeKind::TokenPunct
        && (after_rhs->punct_id == PunctuatorId::Dot
             || after_rhs->punct_id == PunctuatorId::Arrow
             || opens_list(after_rhs))) {   // `(T)vt<1 | 2>`
        return false;
    }
    // CB-202: same precedence concern for call / subscript /
    // (paren-grouped operand). `(T)foo(x)` means cast applied
    // to the whole call `foo(x)` — defer so func-call /
    // subscript folds rhs first; cast-named-primary-ambig
    // will fire on the next pass with the postfix-chain
    // result in rhs. Mirrors cast-builtin's analogous
    // postfix-binds-tighter guard.
    if (after_rhs && (after_rhs->kind == NodeKind::ParenGroup
                       || after_rhs->kind == NodeKind::ParenExpr
                       || after_rhs->kind == NodeKind::BracketGroup)) {
        return false;
    }

    // See `paren_group_may_start_cast` above.
    if (i > 0 && !paren_group_may_start_cast(p, i)) return false;
    return true;
}

// `(NAME)(v)[1]`: the operand is `(v)[1]` when NAME is a type, and the
// subscript is of the call `(NAME)(v)` when it is a function ([expr.post],
// [expr.cast]). Turns a copy of the first reading's operand into the second.
// `(NAME)(v) * x` likewise: there the operand is the ambiguity of `(v) * x`,
// and beside a function `v` is a value.
NodePtr call_at_the_base(const Node& operand, const Node& group) {
    const bool product = operand.kind == NodeKind::Ambiguous && operand.children.size() == 2
        && operand.children[1] && operand.children[1]->kind == NodeKind::BinaryOp
        && operand.children[1]->children.size() == 2 && operand.children[1]->children[0];
    NodePtr whole = deep_copy(product ? *operand.children[1] : operand);
    NodePtr* base = product ? &whole->children[0] : &whole;
    while (((*base)->kind == NodeKind::SubscriptExpr
            || (*base)->kind == NodeKind::MemberAccess
            || (*base)->kind == NodeKind::CallExpr)
           && !(*base)->children.empty() && (*base)->children[0]) {
        base = &(*base)->children[0];
    }
    if (base == &whole || (*base)->kind != NodeKind::ParenExpr
        || (*base)->children.size() != 1) return nullptr;
    auto callee = fresh(NodeKind::ParenExpr, group, group);
    callee->children.push_back(deep_copy(*group.children[0]));
    auto args = fresh(NodeKind::ArgList, **base, **base);
    args->children.push_back(std::move((*base)->children[0]));
    auto call = fresh(NodeKind::CallExpr, group, **base);
    call->children.push_back(std::move(callee));
    call->children.push_back(std::move(args));
    *base = std::move(call);
    return whole;
}

// A C-style cast to a *typedef-name* immediately applied to a primary
// expression: `(size_t)5`, `(MyAlias)x`, `(std::size_t)n`. Without
// name lookup the parser can't tell whether the NameRef inside the
// parens is a type (→ a cast of the following operand) or a value
// (→ a parenthesised value, which makes the juxtaposition ill-formed).
// `cast-builtin` only fires for keyword-spelled builtin types and
// `cast-unary-ambig` only covers the `(name) * x` / `(name) & x`
// shape, so a parenthesised NameRef followed by a *non-operator*
// primary slipped through to `paren-expr`, which lifted `(name)` into
// a ParenExpr and stranded the operand (splitting `{p, (size_t)5}`
// into three init elements, tripping CB-143/165 std repros).
//
// Both readings survive as an `Ambiguous`; the resolver
// (try_resolve_cast_ambig) collapses to the cast when the name
// resolves to a type and to the bare ParenExpr otherwise.
//
// Priority: must fire BEFORE `paren-expr`.
class CastNamedPrimaryAmbigRule : public Rule {
public:
    std::string_view name() const override {
        return "cast-named-primary-ambig";
    }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 2; }

    RuleResult apply(Node& p, std::size_t i) const override {
        if (!rule_would_match(p, i)) return {};
        const Node* lhs = peek(p, i);
        const Node* rhs = peek(p, i, 1);
        const Node& inner = *lhs->children[0];

        // Alt 1 — cast: CastExpr(NAME, operand).
        auto cast = fresh(NodeKind::CastExpr, *lhs, *rhs);
        cast->children.push_back(deep_copy(inner));
        cast->children.push_back(deep_copy(*rhs));

        // Alt 2 — value: ParenExpr(NAME). When `inner` is a value the
        // trailing primary has no valid expression reading, so this
        // branch is only ever chosen for ill-formed code; it keeps the
        // resolver's cast-vs-value machinery satisfied.
        // Not so with an operand in parentheses: `(f)(v)[1]`.
        NodePtr value = call_at_the_base(*rhs, *lhs);
        if (!value) {
            value = fresh(NodeKind::ParenExpr, *lhs, *lhs);
            value->children.push_back(deep_copy(inner));
        }

        auto rep = fresh(NodeKind::Ambiguous, *lhs, *rhs);
        rep->children.push_back(std::move(cast));
        rep->children.push_back(std::move(value));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_cast_named_primary_ambig_rule() {
    return std::make_unique<CastNamedPrimaryAmbigRule>();
}

// #916 — the CB-202 deferral above is only worth anything if the
// ParenGroup is STILL THERE when the operand's postfix chain finishes
// folding. For `.` / `->` (member-access) and `[` (subscript-expr) it
// is: both of those rules outrank `paren-expr`, so the operand is a
// complete postfix-expression before paren-expr is ever offered the
// group. `func-call` is the exception — it is registered AFTER
// `paren-expr`, and it has to be: a single-argument call `f(x)` needs
// paren-expr to lift `(x)` into the ParenExpr that func-call accepts as
// its argument tail. So in `(u64)f()` the pass order was
//
//   cast-named-primary-ambig  defers (call tail not folded yet)
//   paren-expr                lifts `(u64)` → ParenExpr   ← the theft
//   func-call                 folds `f()` → CallExpr
//
// and the cast reading was gone for good: the rule only ever matches an
// unlifted ParenGroup, so it never got its second chance. `u64 a = …`
// then lost its declarator entirely and `a` was reported undeclared.
// A builtin-spelled cast type is immune only by accident — paren-expr
// requires an *expression* inside the parens, and `(unsigned long long)`
// holds a BuiltinType.
//
// So paren-expr asks here before lifting, and this predicate answers
// for exactly the window the CB-202 guard opened: a `( Name )` in a
// cast position whose operand is an expression with an unconsumed call
// tail behind it.
//
// A deferral is only ever safe if something can CLEAR it, so the
// container test mirrors func-call's own first guard: it fires in
// sequence containers, plus a ClassBody in-class-initialiser context
// which it detects by walking back for the `=`. Requiring the `=` to
// be our IMMEDIATE left sibling is a strict subset of that walk (which
// only stops at `;` `{` `}` `,`), so whenever this returns true for a
// ClassBody, func-call is guaranteed to fire on the next scan and take
// the deferral away. Anywhere else paren-expr lifts as it always did.
bool cast_named_primary_defers_to_pending_call(const Node& p,
                                               std::size_t i) {
    const bool in_class_init =
        p.kind == NodeKind::ClassBody && i > 0
        && is_punct(peek(p, i, -1), PunctuatorId::Assign);
    if (!is_sequence_kind(p.kind) && !in_class_init) return false;
    const Node* lhs = peek(p, i);
    if (!lhs || lhs->kind != NodeKind::ParenGroup) return false;
    if (lhs->children.size() != 1 || !lhs->children[0]) return false;
    if (!is_named_type_spelling(lhs->children[0]->kind)) return false;

    // #1282 — the rule OUTRANKS paren-expr, so a group it would fold on
    // the next scan must not be lifted now. Rule-major application makes
    // that window real: the operand can finish folding later in the same
    // pass, after this position has already been offered to the rule.
    if (rule_would_match(p, i)) return true;

    const Node* rhs = peek(p, i, 1);
    if (!rhs) return false;
    const Node* after_rhs = peek(p, i, 2);

    // `(T) sizeof x`, `(P) new int(1)`: a value has no operand behind it.
    if (begins_unary_expression(*rhs)
        || (is_punct(rhs, PunctuatorId::ScopeResolution)
            && (is_kw(after_rhs, KeywordId::New) || is_kw(after_rhs, KeywordId::Operator))))
        return i == 0 || paren_group_may_start_cast(p, i);

    // `(T)int(x)`: builtin-functional-cast folds the operand (`follows_a_cast`).
    if ((rhs->kind == NodeKind::BuiltinType || rhs->kind == NodeKind::DecltypeExpr)
        && after_rhs && (after_rhs->kind == NodeKind::ParenGroup
                         || after_rhs->kind == NodeKind::ParenExpr)) {
        return i == 0 || paren_group_may_start_cast(p, i);
    }

    // `(T)vt<1 | 2>`, `(T)s.g<1 | 2>(3)`: the operand's template-id waits for
    // its arguments (angle_roles.h).
    if (is_expr_kind(rhs->kind)) {
        long at = 2;
        while (is_punct(peek(p, i, at), PunctuatorId::Dot)
               || is_punct(peek(p, i, at), PunctuatorId::Arrow)) {
            at += is_kw(peek(p, i, at + 1), KeywordId::Template) ? 3 : 2;
        }
        if (opens_list(peek(p, i, at))) return true;
    }

    // `(T)(v)[1]`, `(T)(p)->m`: the postfix-expression is folded once `(v)`
    // is a ParenExpr, which takes a pass of this very rule.
    if ((rhs->kind == NodeKind::ParenExpr || rhs->kind == NodeKind::ParenGroup)
        && rhs->children.size() == 1 && rhs->children[0]
        && is_expr_kind(rhs->children[0]->kind)
        && (is_punct(after_rhs, PunctuatorId::Dot) || is_punct(after_rhs, PunctuatorId::Arrow))
        && peek(p, i, 3) && peek(p, i, 3)->kind == NodeKind::NameRef) {
        return i == 0 || paren_group_may_start_cast(p, i);
    }
    if ((rhs->kind == NodeKind::ParenExpr || rhs->kind == NodeKind::ParenGroup)
        && rhs->children.size() == 1 && rhs->children[0]
        && is_expr_kind(rhs->children[0]->kind)
        && after_rhs && after_rhs->kind == NodeKind::BracketGroup
        && after_rhs->children.size() == 1 && after_rhs->children[0]
        && is_expr_kind(after_rhs->children[0]->kind)) {
        return i == 0 || paren_group_may_start_cast(p, i);
    }

    // #1282 — the same theft one level of NESTING deeper. A cast operand
    // is itself a cast-expression ([expr.cast]/4), so in
    // `(size_t)(unsigned)md.month()` the INNER `(unsigned)` cast cannot
    // fold until `md.month()` finishes its postfix chain (cast-builtin
    // runs the same postfix-binds-tighter guard the rule above runs for
    // `.` / `->`), and while it waits it is a bare ParenGroup holding a
    // TYPE — not an `is_expr_kind` rhs. So neither the rule nor the
    // call-tail branch below saw anything, paren-expr lifted the OUTER
    // `(size_t)` into a ParenExpr, and the outer cast reading was gone
    // for good: `return` and the rest of the expression reached the
    // lowerer as loose tokens (`unsupported statement kind: TokenKw` —
    // 46 of the 51 such Placeholders of the whole-program ladder, all in
    // std/chrono's `hash<chrono::…>::operator()` bodies).
    //
    // `paren_group_may_start_cast` already states the mirror image of this for
    // the LEFT neighbour ("a still-UNFOLDED ParenGroup … is an enclosing
    // C-style cast"); this is the right-hand half of the same rule.
    //
    // The deferral clears: the inner group is a cast type followed by an
    // expression, so cast-builtin / cast-named-primary-ambig folds it as
    // soon as that operand's postfix chain is complete, after which the
    // ordinary path here applies. Requiring the operand to be present as
    // an expression keeps declarator shapes out — `typedef int (F)(int);`
    // has `;` there (and a folded BuiltinType on the left, which
    // `paren_group_may_start_cast` already refuses).
    long operand = 1;   // `(I)(long)(I) x`
    for (const Node* g = rhs; g && g->kind == NodeKind::ParenGroup && g->children.size() == 1 && g->children[0]
             && (g->children[0]->kind == NodeKind::BuiltinType || is_named_type_spelling(g->children[0]->kind));)
        g = peek(p, i, ++operand);
    // `(I)(long)(a);`, `(I)(long)(a + b);`: a group behind the name of a builtin type is its operand.
    for (long k = 1; k <= operand; ++k) {
        const Node* const type = peek(p, i, k);
        const Node* const x = peek(p, i, k + 1);
        if (type && type->kind == NodeKind::ParenGroup && type->children.size() == 1 && type->children[0]
            && type->children[0]->kind == NodeKind::BuiltinType && type->children[0]->keyword_id != KeywordId::Auto && x
            && (x->kind == NodeKind::ParenExpr || (x->kind == NodeKind::ParenGroup && x->children.size() == 1
                                                   && x->children[0] && is_expr_kind(x->children[0]->kind))))
            return i == 0 || paren_group_may_start_cast(p, i);
    }
    if (const Node* const x = operand > 1 ? peek(p, i, operand) : nullptr;
        x && (is_expr_kind(x->kind) || begins_unary_expression(*x))) {
        return i == 0 || paren_group_may_start_cast(p, i);
    }
    // The same window when the inner cast's operand still starts with a
    // prefix operator — `(int)(u8)(int)-1`: `(int)-1` folds (the sign,
    // then cast-builtin) a pass later, and until then `(u8)` must not be
    // lifted to a value. Only a keyword-only inner type: `(int)` has no
    // value reading, so `(int)-1` is a cast and the deferral clears;
    // `(B)-1` could be a subtraction and is left as it was.
    if (rhs->kind == NodeKind::ParenGroup
        && rhs->children.size() == 1 && rhs->children[0]
        && is_pure_builtin_type_spec(*rhs->children[0])
        && !(rhs->children[0]->kind == NodeKind::BuiltinType
             && rhs->children[0]->keyword_id == KeywordId::Auto)
        && after_rhs && after_rhs->kind == NodeKind::TokenPunct
        && (after_rhs->punct_id == PunctuatorId::Minus
            || after_rhs->punct_id == PunctuatorId::Plus
            || after_rhs->punct_id == PunctuatorId::Star
            || after_rhs->punct_id == PunctuatorId::Amp
            || after_rhs->punct_id == PunctuatorId::Tilde
            || after_rhs->punct_id == PunctuatorId::LogicalNot
            || after_rhs->punct_id == PunctuatorId::PlusPlus
            || after_rhs->punct_id == PunctuatorId::MinusMinus)) {
        return i == 0 || paren_group_may_start_cast(p, i);
    }

    if (!is_expr_kind(rhs->kind)) return false;
    // Same operand exclusions the rule itself applies: `(a)(b)` is
    // call-vs-cast ambiguous and braced operands aren't cast operands.
    if (rhs->kind == NodeKind::ParenExpr
        || rhs->kind == NodeKind::InitList
        || rhs->kind == NodeKind::DesignatedInit) {
        return false;
    }
    // The pending call tail: still-raw `( … )` (empty or already
    // grouped into an ArgList) or the ParenExpr a single argument
    // becomes once paren-expr has lifted it. Both are shapes func-call
    // consumes, so the deferral is guaranteed to clear.
    if (!after_rhs
        || (after_rhs->kind != NodeKind::ParenGroup
            && after_rhs->kind != NodeKind::ParenExpr)) {
        return false;
    }
    return i == 0 || paren_group_may_start_cast(p, i);
}

// #1282 — the typedef-name half of expr-stmt's "pending C-style cast"
// guard. That guard already defers `<Expr> ;` when the preceding live
// sibling is a ParenGroup holding a KEYWORD-spelled type (`(int)`,
// `(char*)`, `(const T)`, `(T[3])`), because the operand belongs to the
// cast that is still waiting to fold. A ParenGroup holding a NAME was
// never in that list, so in
//
//     return (u64)(uint)x;
//
// the inner cast folded first (this rule, at the inner position),
// expr-stmt then ate `Ambiguous ;` as a statement, and the outer
// `(u64)` — now followed by an ExprStmt, not an expression — was lifted
// by paren-expr and lost its cast reading for good. The `return`
// keyword and the rest of the line reached the lowerer as loose tokens
// (`unsupported statement kind: TokenKw`): 46 of the 51 such
// Placeholders on the whole-program ladder, every one of them in
// std/chrono's `hash<chrono::…>::operator()` bodies.
//
// A NAME in parens is not self-evidently a cast type the way `(int)` is
// — `while (c) x;` puts exactly this shape in front of a statement — so
// the answer is gated on the POSITION: the same `paren_group_may_start_cast`
// table the rule itself uses, which admits only a statement/expression
// start, an operator or separator punctuator, and the handful of
// keywords a cast may follow (`return`, `throw`, …). A control-flow
// keyword's condition parens are refused there, so the braceless-body
// statement after them is left alone.
bool cast_named_primary_group_in_cast_position(const Node& p,
                                               std::size_t i) {
    const Node* g = peek(p, i);
    if (!g || g->kind != NodeKind::ParenGroup) return false;
    if (g->children.size() != 1 || !g->children[0]) return false;
    if (!is_named_type_spelling(g->children[0]->kind)) return false;
    return i == 0 || paren_group_may_start_cast(p, i);
}
