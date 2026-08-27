#pragma once

// One shared syntactic value-category classifier for call arguments.
//
// Several callers need the same answer to "is this argument expression
// an lvalue?" and used to keep private copies that drifted apart:
//   * `deduce.cpp`   — feeds forwarding-reference deduction
//                      ([temp.deduct.call]/3: an lvalue argument makes
//                      `T&&` deduce `T = U&`).
//   * `overload.cpp` — feeds the reference-binding tie-break
//                      ([over.ics.rank]).
//   * `lower_class_init.cpp` — feeds the IR ctor picker's copy-vs-move
//                      choice; its private copy lacked the CallExpr and
//                      cast cases, so `S a(get());` with `S& get()` ran
//                      the move ctor (#526).
//   * `callable_select.cpp` — feeds the IR method re-pick scorer's
//                      value-category rank and its `T&&`-vs-lvalue
//                      reject (#541 review).
//   * `intrinsics.cpp` — feeds `decltype((expr))` argument
//                      normalisation for the type-trait intrinsics:
//                      [dcl.type.decltype]/4 wraps the inferred type
//                      in `T&` exactly when the parenthesised operand
//                      is an lvalue. Its private copy knew only the
//                      named-source shapes, so `decltype((N::v))` and
//                      `decltype((static_cast<int&>(x)))` answered
//                      `int` (#527).
// The copies disagreeing is a real bug source: overload.cpp had grown
// the `CallExpr` (CB-72) and `NamedCast`/`CastExpr` (#404) cases while
// deduce.cpp had not, so call-site ranking and deduction classified the
// same argument differently (#347).
//
// Deliberately NOT merged in: `resolve_auto.cpp`'s narrower classifier
// (`is_lvalue_expr`). It answers a different question —
// `decltype(auto)` category preservation — and stays conservative on
// purpose. The boundary is "deduction of a declared type"
// (resolve_auto, narrow) vs "the value category of an argument or
// operand expression" (this header). #527 closed every OTHER copy;
// this one is the documented exception.
//
// #765 update: that classifier has since grown the CAST shapes, which
// this comment used to say would move a committed resolved-ast golden
// — it does not (the full unit suite is green with them). It had to:
// `decltype(auto) f() { return static_cast<T&&>(t); }`, the return of
// every perfect-forwarding wrapper, deduced a BY-VALUE type and the
// caller then read the address bits as the value. resolve_auto also
// grew the XVALUE leg that this header still does not model — it
// distinguishes lvalue from "everything else", while
// [dcl.type.decltype]/1 needs all three categories to pick between
// `T&`, `T&&` and `T`. Merging the two would therefore mean teaching
// THIS classifier about xvalues first; until then they stay separate.
//
// This is a *syntactic* approximation, not a full [basic.lval]
// implementation: it answers "lvalue" only for shapes it can pin, and
// falls back to prvalue when a callee is unresolved. Silence is not
// validity — see the CLAUDE.md diagnostics note.

#include "parser/ast.h"
#include "semantics/declaration.h"

#include <functional>

namespace value_category {

// #793 — optional alias-template reducer.
//
// The const half of the classifier reads cv-qualification straight
// off a type NODE, which works only while the const is spelled
// where the walk looks. It is not, for the single most important
// case: `std::move`'s instantiated return type is
//
//     ReferenceType(&&) -> TemplateId remove_reference_t<
//                              ReferenceType(&) -> QualifiedType const -> S >
//
// The const sits inside the alias's ARGUMENT, so the walk lands on
// an opaque TemplateId and answers "not known to be const" — and
// the IR ctor picker then moved out of a const object.
//
// Reducing that TemplateId needs the SymbolTable (the alias body,
// the matching partial specialization, its member typedef), which a
// header-only classifier cannot have. So the caller supplies the
// engine instead of the classifier growing a private copy of it:
// `Lowerer::ctor_pick_arg_type` passes
// `try_reduce_alias_template_id` (instantiate.h), the same
// reduction the canonical-name hook uses. Callers with no
// SymbolTable pass nothing and get exactly the previous answers.
//
// Returning a null NodePtr means "cannot reduce" — never a guess.
using AliasReducer = std::function<NodePtr(const Node&)>;

// Return the return-type slot of a function declaration node, peeling a
// `DeclModifierList` wrapper (`constexpr`/`static` etc. ride on the
// modifier list, not the FuncDef — see the `constexpr` landmine in
// CLAUDE.md). Returns null when `fa` is not a function shape.
inline const Node* func_return_slot(const Node& fa) {
    if ((fa.kind == NodeKind::FuncDef || fa.kind == NodeKind::FuncDecl)
        && !fa.children.empty()) {
        return fa.children[0].get();
    }
    if (fa.kind == NodeKind::DeclModifierList
        && !fa.children.empty()
        && fa.children.back()) {
        const Node& inner = *fa.children.back();
        if ((inner.kind == NodeKind::FuncDef
              || inner.kind == NodeKind::FuncDecl)
            && !inner.children.empty()) {
            return inner.children[0].get();
        }
    }
    return nullptr;
}

// True iff `t` is an lvalue-reference type node (`T&`, not `T&&`).
// The parser folds the written punctuator into `punct_id`, so `&&`
// reads back as `LogicalAnd`; a synthesised ReferenceType carrying no
// `punct_id` answers false rather than guessing.
inline bool is_lvalue_ref_type(const Node* t) {
    return t != nullptr
        && t->kind == NodeKind::ReferenceType
        && t->punct_id == PunctuatorId::Amp;
}

// True iff the type node `t` denotes a `const`-qualified type at the
// top level. One leading ReferenceType is peeled first — the const in
// `const S&&` sits on the REFERRED-TO type, which is exactly the
// qualification [dcl.init.ref] compares against a reference parameter.
// Nested QualifiedType wrappers (`const volatile S`) are walked.
inline bool is_const_qualified_type(const Node* t,
                                    const AliasReducer& reduce) {
    if (t && t->kind == NodeKind::ReferenceType) {
        t = t->children.empty() ? nullptr : t->children[0].get();
    }
    while (t && t->kind == NodeKind::QualifiedType) {
        if (t->keyword_id == KeywordId::Const) return true;
        t = t->children.empty() ? nullptr : t->children[0].get();
    }
    // #793 — the referent may still be an unreduced alias-template
    // TemplateId (`remove_reference_t<const S&>`). Ask the caller's
    // reducer once; the engine commits only on a FULLY reduced
    // shape, so the result is a concrete type node and one hop is
    // enough — the recursive call therefore passes no reducer,
    // which also makes non-termination impossible.
    if (t && t->kind == NodeKind::TemplateId && reduce) {
        if (NodePtr reduced = reduce(*t)) {
            return is_const_qualified_type(reduced.get(), AliasReducer{});
        }
    }
    return false;
}

inline bool is_const_qualified_type(const Node* t) {
    return is_const_qualified_type(t, AliasReducer{});
}

// True iff the expression `e` is known to have a `const`-qualified
// type, judged syntactically from the shapes that carry a readable
// type node. Used to answer the reference-binding half of
// [dcl.init.ref]/5: an rvalue-reference parameter (`S&&`) binds only a
// NON-const rvalue, so `static_cast<const S&&>(x)` — and `std::move`
// of a const object, whose instantiated return type spells the same
// thing — must fall back to the `const S&` copy constructor (#648).
//
// Same contract as `is_lvalue_expr_shape`: it answers true only for
// shapes it can pin, and false ("not known to be const") otherwise.
inline bool is_const_qualified_expr_shape(const Node& e,
                                          const AliasReducer& reduce) {
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return !e.children.empty() && e.children[0]
                && is_const_qualified_expr_shape(*e.children[0], reduce);
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            // Both node kinds keep the target type in `children[0]`.
            return !e.children.empty()
                && is_const_qualified_type(e.children[0].get(), reduce);
        case NodeKind::CallExpr: {
            // Read the const off the callee's declared return type,
            // the same pin `is_lvalue_expr_shape` uses for the
            // value-category half.
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children[0]) {
                d = e.children[0]->resolved_decl;
            }
            if (!d || !d->ast_node) return false;
            return is_const_qualified_type(func_return_slot(*d->ast_node),
                                           reduce);
        }
        default:
            return false;
    }
}

inline bool is_const_qualified_expr_shape(const Node& e) {
    return is_const_qualified_expr_shape(e, AliasReducer{});
}

// True iff the expression `e` is an lvalue, judged syntactically.
//
// Named sources (NameRef, member-access, subscript, `*p`, prefix
// `++`/`--`, parens around an lvalue) are lvalues. A call is an lvalue
// iff its callee's declared return type is an lvalue reference
// ([expr.call]/14). A cast is an lvalue iff its target type is an
// lvalue reference ([expr.static.cast]/1), so `static_cast<T&>(x)` is
// an lvalue while `static_cast<T&&>(x)` stays an xvalue. Everything
// else (literals, BinaryOp, prvalue calls) is a prvalue.
inline bool is_lvalue_expr_shape(const Node& e) {
    switch (e.kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::SubscriptExpr:
        case NodeKind::ThisExpr:
        case NodeKind::MemberAccess:
            return true;
        case NodeKind::UnaryOp:
            if (e.punct_id == PunctuatorId::Star) return true;
            if (e.punct_id == PunctuatorId::PlusPlus
                || e.punct_id == PunctuatorId::MinusMinus) return true;
            return false;
        case NodeKind::ParenExpr:
            return !e.children.empty() && e.children[0]
                && is_lvalue_expr_shape(*e.children[0]);
        case NodeKind::CallExpr: {
            // The call node itself is usually pinned; when it is not,
            // fall back to the callee child, and through a member-access
            // callee to its member name. An unresolved callee keeps the
            // historical prvalue answer.
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children[0]) {
                d = e.children[0]->resolved_decl;
                if (!d
                    && e.children[0]->kind == NodeKind::MemberAccess
                    && e.children[0]->children.size() == 2
                    && e.children[0]->children[1]) {
                    d = e.children[0]->children[1]->resolved_decl;
                }
            }
            if (!d || !d->ast_node) return false;
            return is_lvalue_ref_type(func_return_slot(*d->ast_node));
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            // Both node kinds keep the target type in `children[0]`.
            return !e.children.empty()
                && is_lvalue_ref_type(e.children[0].get());
        case NodeKind::TernaryExpr:
            // [expr.cond]/4 — a conditional whose two RESULT arms are
            // both lvalues of the same type is itself an lvalue; one
            // prvalue arm makes the whole thing a prvalue. Children are
            // (cond, then, else). Without this arm `sink(c ? a : b)` at
            // a by-value class parameter classified as a prvalue and
            // picked the MOVE constructor, emptying the caller's `a`
            // (#965).
            return e.children.size() >= 3 && e.children[1] && e.children[2]
                && is_lvalue_expr_shape(*e.children[1])
                && is_lvalue_expr_shape(*e.children[2]);
        case NodeKind::CommaExpr:
            // [expr.comma]/1 — the result IS the right operand, value
            // category included, so `sink((b, a))` copies from the
            // lvalue `a`.
            return !e.children.empty() && e.children.back()
                && is_lvalue_expr_shape(*e.children.back());
        default:
            return false;
    }
}

}  // namespace value_category
