#include "semantics/adl.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <unordered_set>

namespace {

// Walk the scope chain upward until we hit a namespace-like scope.
// Returns the first Namespace / Global ancestor (inclusive of `s`
// itself). Used to map "the scope where Type X lives" to "the
// namespace that owns X".
Scope* enclosing_namespace(Scope* s) {
    for (Scope* cur = s; cur != nullptr; cur = cur->parent) {
        if (cur->kind == ScopeKind::Namespace
            || cur->kind == ScopeKind::Global) {
            return cur;
        }
    }
    return nullptr;
}

// Pull the trailing identifier out of a type-shape node. For NameRef
// it's just the text; for QualifiedName it's the last component. We
// use this name to resolve the type Declaration via ordinary lookup,
// then walk its owning_scope to find the enclosing namespace.
std::vector<std::string_view> type_lookup_path(const Node& t) {
    if (t.kind == NodeKind::NameRef) return {t.text};
    if (t.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(t.children.size());
        for (const auto& c : t.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    if (t.kind == NodeKind::TemplateId && !t.children.empty()) {
        // `vector<int>` → use the template's name to find the
        // template declaration's namespace.
        return type_lookup_path(*t.children[0]);
    }
    return {};
}

// Add `s` to `out` if absent. Cheap O(n) check — the set is small
// in practice (rarely >2 namespaces per call site).
void add_unique(Scope* s, std::vector<Scope*>& out) {
    if (!s) return;
    for (Scope* existing : out) {
        if (existing == s) return;
    }
    out.push_back(s);
}

// Recurse into a type-shape node, adding associated namespaces of
// each "leaf" class / template type we find. Wrappers (pointer,
// reference, cv-qualified, array) are transparent.
//
// M8 extensions:
//   * Base-class propagation — once a class Declaration is found, its
//     transitive bases (via Declaration::bases) contribute their own
//     enclosing namespaces. Recursion guarded by `seen_decls`.
//   * Template type-arg propagation — for a TemplateId leaf, after
//     handling the template's own namespace, walk the TemplateArgList
//     children and treat each type argument as another leaf type
//     (recursion goes through collect_from_type itself).
void collect_from_type(const Node& t,
                       SymbolTable& st,
                       const Scope* call_scope,
                       std::vector<Scope*>& out,
                       std::unordered_set<const Declaration*>& seen_decls) {
    // Wrapper kinds: peel and recurse.
    switch (t.kind) {
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::QualifiedType:
            for (const auto& c : t.children) {
                collect_from_type(*c, st, call_scope, out, seen_decls);
            }
            return;
        case NodeKind::BuiltinType:
        case NodeKind::DecltypeExpr:
            // Builtin types have no associated namespace. `decltype(...)`
            // would need expression-type inference; skip in MVP — the
            // outer infer_type already resolved the receiver.
            return;
        default:
            break;
    }

    // Leaf: resolve the type's name → Declaration → enclosing namespace.
    auto path = type_lookup_path(t);
    if (path.empty()) return;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(call_scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;

    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias) continue;
        if (!seen_decls.insert(d).second) continue;
        if (d->owning_scope) {
            add_unique(enclosing_namespace(d->owning_scope), out);
        }
        // Base-class propagation.
        for (Declaration* base : d->bases) {
            if (!base) continue;
            if (!seen_decls.insert(base).second) continue;
            if (base->owning_scope) {
                add_unique(enclosing_namespace(base->owning_scope), out);
            }
            // Indirect bases: BFS-walk via the same path. Push them
            // through a synthetic "name" path is unnecessary — we
            // already have the Declaration; just keep walking.
            std::vector<Declaration*> queue(base->bases.begin(), base->bases.end());
            while (!queue.empty()) {
                Declaration* b2 = queue.back();
                queue.pop_back();
                if (!b2 || !seen_decls.insert(b2).second) continue;
                if (b2->owning_scope) {
                    add_unique(enclosing_namespace(b2->owning_scope), out);
                }
                for (Declaration* bb : b2->bases) queue.push_back(bb);
            }
        }
    }

    // Template-type-arg propagation. For `Container<T>`, walk the
    // TemplateArgList and treat each type-shaped argument as an
    // additional associated source. Non-type args (NTTPs) and packs
    // contribute nothing.
    if (t.kind == NodeKind::TemplateId && t.children.size() >= 2) {
        const Node& args = *t.children[1];
        if (args.kind == NodeKind::TemplateArgList) {
            for (const auto& a : args.children) {
                if (a) collect_from_type(*a, st, call_scope, out, seen_decls);
            }
        }
    }
}

}  // namespace

std::vector<Scope*> associated_namespaces(
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* call_scope) {
    std::vector<Scope*> out;
    std::unordered_set<const Declaration*> seen_decls;
    for (const Node* arg : args) {
        if (!arg) continue;
        NodePtr ty = infer_type(*arg, st, call_scope);
        if (!ty) continue;
        collect_from_type(*ty, st, call_scope, out, seen_decls);
    }
    return out;
}

std::vector<const Declaration*> adl_lookup_functions(
    std::string_view name,
    const std::vector<Scope*>& namespaces) {
    std::vector<const Declaration*> out;
    std::unordered_set<const Node*> seen;
    for (Scope* ns : namespaces) {
        if (!ns) continue;
        const auto* hit = ns->find_direct(name);
        if (!hit) continue;
        for (Declaration* d : *hit) {
            if (d->kind != DeclKind::Function) continue;
            // Dedupe by ast_node: ordinary lookup and ADL may surface
            // the same Declaration when the call site is itself inside
            // the namespace that owns the argument's type.
            if (d->ast_node && !seen.insert(d->ast_node).second) continue;
            out.push_back(d);
        }
    }
    return out;
}
