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

// wave-d10 — the one layout attribute an ENUMERATION's head models:
// GNU's `packed` (`[[gnu::packed]]`, `[[__gnu__::__packed__]]`,
// `[[using gnu: packed]]`, `__attribute__((__packed__))`), which shrinks
// an enumeration with no fixed underlying type to the smallest integer
// type holding its values (ast.h `gnu_packed_enum`). Unlike the refusal
// above this CHANGES a layout, so it is exact about the namespace: in
// `[[…]]` an unqualified `packed` or another vendor's `foo::packed` is
// not GNU's attribute, and g++ and clang ignore it ([dcl.attr.grammar]/6
// — an unknown attribute is ignored); only the `__attribute__((…))`
// syntax names GNU's attributes bare.
inline bool is_packed_attribute_name(std::string_view t) {
    return t == "packed" || t == "__packed__";
}

inline bool is_gnu_attribute_namespace(std::string_view t) {
    return t == "gnu" || t == "__gnu__";
}

inline bool is_attribute_name_token(const Node* n) {
    return n && (n->kind == NodeKind::NameRef || n->kind == NodeKind::TokenId);
}

// Is the run `entries` — an AttributeList's children, or a raw group's
// flat tokens — a GNU `packed`? `bare_is_gnu`: an unqualified name
// names a GNU attribute (the `__attribute__` syntax). A leading
// `using NS :` prefix makes every name in the run NS's.
inline bool attribute_run_has_gnu_packed(const ChildList& entries,
                                         bool bare_is_gnu) {
    std::size_t first = 0;
    if (entries.size() >= 3 && entries[0]
        && entries[0]->kind == NodeKind::TokenKw
        && entries[0]->keyword_id == KeywordId::Using
        && is_attribute_name_token(entries[1].get()) && entries[2]
        && entries[2]->kind == NodeKind::TokenPunct
        && entries[2]->punct_id == PunctuatorId::Colon) {
        bare_is_gnu = is_gnu_attribute_namespace(entries[1]->text);
        first = 3;
    }
    for (std::size_t i = first; i < entries.size(); ++i) {
        const Node* n = entries[i].get();
        if (!n) continue;
        if (n->kind == NodeKind::QualifiedName) {
            if (n->children.size() == 2
                && is_attribute_name_token(n->children[0].get())
                && is_attribute_name_token(n->children[1].get())
                && is_gnu_attribute_namespace(n->children[0]->text)
                && is_packed_attribute_name(n->children[1]->text)) {
                return true;
            }
            continue;
        }
        if (!is_attribute_name_token(n) || !is_packed_attribute_name(n->text))
            continue;
        // A raw run may still spell the qualification as tokens:
        // `gnu` `::` `packed`.
        const bool qualified = i >= 2 && entries[i - 1]
            && entries[i - 1]->kind == NodeKind::TokenPunct
            && entries[i - 1]->punct_id == PunctuatorId::ScopeResolution;
        if (qualified) {
            if (is_attribute_name_token(entries[i - 2].get())
                && is_gnu_attribute_namespace(entries[i - 2]->text)) {
                return true;
            }
            continue;
        }
        if (bare_is_gnu) return true;
    }
    return false;
}

inline bool attribute_list_has_packed(const Node& list) {
    if (list.kind != NodeKind::AttributeList) return false;
    // ast.h `AttributeList`: a non-empty `text` marks the
    // `__attribute__((…))` syntax.
    return attribute_run_has_gnu_packed(list.children,
                                        /*bare_is_gnu=*/!list.text.empty());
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

// `attribute_list_has_packed` for a raw `[[…]]` group (above): its
// flat token run, where an unqualified `packed` is not GNU's.
inline bool raw_attribute_group_has_packed(const Node& g) {
    if (!is_raw_attribute_group(&g)) return false;
    return attribute_run_has_gnu_packed(g.children[0]->children,
                                        /*bare_is_gnu=*/false);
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
