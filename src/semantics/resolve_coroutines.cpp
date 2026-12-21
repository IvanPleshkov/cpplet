#include "semantics/resolve_coroutines.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/lower_coroutines.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <string>

namespace {

// Peel `ReferenceType` / `QualifiedType` wrappers off a return type
// to get at the underlying class-like node. Conservative — we only
// strip the standard "by-value-ish-naming" wrappers; anything more
// exotic just falls through.
const Node* unwrap_return_type(const Node* t) {
    while (t) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType) {
            if (t->children.empty()) return nullptr;
            t = t->children[0].get();
            continue;
        }
        break;
    }
    return t;
}

// Resolve a type node to its class Declaration when it names one.
// Prefers the cached `resolved_decl` (populated by
// `mark_dependent_names` for non-dependent NameRef and post-substitute
// QualifiedNames); falls back to ordinary lookup when the cache
// missed.
const Declaration* class_decl_for_type(const Node* t, SymbolTable& st,
                                         const Scope* scope) {
    if (!t) return nullptr;
    if (t->resolved_decl
        && t->resolved_decl->kind == DeclKind::Type) {
        return t->resolved_decl;
    }
    if (t->kind == NodeKind::NameRef) {
        LookupRequest req;
        req.path = {t->text};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        // #1279 — a coroutine return type written `::Task` is looked
        // up in the GLOBAL namespace, the same rule as every other
        // request built from a name node (#1242's helper pair). The
        // helper leaves an unstamped node alone.
        apply_global_qualifier(st, *t, req);
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous
            && res.candidates.size() == 1
            && res.candidates.front()->kind == DeclKind::Type) {
            return res.candidates.front();
        }
        return nullptr;
    }
    if (t->kind == NodeKind::QualifiedName) {
        // The qualified name's own resolved_decl is set by
        // mark_dependent_names when all components resolve.
        if (t->resolved_decl
            && t->resolved_decl->kind == DeclKind::Type) {
            return t->resolved_decl;
        }
        return nullptr;
    }
    if (t->kind == NodeKind::TemplateId) {
        // For an instantiated TemplateId, `resolved_decl` points at
        // the instance class — already covered by the top-level
        // check. Fall back to the head's class Declaration: nested
        // types like `promise_type` live in the primary class
        // template's scope, so the head NameRef / QualifiedName is
        // the right introduced_scope to walk for the nested member
        // lookup.
        if (!t->children.empty() && t->children[0]) {
            return class_decl_for_type(t->children[0].get(), st, scope);
        }
        return nullptr;
    }
    return nullptr;
}

// Synthesise a `R::promise_type` QualifiedName node — used as the
// resolved promise type for a coroutine whose return type is `R`.
// The new node deep-copies `return_type_ast` for its head so the
// promise_type node's lifetime is independent of the FuncDef.
NodePtr make_qualified_promise_node(const Node& return_type_ast) {
    auto qn = std::make_unique<Node>();
    qn->kind = NodeKind::QualifiedName;
    qn->start_loc = return_type_ast.start_loc;
    qn->end_loc = return_type_ast.end_loc;
    qn->children.push_back(deep_copy(return_type_ast));
    auto inner = std::make_unique<Node>();
    inner->kind = NodeKind::NameRef;
    inner->text = "promise_type";
    inner->start_loc = return_type_ast.start_loc;
    inner->end_loc = return_type_ast.end_loc;
    qn->children.push_back(std::move(inner));
    return qn;
}

// Find the first `ReturnStmt` reachable from `n` without crossing a
// nested function / lambda boundary. Diagnostic walker — used to
// flag `return` inside a coroutine, which is ill-formed per
// [stmt.return.coroutine]. Returns nullptr if none.
const Node* find_return_stmt(const Node& n) {
    switch (n.kind) {
        case NodeKind::ReturnStmt:
            return &n;
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return nullptr;  // nested function-scope — don't descend
        default:
            break;
    }
    for (const NodePtr& c : n.children) {
        if (!c) continue;
        if (const Node* hit = find_return_stmt(*c)) return hit;
    }
    return nullptr;
}

// Walk every Scope rooted at `s`. For each `is_coroutine` Function
// Declaration: (a) resolve its promise type, (b) emit a diagnostic
// if its body contains a `return` statement. Scope walk gives us
// O(decls) without needing a public iterator on SymbolTable.
void walk_scope(SymbolTable& st, Scope* s, Diagnostics& diag) {
    if (!s) return;
    for (auto& kv : s->by_name) {
        for (Declaration* d : kv.second) {
            if (!d) continue;
            if (d->kind != DeclKind::Function) continue;
            if (!d->is_coroutine) continue;
            if (!d->ast_node) continue;
            const Node& fd = *d->ast_node;

            // (a) promise type, idempotent.
            // #3249 — the frame's promise type is the trait's.
            if (!d->promise_type_node)
                if (NodePtr via = promise_type_via_traits(fd)) d->promise_type_node = std::move(via);
            if (!d->promise_type_node && !fd.children.empty()) {
                const Node* rt = unwrap_return_type(fd.children[0].get());
                const Declaration* cls = class_decl_for_type(rt, st,
                                                              d->owning_scope);
                // #3157 — the promise is `R::promise_type` for the TYPE R
                // ([dcl.fct.def.coroutine]/4), however it is spelled: a
                // typedef / alias-declaration (`using Eager =
                // G<std::suspend_never>;`) hops to the type it names,
                // through the declaration's own AST, from the scope the
                // alias was declared in (bounded, like every alias peel).
                // An alias TEMPLATE (`template <class T> using R =
                // Task<T>;`, a class member's included) has a scope of
                // its own — its template parameters' — and is still an
                // alias: the hop asks the declaration, not the scope.
                for (int hop = 0; hop < 8 && cls && cls->ast_node
                                  && ast_helpers::alias_target_of(*cls->ast_node);
                     ++hop) {
                    const Node* target =
                        ast_helpers::alias_target_of(*cls->ast_node);
                    if (!target) break;
                    cls = class_decl_for_type(unwrap_return_type(target), st,
                                              cls->owning_scope);
                }
                // For class templates, `introduced_scope` is the
                // `TemplateParams` scope; the actual class body
                // scope sits one level below as its single
                // `ScopeKind::Class` child. Walk through to find
                // the member scope where `promise_type` lives.
                const Scope* member_scope = nullptr;
                if (cls && cls->introduced_scope) {
                    if (cls->introduced_scope->kind == ScopeKind::Class) {
                        member_scope = cls->introduced_scope;
                    } else if (cls->introduced_scope->kind
                                == ScopeKind::TemplateParams) {
                        for (Scope* c : cls->introduced_scope->children) {
                            if (c && c->kind == ScopeKind::Class) {
                                member_scope = c;
                                break;
                            }
                        }
                    }
                }
                if (member_scope) {
                    const auto* hits =
                        member_scope->find_direct("promise_type");
                    if (hits && !hits->empty()) {
                        d->promise_type_node =
                            make_qualified_promise_node(*fd.children[0]);
                    }
                }
            }

            // (b) validity — no `return` inside a coroutine.
            if (fd.children.size() >= 4) {
                const Node* body = fd.children[3].get();
                if (body) {
                    if (const Node* ret = find_return_stmt(*body)) {
                        DiagnosticLocation loc;
                        loc.line = ret->start_loc.line;
                        loc.column = ret->start_loc.column;
                        diag.error(loc,
                            "'return' statement is not allowed in a coroutine; "
                            "use 'co_return' instead");
                    }
                }
            }
        }
    }
    for (Scope* c : s->children) walk_scope(st, c, diag);
}

}  // namespace

void resolve_coroutine_promise_types(SymbolTable& st, Node& /*root*/,
                                       Diagnostics& diag) {
    walk_scope(st, &st.root(), diag);
}
