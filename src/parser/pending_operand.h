// The list of a template-id waits until the rules have made one node of each
// argument, `f<c ? 1 : 2>(3)` for a pass or two. What stands around it must
// wait with it; `closes_list` / `opens_list` (angle_roles.h) say where such a
// list still is.
#pragma once

#include "parser/rule_helpers.h"

#include <algorithm>

namespace rules {

// Is `n` a template-id of a variable template or a concept, `v<int>`,
// `n::v<int>`: an operand, though its kind is also one of a type?
inline bool is_variable_template_id(const Node* n) {
    if (n && n->kind == NodeKind::QualifiedName && !n->children.empty())
        n = n->children.back().get();
    return n && n->kind == NodeKind::TemplateId && n->names_variable_template;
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
    const Node* t = peek(p, i);
    if (!t) return false;
    if (t->kind == NodeKind::QualifiedName) {
        if (std::none_of(t->children.begin(), t->children.end(), [](const NodePtr& c) {
                return c && c->kind == NodeKind::TemplateId;
            })) return false;
    } else if (t->kind != NodeKind::TemplateId) {
        return false;
    }
    if (!type_starts_statement(p, i)) return false;
    if (declares_range_variable(p, i)) return true;
    if (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody
        || p.kind == NodeKind::ClassBody) {
        return true;
    }
    // In a `for` / `if` / `switch` header only the init-statement
    // declares; the condition and the increment follow a `;` too.
    if (p.kind == NodeKind::ParenGroup
        && (!is_statement_header(p) || peek_prev_alive(p, i))) {
        return false;
    }
    if (p.kind != NodeKind::Block && p.kind != NodeKind::ParenGroup) {
        return false;
    }
    const Node* name = peek(p, i, 2);
    return is_punct(peek(p, i, 1), op)
        && name && name->kind == NodeKind::NameRef
        && is_punct(peek(p, i, 3), PunctuatorId::Assign);
}

}  // namespace rules
