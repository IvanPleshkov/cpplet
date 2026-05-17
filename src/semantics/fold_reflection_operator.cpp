#include "semantics/fold_reflection_operator.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace semantics {

namespace {

// Resolve a type-id / id-expression / namespace-name operand to its
// Declaration. NameRef and QualifiedName operands typically already
// have `resolved_decl` populated by `mark_dependent_names`; the leaf
// of a QualifiedName is what we want for either case.
const Declaration* resolve_operand(const Node& operand) {
    if (operand.kind == NodeKind::NameRef) {
        return operand.resolved_decl;
    }
    if (operand.kind == NodeKind::QualifiedName
        && !operand.children.empty()) {
        const Node& leaf = *operand.children.back();
        if (leaf.kind == NodeKind::NameRef) return leaf.resolved_decl;
    }
    if (operand.kind == NodeKind::TemplateId
        && !operand.children.empty()
        && operand.children[0]->kind == NodeKind::NameRef) {
        return operand.children[0]->resolved_decl;
    }
    // Type-shape operands like `BuiltinType int`, `PointerType *`,
    // `ReferenceType &` don't name an entity directly — the type's
    // "identity" lives in the keyword_id / structural shape. Tier 3
    // `name_of` / `type_of` reads the operand subtree directly.
    return nullptr;
}

void walk(Node& n) {
    if (n.kind == NodeKind::ReflectionExpr
        && !n.children.empty()) {
        const Node& operand = *n.children[0];
        if (const Declaration* d = resolve_operand(operand)) {
            n.resolved_decl = d;
        }
        // Don't descend into the operand — type-position children
        // (e.g. `^^int`) and id-expressions look like ordinary
        // syntax to mark_dependent_names, but having them re-walked
        // by downstream passes via this same walker would double-
        // process them. The operand stays as a passive AST child.
        return;
    }
    for (auto& c : n.children) {
        if (c) walk(*c);
    }
}

}  // namespace

void fold_reflection_operator(Node& root, SymbolTable& /*st*/) {
    walk(root);
}

}  // namespace semantics
