#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

// #882 — brace-initialisation of a NON-aggregate must call a
// constructor. cpplet's lowerer otherwise falls back to positional
// field writes, so `struct P { P(int); int a, b; }; P p{7, 3};`
// silently stores a=7, b=3 instead of being rejected.
//
// This pass rejects the provably-wrong subset at compile time: a
// VarDecl initialised by a positional InitList of >= 2 elements whose
// type is a class that `semantics::classify_aggregate` calls
// `DeclaredCtor`, and whose declared constructors cannot accept that
// many arguments.
//
// Deliberately ONE-SIDED (SILENCE IS NOT VALIDITY). It skips the whole
// class whenever an arity window cannot be computed with certainty —
// template constructors, inherited constructors (`using B::B;`),
// `initializer_list` constructors, parameter packs, or any unrecognised
// parameter-list shape — and it skips lists of 0 or 1 elements (value
// init / copy / conversion need type analysis), pack expansions,
// designated lists, `T{…}` prvalue expressions, new-expressions, NSDMIs
// and member-init lists.
void validate_aggregate_init(SymbolTable& st, Diagnostics& diag, Node& root);

// #2384: final root-owned array list validation, shared with call SFINAE.
void validate_array_initializers(SymbolTable& st, Diagnostics& diag, Node& root);
