#pragma once

struct Node;
struct Scope;
class SymbolTable;
class Diagnostics;

// A one-sided [dcl.init.list]/7 proof for a selected conversion.
// Types are supplied already inferred / alias-reduced by the caller;
// top-level cv and references are peeled here. False includes unknown:
// it is not a guarantee that the conversion is non-narrowing. `never_constant`: the source is known to be no
// constant expression.
bool list_conversion_provably_narrows(const Node& expression,
                                       const Node& source_type,
                                       const Node& target_type,
                                       SymbolTable& st,
                                       const Scope* scope, bool never_constant = false);

// Narrowing-conversion diagnostics (#260). Walks the AST after
// build_scopes and rejects a braced initializer whose only element
// narrows to the declared scalar type ([dcl.init.list]/7):
//
//   int   x{3.5};                  // floating -> integer
//   int   y{4000000000};           // constant that does not fit
//   long  big = …; int z{big};     // wider integer, not constant
//   float f{d};                    // double -> float
//
// Deliberately one-sided — it fires only when BOTH sides are known
// exactly:
//
//   * the destination is a bare `BuiltinType` scalar written directly
//     in the declaration (a `QualifiedType const` / alias / class /
//     pointer / `auto` slot is skipped, so nothing dependent, deduced
//     or user-defined is ever judged);
//   * the source is either a literal (value known, so the
//     "constant expression that fits" carve-out of [dcl.init.list]/7
//     can be applied exactly) or a `NameRef` that ordinary lookup pins
//     to exactly one variable declared with a bare `BuiltinType`
//     scalar. A `const`/`constexpr` source is wrapped in
//     `QualifiedType` and therefore skipped — which is what keeps the
//     constant carve-out honest for names as well.
//
// Everything else — casts, calls, arithmetic, member access, enums,
// user-defined conversions, aggregates with more than one element —
// is left alone on purpose. Coverage is partial by construction, but a
// diagnostic implies a genuinely ill-formed program.
void validate_narrowing(SymbolTable& st, Diagnostics& diag, Node& root);

// `E{1}`, `E e{1};` for an enumeration whose underlying type is not fixed: a number does not initialize one
// ([dcl.init.list]/3.8). Asked when the names are pinned; templates are left out.
void validate_enumeration_lists(SymbolTable& st, Diagnostics& diag, const Node& root);

// [lex.icon]/4 — an integer literal that no type of its candidate list
// can represent is ill-formed when no extended integer type can (cpplet
// gives no literal the type `__int128`): `9223372036854775808`, `18446744073709551615` (no
// `u`), `2147483648z` on ILP32. One error per such literal, at its
// position (T2 review N1; `semantics::integer_literal_kind_of` answers
// nullopt for it, so it has no type anywhere else either). A user-defined
// literal is a call and is not judged.
void validate_integer_literals(SymbolTable& st, Diagnostics& diag, const Node& root);
