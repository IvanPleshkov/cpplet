#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

// Unconsumed out-of-line member definitions (#562). An out-of-line
// definition binds to an in-class declaration; when no such declaration
// exists the definition is dead code that every later phase quietly
// ignores. Most member kinds eventually die loud at a call site
// ("function 'f' has no body"), but a DESTRUCTOR has no call site — a
// refused `C::~C() { … }` splice simply never runs, which is exactly the
// silent shape #551 fixed and nothing could have caught:
//
//   struct C { int x; };
//   void C::foo() { }     // error: 'foo' is not a member of 'C'
//   struct D { };
//   D::~D() { }           // error: 'D' declares no destructor
//
// One-sided by construction — the pass speaks only when the owner is
// fully pinned down and the member name is provably absent, and stays
// silent about everything else (SILENCE IS NOT VALIDITY):
//
//   * every component of the definition's qualifier must be a non-empty
//     `NameRef`, so a class-template owner (`C<T>::f`, a `TemplateId`)
//     is never judged — those are `merge_out_of_line_template_members`'s
//     business;
//   * the qualifier must resolve, by ordinary lookup from the scope the
//     definition sits in, to exactly one non-template, non-dependent
//     class *definition* (a forward declaration, an alias, an enum and
//     an ambiguous name all suppress the check);
//   * for a named member the check is name-only — the class scope must
//     hold no declaration of that name at all. A signature that matches
//     nothing while the name exists is left to the phases that can
//     compare parameter types. `OperatorName` and conversion-function
//     declarators are skipped outright;
//   * a constructor / destructor definition is judged against the
//     owner's ClassBody (both register under the class's own name, so
//     the scope map cannot tell them apart): the body must declare no
//     `CtorDecl`/`CtorDef` — resp. no `DtorDecl`/`DtorDef` — anywhere
//     under its modifier and template wrappers.
//
// Coverage is partial, but a diagnostic implies a genuinely ill-formed
// program.
void validate_out_of_line_defs(SymbolTable& st, Diagnostics& diag, Node& root);
