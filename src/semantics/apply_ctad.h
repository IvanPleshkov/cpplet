#pragma once

#include <string>

class InstanceRegistry;
class SymbolTable;
struct Node;
struct Scope;

namespace semantics {

// Class-template argument deduction ([over.match.class.deduct]).
// Rewrites a bare class-template name that is used as a type into a
// fully-formed `TemplateId(head, TemplateArgList(args…))`; the normal
// instantiation pipeline materialises the concrete instance from
// there.
//
// Two CTAD contexts are handled, both by the same deducer:
//   - a `VarDecl` whose type slot is a `NameRef` / `QualifiedName`
//     naming a class-template primary — `Tmpl x{…}`, `Tmpl x(…)`;
//   - a functional cast / explicit temporary spelled with the bare
//     template name — `CallExpr` and `NewExpr` (`return W(7);`,
//     `f(W{1,2})`, `new W(7)`), where the callee slot is rewritten
//     instead of a type slot.
// Argument holders recognised: `InitList(e0, …)` (brace form),
// `ParenGroup(ArgList(e0, …))` and single-arg `ParenExpr(e0)`.
//
// Guides are tried in standard order, first match wins:
//   0. the copy deduction candidate ([over.match.best]/2.10);
//   1. explicit `DeductionGuide`s attached to the primary (pack-aware:
//      a trailing `PackExpansion` absorbs the tail of the call);
//   2. constructor-derived implicit guides ([over.match.class.deduct]
//      /1.7), synthesised from each ctor without materialising a
//      guide node — for a brace-init call an `initializer_list<E>`
//      ctor is matched first, per [over.match.list]/1;
//   3. the aggregate deduction candidate (/1.8), brace-init only,
//      matching args against the public data members in order;
//   4. a single-array-field fallback for
//      `template<class T, size_t N> struct C { T elems[N]; … };`
//      (std::array, whose explicit guide spells `1 + sizeof...(U)`,
//      which the plain deduce-and-substitute path cannot fold).
// A deduced head that lost its qualifier (`std::vector` → `vector`)
// is rebuilt from the original type node before hand-off, since
// `instantiate_all` looks the primary up through the head as written.
//
// Idempotent / one-sided: no-op when the slot already carries a
// `TemplateId` with a non-empty `TemplateArgList`, when the name
// doesn't resolve to a class-template primary, when the init has no
// arguments to deduce from, or when no guide matches.
//
// Ordering note: this runs BEFORE `resolve_auto_types`, so an `auto`
// in a deduced position is still a placeholder here (#667). It runs again
// behind the instantiation, for the arguments typed by an instance (#3307).
// Did it deduce anything?
bool apply_ctad(SymbolTable& st, Node& root);

// In a template `B b(Traits<T>::k);` has the type of its argument, and with it
// the arguments of `B`, only in an instance: the same for the tree of one that has
// just been made, and for `root` and all instances, for the arguments whose type
// comes from a call that is resolved later (`B b(id(4));`).
bool apply_ctad_in_instance(SymbolTable& st, Node& tree);
// The same for `tree`, a copy that is asked about in `scope`: `decltype(vector(from_range, r))` as a template argument.
bool deduce_classes_in(SymbolTable& st, Node& tree, const Scope* scope);
bool apply_ctad_with_instances(SymbolTable& st, Node& root, InstanceRegistry& registry);

// Is `type`, inferred for an expression in `scope`, a class template whose arguments
// are not deduced yet, or a pointer or a reference to one: `B` of `B(id(4))`, `B*` of
// `new B(id(4))`? Not the injected-class-name, which is a class.
bool is_undeduced_class(const Node& type, const Scope* scope);
// Is an argument of the class that `type` names, at any depth, without its type yet? `W<auto>` and `W<pair&>`
// are what `W<T> mk(T&&)` gives for a variable declared `auto` or `std::pair` whose initializer is waited for.
bool has_undeduced_argument(const Node& type, const Scope* scope);

// Does `n`, a type without template parameters, hold a `C<A>::name` where the class `C<A>` provably has no `name`?
bool holds_missing_member(const Node& n, SymbolTable& st, const Scope* scope);

// The object, the cast or the `new` expression `n` names a class template no class of which is
// deduced ([dcl.type.class.deduct]/2); `why` says it. False: one is, or not all is known.
bool class_provably_not_deduced(SymbolTable& st, const Node& n, const Scope* scope, std::string& why);

}  // namespace semantics
