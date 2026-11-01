#pragma once

#include <string_view>

#include "parser/ast.h"

// #2300 T4 (review N1) — the GNU attributes that change a record's layout
// (`packed`, `aligned`, `ms_struct`, `gcc_struct`, in any spelling:
// `[[gnu::packed]]`, `[[gnu::aligned(8)]]`, `[[__gnu__::__packed__]]`).
// The ABI layout engine does not model them, so a class or member that
// carries one gets NO layout — both describers (the AST's
// semantics/ast_layout.cpp and the IR's lower_type.cpp) refuse — rather
// than a size or offset that ignores the attribute. `#pragma pack` is
// refused by the preprocessor. An entry of an `AttributeList` is a
// `NameRef`, a `QualifiedName` (`gnu::packed`) or a `CallExpr` over one
// (`gnu::aligned(8)`); the namespace is not consulted, so an unknown
// vendor's spelling of the same name is refused too (one-sided).
inline bool attribute_entry_is_unmodelled_layout(const Node& e) {
    const Node* n = &e;
    if (n->kind == NodeKind::CallExpr && !n->children.empty())
        n = n->children[0].get();
    if (n && n->kind == NodeKind::QualifiedName && !n->children.empty())
        n = n->children.back().get();
    if (!n || n->kind != NodeKind::NameRef) return false;
    const std::string_view t = n->text;
    return t == "packed" || t == "__packed__" || t == "aligned"
           || t == "__aligned__" || t == "ms_struct" || t == "__ms_struct__"
           || t == "gcc_struct" || t == "__gcc_struct__";
}

inline bool attribute_list_has_unmodelled_layout(const Node& list) {
    if (list.kind != NodeKind::AttributeList) return false;
    for (const auto& e : list.children) {
        if (e && attribute_entry_is_unmodelled_layout(*e)) return true;
    }
    return false;
}
