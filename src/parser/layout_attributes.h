#pragma once

#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "parser/ast.h"

// #2300 T4 (review N1) — the GNU attributes that change a record's layout
// (`packed`, `aligned`, `ms_struct`, `gcc_struct`, in any spelling:
// `[[gnu::packed]]`, `[[gnu::aligned(8)]]`, `[[__gnu__::__packed__]]`).
// `packed` and `aligned` are read by `read_layout_attributes` below (#3453).
// The ABI layout engine does not model the others, so a class or member that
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

// wave-d10 — the one layout attribute an ENUMERATION's head models:
// GNU's `packed` (`[[gnu::packed]]`, `[[__gnu__::__packed__]]`,
// `[[using gnu: packed]]`, `__attribute__((__packed__))`), which shrinks
// an enumeration with no fixed underlying type to the smallest integer
// type holding its values (ast.h `gnu_packed`). Unlike the refusal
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

// What the layout attributes of a class or of a declaration ask for.
struct LayoutAttributes {
    bool packed = false;
    bool unmodelled = false;         // one that gives no layout
    std::vector<NodePtr> aligned;    // an operand in parentheses each, as that of `alignas`
};

inline bool is_raw_attribute_group(const Node* n);

// Adds those of `list`, an AttributeList or a `[[...]]` group that is not folded yet (`is_raw_attribute_group`). Its entries
// are names, calls (`aligned(8)`) or, behind `__attribute__` and in such a group, a name with a parenthesis after it.
inline void read_layout_attributes(const Node& list, LayoutAttributes& out) {
    const bool raw = is_raw_attribute_group(&list);
    if (!raw && list.kind != NodeKind::AttributeList) return;
    const ChildList& entries = raw ? list.children[0]->children : list.children;
    const auto is_scope = [](const Node* n) { return n && n->kind == NodeKind::TokenPunct && n->punct_id == PunctuatorId::ScopeResolution; };
    bool gnu = !raw && !list.text.empty();
    std::size_t first = 0;
    if (entries.size() >= 3 && entries[0] && entries[0]->kind == NodeKind::TokenKw && entries[0]->keyword_id == KeywordId::Using
        && is_attribute_name_token(entries[1].get())) {
        gnu = is_gnu_attribute_namespace(entries[1]->text);
        first = 3;
    }
    // (A group that is not folded has empty places where words were joined.)
    const auto behind = [&](std::size_t i) { do ++i; while (i < entries.size() && !entries[i]); return i < entries.size() ? entries[i].get() : nullptr; };
    for (std::size_t i = first; i < entries.size(); ++i) {
        const Node* const entry = entries[i].get();
        if (!entry) continue;
        // `int a alignas(16), b;`: specifier_order.cpp writes it as an attribute of `a`.
        if (entry->kind == NodeKind::TokenKw && entry->keyword_id == KeywordId::Alignas) {
            if (const Node* const operand = behind(i); operand) out.aligned.push_back(deep_copy(*operand));
            continue;
        }
        const bool is_word = is_attribute_name_token(entry);
        if (!attribute_entry_is_unmodelled_layout(*entry) && !(is_word && is_unmodelled_layout_attribute_name(entry->text))) continue;
        if (is_word && i + 1 < entries.size() && is_scope(entries[i + 1].get())) continue;   // the namespace of the next word
        const Node* const name = entry->kind == NodeKind::CallExpr ? entry->children[0].get() : entry;
        const bool qualified = name->kind == NodeKind::QualifiedName;
        const bool known = qualified ? name->children.size() == 2 && is_attribute_name_token(name->children[0].get())
                                           && is_gnu_attribute_namespace(name->children[0]->text)
                           : is_word && i >= first + 2 && is_scope(entries[i - 1].get())
                               ? is_attribute_name_token(entries[i - 2].get()) && is_gnu_attribute_namespace(entries[i - 2]->text)
                               : gnu;
        const std::string_view text = qualified ? name->children.back()->text : name->text;
        const Node* operands = entry->kind == NodeKind::CallExpr && entry->children.size() == 2 ? entry->children[1].get() : nullptr;
        // (No comma behind the name: whatever stands there is its operand.)
        if (const Node* const next = behind(i);
            next && !operands && next->kind != NodeKind::TokenPunct) operands = next;
        if (operands && operands->children.empty()) {   // `aligned()`, or an operand without its parentheses
            out.unmodelled = true;
            continue;
        }
        if (known && is_packed_attribute_name(text) && !operands) {
            out.packed = true;
        // The operand in a group that is not folded is no expression yet: it is folded where it hangs, as that of `alignas`.
        } else if (raw && known && (text == "aligned" || text == "__aligned__") && operands && operands->kind == NodeKind::ParenGroup) {
            out.aligned.push_back(deep_copy(*operands));
        } else if (known && (text == "aligned" || text == "__aligned__") && (!operands || (!raw && operands->children.size() == 1))) {
            auto paren = std::make_unique<Node>();
            paren->kind = NodeKind::ParenExpr;
            paren->start_loc = entry->start_loc;
            paren->end_loc = entry->end_loc;
            if (operands) {
                paren->children.push_back(deep_copy(*operands->children[0]));
            } else {   // the greatest alignment of the target, 16 on every one that is known
                auto most = std::make_unique<Node>();
                most->kind = NodeKind::IntegerLit;
                most->text = "16";
                most->int_value = 16;
                most->start_loc = entry->start_loc;
                most->end_loc = entry->end_loc;
                paren->children.push_back(std::move(most));
            }
            out.aligned.push_back(std::move(paren));
        } else {
            out.unmodelled = true;
        }
    }
}

// Hangs each operand of `aligned` on `at`, the name of a variable or of an alias, as an `alignas` with that operand.
inline void add_aligned_attributes(Node& at, LayoutAttributes& attributes) {
    for (NodePtr& operand : attributes.aligned) {
        auto spec = std::make_unique<Node>();
        spec->kind = NodeKind::TokenKw;
        spec->keyword_id = KeywordId::Alignas;
        spec->text = "alignas";
        spec->start_loc = operand->start_loc;
        spec->end_loc = operand->end_loc;
        spec->children.push_back(std::move(operand));
        at.children.push_back(std::move(spec));
    }
}

// Hangs them on the class-key `key`, as the alignas-spec rule does with an `alignas`: the class-decl rule takes them from there.
inline void add_layout_attributes(Node& key, LayoutAttributes attributes) {
    key.gnu_packed = key.gnu_packed || attributes.packed;
    key.unmodelled_layout_attribute = key.unmodelled_layout_attribute || attributes.unmodelled;
    key.has_alignment_spec = key.has_alignment_spec || !attributes.aligned.empty();
    add_aligned_attributes(key, attributes);
}

// The name that the variable declaration `decl`, bare or behind modifiers, declares; null for any other declaration.
inline Node* declared_variable_name(Node& decl) {
    Node* n = &decl;
    while (n && n->kind == NodeKind::DeclModifierList) n = n->children.empty() ? nullptr : n->children.back().get();
    if (!n || n->kind != NodeKind::VarDecl || n->children.size() < 2) return nullptr;
    n = n->children[1].get();
    while (n && n->kind == NodeKind::QualifiedName) n = n->children.empty() ? nullptr : n->children.back().get();
    return n && n->kind == NodeKind::NameRef ? n : nullptr;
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
