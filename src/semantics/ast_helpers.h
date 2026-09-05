#pragma once

#include "parser/ast.h"

#include <cstddef>
#include <string_view>

// Small, shape-only AST accessors that several semantics passes had each
// re-typed by hand (#1052, docs/design/consolidation/dups.md). Nothing
// here looks anything up or mutates: they are pure walks over
// `Node::kind` / `Node::children`, safe to call from any phase that
// holds a `const Node*`.
//
// They live in their own namespace on purpose. The copies these replace
// sit in anonymous namespaces inside individual .cpp files; a global
// `child_at` would be found by ADL on `Node` alongside such a copy and
// make the unqualified call ambiguous, so callers say
// `using ast_helpers::peel_cv;` (or qualify) and any not-yet-migrated
// local copy keeps winning unqualified lookup in its own file.
namespace ast_helpers {

// Child `i`, or null when the node does not have that many. The bounds
// check is the point: several node kinds are built with fewer children
// than their canonical shape while the parser fixpoint is still running.
inline const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

// The type an alias declaration names: `children[0]` for
// `typedef T N;` (the name is children[1]), `children[1]` for
// `using N = T;` (the name is children[0]). Null for anything else or
// for a malformed node. Hoisted out of scope_builder.cpp in C-5 (D7)
// so the ONE alias-equivalence predicate can be shared with
// merge_program's cross-TU dedup.
inline const Node* alias_target_of(const Node& n) {
    if (n.kind == NodeKind::TypedefDecl) {
        return n.children.empty() ? nullptr : n.children[0].get();
    }
    if (n.kind == NodeKind::UsingAliasDecl) {
        return n.children.size() >= 2 ? n.children[1].get() : nullptr;
    }
    return nullptr;
}

// The name an alias declaration introduces, or null.
inline const Node* alias_name_of(const Node& n) {
    if (n.kind == NodeKind::TypedefDecl) {
        return n.children.size() >= 2 ? n.children[1].get() : nullptr;
    }
    if (n.kind == NodeKind::UsingAliasDecl) {
        return n.children.empty() ? nullptr : n.children[0].get();
    }
    return nullptr;
}

// Strip every `QualifiedType` (cv) wrapper off a type node. A childless
// `QualifiedType` yields null rather than indexing out of bounds — the
// guard is `child_at`'s and must stay mediated by it.
inline const Node* peel_cv(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type;
}

// Strip every enclosing `(...)` off an expression. A `ParenExpr` with no
// (or a null) child stops the walk and is returned as-is — callers rely
// on getting back a non-null node whenever they passed one in.
inline const Node* peel_parens(const Node* e) {
    while (e && e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    return e;
}

// Is `n` the bare `auto` builtin type node? (`decltype(auto)` and a
// constrained `Concept auto` are OTHER node kinds and answer false here;
// the callers that care compose those tests themselves.)
inline bool is_auto_builtin(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// Is `name` compiler-synthesised? Everything the pipeline invents for
// itself is spelled with a leading `__`, and the validators use that to
// stay silent on trees the user never wrote.
inline bool is_synthesised_name(std::string_view name) {
    return name.size() >= 2 && name[0] == '_' && name[1] == '_';
}

}  // namespace ast_helpers
