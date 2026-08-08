#pragma once

#include "parser/ast.h"

#include <vector>

class SymbolTable;

namespace semantics {

// Inline-expand every reference to a variable template into the
// template's substituted initializer. Variable templates parse as
// `TemplateDecl(params, [DeclModifierList(] VarDecl(Type, Name, Init) [)])`;
// references appear as `TemplateId(name-head, TemplateArgList)`. For each
// reference we substitute the template parameters with the supplied
// arguments inside the var-template's initializer and replace the
// TemplateId in its parent slot with the result. The replacement is
// then walked recursively so chains like
// `derived_from<…>` → `is_base_of_v<…>` → `is_base_of<…>::value` all
// collapse before downstream passes (class-template instantiation,
// constant folding, …) see the expression.
//
// Idempotent: a TemplateId that no longer resolves to a known
// var-template is left alone. Run AFTER scope/name resolution so the
// var-template's body can carry its own resolved references, and
// BEFORE `instantiate_all` so class-template references created by
// the substitution (`is_class<const B>` etc.) are picked up by the
// instance materialisation pass.
//
// `st`: optional SymbolTable. When provided, the value-alias fold
// (`Cls<args>::value` / `Cls<args>()` shapes) consults
// `select_specialization` before pulling the body — so partial /
// explicit specs (`is_const<const T>`, `extent<T[N]>`,
// `tuple_size<Wrap>`, …) win over the primary's default. Null `st`
// keeps the legacy primary-only path for dump pipelines that don't
// construct a SymbolTable.
void fold_variable_templates(Node& root, const SymbolTable* st = nullptr);

// Same rewrite, but with the target declarations taken from
// `decl_sources` instead of from `subtree` itself.
//
// The entry point above collects its var-template / value-alias maps
// by walking the very tree it rewrites, which only works when that
// tree is the translation unit. Constraint evaluation hands it a
// synthetic one-expression wrapper (a substituted requires-clause
// atom) that contains no declaration at all, so the maps came out
// empty and the pass was a no-op (#371). Pass the atom's own
// `TemplateDecl`s here instead.
//
// `decl_sources` must hold the LIVE TU nodes: the fold feeds them to
// `SymbolTable::primary_for_template_decl` to reach the primary
// Declaration and pick explicit / partial specialisations. A copy
// would miss that registry and always fold through the primary.
void fold_variable_templates_in(Node& subtree,
                                 const std::vector<const Node*>& decl_sources,
                                 const SymbolTable* st = nullptr);

}  // namespace semantics
