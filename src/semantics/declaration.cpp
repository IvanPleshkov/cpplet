#include "semantics/declaration.h"

#include <unordered_set>

const char* decl_kind_name(DeclKind kind) {
    switch (kind) {
        case DeclKind::Variable:       return "Variable";
        case DeclKind::Function:       return "Function";
        case DeclKind::Type:           return "Type";
        case DeclKind::Namespace:      return "Namespace";
        case DeclKind::Concept:        return "Concept";
        case DeclKind::TemplateParam:  return "TemplateParam";
        case DeclKind::TypeAlias:      return "TypeAlias";
        case DeclKind::Enumerator:     return "Enumerator";
    }
    return "?";
}

ClassKey class_key_of(const Declaration* d) {
    if (!d || d->kind != DeclKind::Type) return ClassKey::None;
    const Node* n = d->ast_node;
    if (!n || n->kind != NodeKind::ClassDecl) return ClassKey::None;
    switch (n->keyword_id) {
        case KeywordId::Class:  return ClassKey::Class;
        case KeywordId::Struct: return ClassKey::Struct;
        case KeywordId::Union:  return ClassKey::Union;
        default:                return ClassKey::None;
    }
}

bool is_derived_from(const Declaration* derived, const Declaration* base) {
    if (!derived || !base) return false;
    if (derived == base) return true;
    // BFS through the bases graph. `visited` guards against
    // diamond duplication AND any accidental cycles from a malformed
    // base set (we never want this helper to spin forever).
    std::unordered_set<const Declaration*> visited;
    std::vector<const Declaration*> stack(derived->bases.begin(),
                                            derived->bases.end());
    while (!stack.empty()) {
        const Declaration* cur = stack.back();
        stack.pop_back();
        if (!cur) continue;
        if (cur == base) return true;
        if (!visited.insert(cur).second) continue;
        for (Declaration* b : cur->bases) {
            if (b) stack.push_back(b);
        }
    }
    return false;
}
