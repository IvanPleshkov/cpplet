#pragma once

struct Node;
struct Scope;
class SymbolTable;
class Diagnostics;

// Access-control diagnostics (#262). Walks the AST after build_scopes
// and rejects a `obj.member` read of a member the class declared
// `private:` or `protected:` from a context that is provably outside
// the class ([class.access.general]/4):
//
//   class C { int secret = 42; public: int get(); };
//   int main() { C c; return c.secret; }   // error
//
// One-sided by construction — the pass fires only when the whole
// picture is known exactly, and skips anything it cannot pin down:
//
//   * the object must be written as a bare identifier that ordinary
//     lookup pins to exactly one variable or parameter whose declared
//     type is a bare identifier naming exactly one non-template class
//     definition — behind at most a cv-qualifier, one reference, and,
//     for the `->` form, one pointer level. Temporaries, casts, member
//     chains, `this`, aliases, template-ids, arrays, smart pointers and
//     everything dependent all fail this and are skipped;
//   * bases do not matter: only the class's OWN declarations of the name
//     are read, and an entry a using-declaration brought in (the base's
//     Declaration, carrying the base's access) makes the check bail;
//   * friends: a class whose friend declarations cannot all be read is
//     not judged, and a namespace-scope function whose name matches one
//     of its friend functions is never judged against it (#2237);
//   * every declaration of the member name found *directly* in the
//     class scope must carry `private`/`protected` — a single public
//     overload makes the access potentially valid, so nothing is said
//     (a protected STATIC member is not judged: a friend of a derived
//     class may reach it).
//
// #2237 adds QUALIFIED names — the callee of `C::f(…)` / `C<int>::f<…>(…)`
// and the operand of `&C::f` — judged for PRIVATE member functions only,
// in function bodies (and, outside templates, anywhere but a declarator).
// Explicit specialisations and instantiations are exempt except for
// their bodies, default arguments and initialisers ([temp.spec.general]/6).
// Explicit receivers (`obj.B::f<T>()`) use the same qualified target
// reader. Outside member/friend contexts they also check non-public
// members and base paths; an unknown context or base graph stays unjudged.
//
// The use site is gated just as hard: the walk never descends into a
// `ClassDecl`, and skips out-of-line member definitions
// (`void C::f() { … }`), so every context that could be a member, a
// nested class, or a friend body is out of reach. Coverage is partial,
// but a diagnostic implies a genuinely ill-formed program.
void validate_member_access(SymbolTable& st, Diagnostics& diag, Node& root);

// #2240 — true when `name` (`C::f`, `C<int>::f<…>`, …) provably names a
// member function every declaration of which is a PRIVATE member of a
// friendless class, and `from` — the requirement's DEFINITION scope —
// lies outside that class. The constraint evaluator reads it as an
// unsatisfied requirement: access checking is part of substitution
// ([temp.deduct.general]/8). False = accessible or unknown.
bool qualified_member_provably_private(SymbolTable& st, const Node& name,
                                       const Scope* from);

// Late/on-use access proofs for selected members and member-pointer receivers.
// An unknown or potentially privileged context gives no verdict.
struct Declaration;
bool selected_member_provably_inaccessible(SymbolTable& st, const Node& access,
    const Declaration& member, const Scope* from);
bool base_access_provably_invalid(const Declaration* derived,
    const Declaration* base, const Scope* from);

bool selected_conversion_provably_inaccessible(const Declaration& member, const Scope* from);

// #2240 review — does class declaration `cls` declare a friend of ANY
// shape (function, class, template, or an unfolded `friend …` token)?
// Such a class grants access to contexts the access readers cannot
// always name, so every one-sided access proof declines it.
bool class_has_any_friend(const Node& cls);
