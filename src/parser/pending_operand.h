// The list of a template-id waits until the rules have made one node of each
// argument, `f<c ? 1 : 2>(3)` for a pass or two. What stands around it must
// wait with it; `closes_list` / `opens_list` (angle_roles.h) say where such a
// list still is.
#pragma once

#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"

#include <algorithm>

namespace rules {

// Is `n` a template-id of a variable template, a function template or a
// concept, `v<int>`, `n::v<int>`: an operand, though its kind is also one of
// a type?
inline bool is_value_template_id(const Node* n) {
    if (n && n->kind == NodeKind::QualifiedName && !n->children.empty())
        n = n->children.back().get();
    return n && n->kind == NodeKind::TemplateId && n->names_value_template;
}

// Is the expression at `i` only the tail of an operand whose template-id
// still waits for its arguments? The `(3)` of `f<c ? 1 : 2>(3)`, the `v` of
// `B<c ? 1 : 2>::v`, the `m` of `B<c ? 1 : 2>{}.m`.
inline bool operand_waits_for_list(const Node& p, std::size_t i) {
    if (i == 0) return false;
    long off = -1;
    const Node* before = peek(p, i, off);
    // `B<1 | 2>()(5)(6)`
    if (const Node* self = peek(p, i); self && self->kind == NodeKind::ParenExpr)
        while (before && (before->kind == NodeKind::ParenGroup
                          || before->kind == NodeKind::ParenExpr
                          || before->kind == NodeKind::BracketGroup)) before = peek(p, i, --off);
    if (closes_list(before)) return true;
    if (off != -1) return false;
    // `B<1 | 2>::T x = 5;`, `B<1 | 2>::T* p = q;`: a declarator behind such a
    // name.
    while (is_punct(before, PunctuatorId::Star) || is_punct(before, PunctuatorId::Amp)
           || is_punct(before, PunctuatorId::LogicalAnd) || is_kw(before, KeywordId::Const))
        before = peek(p, i, --off);
    if (closes_list(before)) return true;
    // Only a list counts here: in `a->b && c[0]` the `c` is no declarator.
    if (before && before->kind == NodeKind::NameRef) {
        const std::size_t type = index_alive_offset(p, i, off);
        return closes_list(peek(p, type, -1)) || continues_raw_template_id(p, type);
    }
    if (off != -1) return false;
    if (continues_raw_template_id(p, i)) return true;
    if (!is_punct(before, PunctuatorId::Dot) && !is_punct(before, PunctuatorId::Arrow))
        return false;
    const Node* object = peek(p, i, -2);   // none in `{.a = 1, .b = 2}`
    return object && !is_punct(object, PunctuatorId::Comma);
}

// Does the operand in front of `after` go on: `delete q<1 | 2>()`,
// `co_await s.g<1 | 2>(3)`? Every postfix operator binds tighter than a
// prefix one.
inline bool operand_goes_on(const Node* after) {
    if (!after) return false;
    if (after->kind == NodeKind::ParenGroup || after->kind == NodeKind::ParenExpr
        || after->kind == NodeKind::BracketGroup) return true;
    return opens_list(after) || is_punct(after, PunctuatorId::Dot)
        || is_punct(after, PunctuatorId::Arrow)
        || is_punct(after, PunctuatorId::ScopeResolution);
}

// The same of an assignment-expression, the operand of `throw` and
// `co_yield`: `throw 1 + f<1 | 2>(3)`.
inline bool assignment_expression_goes_on(const Node* after) {
    return operand_goes_on(after) || infix_precedence(after) > 0
        || is_punct(after, PunctuatorId::Question);
}

// Does a list still wait to be folded before the comma on the left of
// `p.children[i]`, in the same statement? `B<1 | 2> a[2], *p = a;`: what
// stands behind the comma is a declarator as soon as `B<1 | 2>` is a type.
inline bool follows_comma_after_raw_list(const Node& p, std::size_t i) {
    if (!is_punct(peek(p, i, -1), PunctuatorId::Comma)) return false;
    for (std::size_t k = i; k-- > 0;) {
        const Node* c = p.children[k].get();
        if (is_punct(c, PunctuatorId::Semicolon)) return false;
        if (closes_list(c)) return true;
    }
    return false;
}

// Does an operand whose list still waits end on the left of `i`, so that the
// operator at `i` is no prefix one: `vt<1 | 4> + 1`, `B<1 | 2>::sv[2] * 2`?
inline bool follows_operand_with_raw_list(const Node& p, std::size_t i) {
    if (i == 0) return false;
    long off = -1;
    const Node* n = peek(p, i, off);
    while (n && (n->kind == NodeKind::ParenGroup || n->kind == NodeKind::ParenExpr
                 || n->kind == NodeKind::BracketGroup || n->kind == NodeKind::Block
                 || n->kind == NodeKind::InitList)) n = peek(p, i, --off);
    if (closes_list(n)) return true;
    // `requires { … } + 1`, `requires (T t) { … } - 1`: the
    // requires-expression is not folded yet.
    if (off != -1 && is_kw(n, KeywordId::Requires)) return true;
    return n && n->kind == NodeKind::NameRef
        && operand_waits_for_list(p, index_alive_offset(p, i, off));
}

// `(*f)(int)` or `(*a)[3]` at `name` nodes behind `i`, as in `B<1 | 2>* (*f)(int) = g;`.
inline bool is_grouped_declarator(const Node& p, std::size_t i, long name) {
    const Node* const group = peek(p, i, name);
    const Node* const behind = peek(p, i, name + 1);
    if (!group || group->kind != NodeKind::ParenGroup || !behind
        || (behind->kind != NodeKind::ParenGroup && behind->kind != NodeKind::BracketGroup)) return false;
    const Node* const first = peek(*group, 0);
    return is_punct(first, PunctuatorId::Star) || is_punct(first, PunctuatorId::Amp)
        || (first && first->kind == NodeKind::UnaryOp && first->punct_id == PunctuatorId::Star);
}

// #2975 — `Fn<S()>* p = &f;`. A template-id whose argument is a
// niladic function type spelled with a NAME head (`S()`) only
// becomes a TemplateId in the fixpoint (the skeleton's `func-type-
// template-arg` declines a name head: `Tmpl<f()>` may be a call), so
// the skeleton composer, which folds `Fn<S>* p;` / `Fn<int()>* p;`,
// never saw it, and this late twin refuses every expression-capable
// head — a TemplateId may be a VARIABLE template (`vt<f()> * k;` is
// a product, and lookup alone tells `f()` from `S()`). So the late
// twin takes the head only where no expression can stand:
//  * at the start of a declaration at namespace or class scope,
//    where no expression statement exists at all;
//  * at the start of a block statement or of a header's init-
//    statement, only when the declarator name is followed by `=`:
//    `vt<f()> * k = 5` would assign to the prvalue product, which is
//    ill-formed, while `vt<f()> * k;` and `vt<f()> * k, x = 5;` are
//    valid expression statements and stay products (the block-scope
//    `Fn<S()>* p;` without an initializer is left unfolded).
// The composer's own declarator guards still run in
// `PointerTypeRule::apply`.
//
// The same holds of a name qualified by such a template-id
// (`B<1 | 2>::T* p = q;`), and of `&` and `&&`.
inline bool late_template_id_starts_declaration(const Node& p, std::size_t i, PunctuatorId op) {
    if (!names_with_template_id(peek(p, i))) return false;
    // `typename B<N - 1>::T* p;`: the keyword says that it is a type. `T* (p) = &x;` declares too, but as the product
    // that the declarations of the names settle.
    if (is_kw(peek(p, i, -1), KeywordId::Typename)) {
        const Node* const operand = peek(p, i, 2);
        return is_punct(peek(p, i, 1), op) && !(operand && operand->kind == NodeKind::ParenExpr);
    }
    if (!type_starts_statement(p, i)) return false;
    if (declares_range_variable(p, i)) return true;
    if (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody
        || p.kind == NodeKind::ClassBody) {
        return true;
    }
    // The increment of a `for` follows a `;` too, but assigns to no product either.
    if (p.kind != NodeKind::Block && !begins_declaring_slot(p, i)) return false;
    const long name = behind_ptr_operators(p, i, 2);   // `B<1 | 2>** pp = &p;`
    const Node* const declared = peek(p, i, name);
    if (!is_punct(peek(p, i, 1), op) || !declared) return false;
    const bool grouped = is_grouped_declarator(p, i, name);
    if (!grouped && declared->kind != NodeKind::NameRef) return false;
    long behind = name + 1;
    while (peek(p, i, behind) && (peek(p, i, behind)->kind == NodeKind::BracketGroup
                                  || (grouped && peek(p, i, behind)->kind == NodeKind::ParenGroup))) ++behind;   // `B<1 | 2>* p[2] = {…};`
    if (is_punct(peek(p, i, behind), PunctuatorId::Assign)) return true;
    // `B<1 | 2>* p;`, `B<1 | 2>& r{b};`: a class template by its declaration, no variable template. The value of a
    // member, `B<1 | 2>::v * k;`, may be multiplied, though to no effect.
    const Node& type = *p.children[i];
    const Node* const next = peek(p, i, behind);
    // `B<1 | 2>::v * K{2}`: made a declaration, too; `parser_rescue` asks what `v` is.
    if (type.kind == NodeKind::QualifiedName && op == PunctuatorId::Star && behind == name + 1) {
        const Node* const end = peek(p, i, behind + 1);
        return next && (next->kind == NodeKind::Block || next->kind == NodeKind::InitList)
            && (!end || is_punct(end, PunctuatorId::Semicolon) || is_punct(end, PunctuatorId::Comma));
    }
    if (p.kind != NodeKind::Block || type.kind != NodeKind::TemplateId || is_value_template_id(&type)) return false;
    return is_punct(next, PunctuatorId::Semicolon) || is_punct(next, PunctuatorId::Comma)
        || (next && (behind == name + 1 || grouped) && (next->kind == NodeKind::Block || next->kind == NodeKind::InitList
                                           || next->kind == NodeKind::ParenGroup || next->kind == NodeKind::ParenExpr));
}

// Does an operator follow what the ptr-operator at `i` stands before, as in `B<N - 1>::v * *q > 2` and
// `B<N - 1>::v && *f(q) ? 1 : 2`? Behind a declarator there is none. The operator of the operand has to be made before
// the one that follows, which would take `q > 2`.
inline bool operand_of_ptr_operator_is_no_declarator(const Node& p, std::size_t i) {
    long k = 1;
    const auto is_group = [&](long at) {
        const Node* const n = peek(p, i, at);
        return n && (n->kind == NodeKind::ParenGroup || n->kind == NodeKind::ParenExpr || n->kind == NodeKind::BracketGroup);
    };
    while (is_punct(peek(p, i, k), PunctuatorId::Star) || is_punct(peek(p, i, k), PunctuatorId::Amp)
           || is_punct(peek(p, i, k), PunctuatorId::LogicalAnd) || is_kw(peek(p, i, k), KeywordId::Const)
           || is_kw(peek(p, i, k), KeywordId::Volatile)) ++k;
    while (is_punct(peek(p, i, k + 1), PunctuatorId::ScopeResolution)) k += 2;   // `*ns::q > 2`
    const Node* const operand = peek(p, i, k);
    if (!operand || operand->kind == NodeKind::TokenPunct) return false;
    if (operand->kind != NodeKind::NameRef && !is_group(k)) return is_expr_kind(operand->kind);
    const bool grouped = is_group(k) || is_group(k + 1);
    do ++k; while (is_group(k));
    const Node* const next = peek(p, i, k);
    if (!next || next->kind != NodeKind::TokenPunct) return false;
    switch (next->punct_id) {
    case PunctuatorId::Assign: case PunctuatorId::Comma: case PunctuatorId::Semicolon: case PunctuatorId::Colon:
    case PunctuatorId::Ellipsis:
        return false;
    case PunctuatorId::Amp: case PunctuatorId::LogicalAnd: {   // `B<N - 1>::T** f() &;`
        const Node* const behind = grouped ? peek(p, i, k + 1) : next;
        return behind && !is_punct(behind, PunctuatorId::Semicolon) && !is_punct(behind, PunctuatorId::Assign)
            && behind->kind != NodeKind::Block && behind->kind != NodeKind::TokenKw;
    }
    default:
        return true;
    }
}

// Is the ptr-operator at `i` the second one, or a later one, of a declarator whose type is still to be composed, as in
// `B<N - 1>::T** pp = &p;`, or may it be, because the list `<N - 1>` waits?
inline bool follows_ptr_operator_of_late_type(const Node& p, std::size_t i) {
    if (operand_of_ptr_operator_is_no_declarator(p, i)) return false;
    std::size_t at = i;
    std::size_t first = i;
    for (;;) {
        at = index_alive_offset(p, at, -1);
        if (at == static_cast<std::size_t>(-1)) return false;
        const Node* const n = p.children[at].get();
        if (is_punct(n, PunctuatorId::Star) || is_punct(n, PunctuatorId::Amp) || is_punct(n, PunctuatorId::LogicalAnd))
            first = at;
        else if (!is_kw(n, KeywordId::Const) && !is_kw(n, KeywordId::Volatile))
            break;
    }
    if (first == i) return false;
    const Node& type = *p.children[at];
    if (is_punct(&type, PunctuatorId::Greater)) {
        const angle::Enclosing open = angle::find_enclosing_angle(p, at, angle::kBackFuncCallDeclarator);
        return closes_list(&type) || (open.found && angle::proven_argument_list(p, open.lt_idx));
    }
    return closes_list(&type) || (type.kind == NodeKind::NameRef && operand_waits_for_list(p, at))
        || late_template_id_starts_declaration(p, at, p.children[first]->punct_id);
}

// Is `i` the name that `B<N - 1>::T* f(T& t);` declares, whose type is still to be composed?
inline bool declared_with_late_template_id(const Node& p, std::size_t i) {
    std::size_t at = i;
    PunctuatorId op = PunctuatorId::Invalid;
    for (;;) {
        at = index_alive_offset(p, at, -1);
        if (at == static_cast<std::size_t>(-1)) return false;
        const Node* const n = p.children[at].get();
        if (is_punct(n, PunctuatorId::Star) || is_punct(n, PunctuatorId::Amp) || is_punct(n, PunctuatorId::LogicalAnd))
            op = n->punct_id;
        else if (!is_kw(n, KeywordId::Const) && !is_kw(n, KeywordId::Volatile))
            break;
    }
    if (op == PunctuatorId::Invalid) return false;
    const Node& type = *p.children[at];
    if (type.kind == NodeKind::QualifiedType && type.children.size() == 1)
        return names_with_template_id(type.children[0].get());
    return names_with_template_id(&type)
        && (is_kw(peek(p, at, -1), KeywordId::Typename) || late_template_id_starts_declaration(p, at, op));
}

}  // namespace rules
