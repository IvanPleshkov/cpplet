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
