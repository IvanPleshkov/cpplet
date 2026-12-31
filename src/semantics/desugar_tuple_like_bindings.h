#pragma once

#include "parser/node_link.h"

#include <memory>

struct Declaration;
struct Node;
struct Scope;
class SymbolTable;
class InstanceRegistry;
using NodePtr = std::unique_ptr<Node>;

// AST pass — desugars tuple-like `auto [a, b] = expr;` into the
// canonical `auto __sb_K = expr; auto& a = get<0>(__sb_K);
// auto& b = get<1>(__sb_K);` form, per [dcl.struct.bind]/4.1.
//
// Detection: the rewrite fires when ordinary lookup of
// `std::tuple_size` from the binding's enclosing scope finds a
// primary template whose specialisation list contains a spec
// matching the init's inferred type. Aggregate / array sources
// fall through unchanged — the lowerer handles them via its
// FieldAccess / Subscript paths.
//
// Why this lives between `bind_capture_types` and
// `mark_dependent_names`: the synthesised VarDecls / NameRefs need
// to participate in normal name resolution + auto deduction, so
// the rewrite must land before those passes run.
//
// The pass keeps the binding's existing `Declaration` objects
// (registered by `register_structured_binding`) and re-points each
// to its new VarDecl. A fresh Declaration is registered for the
// hidden `__sb_K` local. Bindings stay in the enclosing block's
// scope — the rewrite splices statements at parent level rather
// than wrapping in a new Block.
void desugar_tuple_like_bindings(SymbolTable& st, Node& root);

// #2678 — the SAME rewrite, re-asked from the resolve fixpoint
// (resolve_auto.cpp `resolve_auto_types_with_instances`, over the main
// tree and every instance tree) for each structured binding still in
// place. The early pass can decide only when the initializer's type is
// inferable at build_scopes time — a named lvalue or a functional cast.
// A call (`auto [a, b] = mkv();`, `std::make_tuple(…)`, `std::move(t)`)
// has no type until overload resolution has pinned it, and a dependent
// source (`auto& [a, b] = t;` with `T& t`) has none until the instance
// body exists. Left alone, those fell to the member-wise path, which
// binds cpplet's `std::tuple` implementation storage. [dcl.struct.bind]
// /4 puts the tuple-like protocol BEFORE the member-wise one, so the
// rewrite takes over whenever the type becomes known; until then the
// member-wise typer refuses a tuple-like source (the predicate below),
// so no binding of one is ever typed member-wise. Returns the
// number of rewrites, which the caller counts as fixpoint progress.
int desugar_tuple_like_bindings_late(SymbolTable& st, Node& tree,
                                     const InstanceRegistry* registry);

// The late rewrite over the main tree and every live instance tree.
int desugar_tuple_like_bindings_late_all(SymbolTable& st, Node& root,
                                         const InstanceRegistry& registry);

// [dcl.struct.bind]/4 — THE predicate for "is E tuple-like": a class
// type (reference / cv peeled) for which `std::tuple_size<E>` names a
// specialisation that is COMPLETE and has a member named `value`
// (declared or inherited; a declared-only or `value`-less one leaves E
// member-wise). The standard decides by this trigger ALONE, so a class
// that is also an aggregate with as many members as bindings is still
// tuple-like. Asked by both rewrite passes above AND by the member-wise
// typer (scope_builder.cpp `compute_structured_binding_types`), which
// refuses such a source: member-wise must never type a binding the
// rewrite will take over, or a deduction made from those types in the
// meantime (`auto bx = boxit(x);`) stays stale after the rewrite (#2678).
//
// #2783 — the trigger is asked of E WITH its cv ([dcl.struct.bind]/4
// names `std::tuple_size<E>`): `e_const` / `e_volatile` are the cv the
// caller knows E has (the written decl-specifiers', and for a reference
// binding the initializer's), and for a `reference_binding` the cv the
// source type's own wrappers and aliases carry is added here, so
// `const M cm; auto& [a, b] = cm;` (or `using CM = const M; CM cm;`)
// asks `tuple_size<const M>`, which only a `tuple_size<const T>`
// forwarder answers: a program that declares `tuple_size<M>` alone
// decomposes `cm` member-wise. A by-value e is a copy: only the
// written cv is E's.
bool is_tuple_like_binding_source(SymbolTable& st, const Scope* scope,
                                  const Node& source_type,
                                  bool e_const = false,
                                  bool e_volatile = false,
                                  bool reference_binding = false);

// #2727 — does the type `t` (a structured binding's E) name a template
// parameter visible from `scope`? A dependent E is decided per
// instance ([temp.res]): both build_scopes-time passes (the tuple-like
// rewrite and the binding-pack expansion) leave such a declaration to
// their late legs.
bool type_names_template_parameter(const Node& t, SymbolTable& st,
                                   const Scope* scope);

// The facts of a structured binding declaration's type-specifier that
// decide E's cv ([dcl.struct.bind]/1: e is declared `type_spec e =
// init;`): its written `const` / `volatile`, and whether it declares a
// reference (then the initializer's cv is E's too).
void structured_binding_written_cv(const Node& type_spec, bool& is_const,
                                   bool& is_volatile, bool& is_reference);

// #2725 — the element count of a tuple-like E: `std::tuple_size<E>::
// value`, read from the selected specialisation's own `value`
// initializer or its `integral_constant<…, N>` base, folded to a
// constant; -1 when it cannot be read. Ask it only after
// `is_tuple_like_binding_source` answered true: the binding-pack
// expansion (expand_structured_binding_packs.cpp) and `template for`
// (expand_template_for.cpp) size a tuple-like E by it BEFORE counting
// data members, as [dcl.struct.bind]/4 and [stmt.expand] order them.
int tuple_like_binding_arity(SymbolTable& st, const Scope* scope,
                             const Node& source_type);

// The type T_i of a structured binding that the rewrite above made a variable `auto& a = get<i>(e)`:
// `std::tuple_element<i, E>::type` ([dcl.struct.bind]/4), a reference where T_i is one, which the
// type of the variable does not tell. Null when `binding` is no such variable, or T_i is not known yet.
NodePtr tuple_like_binding_type(const Declaration& binding, SymbolTable& st, const InstanceRegistry* registry);
