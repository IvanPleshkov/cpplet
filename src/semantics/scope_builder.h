#pragma once

#include <memory>
#include <string_view>

class SymbolTable;
struct Node;
using NodePtr = std::unique_ptr<Node>;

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

// #2587 / #2593 — add `const` / `volatile` to the OBJECT type `t` as
// the declarator grammar spells it: onto the innermost ELEMENT of an
// array type ([basic.type.qualifier]/3 — `const S a[2]` is
// `ArrayType(QualifiedType<const>(S), 2)`), never onto a reference
// ([dcl.ref]/1), and not twice where the qualifier is already written.
// The one cv-adder of a structured binding's per-binding type and of a
// class member access's type (resolve_auto.h
// `qualify_member_expression_type`).
void add_object_cv(NodePtr& t, bool add_const, bool add_volatile);

// #2586 — does structured binding `d` belong to a declaration that
// wrote `&` / `&&` (`auto& [x, y] = m;`)? Such a binding's per-binding
// type (`synthesized_type`, `infer_structured_binding_type`) is the
// REFERENCED type "cv T_i" of [dcl.struct.bind]/5 wrapped in exactly one
// ReferenceType (`wrap_per_binding_type`), the reference the lowering
// binds; `decltype(x)` denotes the referenced type itself
// ([dcl.type.decltype]/1.1), never the wrapper. False for a by-value
// declaration (its per-binding type IS the referenced type) and for any
// non-binding declaration. TRUE for every tuple-like binding (re-pointed
// at a synthesized VarDecl marked `NodePayload::is_tuple_like_binding`),
// whatever the declaration wrote: it is introduced through a reference
// variable `r_i` of type "reference to T_i" ([dcl.struct.bind]/4), so
// its type is the referenced type wrapped in exactly one reference too.
struct Declaration;
bool structured_binding_declares_reference(const Declaration& d);

// #2586 — the per-binding type of member-wise / array structured binding
// `d` as it can be inferred NOW, from its initializer's type: a copy of
// `synthesized_type` once `resolve_auto_types` has stored it, otherwise
// the same computation `type_structured_binding_names` will store, run
// without storing. A binding's type is known as soon as its
// initializer's is — the reason `auto& r = m.n` answers `decltype(r)`
// before `resolve_auto_types` (deduce.cpp `infer_through_auto_init`) —
// so `infer_type` asks this for a binding still untyped, and a trait
// folded at block scope (`Tag<__is_same(decltype(n), const int)>`) sees
// the binding's real type instead of nothing. `source_ok` may veto the
// initializer's inferred type (deduce.cpp refuses a dependent one).
// Null when no answer exists yet.
NodePtr infer_structured_binding_type(const Declaration& d, SymbolTable& st,
                                      const InstanceRegistry* registry,
                                      bool (*source_ok)(const Node&) = nullptr);
