#pragma once

// #2300 T5 review round 1 (B1) — the EXTENDED-PRECISION EVALUATOR behind
// every soft-format transcendental of <cmath> (exp … lgamma), and the
// exact square root / fused multiply-add of ir/softmath.cpp.
//
// `XF` is a binary floating value with a 256-bit significand (eight
// 32-bit limbs) and an unbounded (int64) exponent: no overflow, no
// underflow, no subnormals inside the evaluator. Every operation
// TRUNCATES its exact result to 256 bits and records whether anything was
// cut (`inexact`), so an exactly representable result (a product of two
// 64-bit significands, a sum aligned within the buffer, an exact square
// root) stays exact and rounds exactly once into the target format
// (`xf_round`).
//
// Integer-only, like ir/softfloat.h: no host floating type and no
// builtin appears here (the host's `long double` may not be x87, and
// cpplet compiles this file too). Plain C++17.
//
// Accuracy: each transcendental is evaluated to a relative error far
// below 2^-128 (argument reductions with constants to 256 bits; the
// trigonometric reduction of a huge argument through 2/pi to ~16900
// bits, Payne-Hanek), so the one rounding into a 64-bit significand is
// correct unless the exact value lies within that error of a rounding
// boundary. The bound each function is held to, and the oracle that
// checks it, are in docs/design/target-abi.md §6 and
// tools/softmath-oracle.*.

#include <array>
#include <cstdint>

#include "ir/softfloat.h"

namespace ir {

struct XF {
    bool neg = false;
    bool zero = true;
    bool inexact = false;      // nonzero bits were cut below `m`
    // value = M * 2^(exp - 256), M = m read as a 256-bit integer
    // (limb 0 least significant) with its top bit set: |value| is in
    // [2^(exp - 1), 2^exp).
    std::int64_t exp = 0;
    std::array<std::uint32_t, 8> m{};
};

XF xf_zero(bool neg = false);
XF xf_from_i64(std::int64_t v);
// m * 2^e exactly (m != 0 or a zero).
XF xf_from_u64(std::uint64_t m, std::int64_t e, bool neg = false);
// A finite soft value, exactly.
XF xf_from_unpacked(const SoftUnpacked& u);
// m * 2^e exactly, m up to 128 bits.
XF xf_from_wide(const Wide& m, std::int64_t e, bool neg = false);
XF xf_add(const XF& a, const XF& b);
XF xf_sub(const XF& a, const XF& b);
XF xf_mul(const XF& a, const XF& b);
XF xf_div(const XF& a, const XF& b);          // b != 0
XF xf_div_small(const XF& a, std::uint32_t d);   // d != 0
XF xf_sqrt(const XF& a);                      // a >= 0
XF xf_ldexp(XF a, std::int64_t n);
XF xf_neg(XF a);
XF xf_abs(XF a);
int xf_cmp_abs(const XF& a, const XF& b);
int xf_cmp(const XF& a, const XF& b);
// The nearest integer of |a| < 2^62 (ties away from zero).
std::int64_t xf_round_i64(const XF& a);
// `a` rounded once to format f (ties to even), `inexact` as the sticky.
SoftFloat xf_round(const XF& a, ::target::FloatFormat f,
                   SoftFlags* flags = nullptr);

// Constants to 256 bits.
const XF& xf_pi();
const XF& xf_ln2();
const XF& xf_ln10();

// The functions on XF arguments (finite; domains checked by the caller).
XF xf_exp(const XF& x);        // |x| < 2^20
XF xf_expm1(const XF& x);      // |x| < 2^20
XF xf_log(const XF& x);        // x > 0
XF xf_log1p(const XF& x);      // x > -1
XF xf_atan(const XF& x);
XF xf_sin_small(const XF& r);  // |r| <= pi/2 (no reduction)
XF xf_cos_small(const XF& r);
// x = q * pi/2 + r, |r| <= pi/4: the quadrant q mod 4 and r. x is a
// finite soft value (any magnitude).
int xf_reduce_pi2(const SoftUnpacked& x, XF& r);

// Exact gamma sign from the existing reflection parity reduction.
int soft_gamma_sign(const SoftFloat& a);

}  // namespace ir
