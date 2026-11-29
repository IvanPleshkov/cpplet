#pragma once

struct Node;
struct Scope;
class SymbolTable;
struct Declaration;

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

// Same shapes as `object_class`, plus a receiver whose declared type is a
// template-id (`std::deque<int> d;`) — resolved to the PRIMARY class
// template's Declaration, whose `is_template` is therefore true. Only
// facts that do not depend on the template arguments may be read off it;
// today the one caller is the member-call ARITY check, and a parameter
// list's length is such a fact. Still fully pinned down: the template
// name must resolve to exactly one declaration (any specialization in
// scope makes lookup return several and yields null), and the class
// definition must be present. #530.
const Declaration* object_class_or_template(SymbolTable& st, const Node& obj,
                                            Scope* from, bool arrow);

// The class named by a WRITTEN type slot (`It`, `ns::It`, `Tmpl<int>`),
// read from `from`. Same pinned-down standard as `object_class`: at most a
// cv-qualifier and one reference in front, exactly one non-dependent class
// *definition* behind the name, and a template-id resolves to the PRIMARY
// class template. Type aliases are NOT followed — a caller that wants
// `using const_iterator = …` peeled has to do that itself. Null for
// everything else. #518.
const Declaration* class_named_by_type(SymbolTable& st, const Node& type,
                                       Scope* from);

// The scope holding `cls`'s members. For a plain class that is the
// Declaration's own `introduced_scope`; for a class TEMPLATE the
// Declaration introduces the template-PARAMETER scope and the members
// live one level in. Null when the class has no single such scope.
const Scope* class_scope_of(const Declaration& cls);
