#pragma once

#include "parser/ast.h"

#include <cstddef>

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

// Strip every `QualifiedType` (cv) wrapper off a type node. A childless
// `QualifiedType` yields null rather than indexing out of bounds — the
// guard is `child_at`'s and must stay mediated by it.
inline const Node* peel_cv(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type;
}

}  // namespace ast_helpers
