// require_typed.cpp — see require_typed.h. The definitions live in
// their own TU because `require_typed` mints a Placeholder, which is a
// `Lowerer` member: the header stays include-light (ir.h only) so
// lower_internal.h can include it without a cycle.
#include "ir/require_typed.h"

#include "ir/lower_internal.h"

namespace ir {
namespace detail {

namespace {
std::size_t g_require_typed_ct[static_cast<std::size_t>(TypePos::Count)] = {};
}  // namespace

const char* pos_name(TypePos p) {
    switch (p) {
        case TypePos::CallArg:          return "call-arg";
        case TypePos::MemberBase:       return "member-base";
        case TypePos::SubscriptBase:    return "subscript-base";
        case TypePos::BinaryOperand:    return "binary-operand";
        case TypePos::AssignOperand:    return "assign-operand";
        case TypePos::ReturnValue:      return "return";
        case TypePos::InitValue:        return "init";
        case TypePos::UnaryOperand:     return "unary-operand";
        case TypePos::ConvertOperand:   return "convert-operand";
        case TypePos::Condition:        return "condition";
        case TypePos::ValueRead:        return "value-read";
        case TypePos::DiscardedValue:   return "discarded";
        case TypePos::ByValueParam:     return "by-value-param";
        case TypePos::AggregateElement: return "aggregate-element";
        case TypePos::ConditionalArm:   return "conditional-arm";
        case TypePos::ThrowOperand:     return "throw-operand";
        default:                        return "?";
    }
}

// An operand whose lowered IR type is absent — a call through a callee
// that stayed an unresolved template (`move<auto&>`), a variable whose
// own declared type never resolved (`(Reference ?)`) — cannot be
// classified, cannot pick a constructor, and used to fall through to
// `to_rvalue`: a BITWISE IMAGE of a by-address class. That is the #977
// double free with no diagnostic in front of it (the #1018 shape:
// `push_back(std::move(c))` inside a range-for whose `auto&` never
// resolved handed the callee an image of a `unique_ptr` the caller
// still owned, and both freed it). A by-address class has no honest
// value image, so this is a Placeholder — loud at lowering, and a trap
// with #980's backtrace if the site is ever reached.
//
// Only a MISSING type qualifies. A KNOWN type that is simply not the
// expected class is the "conversion declined" row and keeps its
// existing behaviour.
bool type_unusable(const IrNode& operand) {
    TypePtr t = operand.type;
    if (t && t->kind == TypeKind::Reference) t = t->pointee;
    return !t;
}

std::string untyped_reason(std::string_view what, const Class* cls,
                           const Node& src) {
    std::string reason(what);
    if (cls) reason.append(cls->name);
    reason.append(": argument has no type (");
    reason.append(spell_ast_expr(src));
    reason.append(")");
    return reason;
}

IrNodePtr require_typed(Lowerer& lo, const IrNode& operand, TypePos pos,
                        std::string_view what, const Class* cls,
                        const Node& src) {
    if (!type_unusable(operand)) return nullptr;
    ++g_require_typed_ct[static_cast<std::size_t>(pos)];
    return lo.placeholder(src, untyped_reason(what, cls, src));
}

// The two preconditions are the funnel's own, restated so the question
// is answerable on its own: a slot that is not a class object, or a
// class the lowerer copies BITWISE, has an honest value image whatever
// the operand's type says, and `own_into` declines those before it
// ever gets here. Restating them costs one memoised bit
// (`class_passed_by_address` caches on the `Class`) and buys a helper
// a future consumer can call once `own_into`'s prologue has run (the
// already-a-Placeholder arm, `peel_forwarded_addrof`, `slice_to_base`):
// it restates the two type preconditions, not the whole entry sequence,
// and does not peel a Reference off `target` (D4 review).
IrNodePtr reject_if_untyped_by_address(Lowerer& lo, const IrNode& val,
                                       TypePtr target, TypePos pos,
                                       std::string_view what,
                                       const Node& src) {
    if (!target || target->kind != TypeKind::Struct || !target->class_def) {
        return nullptr;
    }
    Class* cls = target->class_def;
    if (!lo.class_passed_by_address(cls)) return nullptr;
    return require_typed(lo, val, pos, what, cls, src);
}

const std::size_t* require_typed_counts() { return g_require_typed_ct; }

// ---------------------------------------------------------------- C2 (b)
// #1283 — the declaration routes' reference bit. See require_typed.h.
namespace {
std::size_t g_unlowered_ref_refusals = 0;
}  // namespace

const ::Node* declared_reference_type(const ::Node* type_ast) {
    // `lower_type` peels `QualifiedType` before it ever looks at the
    // kind, so `const T&` has to answer the same as `T&` here or the
    // two would disagree about the very same declaration.
    while (type_ast && type_ast->kind == NodeKind::QualifiedType) {
        type_ast = type_ast->children.empty() ? nullptr
                                              : type_ast->children[0].get();
    }
    return (type_ast && type_ast->kind == NodeKind::ReferenceType)
               ? type_ast : nullptr;
}

IrNodePtr refuse_unlowered_reference(Lowerer& lo, bool declared_reference,
                                     TypePtr lowered,
                                     const std::string& what,
                                     const ::Node& src) {
    if (lowered || !declared_reference) return nullptr;
    ++g_unlowered_ref_refusals;
    return lo.placeholder(
        src, "reference to a type that did not lower: " + what);
}

IrNodePtr refuse_unlowered_reference_type(Lowerer& lo,
                                          const ::Node* type_ast,
                                          TypePtr lowered,
                                          const ::Node& src) {
    if (lowered) return nullptr;
    const ::Node* ref = declared_reference_type(type_ast);
    if (!ref) return nullptr;
    // An uninstantiated primary's body: `T&` is SUPPOSED not to lower
    // there, and every such declaration would refuse. The same ground
    // the census exempts as `PrimaryBody`, asked of the type node
    // itself rather than of the whole enclosing function, so a
    // concrete declaration that happens to sit inside a template body
    // still refuses.
    if (tree_has_dependent_name_ref(*ref)) return nullptr;
    std::string what = (!ref->children.empty() && ref->children[0])
                           ? spell_ast_expr(*ref->children[0])
                           : std::string("?");
    what += (ref->punct_id == PunctuatorId::LogicalAnd) ? "&&" : "&";
    return refuse_unlowered_reference(lo, true, nullptr, what, src);
}

std::size_t unlowered_reference_refusals() {
    return g_unlowered_ref_refusals;
}

ClassOf class_of_operand(const IrNode& expr) {
    if (!expr.type) return ClassOf{ClassAnswer::Unknown, nullptr};
    if (expr.type->kind == TypeKind::Struct) {
        // A `Struct` with no `class_def` is a type the lowerer knows
        // is a class but could not attach a definition to: not "not a
        // class" either.
        if (!expr.type->class_def) return ClassOf{ClassAnswer::Unknown, nullptr};
        return ClassOf{ClassAnswer::Yes, expr.type->class_def};
    }
    if (expr.type->kind == TypeKind::Pointer
        || expr.type->kind == TypeKind::Reference) {
        if (!expr.type->pointee) {
            // A half-type — `(Pointer ?)` / `(Reference ?)`, what C2
            // stops minting. The pointee could have been anything.
            return ClassOf{ClassAnswer::Unknown, nullptr};
        }
        if (expr.type->pointee->kind == TypeKind::Struct) {
            if (!expr.type->pointee->class_def) {
                return ClassOf{ClassAnswer::Unknown, nullptr};
            }
            return ClassOf{ClassAnswer::Yes, expr.type->pointee->class_def};
        }
    }
    return ClassOf{ClassAnswer::No, nullptr};
}

// #1140 — see the header. The member-access OBJECT contract: a
// Reference is transparent (a `T&` receiver IS the object), a Pointer
// is not.
ClassOf class_of_object_operand(const IrNode& expr) {
    if (!expr.type) return ClassOf{ClassAnswer::Unknown, nullptr};
    TypePtr t = expr.type;
    if (t->kind == TypeKind::Reference) {
        if (!t->pointee) {
            // A half-type `(Reference ?)` — the referent could have
            // been anything, so the question is unanswered.
            return ClassOf{ClassAnswer::Unknown, nullptr};
        }
        t = t->pointee;
    }
    if (t->kind == TypeKind::Struct) {
        if (!t->class_def) return ClassOf{ClassAnswer::Unknown, nullptr};
        return ClassOf{ClassAnswer::Yes, t->class_def};
    }
    // Every other KNOWN type, Pointer included, is not a class object.
    return ClassOf{ClassAnswer::No, nullptr};
}

// #1140 — see the header.
TypePtr deref_result_type(TypePtr t) {
    if (!t) return nullptr;
    if (t->kind == TypeKind::Reference && t->pointee
        && t->pointee->kind == TypeKind::Pointer && t->pointee->pointee) {
        t = t->pointee;
    }
    if ((t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference)
        && t->pointee) {
        return t->pointee;
    }
    return nullptr;
}

}  // namespace detail
}  // namespace ir
