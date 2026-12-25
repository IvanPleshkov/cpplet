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

    // The same for an initializer that only looks constant
    // (`const_evaluable_init`): throws also when it reaches a variable that the
    // program may change. No constant expression reads or writes one
    // ([expr.const]/5), and what it holds is known at its turn of the run.
    virtual Value evaluate_unchanging(const IrNode& expr) = 0;

    // C14 / P2741 — the message of a failed static_assert: evaluate its
    // message expression, `__cpplet_static_assert_message(M.data(),
    // M.size())` (#2300 T7d-1, desugar_static_assert.h), and return the
    // characters the intrinsic copied while `M` was alive. Throws when the
    // evaluation fails (the message is not a constant expression).
    virtual std::optional<std::string>
    evaluate_to_string(const IrNode& expr) = 0;
};

// #691 — an initializer the constant-evaluation sub-Machine can
// run on its own: no reads of this frame's locals, no lvalue
// machinery, no object construction. Whitelisted on purpose;
// anything unlisted keeps the ordinary runtime descent.
// `require_constexpr_callee` asks the stronger question "is this
// initializer a CONSTANT EXPRESSION" (used to tell constant
// initialization of a global from dynamic initialization); a
// `constexpr` variable already answers that by declaration.
inline bool const_evaluable_init(const IrNode& n,
                                  bool require_constexpr_callee) {
    switch (n.kind) {
        case IrKind::IntConst:
        case IrKind::MemberOffsetConst:
        case IrKind::FloatConst:
        case IrKind::BoolConst:
        case IrKind::IsConstantEvaluated:
            break;
        case IrKind::Call:
            // Indirect calls (`callee == nullptr`) evaluate a
            // function-pointer operand — out of scope here. A
            // callee that isn't `constexpr` can't appear in a
            // constant expression at all, so its presence means
            // this initializer is not one.
            if (!n.callee) return false;
            if (require_constexpr_callee
                && !n.callee->is_constexpr && !n.callee->is_consteval)
                return false;
            break;
        case IrKind::BinaryOp:
        case IrKind::UnaryOp:
        case IrKind::Convert:
        case IrKind::Ternary:
            break;
        case IrKind::LValueToRValue: {
            // The value of a `constexpr` arithmetic variable
            // ([expr.const]/8), initialised before its reader.
            const IrNode* g = n.children.size() == 1 ? n.children[0].get() : nullptr;
            return g && g->kind == IrKind::GlobalRef && g->global_ref
                && g->global_ref->is_constexpr && g->global_ref->init
                && g->global_ref->type
                && (g->global_ref->type->kind == TypeKind::Int
                    || g->global_ref->type->kind == TypeKind::Bool
                    || g->global_ref->type->kind == TypeKind::Float);
        }
        default:
            return false;
    }
    for (const auto& c : n.children)
        if (c && !const_evaluable_init(*c, require_constexpr_callee)) return false;
    return true;
}
// …and worth the detour only when a call is involved: pure
// literal arithmetic answers the same either way.
inline bool init_has_call(const IrNode& n) {
    if (n.kind == IrKind::Call) return true;
    for (const auto& c : n.children)
        if (c && init_has_call(*c)) return true;
    return false;
}

// The calls of `n`, a constant expression by its position, are evaluated as
// one ([expr.const]/20): `if consteval` in what they call answers true. Only
// calls of constexpr functions; any other makes `n` no constant expression.
inline void mark_constant_evaluated(IrNode& n) {
    if (n.kind == IrKind::Call && n.callee && n.callee->is_constexpr) n.bool_value = true;
    for (auto& c : n.children)
        if (c) mark_constant_evaluated(*c);
}

}  // namespace ir
