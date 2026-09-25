#pragma once

// Named tests over `Scope::kind`, shared by every pass that asks the
// same structural questions of the scope tree.
//
// #1052 D8 — the vocabulary existed in exactly ONE module
// (`bind_capture_types.cpp`, which named `decl_is_function_local` /
// `decl_is_class_member`) while `lookup.cpp` hand-wrote the equivalent
// tests eight times inline, each shaped for its local control flow.
// That is the weakest form of the "one predicate, N copies" family:
// the copies did not disagree, they simply had no shared name, so a
// change to what counts as (say) "namespace-like" had to be found by
// grepping `ScopeKind::` rather than by following a caller list.
//
// These are deliberately thin and total (a null scope answers false),
// because that is what the inline copies were: every one of them
// guarded on the pointer before reading `kind`.

#include "semantics/scope.h"

namespace scope_pred {

// A class body (`ScopeKind::Class`). For a class TEMPLATE this is the
// child of the TemplateParams wrapper, not the wrapper itself — see
// `class_body_of_template_params`.
inline bool is_class(const Scope* s) {
    return s && s->kind == ScopeKind::Class;
}

// The wrapper scope holding a template's parameters. `introduced_scope`
// of a class template names THIS, which is why lookup has to step
// through it to reach the members.
inline bool is_template_params(const Scope* s) {
    return s && s->kind == ScopeKind::TemplateParams;
}

// A scope whose names are reachable by qualification from anywhere:
// the global scope or a namespace. Used as the stop condition of an
// outward walk ("we left every function body without finding one").
inline bool is_namespace_like(const Scope* s) {
    return s && (s->kind == ScopeKind::Namespace
                 || s->kind == ScopeKind::Global);
}

// A scope that only exists while we stand lexically inside a function:
// its parameter scope or one of its block scopes.
inline bool is_function_local(const Scope* s) {
    return s && (s->kind == ScopeKind::Function
                 || s->kind == ScopeKind::Block);
}

// The class body parked under a TemplateParams wrapper, or null when
// `s` is not a wrapper (or has no class child). Lookup needs this in
// three places: a TemplateId's pinned decl is typically the PRIMARY
// template, whose `introduced_scope` is the wrapper holding only the
// template parameters — the members live one level down (#543).
inline Scope* class_body_of_template_params(Scope* s) {
    if (!is_template_params(s)) return nullptr;
    for (Scope* c : s->children) {
        if (is_class(c)) return c;
    }
    return nullptr;
}

inline const Scope* class_body_of_template_params(const Scope* s) {
    if (!is_template_params(s)) return nullptr;
    for (const Scope* c : s->children) {
        if (is_class(c)) return c;
    }
    return nullptr;
}

// Does a using-directive sit on the scope chain from `s` out to the
// global scope? An unqualified lookup from such a scope reaches names
// through `lookup.cpp`'s `walk_chain` using-directive union, which is
// known-wrong in two ways ([namespace.udir]/2): it unions the nominated
// namespace's DIRECT names only (not transitively through that
// namespace's own directives), and it merges them AT the directive's
// scope instead of in the nearest enclosing namespace that contains both
// the directive and the nominated namespace. So from such a scope a
// lookup can MISS a name that is visible and FIND one that is hidden.
// A one-sided diagnostic that turns a lookup answer into "the program is
// ill-formed" must decline there (c4 round 2). A directive anywhere on
// the chain counts, whatever its point of declaration: the question is
// only whether the answer can be trusted.
inline bool using_directive_on_chain(const Scope* s) {
    for (; s; s = s->parent) {
        if (!s->using_directives.empty()) return true;
    }
    return false;
}

}  // namespace scope_pred
