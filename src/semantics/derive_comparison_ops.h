#pragma once

struct Node;

// S12 — auto-derive `<`, `<=`, `>`, `>=` from a defaulted
// `operator<=>`. C++20 says that when a class declares a defaulted
// three-way comparison, the four relational operators are synthesised
// alongside (per `[over.match.oper]`/`[class.spaceship]`). cpplet has
// no codegen for these — what we need is for overload resolution to
// find a callable named `operator<` (etc.) when the user writes
// `a < b` against a type with defaulted `<=>`.
//
// This pass runs BEFORE build_scopes. It walks ClassBody nodes; for
// every FuncDecl/FuncDef whose name is `operator<=>` and whose
// `is_defaulted` flag is set, it splices four sibling FuncDecls — one
// per relational operator — into the same ClassBody. The synthesised
// FuncDecls carry a fresh `bool` return type and a deep-copied
// ParamList (qualifiers and `const`-ness are mirrored from the
// source). Subsequent build_scopes / overload resolution sees them
// as ordinary member operators.
//
// Behaviour preserved when the user has explicitly defined any of the
// four operators: we only synthesise from a *defaulted* `<=>`, so a
// hand-written `bool operator<(...)` simply wins on its own merits
// and our synth would create a sibling — which the picker resolves
// like any normal overload set.
void derive_comparison_ops(Node& root);

// Did `derive_comparison_ops` write this definition, from a comparison that is
// `= default`? Such a function is defined when it is used ([class.compare.default]/1),
// and one that would be ill-formed is deleted.
bool is_derived_comparison(const Node& fn);
