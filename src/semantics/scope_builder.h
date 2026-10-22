#pragma once

#include <string_view>

class SymbolTable;
struct Node;

// Walks the parser's AST and populates a SymbolTable: creates scopes for
// every namespace / function / class / block, registers every Variable /
// Function / Type / Namespace declaration in its enclosing scope, and
// indexes scope-introducing nodes so the resolver can find them later.
//
// Idempotent in the sense that the AST is not mutated — only read.
void build_scopes(SymbolTable& st, const Node& root);

// Register a single declaration (FuncDef / ClassDecl / VarDecl / …) in
// `parent`. Internally dispatches through the same visitor
// `build_scopes` uses. Exposed for the slice-4 instantiator, which
// needs to graft a freshly substituted decl onto an existing scope
// tree without rerunning `build_scopes` on the whole AST.
struct Scope;
void register_declaration(SymbolTable& st, const Node& decl, Scope* parent);

// #2127 — the key a declaration's NAME node registers under: a
// NameRef's text, an OperatorName's operator spelling (`operator+=`,
// `operator()`, a conversion's interned `operator T`). The one reader
// `register_declaration` and a using-declaration's member component
// share, so a reader comparing the two cannot drift. Empty for any
// other shape.
std::string_view declared_name_of(const Node& n, SymbolTable& st);

// #2133 — `declared_name_of`'s OperatorName arm for the plain
// operators (`operator+=`, `operator[]`, `operator new`), which needs
// no string pool: static storage. Empty for a conversion function or
// a literal operator (composite spellings) and for any non-OperatorName.
std::string_view simple_operator_name_text(const Node& n);

// CB-213: rebind each `Declaration::constraint_expr` to its
// CURRENT location inside the `template_decl_node` AST. The
// constraint is initially set at scope-build time as a raw pointer
// into a parser-allocated Node; `fold_variable_templates` later
// rewrites parts of that tree (`is_integral_v<X>` →
// `BoolLit(true|false)`), freeing the pointed-to Node. This
// post-pass walks every Declaration and re-extracts the constraint
// from the current AST so the pointer stays valid.
//
// Skips Declarations whose `synthesized_constraint` is populated —
// those already own their constraint tree via `unique_ptr` and
// aren't affected by fold rewrites.
//
// Idempotent and cheap (~O(decls)). Call once after
// `fold_variable_templates` in the compiler pipeline; safe to call
// multiple times.
void rebind_constraint_exprs(SymbolTable& st);

// [dcl.struct.bind] — (re)compute the per-binding `synthesized_type` for
// every name a `StructuredBindingDecl` introduces, and return how many
// bindings this call newly typed. Bindings that already carry a type are
// left alone, so the call is idempotent and safe to repeat.
//
// #1231: `build_scopes` gets the FIRST attempt, but the range-for shape
// `for (auto& [k, v] : c)` cannot be answered there — its synthesized
// initializer is `*__it_K` over an `auto` iterator no pass has deduced
// yet. resolve_auto.cpp re-asks inside the resolve fixpoint, where the
// iterator's type is known and `registry` reaches the class-template
// INSTANCE whose members are already substituted. Untyped bindings used
// to stay untyped forever, and every `auto`/`auto&` deduced from such a
// name collapsed to the half type `(Reference ?)`.
class InstanceRegistry;
int type_structured_binding_names(const Node& sbd, SymbolTable& st,
                                   const Scope* scope,
                                   const InstanceRegistry* registry);
