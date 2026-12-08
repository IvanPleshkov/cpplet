#pragma once

#include <vector>

class SymbolTable;
class Diagnostics;
struct Node;
struct Declaration;
namespace target { struct TargetInfo; }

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
// Two callee shapes are judged, and both require
//   * every candidate to be a non-template, non-deleted function with a
//     parameter list of fundamental arithmetic types (`bool`, the `char`
//     family without the `charN_t` / `wchar_t` members, the `int` family,
//     `float`, `double`), no default argument and no `...`, and
//   * every argument to be a literal or a plain variable whose declared
//     type is one of those same fundamental types.
// On top of that:
//   * an unqualified `NameRef` callee: every candidate the name resolves
//     to is a non-member function declared at namespace scope;
//   * `obj.g(…)` / `p->g(…)` (#239): the receiver is a plain variable of a
//     base-less, non-template class (so the class's own declarations of
//     the name are the whole candidate set — no hiding, no
//     using-declaration merge), and every candidate is a non-static member
//     with the same cv-qualification, which makes the implicit object
//     argument's conversion sequence identical across the set.
// Anything else — a class type, a reference or pointer parameter, a
// template, a static member, a mixed-cv overload set, an argument the pass
// cannot type — makes the whole call unjudged.
void validate_ambiguous_calls(SymbolTable& st, Diagnostics& diag, Node& root);

// #2895 — the same ranking as a PROOF for one call in a SFINAE context
// (a requires-expression, a `decltype` in a signature), where an
// ambiguous call is a substitution failure ([over.match.best]/3,
// [temp.deduct.general]/8). `candidates` is the call's WHOLE candidate
// set as the caller gathered it — completeness (lookup, ADL, point of
// declaration) is the caller's burden; `arg_types` are the argument
// types (a reference and cv are peeled here; a bit-field argument must
// not be passed: its promotion depends on its width, not its type).
// `member_of` is the receiver's class for `obj.g(…)`, null for a call
// by name. True when the set passes the gate this pass applies to the
// same callee shape (or, by name, is static members only), every
// argument is one of its fundamental types, and no viable candidate is
// better than every other. False: not ambiguous, or not judged.
bool arithmetic_call_provably_ambiguous(
        const std::vector<const Declaration*>& candidates,
        const Declaration* member_of,
        const std::vector<const Node*>& arg_types,
        const target::TargetInfo& ti);
