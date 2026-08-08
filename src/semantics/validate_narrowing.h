#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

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
