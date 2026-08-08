#pragma once

// Shared AST-shape lvalue classification.
//
// Two callers need the *same* answer to "is this argument expression an
// lvalue?": `overload.cpp` (reference-binding tie-break, [over.ics.rank])
// and `deduce.cpp` (forwarding-reference deduction, [temp.deduct.call]/3).
// They used to keep independent copies, and the copies drifted — the
// overload copy learned about call results and casts (#404) while the
// deduce copy still answered "prvalue" for both, so `f(g())` with
// `int& g()` deduced `T = int` instead of `T = int&` (#347). One
// definition, one answer.
//
// This is deliberately NOT shared with `resolve_auto.cpp`'s
// `is_lvalue_expr`: that one drives `decltype(auto)` deduction and
// answers a narrower question (see its comment there).

#include "parser/ast.h"
#include "semantics/declaration.h"

// True when `e` is an lvalue by AST shape. Any obviously-named source
// (NameRef, member-access, subscript, `*p`, prefix `++`/`--`, parens
// around an lvalue) is an lvalue; a call is an lvalue exactly when the
// callee returns `T&`; a cast is an lvalue exactly when its target type
// is `T&`. Everything else (literals, BinaryOp, unresolved calls, …) is
// reported as a prvalue.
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
            return !e.children.empty() && is_lvalue_expr_shape(*e.children[0]);
        case NodeKind::CallExpr: {
            // A function call expression is an lvalue iff the function's
            // return type is an lvalue-reference type ([basic.lval]).
            // Probe the resolved declaration's return-type slot; if the
            // first child is `ReferenceType` with `punct_id ==
            // Amp` (lvalue ref, not rvalue ref `&&` / LogicalAnd), the
            // call is an lvalue. Falls back to prvalue when the callee
            // isn't yet resolved (matches the prior behaviour). CB-72
            // residual: a chained `cref(t.get())` where `get` returns
            // `T&` needs lvalue category so the sibling
            // `cref(const T&&) = delete` overload's reference-binding
            // penalty kicks in and `cref(const T&)` wins unambiguously.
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
            const Node& fa = *d->ast_node;
            const Node* ret_slot = nullptr;
            if ((fa.kind == NodeKind::FuncDef
                  || fa.kind == NodeKind::FuncDecl)
                && !fa.children.empty()) {
                ret_slot = fa.children[0].get();
            } else if (fa.kind == NodeKind::DeclModifierList
                        && !fa.children.empty()
                        && fa.children.back()) {
                const Node& inner = *fa.children.back();
                if ((inner.kind == NodeKind::FuncDef
                      || inner.kind == NodeKind::FuncDecl)
                    && !inner.children.empty()) {
                    ret_slot = inner.children[0].get();
                }
            }
            if (!ret_slot) return false;
            return ret_slot->kind == NodeKind::ReferenceType
                && ret_slot->punct_id == PunctuatorId::Amp;
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            // A cast is an lvalue exactly when its target type is an
            // lvalue reference ([expr.static.cast]/1): `static_cast<T&>(x)`
            // is an lvalue, `static_cast<T&&>(x)` an xvalue and
            // `static_cast<T>(x)` a prvalue. Without this the ranking saw
            // every cast as a prvalue, so `g(T&&)` beat `g(T&)` for a
            // `static_cast<T&>(x)` argument (#404). Both node kinds keep
            // the target type in `children[0]`. The parser folds the
            // written punctuator into `punct_id`, so `&&` reads back as
            // `LogicalAnd`; a synthesised ReferenceType with no `punct_id`
            // answers "not an lvalue ref" and keeps the prior prvalue
            // answer rather than guessing.
            return !e.children.empty() && e.children[0]
                && e.children[0]->kind == NodeKind::ReferenceType
                && e.children[0]->punct_id == PunctuatorId::Amp;
        }
        default:
            return false;
    }
}
