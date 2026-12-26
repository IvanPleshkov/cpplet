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

// The initializer of a `constexpr` variable and the condition of an `if constexpr` are constant
// expressions ([dcl.constexpr]/6, [stmt.if]/2), and so is the message of a static_assert
// ([dcl.pre]/11), also of one that holds. Reported is what cannot be one ([expr.const]/5): it
// calls a function that is not constexpr (`Function::never_constant`), directly or through one
// that is, throws, asks for the order of two variables in memory, or reads a variable that the
// program may change. Whatever else has no value here is left alone.
void check_constant_expressions(const Module& module, ConstantEvaluator& evaluator, Diagnostics& diag);

}  // namespace ir
