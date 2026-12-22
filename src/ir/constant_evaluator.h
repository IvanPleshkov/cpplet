#pragma once

#include "ir/ir.h"

#include <optional>
#include <string>

namespace ir {

// Compile-time evaluation of Tree IR: `static_assert` conditions and
// messages (constexpr_eval.cpp) and the folds that need a call executed —
// template arguments, consteval calls, enumerators (fold_constants.cpp).
//
// The CPS interpreter is the only implementation, by decision and not for
// want of a second one: a constant has ONE evaluator, whatever generates
// the program's code (docs/design/codegen.md §2.2).
class ConstantEvaluator {
public:
    virtual ~ConstantEvaluator() = default;

    // The module the expressions below refer to. Called again after every
    // re-lowering: the previous Module is gone by then.
    virtual void load(const Module& m) = 0;

    // The value of `expr`, evaluated in an empty function frame: only an
    // expression without locals is meaningful. Throws when it cannot be
    // evaluated (a Placeholder, undefined behaviour, a call to a function
    // with no body, …); the caller decides whether that is an error.
    virtual Value evaluate_expr(const IrNode& expr) = 0;

    // C14 / P2741 — the message of a failed static_assert: evaluate its
    // message expression, `__cpplet_static_assert_message(M.data(),
    // M.size())` (#2300 T7d-1, desugar_static_assert.h), and return the
    // characters the intrinsic copied while `M` was alive. Throws when the
    // evaluation fails (the message is not a constant expression).
    virtual std::optional<std::string>
    evaluate_to_string(const IrNode& expr) = 0;
};

}  // namespace ir
