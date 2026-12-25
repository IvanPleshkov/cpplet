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

#include "semantics/declaration.h"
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

// #1910 — a MEMBER class of a concrete class, named by identity: a class
// Declaration (its scope round-trips through `owning_decl`, which an
// enumeration's `ScopeKind::Class` scope does not) owned by a class
// whose every enclosing class up to a namespace is concrete — no
// template primary, no dependent class, no template-parameter scope on
// the way. Such a class is ONE entity wherever its name is carried: a
// bare `Q` the resolver pinned at `G::Q` where it was written (a member
// function's declared return type, handed to a use site as written by
// `infer_type` and `auto`) names `G::Q`, while the same text looked up
// again from the use site finds nothing or a namespace-scope `::Q`.
// A member of a class-template PATTERN is per instance, and stays with
// the by-name walk that re-binds it to the instance's copy.
inline bool is_concrete_member_class(const Declaration* d) {
    if (!d || d->kind != DeclKind::Type || d->is_template || d->is_dependent
        || !is_class(d->introduced_scope)
        || d->introduced_scope->owning_decl != d
        || !is_class(d->owning_scope)) {
        return false;
    }
    for (const Scope* s = d->owning_scope; s; s = s->parent) {
        if (is_namespace_like(s)) return true;
        if (!is_class(s) || !s->owning_decl || s->owning_decl->is_template
            || s->owning_decl->is_dependent) {
            return false;
        }
    }
    return false;
}

// Is the declaration a name has (null: none yet) a class or an enumeration, no
// template? Such a name is the end of a chain of aliases. It may have come with
// a template argument, and the scope it now stands in have an alias of the same
// text: `size_type` in the members of `V<size_type>` ([basic.lookup.unqual]).
inline bool is_class_or_enum(const Declaration* d) {
    return d && d->kind == DeclKind::Type && !d->is_template && d->ast_node
        && (d->ast_node->kind == NodeKind::ClassDecl
            || d->ast_node->kind == NodeKind::EnumDecl);
}

}  // namespace scope_pred
