#pragma once

struct Node;
class Diagnostics;
class SymbolTable;

// #264 — four ill-formed shapes that cpplet used to accept silently, all
// of which surface downstream as a bare `exit 1` or as a runtime
// "kind not yet supported: Placeholder":
//
//   1. redefinition of a variable in one block
//      ([basic.def.odr]/1)                    `{ int x = 1; int x = 2; }`
//   2. (a second function: `validate_redeclarations`, with the names of
//      namespaces and classes)
//   3. duplicate `case` values / two `default` labels in one switch
//      ([stmt.switch]/5)
//   4. a call with too few / too many arguments ([expr.call]/1), in both
//      the free form `f(1, 2)` and the member form `obj.f(1, 2)` /
//      `p->f(1, 2)`. The member form is where a hidden base overload is
//      caught: member lookup stops at the first class that declares the
//      name ([class.member.lookup]/4), so `Base::f(int)` cannot rescue
//      `d.f(10)` once `Derived` declares its own `f()` (#236).
//
// Like every other `validate_*` pass this one is deliberately partial: it
// judges a shape only when the AST pins it down without help from the
// resolver (which has not run yet). Anything template-shaped, anything
// whose parameter types the pass cannot spell unambiguously, and every
// overload set is skipped rather than guessed at. See the comments in the
// .cpp for the individual gates.
//
// Runs right after `validate_ambiguous_calls`, i.e. on the post-desugar,
// post-`build_scopes` AST and before any instantiation.
void validate_redefinitions(SymbolTable& st, Diagnostics& diag, Node& root);

// The labels of each `switch` once more ([stmt.switch]/3), by the values that they have when their names are pinned.
void validate_case_values(SymbolTable& st, Diagnostics& diag, Node& root);

// Repeat only call arity after resolve_ambiguous: a selected comma
// alternative can contribute more than one argument to a call.
void validate_resolved_call_arity(SymbolTable& st, Diagnostics& diag, Node& root);
