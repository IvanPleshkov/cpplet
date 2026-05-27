#pragma once

struct Node;
class SymbolTable;

namespace semantics {

// C5 / P1306 — `template for (Type e : { v0, v1, … }) body` expands
// at fold time into a Block of N inner Blocks. Each inner Block
// introduces a fresh `Type e = v_k;` followed by a deep-copy of the
// loop body, so the unrolled iterations have independent storage for
// the loop variable and the body's references to `e` resolve through
// ordinary lookup. Handles the InitList range form (literal list of
// values) directly. Pack-expansion ranges (`template for (auto x :
// pack...)`) unroll at substitute time via
// `try_unroll_template_for_pack` in `substitute.cpp`.
//
// Walks the AST in place. Idempotent — `TemplateForStmt` nodes are
// replaced by their unrolled Block, so re-running the pass finds
// nothing left to expand.
void expand_template_for(Node& root);

// C5 / P1306 (continued) — tuple-like ranges. Runs AFTER
// scope-builder + instantiation so the range expression's type is
// known. For each `TemplateForStmt` whose range is neither
// `InitList` nor `PackExpansion`, infers the range's type and
// probes `std::tuple_size<T>::value` (using the same
// `select_specialization` + integral_constant-base pattern as
// `expand_structured_binding_packs`). When N is known, replaces
// the TemplateForStmt in place with:
//
//     { auto __range_K = range_expr;
//       { auto loop_var = std::get<0>(__range_K); body }
//       { auto loop_var = std::get<1>(__range_K); body }
//       … }
//
// Per-iteration `loop_var` Declarations are registered manually
// in fresh Block scopes via `st.make_scope` / `st.make_declaration`,
// so subsequent `mark_dependent_names` passes resolve the body's
// NameRefs uniformly. The hidden `__range_K` capture mirrors
// the C++ standard's binding rule: each iteration sees the SAME
// range, evaluated once.
void expand_template_for_tuple_like(SymbolTable& st, Node& root);

}  // namespace semantics
