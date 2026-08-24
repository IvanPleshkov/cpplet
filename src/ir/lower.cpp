#include "ir/lower_internal.h"

// Lowerer — AST -> Tree IR.
//
// Phase 3: free functions / scalar types / control flow / direct calls.
// Phase 5: classes / inheritance (single + multi + diamond, non-virtual) /
//          methods (implicit `this` synthesised) / field & method
//          member access / aggregate-init constructors.
//
// Layout philosophy: ir::Class::fields is flattened in C++ declaration
// order (each direct base's flattened fields first, then own).
// Diamond non-virtual inheritance therefore deliberately produces two
// physical copies of a shared ancestor — matching the spec for
// non-`virtual` bases.
//
// Anything outside this surface → `IrKind::Placeholder` (carries reason
// + source loc). Backends fail gracefully when execution reaches one,
// so lowering can grow coverage feature-by-feature.
//
// File split (incremental refactor):
//   - The `Lowerer` class definition lives in `ir/lower_internal.h`
//     (with all methods currently kept inline-in-class for the
//     initial header move; subsequent moves will shift method groups
//     out into per-concern .cpp files).
//   - This file holds the top-level `lower_to_ir` entry plus the
//     small free helpers declared in the header.

namespace ir {
namespace detail {

// #876 — `tree_has_dependent_name_ref` moved to
// `semantics/constraint.cpp`, next to the constraint evaluator whose
// empty-mapping verdicts it gates. The `if constexpr` fold needs the
// identical predicate, and a second copy that drifted would let the
// fold delete a branch the lowering would have kept. Call sites here
// reach it unqualified (it takes a `const Node&`, so ADL finds it).

bool is_lvalue_kind(IrKind k) {
    switch (k) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
        case IrKind::MemberPtrAccess:
        case IrKind::Subscript:
        case IrKind::Materialize:
            return true;
        default:
            return false;
    }
}

// The exact "this expression is an lvalue" test `to_rvalue`
// (lower_internal.h) applies before it wraps a node in
// `LValueToRValue`. Factored out here so that `peel_lvalue_to_rvalue`,
// which UNDOES that wrap when the consumer turns out to need the
// object's address rather than its value (#900), can never drift away
// from the wrap it is supposed to be the inverse of.
bool to_rvalue_wraps(const IrNode& n) {
    if (is_lvalue_kind(n.kind)) return true;
    if (n.kind == IrKind::UnaryOp && n.un_op == UnOp::Deref) return true;
    // Reference-returning calls behave as lvalues — the returned
    // payload is a `Value*` and the interpreter's place path
    // auto-derefs it.
    return (n.kind == IrKind::Call || n.kind == IrKind::VirtualCall)
           && n.type && n.type->kind == TypeKind::Reference;
}

bool is_glvalue_ternary(const IrNode& n) {
    if (n.kind != IrKind::Ternary || n.children.size() != 3) return false;
    auto arm_is_glvalue = [](const IrNode* arm) {
        if (!arm) return false;
        if (is_lvalue_kind(arm->kind)) return true;
        if (arm->kind == IrKind::UnaryOp
            && arm->un_op == UnOp::Deref) return true;
        // A nested ternary arm is a glvalue only if IT satisfies the
        // same rule — a mixed nested ternary is a prvalue, and
        // counting it as a glvalue here makes the OUTER ternary skip
        // materialization and trap on a legal program (#610).
        if (arm->kind == IrKind::Ternary) return is_glvalue_ternary(*arm);
        return false;
    };
    return arm_is_glvalue(n.children[1].get())
        && arm_is_glvalue(n.children[2].get())
        && n.children[1]->type
        && n.children[1]->type == n.children[2]->type;
}

}  // namespace detail

std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     Diagnostics& diag,
                                     InstanceRegistry& reg) {
    detail::Lowerer L(st, diag, reg);
    return L.lower(root);
}

}  // namespace ir
