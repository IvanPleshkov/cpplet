#pragma once

struct Node;
class SymbolTable;

// C++26 P1061 — structured-binding pack expansion.
//
// Rewrites `auto [a, ...rest, z] = init;` so the pack `...rest`
// is replaced by `pack_size` explicit synth bindings
// (`__pk_K_0`, `__pk_K_1`, …). Uses of the pack name in the
// enclosing scope are rewritten too:
//
//   * `PackExpansion(NameRef rest)`  → expanded list of NameRefs
//     to the synth bindings, spliced into the parent's children
//     in place of the PackExpansion node.
//   * `PackIndex(NameRef rest, Expr i)` → `NameRef synth_i` after
//     folding `i` to a constant.
//   * `SizeofPack(NameRef rest)`     → `IntegerLit pack_size`.
//
// `pack_size` is computed from the init's inferred type:
//
//   - Built-in array `T[N]`              → pack_size = N - (#non-pack).
//   - Tuple-like (matching `std::tuple_size<T>` specialisation)
//                                         → pack_size from
//                                           `tuple_size_v<T>` per
//                                           [dcl.struct.bind]/4.1.
//   - Class aggregate                    → pack_size from own-
//                                           field count.
//
// Runs BEFORE `desugar_tuple_like_bindings` so the downstream
// rewrite of tuple-like sources sees a normal SBD with all
// names explicit.
void expand_structured_binding_packs(SymbolTable& st, Node& root);
