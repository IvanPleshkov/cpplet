#pragma once

struct Node;

namespace semantics {

// C5 / P1306 — `template for (Type e : { v0, v1, … }) body` expands
// at fold time into a Block of N inner Blocks. Each inner Block
// introduces a fresh `Type e = v_k;` followed by a deep-copy of the
// loop body, so the unrolled iterations have independent storage for
// the loop variable and the body's references to `e` resolve through
// ordinary lookup. The InitList range form is the only one cpplet
// supports today; pack expansion / tuple-like ranges defer.
//
// Walks the AST in place. Idempotent — `TemplateForStmt` nodes are
// replaced by their unrolled Block, so re-running the pass finds
// nothing left to expand.
void expand_template_for(Node& root);

}  // namespace semantics
