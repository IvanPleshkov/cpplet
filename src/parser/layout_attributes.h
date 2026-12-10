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
inline bool is_unmodelled_layout_attribute_name(std::string_view t) {
    return t == "packed" || t == "__packed__" || t == "aligned"
           || t == "__aligned__" || t == "ms_struct" || t == "__ms_struct__"
           || t == "gcc_struct" || t == "__gcc_struct__";
}

inline bool attribute_entry_is_unmodelled_layout(const Node& e) {
    const Node* n = &e;
    if (n->kind == NodeKind::CallExpr && !n->children.empty())
        n = n->children[0].get();
    if (n && n->kind == NodeKind::QualifiedName && !n->children.empty())
        n = n->children.back().get();
    if (!n || n->kind != NodeKind::NameRef) return false;
    return is_unmodelled_layout_attribute_name(n->text);
}

inline bool attribute_list_has_unmodelled_layout(const Node& list) {
    if (list.kind != NodeKind::AttributeList) return false;
    for (const auto& e : list.children) {
        if (e && attribute_entry_is_unmodelled_layout(*e)) return true;
    }
    return false;
}

// #3007 — a `[[…]]` attribute-specifier the main fixpoint's
// `attribute-list` rule has not folded yet: a BracketGroup whose one
// child is a BracketGroup. The skeleton's before-compose split of a
// class- / enum-specifier with declarators (`split_specifiers_with_
// declarators`) sees this raw shape after the class-key / enum-key.
inline bool is_raw_attribute_group(const Node* n) {
    return n && n->kind == NodeKind::BracketGroup && n->children.size() == 1
        && n->children[0] && n->children[0]->kind == NodeKind::BracketGroup;
}

// The same layout question for a raw group, whose entries are still a
// flat token run (`gnu`, `::`, `packed`, `aligned`, `(8)`): any name of
// the set anywhere in it counts (one-sided, as above).
inline bool raw_attribute_group_has_unmodelled_layout(const Node& g) {
    if (!is_raw_attribute_group(&g)) return false;
    for (const auto& e : g.children[0]->children) {
        if (!e) continue;
        // The skeleton has composed the group's own leaves already
        // (`gnu :: packed` may be a QualifiedName, `aligned (8)` not
        // yet a call), so read both the entry shapes and bare names.
        if (attribute_entry_is_unmodelled_layout(*e)) return true;
        if (e->kind == NodeKind::TokenId
            && is_unmodelled_layout_attribute_name(e->text)) return true;
    }
    return false;
}
