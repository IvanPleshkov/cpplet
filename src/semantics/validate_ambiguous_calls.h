#pragma once

class SymbolTable;
class Diagnostics;
struct Node;

// Diagnoses calls to an overload set where no candidate is the *best
// viable function* ([over.match.best]) — every other viable candidate must
// have a worse (or equal-then-strictly-worse-somewhere) implicit conversion
// sequence, otherwise the call is ill-formed. cpplet's picker used to fold
// the per-argument ranks into one scalar sum and take the minimum, which
// silently accepts such calls; the picker now bails out instead, but a
// discarded-result call then just resolves to nothing and the program runs
// (#263).
//
// Scope: deliberately narrow, so a false report is very unlikely.
// The pass only judges a call when
//   * the callee is an unqualified `NameRef`,
//   * every candidate the name resolves to is a non-template, non-member
//     function declared at namespace scope with a parameter list of
//     fundamental arithmetic types (`bool`, the `char` family without the
//     `charN_t` / `wchar_t` members, the `int` family, `float`, `double`),
//     no default argument and no `...`, and
//   * every argument is a literal or a plain variable whose declared type
//     is one of those same fundamental types.
// Anything else — a class type, a reference or pointer parameter, a
// template, a member function, an argument the pass cannot type — makes
// the whole call unjudged.
void validate_ambiguous_calls(SymbolTable& st, Diagnostics& diag, Node& root);
