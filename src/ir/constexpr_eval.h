#pragma once

class Diagnostics;

namespace ir {

struct Module;
class ConstantEvaluator;

// Phase N v1 — check every `static_assert` collected during lowering
// by handing its condition expression to `ConstantEvaluator::evaluate_expr`.
// Reports diagnostics via `diag` for each assertion that:
//   * evaluates to false (with the source-supplied message if any),
//   * fails to evaluate at all (placeholder reach, unsupported op, …).
//
// `module` is the one `evaluator` has loaded.
void evaluate_static_asserts(Module& module, ConstantEvaluator& evaluator,
                              Diagnostics& diag);

}  // namespace ir
