#include "semantics/fold_variable_templates.h"
#include "ir/lower_internal.h"
#include "ir/dump.h"

#include <sstream>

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
bool yields_operand_lvalue(const IrNode& n) {
    if (n.kind == IrKind::UnaryOp)
        return (n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec)
            && n.children.size() == 1 && n.children[0];
    if (n.kind == IrKind::Assign)
        return n.children.size() == 2 && n.children[0]
            && !result_lend::is_placement_store(n);
    return false;
}

bool to_rvalue_wraps(const IrNode& n) {
    if (is_lvalue_kind(n.kind)) return true;
    if (n.kind == IrKind::UnaryOp && n.un_op == UnOp::Deref) return true;
    // Reference-returning calls behave as lvalues — the returned
    // payload is a `Value*` and the interpreter's place path
    // auto-derefs it.
    if ((n.kind == IrKind::Call || n.kind == IrKind::VirtualCall)
        && n.type && n.type->kind == TypeKind::Reference) {
        return true;
    }
    // #2583 — a GLVALUE conditional ([expr.cond]/4: both arms glvalues
    // of one type and category, the node `lower_expr` builds unloaded)
    // is an lvalue like any other: in a value context it undergoes
    // [conv.lval] through its PLACE (the interpreter's `KTernaryPlace`
    // picks the arm's place, a reference-returning call's included).
    // Evaluated as a bare value it yielded each arm's VALUE form — the
    // bound ADDRESS for an `int& at(int)` arm — so `(c ? at(0) : at(1))
    // + 1` added to an address. Not a class conditional: it is read by
    // the ownership funnels (`own_conditional_arm`, `classify_arg`'s
    // Glvalue shape).
    //
    // #1477 — an ARRAY one is never LOADED, but it is an lvalue of type
    // `T[N]` all the same (`c ? a : b` over two `int[2]`, [expr.cond]/4),
    // so in a value context it undergoes [conv.array] exactly like a
    // named array: `to_rvalue`'s decay arm builds `&(c ? a : b)[0]`
    // through the conditional's PLACE. Refused here, the conditional
    // reached `int* p = …`, `f(int*)`, `+ 1` as the selected array's
    // VALUE image, read as a null pointer ("Subscript on null pointer").
    // The conditional itself keeps its array type: `sizeof`, `decltype`
    // and a reference binding see the array, as [expr.cond]/4 says.
    if (n.kind == IrKind::Ternary) {
        TypePtr t = n.type;
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || t->kind == TypeKind::Struct || t->kind == TypeKind::Void) {
            return false;
        }
        return is_glvalue_ternary(n);
    }
    return false;
}

TernaryArmCategory ternary_arm_category(const IrNode& arm) {
    if (is_lvalue_kind(arm.kind)) return TernaryArmCategory::LValue;
    if (arm.kind == IrKind::UnaryOp && arm.un_op == UnOp::Deref)
        return TernaryArmCategory::LValue;
    if (yields_operand_lvalue(arm)) return TernaryArmCategory::LValue;   // #2500
    if (arm.type && arm.type->kind == TypeKind::Reference)
        return arm.type->ref_is_rvalue ? TernaryArmCategory::XValue
                                       : TernaryArmCategory::LValue;
    if (arm.kind == IrKind::Ternary && arm.children.size() == 3
        && arm.children[1] && arm.children[2]) {
        // #1853 — [expr.cond]/2.1: a throw arm yields nothing; the
        // conditional has the OTHER arm's category.
        if (const IrNode* other = ternary_other_than_throw_arm(arm))
            return ternary_arm_category(*other);
        const TernaryArmCategory a = ternary_arm_category(*arm.children[1]);
        const TernaryArmCategory b = ternary_arm_category(*arm.children[2]);
        return a == b ? a : TernaryArmCategory::PRValue;
    }
    return TernaryArmCategory::PRValue;
}

const IrNode* ternary_other_than_throw_arm(const IrNode& n) {
    if (n.kind != IrKind::Ternary || n.children.size() != 3
        || !n.children[1] || !n.children[2]) {
        return nullptr;
    }
    const bool then_throws = n.children[1]->kind == IrKind::Throw;
    const bool else_throws = n.children[2]->kind == IrKind::Throw;
    if (then_throws == else_throws) return nullptr;
    return then_throws ? n.children[2].get() : n.children[1].get();
}

bool is_glvalue_ternary_arm_leaf(const IrNode& arm) {
    // A nested conditional is each site's own policy (see the header).
    if (arm.kind == IrKind::Ternary) return false;
    return ternary_arm_category(arm) != TernaryArmCategory::PRValue;
}

bool ternary_arms_differ_in_glvalue_category(const IrNode* then_arm,
                                             const IrNode* else_arm) {
    if (!then_arm || !else_arm) return false;
    const TernaryArmCategory a = ternary_arm_category(*then_arm);
    const TernaryArmCategory b = ternary_arm_category(*else_arm);
    return a != TernaryArmCategory::PRValue
        && b != TernaryArmCategory::PRValue && a != b;
}

bool is_glvalue_ternary(const IrNode& n) {
    if (n.kind != IrKind::Ternary || n.children.size() != 3) return false;
    auto arm_is_glvalue = [](const IrNode* arm) {
        if (!arm) return false;
        if (is_glvalue_ternary_arm_leaf(*arm)) return true;
        // A nested ternary arm is a glvalue only if IT satisfies the
        // same rule — a mixed nested ternary is a prvalue, and
        // counting it as a glvalue here makes the OUTER ternary skip
        // materialization and trap on a legal program (#610).
        if (arm->kind == IrKind::Ternary) return is_glvalue_ternary(*arm);
        return false;
    };
    // #1890 — the same-type test `lower_expr` builds the node by: one
    // object type whether an arm is spelled through a reference or not
    // (#1337's `peel_ref`), so `c ? bx.get() : *p` — `(Reference
    // (Struct N))` against `(Struct N)` — is the glvalue it was built as.
    // #1853 — [expr.cond]/2.1: with ONE throw arm the conditional is a
    // glvalue iff the other arm is (`lower_expr` builds it so).
    if (const IrNode* other = ternary_other_than_throw_arm(n))
        return arm_is_glvalue(other);
    return arm_is_glvalue(n.children[1].get())
        && arm_is_glvalue(n.children[2].get())
        && !ternary_arms_differ_in_glvalue_category(n.children[1].get(),
                                                    n.children[2].get())
        && glvalue_arms_object_type(n.children[1]->type,
                                    n.children[2]->type) != nullptr;
}

TypePtr glvalue_arms_object_type(TypePtr a, TypePtr b) {
    const auto peel_ref = [](TypePtr t) -> TypePtr {
        return t && t->kind == TypeKind::Reference && t->pointee ? t->pointee
                                                                 : t;
    };
    a = peel_ref(a);
    b = peel_ref(b);
    if (!a || !b) return nullptr;
    if (a == b) return a;
    // #2391 — [expr.cond]/5: two lvalue bit-fields (or a bit-field and an
    // object) of ONE declared type are lvalues of that type; the
    // result is a bit-field, and storing through it stores into the
    // selected one. The IR types a bit-field by its width too
    // (`IntPayload::field_bits`), so `unsigned a : 3` and `unsigned c : 4`
    // are two types here and only that decoration may differ. The
    // conditional takes the wider (a plain object's type is the widest):
    // the place of the selected arm carries its own width.
    if (a->kind == TypeKind::Int && b->kind == TypeKind::Int
        && (a->int_.field_bits || b->int_.field_bits)
        && a->int_.kind == b->int_.kind && a->enum_of == b->enum_of
        && a->int_.has_enum_promotion == b->int_.has_enum_promotion
        && (!a->int_.has_enum_promotion
            || a->int_.enum_promotion == b->int_.enum_promotion)) {
        if (!a->int_.field_bits) return a;
        if (!b->int_.field_bits) return b;
        return a->int_.field_bits >= b->int_.field_bits ? a : b;
    }
    return nullptr;
}

bool value_aliases_glvalue(const IrNode& n) {
    switch (n.kind) {
        case IrKind::LValueToRValue:
            return true;
        case IrKind::Ternary:
            if (n.children.size() < 3) return false;
            return (n.children[1] && value_aliases_glvalue(*n.children[1]))
                || (n.children[2] && value_aliases_glvalue(*n.children[2]));
        case IrKind::ExprBlock:
        case IrKind::Block:
            return !n.children.empty() && n.children.back()
                && value_aliases_glvalue(*n.children.back());
        default:
            return false;
    }
}

// #979 — see the declaration in lower_internal.h. Deliberately NOT
// routed through `canonical::spell` / `spell_tid_canonical`: those
// two spell TYPE IDENTITY / SCOPE-WALK PATHS for the instance
// registry and must never be repurposed for a diagnostic tail (the
// registry-key and scope-walk spelling contracts are landmines in
// their own right — see CLAUDE.md). This is a separate, bounded,
// best-effort spelling with its own job: name what a Placeholder was
// looking at, not identify a template instance.
std::string spell_ast_expr(const Node& n) {
    std::string out;
    switch (n.kind) {
        case NodeKind::NameRef:
            out = n.text.empty() ? std::string("<name>")
                                  : std::string(n.text);
            break;
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                if (i) out += "::";
                out += n.children[i] ? spell_ast_expr(*n.children[i])
                                      : std::string("?");
            }
            if (out.empty()) out = "<qualified-name>";
            break;
        case NodeKind::MemberAccess: {
            std::string base = (!n.children.empty() && n.children[0])
                ? spell_ast_expr(*n.children[0]) : std::string("?");
            std::string field = (n.children.size() > 1 && n.children[1])
                ? spell_ast_expr(*n.children[1]) : std::string("?");
            out = base + std::string(punct_spelling(n.punct_id)) + field;
            break;
        }
        case NodeKind::TemplateId:
            out = (!n.children.empty() && n.children[0])
                ? spell_ast_expr(*n.children[0]) + "<...>"
                : std::string("<...>");
            break;
        case NodeKind::CallExpr:
            out = (!n.children.empty() && n.children[0])
                ? spell_ast_expr(*n.children[0]) + "(...)"
                : std::string("(...)");
            break;
        default:
            out = std::string("<") + std::string(node_kind_name(n.kind))
                  + ">";
            break;
    }
    // Bounded: a Placeholder reason clusters on the FULL string
    // (tools/placeholder-census.sh), so a long expression must not
    // blow the tail up — truncate with a stable marker instead of
    // letting an arbitrarily deep member-access chain through.
    constexpr std::size_t kCap = 60;
    if (out.size() > kCap) {
        out.resize(kCap - 3);
        out += "...";
    }
    return out;
}

std::string spell_ir_type_for_reason(TypePtr t) {
    if (!t) return "<untyped>";
    std::ostringstream oss;
    dump_type(oss, *t);
    return oss.str();
}

}  // namespace detail

Module::Module(const ::target::Target& t) : target(t) {}

std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     Diagnostics& diag,
                                     InstanceRegistry& reg,
                                     const target::Target& tgt,
                                     std::string_view input_path) {
    // #2791 — the global variables are collected from `root` once, at
    // the start of lowering, and nothing can insert a declaration into
    // it afterwards: a variable-template object first named by an
    // instance lowering itself creates (`instantiate_member_template_
    // late`) could never be emitted. While lowering runs, such a use
    // keeps the value fold it always had; an object declared before
    // lowering is still named.
    struct CloseVarTemplateObjects {
        SymbolTable& st;
        bool prev;
        explicit CloseVarTemplateObjects(SymbolTable& s)
            : st(s), prev(s.var_template_objects_closed()) {
            st.set_var_template_objects_closed(true);
        }
        ~CloseVarTemplateObjects() {
            st.set_var_template_objects_closed(prev);
        }
    } close_objects(st);
    // #3296 — an instance made here is folded like any other. Lowering
    // declares nothing in the root; it sets parts of an expression aside
    // while it reads the rest (a new-placement) and puts them back.
    semantics::FoldMapWindow fold_maps(st, "lower_to_ir");
    detail::Lowerer L(st, diag, reg, tgt, input_path);
    return L.lower(root);
}

}  // namespace ir
