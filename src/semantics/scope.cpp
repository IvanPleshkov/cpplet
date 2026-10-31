#include "semantics/scope.h"

#include <cstdio>
#include <cstdlib>

const target::TargetInfo& target_of(const Scope& s) {
    if (!s.target_info) {
        std::fprintf(stderr, "internal error: a scope with no target "
                             "(made outside a SymbolTable)\n");
        std::abort();
    }
    return *s.target_info;
}

const std::vector<Declaration*>* Scope::find_direct(std::string_view name) const {
    auto it = by_name.find(name);
    if (it != by_name.end()) return &it->second;
    return find_direct_inline_children(name);
}

// Inline-namespace transparency per [namespace.def]/8: names
// declared in an inline child namespace are reachable from the
// enclosing namespace as if declared there. Fold the child's
// direct find result into ours. Recurses so chains of inline
// namespaces (`inline ns A { inline ns B { … } }`) flatten too.
// Gate the scan on the per-scope flag so namespaces with no
// inline children (the vast majority — `std::`'s ~300+ children
// among them) bail in O(1) instead of walking the full child
// list on every lookup miss.
//
// Split out of `find_direct` for #1498: the enclosing scope's OWN
// bucket short-circuits this fold, and under `--program` that bucket
// may hold nothing but ANOTHER TU's TU-local declarations, which
// `walk_chain` then strips. "As if it had never been declared"
// (#798) means the fold must still run, so the strip site asks for
// the inline children alone.
const std::vector<Declaration*>* Scope::find_direct_inline_children(
    std::string_view name) const {
    for (const Scope* c : inline_namespace_children) {
        if (const auto* hit = c->find_direct(name)) return hit;
    }
    return nullptr;
}

const char* scope_kind_name(ScopeKind kind) {
    switch (kind) {
        case ScopeKind::Global:         return "Global";
        case ScopeKind::Namespace:      return "Namespace";
        case ScopeKind::Class:          return "Class";
        case ScopeKind::Function:       return "Function";
        case ScopeKind::Block:          return "Block";
        case ScopeKind::TemplateParams: return "TemplateParams";
        case ScopeKind::ModulePurview:  return "ModulePurview";
    }
    return "?";
}
