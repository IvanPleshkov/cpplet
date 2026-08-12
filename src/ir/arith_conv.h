#pragma once

// The usual arithmetic conversions ([expr.arith.conv]) in ONE place.
//
// Two consumers used to disagree about them (#637):
//   - lowering typed every binary arithmetic node with its LEFT operand's
//     type, so `int + long long` came out `int` and the interpreter then
//     wrapped the sum to 32 bits — silent truncation, no diagnostic;
//   - the interpreter already computed a proper common type, but only used
//     it to decide signed-vs-unsigned comparison/division, not the width
//     the result wraps to (that came from lowering's result type).
//
// Both now share the rank model below. Conversion rank is modelled by
// width, which is exact for the fundamental integer types cpplet builds.

#include <cstdint>

#include "ir/ir.h"

namespace ir {

// Width and signedness an integer operand/result has *after* the integer
// promotions ([conv.prom]): everything narrower than `int` — bool, the char
// types and short, signed or not — promotes to a 32-bit signed `int`, since
// `int` represents all of their values. Wider types keep their own shape.
// A non-integer (or missing) type is treated as the full 64-bit payload.
inline void promoted_int_shape(const Type* t, unsigned& bits, bool& sgn) {
    bits = 64;
    sgn = true;
    if (t && t->kind == TypeKind::Bool) {
        bits = 32;
        return;
    }
    if (t && t->kind == TypeKind::Int) {
        bits = t->int_.bits ? t->int_.bits : 64;
        sgn = t->int_.sgn;
    }
    if (bits < 32) {                   // integer promotion: -> `int`
        bits = 32;
        sgn = true;
    }
}

// Width and signedness of the *common type* of two integer operands under the
// usual arithmetic conversions ([expr.arith.conv]/1.5). Both operands promote
// first, so anything narrower than `int` is already a signed 32-bit `int` by
// the time we get here; only then does signedness matter.
//
// This is what decides whether a comparison or a division is signed — NOT
// "either operand is unsigned" (#245). That old heuristic got two shapes
// wrong: a promoted narrow unsigned operand (`unsigned char(0) > int(-1)` is
// a *signed* compare, so true), and a lower-rank unsigned operand meeting a
// wider signed one (`unsigned int(1) > (long long)-1` is signed, so true).
inline void common_int_shape(const Type* lt, const Type* rt,
                             unsigned& bits, bool& sgn) {
    unsigned lb = 0, rb = 0;
    bool ls = true, rs = true;
    promoted_int_shape(lt, lb, ls);
    promoted_int_shape(rt, rb, rs);
    if (ls == rs) {                    // same signedness: the higher rank wins
        bits = lb > rb ? lb : rb;
        sgn = ls;
        return;
    }
    const unsigned ub = ls ? rb : lb;  // width of the unsigned operand
    const unsigned sb = ls ? lb : rb;  // width of the signed operand
    // Unsigned rank >= signed rank -> the unsigned type wins. Otherwise the
    // signed type is strictly wider and represents every value of the
    // unsigned one, so it wins. (The standard's third case — the unsigned
    // counterpart of the signed type — needs a same-width-but-higher-rank
    // pair, which cannot arise once rank is modelled by width.)
    bits = ub >= sb ? ub : sb;
    sgn = ub < sb;
}

// Does `t` participate in the usual arithmetic conversions at all?
inline bool is_arith_type(const Type* t) {
    return t && (t->kind == TypeKind::Bool
                 || t->kind == TypeKind::Int
                 || t->kind == TypeKind::Float);
}

// The common type of a binary arithmetic expression's two operands — i.e.
// the type of the expression itself. Returns `lt` unchanged whenever the
// conversions do not apply (a missing type, or an operand that is not a
// fundamental arithmetic type: pointer, struct, function...), which keeps
// the pointer-arithmetic and class-operator paths on their own rules.
inline TypePtr usual_arith_type(TypeArena& types, TypePtr lt, TypePtr rt) {
    if (!lt || !rt) return lt ? lt : rt;
    if (!is_arith_type(lt) || !is_arith_type(rt)) return lt;
    // [expr.arith.conv]/1.3: if either operand is floating-point, the
    // common type is the one with the greater rank (width).
    const bool lf = lt->kind == TypeKind::Float;
    const bool rf = rt->kind == TypeKind::Float;
    if (lf || rf) {
        if (!rf) return lt;
        if (!lf) return rt;
        return lt->float_.bits >= rt->float_.bits ? lt : rt;
    }
    unsigned bits = 0;
    bool sgn = true;
    common_int_shape(lt, rt, bits, sgn);
    return types.int_t(static_cast<std::uint8_t>(bits), sgn);
}

}  // namespace ir
