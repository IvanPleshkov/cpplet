#include "semantics/scope.h"

const std::vector<Declaration*>* Scope::find_direct(std::string_view name) const {
    auto it = by_name.find(name);
    if (it == by_name.end()) return nullptr;
    return &it->second;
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
