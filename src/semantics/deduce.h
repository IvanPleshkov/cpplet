#pragma once

#include "semantics/substitute.h"

#include <memory>
#include <vector>

class SymbolTable;
struct Node;
struct Scope;

// Slice-7 helpers: infer expression types and deduce template
// arguments from a call.

// Infer the type of `expr` in `scope`. Returns a freshly-allocated
// AST subtree (BuiltinType for literals, deep-copy of the Decl's
// type slot for NameRefs, the TemplateId itself for TemplateIds).
// Returns nullptr for expressions whose type we can't (yet) infer.
NodePtr infer_type(const Node& expr,
                    SymbolTable& st,
                    const Scope* scope);

// Recursive structural equality on type-shape nodes. Same-kind +
// same-payload + same-children, locations ignored. Used by deduction
// to check consistency across multiple template-param occurrences,
// and by overload resolution to filter candidates whose param types
// don't match the inferred arg types.
bool types_equal(const Node& a, const Node& b);

// Try to deduce a SubstitutionMap for `template_decl` from the
// argument list of a CallExpr. `call_args` is the `ArgList` child of
// the CallExpr. `owned_storage` keeps the synthesised type subtrees
// alive for the caller (the returned map's values point into them).
//
// Returns true on success and populates `out_mapping`. Returns
// false on any of: not a function template, parameter count
// mismatch, inconsistent deduction across multiple uses of the
// same parameter, or any parameter left undeducible.
bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           std::vector<NodePtr>& owned_storage);
