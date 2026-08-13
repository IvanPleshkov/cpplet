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

bool tree_has_dependent_name_ref(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        // The cached `is_dependent` flag survives substitute() verbatim,
        // so a NameRef substituted into an INSTANCE from a primary's
        // dependent body still reports `is_dependent=true` even though
        // its `resolved_decl` now pins it to a concrete entity (e.g.
        // `using value_type = C;` becomes `using value_type = char;`
        // in `V<char>` — the inner `value_type` NameRef in
        // `using const_pointer = const value_type*;` keeps the stale
        // flag but resolves to the instance's concrete alias). When a
        // `resolved_decl` is available, trust it: only a
        // `TemplateParam` reference is genuinely dependent at lowering
        // time. Fall back to the flag for pre-resolution scans.
        if (n.resolved_decl) {
            return n.resolved_decl->kind == DeclKind::TemplateParam;
        }
        if (n.is_dependent) return true;
    }
    for (const auto& c : n.children) {
        if (c && tree_has_dependent_name_ref(*c)) return true;
    }
    return false;
}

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
