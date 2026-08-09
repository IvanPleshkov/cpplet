#pragma once

struct Node;
class SymbolTable;

// AST pass — desugars C++ range-based `for (T x : range) body` into
// the standard pre-iteration form:
//
//   {
//       auto __range_K = range;
//       auto __it_K = __range_K.begin();
//       auto __end_K = __range_K.end();
//       while (__it_K != __end_K) {
//           T x = *__it_K;
//           body;
//           ++__it_K;
//       }
//   }
//
// Runs before `build_scopes` so the synthesised VarDecls / NameRefs
// participate in normal scope-binding and name resolution.
// `auto` deduction happens later via `resolve_auto_types` — the
// desugar pass just plants the syntactic shape.
//
// Notes:
//   * `auto` (by-value) is used for `__range_K` rather than `auto&&`
//     since cpplet's reference-binding semantics for prvalues are
//     less battle-tested; this copies the range, which is fine for
//     shallow-copyable iterables (coroutine `Gen` shapes, simple
//     containers).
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
// modelled yet.)
//
// Must run AFTER `build_scopes`: deciding "is this an array" needs
// the range expression's declared type, which is only reachable
// once names are bound. Ranges whose type isn't a bounded array —
// containers, dependent types in an un-instantiated template — are
// left in the member-call form.
void rewrite_array_range_fors(SymbolTable& st, Node& root);
