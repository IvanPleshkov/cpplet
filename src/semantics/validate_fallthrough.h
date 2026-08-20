#pragma once

struct Node;
class Diagnostics;
class SymbolTable;

// #496 — a `[[fallthrough]];` statement that no case/default label follows.
//
// [dcl.attr.fallthrough]/1: the attribute may appear only in a statement
// of a switch body, and "the next statement that would be executed after
// the fallthrough statement shall be a labeled statement whose label is a
// case label or default label for the same switch". Both violations are
// ill-formed, diagnostic required — cppreference's own fallthrough example
// (the P3/compile-fail-accepted bucket of #496) ends with exactly the
// trailing-`[[fallthrough]]` form and cpplet used to accept it silently:
// the attribute statement lowers to nothing, so nothing downstream ever
// notices.
//
// One-sided like every other `validate_*` pass. Only two provably-pinned
// shapes fire:
//
//   * the statement sits DIRECTLY in the body block of a switch and no
//     later sibling in that block carries — anywhere in its subtree — a
//     case/default label of that same switch;
//   * the statement has no enclosing switch at all, and the function it
//     lives in mentions no switch whatsoever (so a misparsed or reparented
//     switch cannot be mistaken for an absent one).
//
// A `[[fallthrough]]` in a nested block, in a switch whose body is not a
// block, or in a function that also contains some other switch is left
// alone. SILENCE IS NOT VALIDITY.
void validate_fallthrough(SymbolTable& st, Diagnostics& diag, Node& root);
