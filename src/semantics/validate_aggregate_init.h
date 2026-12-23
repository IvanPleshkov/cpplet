#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

// #882 — brace-initialisation of a NON-aggregate must call a
// constructor. cpplet's lowerer otherwise falls back to positional
// field writes, so `struct P { P(int); int a, b; }; P p{7, 3};`
// silently stores a=7, b=3 instead of being rejected.
//
// This pass rejects the provably-wrong subset at compile time: `T x{…}`,
// `T x(…)`, `T{…}`, `T(…)`, `return {…};` and the elements of an array,
// whose type is a class `semantics::classify_aggregate` calls no
// aggregate and none of whose constructors takes that many arguments.
// A class that declares none (private data, a virtual function, a
// virtual or non-public base) has the implicit ones only.
//
// Deliberately ONE-SIDED (SILENCE IS NOT VALIDITY). It skips the whole
// class whenever an arity window cannot be computed with certainty —
// template constructors, inherited constructors (`using B::B;`),
// `initializer_list` constructors, parameter packs, or any unrecognised
// parameter-list shape — and it skips empty lists, lists of one element
// that is no literal (copy / conversion need type analysis), pack
// expansions, designated lists, new-expressions and member-init lists,
// and leaves a parenthesised call of a declared constructor to its
// overload resolution.
void validate_aggregate_init(SymbolTable& st, Diagnostics& diag, Node& root);

// #2384: final root-owned array list validation, shared with call SFINAE.
void validate_array_initializers(SymbolTable& st, Diagnostics& diag, Node& root);
