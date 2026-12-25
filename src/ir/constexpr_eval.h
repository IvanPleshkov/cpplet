#pragma once

#include <functional>

class Diagnostics;
struct Node;

namespace ir {

struct Module;
class ConstantEvaluator;

// Phase N v1 — check every `static_assert` collected during lowering
// by handing its condition expression to `ConstantEvaluator::evaluate_expr`.
// Reports diagnostics via `diag` for each assertion that:
//   * evaluates to false (with the source-supplied message if any),
//   * fails to evaluate at all (placeholder reach, unsupported op, …).
//
// `module` is the one `evaluator` has loaded. `only_named`: the assertions of an instance of a
// class template that nothing needs complete are not judged (named_only.h).
void evaluate_static_asserts(Module& module, ConstantEvaluator& evaluator,
                              Diagnostics& diag,
                              const std::function<bool(const ::Node& instance)>& only_named = {});

}  // namespace ir
