#pragma once

#include "parser/ast.h"

#include <memory>

class SymbolTable;

// C++20 abbreviated function templates: `void f(auto x)` desugars to
// `template<typename __auto_0> void f(__auto_0 x)`, and
// `void f(Concept auto x)` adds an implicit `Concept<__auto_0>`
// constraint. This pass walks the AST and rewrites every FuncDef /
// FuncDecl — and, #2936, every CtorDef / CtorDecl (`S(auto x)`) — that
// has at least one `auto`-typed parameter:
//
//   - Each `auto` param gets a fresh synthetic template-parameter
//     name (`__auto_0`, `__auto_1`, …) per function.
//   - The param's type slot is rewritten from `BuiltinType auto`
//     (or `ConstrainedAutoType`) to a NameRef of the synth name,
//     marked dependent so substitute treats it as a template
//     parameter.
//   - The function is wrapped in a fresh `TemplateDecl` (or, when
//     already templated, has the synth params appended to the
//     existing `TemplateParamList`).
//   - For each `Concept auto` param a synth `Concept<__auto_N>`
//     atomic constraint is appended to the function's
//     `RequiresClause` (created on demand).
//
// Runs before `build_scopes` so the standard template-decl scope-
// building machinery sees the rewritten AST and treats the function
// as an ordinary template.
void abbreviate_function_templates(SymbolTable& st, Node& root);

// `template<class...>` and `template<template<class> class...>`: the pack of
// a template declaration or of a lambda gets the name `__tpack<position>`, as
// the parser names an unnamed value parameter `__nttp<position>`. What an
// argument is bound to, and with it the identity of the specialization
// ([temp.type]/1), is kept by name. In a head inside of another template the
// depth is a part of these names: `template <int> struct C { template <int>
// int f(); };` has two parameters.
// A type or a template parameter that is no pack gets the name
// `__tparam<position>` when its template, or a member of it, is defined out of
// line: `template <class T> int C<T>::f() { … }` for `template <class> struct
// C { int f(); };` is merged under the names of the declaration. Runs before
// out-of-line definitions are merged.
void name_unnamed_parameters(SymbolTable& st, Node& root);

// #3300 — a base class that is a decltype-specifier gets a name, that of an alias (or alias
// template) declared before the class:
//     template <class T> struct Has : decltype(test<T>(0)) {};
// is read as
//     template <class T> using __base = decltype(test<T>(0));
//     template <class T> struct Has : __base<T> {};
// The name has the class and the place in the source in it, so that it is the same in every
// translation unit. Runs before `stamp_tu_order`.
void name_decltype_bases(SymbolTable& st, Node& root);

// `C T`, `C<X> T` or `ns::C... Ts` in a template head, which the parser takes for a value of the type `C`: the atom
// `C<T, X>` ([temp.param]/4) that it means if `C` is a concept. Null where no name of a concept can stand there.
NodePtr type_constraint_of(const Node& parameter);
// `C` is one: the parameter becomes the type parameter `T`. Gives what is asked of it, for a pack a fold over `atom`.
NodePtr take_type_constraint(Node& parameter, NodePtr atom);
// The class of a lambda is declared at the beginning of the program, where no concept is known yet: `[]<C T>(T x)` is
// written `[]<class T>(T x) requires C<T>` before `lower_lambdas`.
void constrain_lambda_heads(Node& root);

// #2723 — the other placeholder positions: a `C auto` / `C
// decltype(auto)` typing a VarDecl or a FuncDef / FuncDecl return is
// rewritten to the bare `auto` (`BuiltinType auto`) whose ONE child is
// the type-constraint (`C`, `ns::C` or `C<X>`), so deduction reads the
// slot as any `auto` and resolve_auto checks the constraint on the
// deduced type. Parameters are left to the pass above. Runs before
// `lower_lambdas`, so a closure body is rewritten too.
void unconstrain_declared_placeholders(Node& root);

// The pass's step for ONE declaration, for a function built after the
// pass ran: instantiate_closures.cpp's per-instance closure (`synthesize_for_
// lambda`) copies a generic lambda's `auto` parameters out of the
// instance and must give its `operator()` the member-template shape the
// primary closure got from this pass. `decl` holds a FuncDef / FuncDecl
// (wrapped in a fresh TemplateDecl; `decl` then owns it) or a
// TemplateDecl (its parameter list extended). The synthetic names are
// fresh per call (`__auto_0`, …): they only have to be unique within
// the one function's template-parameter scope. True when it changed.
bool abbreviate_function_template(SymbolTable& st,
                                  std::unique_ptr<Node>& decl);

// Read-only counterpart of the placeholder-parameter rewrite. True for a
// ParamList with an auto/Concept-auto parameter, including cv/ref/pointer
// wrappers; return-type auto does not make a function templated.
bool has_placeholder_parameters(const Node& params);
