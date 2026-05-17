#pragma once

struct Node;
class SymbolTable;

namespace semantics {

// C1 reflection — Tier 1.
//
// Walk the AST and, for each `ReflectionExpr(operand)`, resolve the
// operand to the `Declaration*` it names. The result is pinned on
// the `ReflectionExpr` node's `resolved_decl` slot, so downstream
// passes can recover the reflected entity without re-running
// lookup.
//
// Operand shapes per [expr.reflect]:
//   - `::`                       -> global namespace (Declaration nullptr,
//                                    treated as a sentinel for the root scope)
//   - `namespace-name` (NameRef) -> that namespace's Declaration
//   - `type-id` (BuiltinType / NameRef / QualifiedName / PointerType /
//                ReferenceType / TemplateId / …) -> the named type's
//                                                    Declaration (or nullptr
//                                                    for builtin types like `int`)
//   - `id-expression` (NameRef / QualifiedName)  -> that entity's Declaration
//
// Runs AFTER `mark_dependent_names` so NameRef / QualifiedName
// children already carry their own `resolved_decl`. For type-id
// operands we re-run lookup on the leaf name. Pure-builtin operands
// (`^^int`) leave `resolved_decl` null and the `ReflectionExpr`
// `keyword_id` slot carries the builtin's keyword id as a payload
// stash (Tier 3's `name_of` reads it back).
void fold_reflection_operator(Node& root, SymbolTable& st);

}  // namespace semantics
