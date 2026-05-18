#include "semantics/scope.h"

const std::vector<Declaration*>* Scope::find_direct(std::string_view name) const {
    auto it = by_name.find(name);
    if (it != by_name.end()) return &it->second;
    // Inline-namespace transparency per [namespace.def]/8: names
    // declared in an inline child namespace are reachable from the
    // enclosing namespace as if declared there. Fold the child's
    // direct find result into ours. Recurses so chains of inline
    // namespaces (`inline ns A { inline ns B { … } }`) flatten too.
    for (const Scope* c : children) {
        if (c && c->is_inline_namespace) {
            if (const auto* hit = c->find_direct(name)) {
                return hit;
            }
        }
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
