#pragma once

#include "parser/ast.h"

struct Node;
struct Scope;
class SymbolTable;
class InstanceRegistry;

// AST pass — desugars C++ range-based `for (T x : range) body` into
// the standard pre-iteration form:
//
//   {
//       auto& __range_K = range;
//       auto __it_K = __range_K.begin();
//       auto __end_K = __range_K.end();
//       for (; __it_K != __end_K; ++__it_K) {
//           T x = *__it_K;
//           body;
//       }
//   }
//
// The increment lives in the for-header's iteration slot, NOT at
// the tail of the body: `continue` in `body` must still advance the
// iterator ([stmt.cont]), and the older while-shaped desugaring
// looped forever instead (#512).
//
// Runs before `build_scopes` so the synthesised VarDecls / NameRefs
// participate in normal scope-binding and name resolution.
// `auto` deduction happens later via `resolve_auto_types` — the
// desugar pass just plants the syntactic shape.
//
// Notes:
//   * `auto&` is used for `__range_K` rather than `auto&&` — see the
//     comment on `make_auto_ref_type` in the .cpp for why binding a
//     reference (not a copy) is load-bearing.
//   * The synthesised names are interned via `SymbolTable` for
//     stability.
//   * Stops recursion at nested function-shaped boundaries.
void desugar_range_for_loops(SymbolTable& st, Node& root);

// Second half of the desugaring, for the array case of
// [stmt.ranged]/1.3: when `__range_K` names an array, `begin` /
// `end` are NOT member calls — they are `__range_K` and
// `__range_K + N`. The member-call form the syntactic pass plants
// bottoms out in "member-call on non-class type" for every raw
// C array, so this pass rewrites the two initialisers to
//
//   auto __it_K  = &__range_K[0];
//   auto __end_K = &__range_K[0] + N;
//
// (`&__range_K[0]` rather than a bare decayed `__range_K` because
// array-to-pointer decay through a reference-to-array is not
// modelled yet.) `N` is the bound when it is a literal; any other
// bound (`E a[kCount]`, a class-scope constant, a template
// parameter) is NOT copied to the loop, whose scope may not see its
// names — `N` is then `sizeof(__range_K) / sizeof(__range_K[0])`,
// read off the range's own type in every instance (#2570).
//
// Must run AFTER `build_scopes`: deciding "is this an array" needs
// the range expression's declared type, which is only reachable
// once names are bound. Ranges whose type isn't a bounded array —
// containers, dependent types in an un-instantiated template — are
// left in the member-call form.
//
// The third half (#1931) lives in the resolver: once a CLASS range's
// type is proven, overload.cpp `rewrite_range_for_to_adl` keeps the
// member calls when the class has members named both `begin` and `end`
// and otherwise rewrites them to the ADL-only `begin(__range_K)` /
// `end(__range_K)` ([stmt.ranged]/1.3, `NodePayload::is_adl_only`).
void rewrite_array_range_fors(SymbolTable& st, Node& root);

// #2599 — [dcl.array]/3: an array declared with no bound and an
// initializer (`int t[] = {1, 2};`, `char s[] = "abc";`, `static
// constexpr E t[] = {{1}, {2}};`) has the COMPLETE type `T[n]`, n the
// initializer's element count — and every reader of the declaration's
// type (deduction against `T (&)[N]`, `decltype`, `sizeof`, the traits)
// must see it. The parser leaves the bound out and the IR lowerer
// recovered it on its own (`deduced_array_type`), so the front end saw
// `int[]`: `std::size(t)` deduced no `N`. This pass writes the bound
// into the declaration's own ArrayType, once, for every variable. A
// bound is written only when it is provable: a list brace elision may
// regroup ([dcl.init.aggr]/16 — an aggregate element initialised by an
// unbraced clause of another type, or a dependent element type) keeps
// its unknown bound, as does a non-static data member (never
// complete-able, [class.mem]) and a template pattern's list with a pack
// expansion. Those two template shapes (`T a[] = {x, y}`, `int a[] =
// {xs...}`) are completed per instance: `materialize_one` runs the same
// walk over each substituted body (`complete_array_bounds_in_instance`),
// where the element type and the list are concrete — except an aggregate
// class element initialised by unbraced clauses, whose clauses' pins in
// the copy are still the pattern's (`T a[] = {x, x}` with `T = P`). A
// declaration left unbounded keeps the IR's own recovery
// (`Lowerer::deduced_array_type`).
//
// Runs after `mark_dependent_names`: an element type's class and a
// TemplateId head are pinned there.
void complete_array_bounds(SymbolTable& st, Node& root);
// The same for one variable that is no member: a closure copies its type before
// that pass runs.
void complete_array_bound(SymbolTable& st, Node& decl, const Scope* scope);
void complete_array_bounds_in_instance(SymbolTable& st, Node& instance_tree);

// The resolver half of the array case (#2570): a range whose type is
// only known once instances exist — a member array of a class-template
// instance, or one reached through a dependent receiver inside a
// template — keeps the member-call form above, and overload.cpp
// `rewrite_range_for_to_array` turns `__range_K.begin()` /
// `__range_K.end()` into this initialiser once the range's TYPE is
// proven a bounded array: `&__range_K[0]`, or (`end`) `&__range_K[0] +
// sizeof(__range_K) / sizeof(__range_K[0])`, carrying `range_ref`'s
// binding on every receiver.
NodePtr array_range_for_init(const Node& range_ref, bool end);

// The ArrayType a range's type stands for, or null ([stmt.ranged]/1.3
// decides on the TYPE, not on its spelling — #2584): reference / cv
// wrappers AND type aliases are peeled at every layer, so `A3 a`
// (`using A3 = int[3]`), `const A3& r`, `typedef int T3[3]`, an alias
// of an alias and an alias whose target is itself cv-qualified all
// reach the array. The alias chain is followed by THE alias peel
// (deduce.h `peel_type_alias_chain`), looked up from `scope`. Both
// halves of the array case ask it: `rewrite_array_range_fors` and
// overload.cpp `rewrite_range_for_to_array`. Read-only: the result may
// be an alias's target, shared by every declaration naming the alias.
const Node* range_array_type(const Node& t, SymbolTable& st,
                             const Scope* scope,
                             const InstanceRegistry* registry);
