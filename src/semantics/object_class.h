#pragma once

struct Node;
class Scope;
class SymbolTable;
class Declaration;

// The class a member-access object belongs to, resolved from declared
// types alone — no type inference, no resolved-AST state. Shared by the
// validator passes that run in the PRE segment (`validate_member_access`,
// `validate_redefinitions`'s member-call arity check), which must agree on
// what "the receiver is provably this class" means.
//
// Returns the class's Declaration only for the fully pinned-down shape:
//
//   * `obj` is a bare identifier that ordinary lookup from `from` pins to
//     exactly one non-dependent variable or parameter;
//   * its declared type is a bare identifier — behind at most a
//     cv-qualifier, one reference, and, for `arrow`, exactly one pointer
//     level. Template-ids, arrays, member pointers, `auto` and two
//     pointer levels all return null;
//   * that identifier names exactly one non-template, non-dependent class
//     *definition* with a class scope.
//
// Everything else (temporaries, casts, member chains, `this`, dependent
// anything) yields null. Callers add their own further gating — the two
// passes need different guarantees about bases, friends and
// using-declarations.
const Declaration* object_class(SymbolTable& st, const Node& obj,
                                Scope* from, bool arrow);
