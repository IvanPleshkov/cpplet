#include "semantics/declaration.h"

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
