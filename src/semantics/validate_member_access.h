#pragma once

#include <string_view>

enum class KeywordId;
struct Declaration;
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

// The name a class is declared with: `W` for `n::W<int>`, the key that names an instance.
std::string_view declared_class_name(const Declaration& cls);

// Late/on-use access proofs for selected members and member-pointer receivers.
// An unknown or potentially privileged context gives no verdict.
bool selected_member_provably_inaccessible(SymbolTable& st, const Node& access,
    const Declaration& member, const Scope* from);
// The same for a member that lookup in the class `naming` finds in `holder`, that class or a
// base of it ([class.access.base]/5); the base path itself is not judged. `through_object`:
// it is named as `object.m` ([class.protected]).
bool member_provably_inaccessible(const Declaration& naming, const Declaration& holder,
                                  const Declaration& member, const Scope* from,
                                  bool through_object = false);
// `from` is in no member and no friend of `cls`, of its bases or of a class derived from it.
bool context_is_unprivileged(const Declaration& cls, const Scope* from);
// Is there a `using B::operator T;` in `cls` or a base of it that did not find the function, which has another name
// (`operator int`)? It gives that function another access.
bool imports_an_unread_conversion_function(const Declaration& cls, int depth = 0);
bool base_access_provably_invalid(const Declaration* derived,
    const Declaration* base, const Scope* from);

// Is `member`, of a base of `cls`, public by `using B::member;` in `cls` or in a base of it that is nearer?
bool using_declaration_makes_public(const Declaration& cls, const Declaration& member);
// `object`: the class of the object that a conversion function is called for.
bool selected_conversion_provably_inaccessible(const Declaration& member, const Scope* from,
                                               const Declaration* object = nullptr);
// The destructor of `cls`, which has this access, of a complete object of that class.
bool destructor_provably_inaccessible(const Declaration& cls, KeywordId access, const Scope* from);

// #2240 review — does class declaration `cls` declare a friend of ANY
// shape (function, class, template, or an unfolded `friend …` token)?
// Such a class grants access to contexts the access readers cannot
// always name, so every one-sided access proof declines it.
bool class_has_any_friend(const Node& cls);
// May a friend declaration of `cls` name `from`, or what it is written in?
bool may_be_a_friend(const Node& cls, const Scope* from);
