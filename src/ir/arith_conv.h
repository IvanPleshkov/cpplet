#pragma once

// The integral promotions ([conv.prom]) and the usual arithmetic
// conversions ([expr.arith.conv]) over IR TYPES, for the two consumers
// that must agree about them (#637): lowering, which TYPES every
// arithmetic node with its common type, and the executor, which WRAPS the
// result to that type's width and decides signed vs unsigned comparison
// and division from it.
//
// #2300 T3 — not a copy of the rules. An IR integer type is a KIND
// (ir.h `IntPayload`), so every function here maps the IR type to its
// kind and asks THE semantics rule (src/semantics/builtin_kinds.h:
// `promoted_int_kind`, `promoted_bit_field_kind`,
// `usual_arithmetic_int_kind`, `usual_arithmetic_float_kind`) with the
// MODULE's target. What the IR adds is only what its types carry beyond
// the kind: a bit-field's own width ([conv.prom]/5) and an unfixed
// enumeration's range promotion ([conv.prom]/3, #2314). The old
// width-modelled copy ("bits < 32 → int32", "rank modelled by width") is
// gone; with it went #2321 (an `unsigned long : 33` bit-field computed at
// 33 bits, because "a width ≥ 32 keeps its own shape").

#include <cstdint>
#include <optional>

#include "ir/ir.h"
#include "semantics/builtin_kinds.h"
#include "target/target.h"

namespace ir {

// The kind a prvalue of IR type `t` has after the integral promotions:
//   * an unfixed enumeration decorated with its [conv.prom]/3 promotion
//     (or a bit-field of enumeration type, /5 last sentence) — that kind;
//   * a bit-field — [conv.prom]/5 by its width (`int` if `int` holds
//     every value of the field, else `unsigned int` if that does), and a
//     field too wide for either promotes as its declared kind does,
//     which leaves it unchanged;
//   * `bool` and every other integer kind — [conv.prom]/1-2, /6.
// Nullopt for a non-integer (or missing) type.
inline std::optional<::target::IntKind> promoted_int_kind_of(
        const ::target::TargetInfo& ti, TypePtr t) {
    if (!t) return std::nullopt;
    if (t->kind == TypeKind::Bool) {
        return semantics::promoted_int_kind(::target::IntKind::Bool, ti);
    }
    if (t->kind != TypeKind::Int) return std::nullopt;
    if (t->int_.has_enum_promotion) return t->int_.enum_promotion;
    if (t->int_.field_bits) {
        if (const std::optional<::target::IntKind> k =
                semantics::promoted_bit_field_kind(t->int_.kind,
                                                   t->int_.field_bits, ti)) {
            return k;
        }
    }
    return semantics::promoted_int_kind(t->int_.kind, ti);
}

// [expr.arith.conv]/1.5: the common kind of two integer operands (each
// promoted first). Nullopt when either is not an integer type.
inline std::optional<::target::IntKind> common_int_kind_of(
        const ::target::TargetInfo& ti, TypePtr lt, TypePtr rt) {
    const std::optional<::target::IntKind> a = promoted_int_kind_of(ti, lt);
    const std::optional<::target::IntKind> b = promoted_int_kind_of(ti, rt);
    if (!a || !b) return std::nullopt;
    return semantics::usual_arithmetic_int_kind(*a, *b, ti);
}

// The executor's view of the two answers above: the VALUE width and
// signedness of the promoted / common kind on the target, which is what
// it wraps a result to and what decides a signed or unsigned comparison
// (#245). An operand the executor holds WITHOUT an integer type is its
// 64-bit signed carrier (`Value`'s `int64_t` payload); it takes part as
// `long long`, the kind of that carrier on every description, until T5
// replaces the carrier (design §6).
inline ::target::IntKind executor_int_kind(const ::target::TargetInfo& ti,
                                           TypePtr t) {
    const std::optional<::target::IntKind> k = promoted_int_kind_of(ti, t);
    return k ? *k : ::target::IntKind::LongLong;
}

inline void promoted_int_shape(const ::target::TargetInfo& ti, TypePtr t,
                               unsigned& bits, bool& sgn) {
    const ::target::IntKind k = executor_int_kind(ti, t);
    bits = ti.int_rep(k).width_bits;
    sgn = ti.is_signed(k);
}

inline void common_int_shape(const ::target::TargetInfo& ti, TypePtr lt,
                             TypePtr rt, unsigned& bits, bool& sgn) {
    const ::target::IntKind k = semantics::usual_arithmetic_int_kind(
        executor_int_kind(ti, lt), executor_int_kind(ti, rt), ti);
    bits = ti.int_rep(k).width_bits;
    sgn = ti.is_signed(k);
}

// Does `t` participate in the usual arithmetic conversions at all?
// (A pointer to data member's carrier is an `Int` too — #2291 —, but it is
// no arithmetic type: `member_of` says so.)
inline bool is_arith_type(const Type* t) {
    return t && !t->member_of && (t->kind == TypeKind::Bool
                 || t->kind == TypeKind::Int
                 || t->kind == TypeKind::Float);
}

// The IR type of an integer prvalue of type `t` after the integral
// promotions (`promoted_int_kind_of`); `t` itself for anything else.
inline TypePtr promoted_int_type(TypeArena& types,
                                 const ::target::TargetInfo& ti, TypePtr t) {
    const std::optional<::target::IntKind> k = promoted_int_kind_of(ti, t);
    return k ? types.int_t(*k) : t;
}

// The common type of a binary arithmetic expression's two operands — i.e.
// the type of the expression itself. Returns `lt` unchanged whenever the
// conversions do not apply (a missing type, or an operand that is not a
// fundamental arithmetic type: pointer, struct, function...), which keeps
// the pointer-arithmetic and class-operator paths on their own rules.
inline TypePtr usual_arith_type(TypeArena& types,
                                const ::target::TargetInfo& ti,
                                TypePtr lt, TypePtr rt) {
    if (!lt || !rt) return lt ? lt : rt;
    if (!is_arith_type(lt) || !is_arith_type(rt)) return lt;
    // [expr.arith.conv]/1.3-1.4: a floating operand decides; of two, the
    // one of greater conversion rank (the ONE rule). Two kinds whose
    // ranks are unordered make the expression ill-formed — semantics'
    // business; the IR keeps the left operand's type rather than guess.
    const bool lf = lt->kind == TypeKind::Float;
    const bool rf = rt->kind == TypeKind::Float;
    if (lf || rf) {
        if (!rf) return lt;
        if (!lf) return rt;
        const std::optional<::target::FloatKind> k =
            semantics::usual_arithmetic_float_kind(lt->float_.kind,
                                                   rt->float_.kind, ti);
        return k ? types.float_t(*k) : lt;
    }
    const std::optional<::target::IntKind> k = common_int_kind_of(ti, lt, rt);
    return k ? types.int_t(*k) : lt;
}

}  // namespace ir
