#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

// Undeclared-name diagnostics (#257, #258). Walks the AST after
// build_scopes and rejects uses of a name that the translation unit
// declares NOWHERE ([basic.lookup]/1):
//
//   - an unqualified `NameRef` in a value position (`return undef;`,
//     `int g = undef;`, `f(undef)`, `a + undef`, …);
//   - an unqualified `NameRef` in the type slot of an object
//     declaration at namespace or block scope (`NotAType x;`);
//   - a bare or qualified name in the return type / a parameter type of
//     a function DEFINITION, or in a base-specifier of a class
//     definition (c4, C6 closeout) — silent under a using-directive on
//     the scope chain, where lookup's answer cannot be trusted;
//   - an unqualified `NameRef` in the callee slot of a call
//     (`undef(3);`), unless it is spelled `__name` — every compiler
//     intrinsic is, and none of them is declared anywhere.
//
// Two independent gates keep it one-sided:
//
//   1. Descent is whitelisted, not blacklisted. `decl` / `stmt` / `expr`
//      recognise a fixed set of node kinds and index positions and walk
//      nothing else, so name slots resolved by some mechanism other than
//      ordinary unqualified lookup — member-access right-hand sides,
//      qualified-name components, designated-initializer fields, `goto`
//      labels, mem-initializer names, capture names, base specifiers —
//      are never reached, and neither is the orphaned parse debris the
//      parser leaves behind when it gives up on a declaration. The
//      callee slot IS reached, but gate 2 is what makes that safe: an
//      ADL-found or member callee is invisible to `lookup` from the call
//      site's scope, yet it is always declared somewhere in the TU.
//   2. A name is reported only if it is absent from `SymbolTable::
//      all_decls()` entirely, not merely invisible from the scope the
//      AST suggests. That covers the shapes whose declaring scope is off
//      the apparent lookup chain (template parameters of a head the
//      parser failed to attach, closure captures rewritten by
//      `lower_lambdas`, members reached through an instantiated base).
//
// Templates, concepts, `requires`, lambdas, enums, aliases, classes with
// base classes, and data-member type slots are skipped wholesale.
//
// Consequence: coverage is partial by construction — a typo colliding
// with an unrelated declaration elsewhere in the TU stays silent — but a
// diagnostic implies a genuinely ill-formed program.
void validate_undeclared_names(SymbolTable& st, Diagnostics& diag, Node& root);

// `int f(int a, int b = a)`: a default argument reads no parameter of the same function ([dcl.fct.default]/9); what is
// not evaluated (`sizeof(a)`) may name one. Asked of the parse tree, before the lambda expressions become classes.
void validate_default_arguments(const Node& root, Diagnostics& diag);

// Definition-time lexical lookup excludes dependent bases, including
// unused template bodies and nested classes. Run after dependent-name marking.
void validate_dependent_base_names(SymbolTable& st, Diagnostics& diag, Node& root);
