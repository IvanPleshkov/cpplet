#pragma once

#include <string>

struct Node;
class SymbolTable;
class Diagnostics;

// const-correctness diagnostics (#259). Walks the AST after
// build_scopes and rejects the three mutations of a const object that
// cpplet used to execute silently:
//
//   const int x = 5;  x = 10;              // [expr.ass]/1
//   struct S { int v; void f() const { v = 9; } };   // [class.this]
//   const int x = 5;  int* p = &x;         // [conv.qual] / [dcl.init.ref]
//
// Every check is one-sided — it fires only when the mutated entity is
// pinned down exactly:
//
//   * the assignment / `++` / `--` target is a bare identifier that
//     ordinary lookup resolves to exactly one variable or parameter.
//     Member chains, subscripts, dereferences, calls and casts are all
//     skipped, so nothing whose constness depends on a computed type is
//     ever judged;
//   * "the variable is const" means the qualifier is written on the
//     declaration's own type slot, at the top level or behind one
//     reference (`const int`, `const int&`, `int* const`). A
//     `const int*` pointee is not the pointer, and a `constexpr` slot
//     carries no `QualifiedType` wrapper at all, so both are left alone;
//   * inside a member function marked `const`, a bare identifier (or
//     `this->m`) that resolves to a non-static, non-`mutable` data
//     non-reference member of a class is reported. Locals, parameters,
//     statics and members reached through some other object resolve elsewhere
//     and say nothing;
//   * a pointer/reference initializer is judged only in the exact shape
//     `T* p = &name;` / `T& r = name;` written with the pointer or
//     reference type spelled out, where `name` is a const variable and
//     the pointee/referent slot is not const. `auto`, casts, function
//     calls and array decay are skipped.
//
// Coverage is partial by construction, but a diagnostic implies a
// genuinely ill-formed program.
void validate_const_correctness(SymbolTable& st, Diagnostics& diag,
                                Node& root);

// #2182: repeat only the bare-variable mutation check after auto deduction.
// Proven scalar/pointer types use the shared cv/alias query; class operators
// remain overload resolution's responsibility. Like the PRE pass, this walks
// the root AST, not eagerly materialized instance bodies in the registry.
void validate_deduced_const_mutations(SymbolTable& st, Diagnostics& diag,
                                      Node& root);

struct Scope;
// A proven builtin mutation of a const scalar/pointer named object.
// Null means unknown or permitted; class/enum operands may overload it.
// Only the lowerer, after selecting the builtin operation, may bypass that
// unresolved-overload guard with builtin_selected.
const Node* const_builtin_mutation_target(const Node& op, SymbolTable& st,
                                          const Scope* scope, bool builtin_selected = false);
// Does the function `fn` return a reference to a const scalar or pointer (`const int& get();`,
// a deduced `auto&` of a member of a const object)? One-sided.
bool returns_const_builtin_lvalue(const Node& fn, SymbolTable& st);
// #888 — the binding checks of the root pass (`T& r = e;` / `T* p = &e;`
// with `e` a const lvalue, a reference initialised by what it provably cannot
// bind) for a declaration in a template INSTANCE, which that pass does not
// walk: the ill-formed operand and the reason in `why`, or null.
const Node* instance_binding_error(const Node& var, SymbolTable& st,
                                   Scope* scope, Diagnostics& diag,
                                   std::string& why);

// #3096 — the object phrase of the diagnostic for a target returned
// above: "const variable 'x'" for a name, "a const lvalue" for a
// built-in `*p` / `p[i]`.
std::string const_mutation_subject(const Node& target);
