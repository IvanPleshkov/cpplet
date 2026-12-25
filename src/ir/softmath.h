#pragma once

// #2300 T5 review round 1 (B1) — <cmath> for the SOFT floating formats
// (x87 double-extended `long double`, and every other format of
// ir/softfloat.h): the executor computes each function in the format of
// its operands, never through binary64.
//
// One entry, `soft_math(op, a, b, c, n, out)`, behind the executor's
// `__cpplet_<p>math` / `__cpplet_<p>math_i` intrinsics (std/cmath; p =
// f, d, ld and, since #2572, f32, f64, f128 — one per type). The op
// numbers are a CONTRACT with std/cmath's `__cpplet_ldm` constants:
// renumber both or neither.
//
//   EXACT ops (softmath.cpp) — correctly rounded or exact by
//   construction, integer arithmetic on the encoding: rounding to
//   integers, ldexp / frexp / logb / ilogb / modf, nextafter / nextup /
//   nextdown, sqrt, fma (one rounding), fmod / remainder / remquo,
//   copysign / fabs, fmin / fmax / fdim and the C23 fmaximum family,
//   fpclassify / signbit, lrint / lround.
//   TRANSCENDENTAL ops (softtrans.cpp) — the XF evaluator of
//   ir/softtrans.h, rounded once.
//
// Edge semantics (infinities, NaNs, signed zeros, poles, domain errors
// and the values returned) are glibc's for `long double` on x86, which
// follows IEEE 754 / C Annex F; a domain error returns the x87 real
// indefinite (the default NaN), a NaN operand is returned quieted.
// <cmath> here sets no errno (math_errhandling is MATH_ERREXCEPT, and
// cpplet raises no floating-point exceptions).

#include <cstdint>

#include "ir/softfloat.h"

namespace ir {

enum class SoftMathOp : int {
    // exact
    Floor = 1,
    Ceil = 2,
    Trunc = 3,
    Round = 4,             // halfway away from zero
    Rint = 5,              // = nearbyint: to nearest, ties to even
    Ldexp = 6,             // a * 2^n (scalbn, scalbln)
    Frexp = 7,             // f: the fraction, i: the exponent
    Logb = 8,
    Ilogb = 9,             // i
    ModfFrac = 10,         // the fractional part (the integral one is Trunc)
    NextAfter = 11,        // = nexttoward(long double, long double)
    Sqrt = 12,
    Fma = 13,
    Fmod = 14,
    Remainder = 15,
    Remquo = 16,           // f: the remainder, i: the quotient's low 3 bits, signed
    Copysign = 17,
    Fabs = 18,
    Fmin = 19,
    Fmax = 20,
    Fdim = 21,
    Fpclassify = 22,       // i: glibc's FP_NAN 0, FP_INFINITE 1, FP_ZERO 2, FP_SUBNORMAL 3, FP_NORMAL 4
    Signbit = 23,          // i
    Lrint = 24,            // i, n = the destination's width in bits
    Lround = 25,           // i, likewise
    NextUp = 26,
    NextDown = 27,
    Fmaximum = 28,
    Fminimum = 29,
    FmaximumNum = 30,
    FminimumNum = 31,
    FmaximumMag = 32,
    FminimumMag = 33,
    FmaximumMagNum = 34,
    FminimumMagNum = 35,
    Nan = 36,              // a quiet NaN, payload n (nanl: glibc's strtold("NAN(s)"))
    GammaSign = 37,        // i: sign reported by lgamma_r
    // nexttoward(x, y) of a NaN operand (std/cmath): glibc's `x + y` in
    // long double, whose NaN the target picks (`LibmFn::NextToward`).
    // Both halves of the function's entry are x's format's: nexttoward
    // and nexttowardf are distinct functions (aarch64's double one returns
    // y's NaN where its float one returns x's — measured, #2300 T6 S5).
    TowardSignaling = 38,  // i, in x's format: bit 0, x is a signalling NaN
                           // AS THE LIBRARY SEES IT (the entry's
                           // quiets_args); bits 1-3, the entry's two_nan
    TowardNan = 39,        // in long double: a = x widened, b = y, n the
                           // TowardSignaling word; the NaN result
    // transcendental
    Exp = 50,
    Exp2 = 51,
    Expm1 = 52,
    Log = 53,
    Log10 = 54,
    Log2 = 55,
    Log1p = 56,
    Pow = 57,
    Cbrt = 58,
    Hypot = 59,
    Hypot3 = 60,
    Sin = 61,
    Cos = 62,
    Tan = 63,
    Asin = 64,
    Acos = 65,
    Atan = 66,
    Atan2 = 67,            // atan2(a, b)
    Sinh = 68,
    Cosh = 69,
    Tanh = 70,
    Asinh = 71,
    Acosh = 72,
    Atanh = 73,
    Erf = 74,
    Erfc = 75,
    Tgamma = 76,
    Lgamma = 77,
};

struct SoftMathResult {
    SoftFloat f;
    std::int64_t i = 0;
};

// `op` (a SoftMathOp number) of a, b, c (all of one format) and the
// integer operand n, under the target's NaN rules for that format
// (`TargetInfo::nan_rules`); false for an unknown op.
bool soft_math(int op, const SoftFloat& a, const SoftFloat& b,
               const SoftFloat& c, std::int64_t n, const ::target::NanRules& nan,
               SoftMathResult& out);

// The NaN the two-operand <cmath> function `fn` returns when an operand
// is a NaN (a, b the operands as the function sees them: quieted first
// where the target's library quiets its arguments). One NaN operand: it,
// quieted, by the format's propagation (an invalid x87 encoding gives
// the default NaN). Two: the target's C library's choice for THIS
// function (`NanRules::libm`, `target::LibmTwoNan`) — IEEE 754 leaves it
// open (6.2.3) and glibc chooses per function, per format and per target
// (measured: tools/nan-oracle.sh pins it bit for bit, except for the five
// functions whose choice varies by glibc build or CPU). The ARITHMETIC
// operators are different: see soft_propagate_nan.
// `choice` is the function's own entry: the format's for every function
// but nexttoward, whose entry is its x's format's (nexttoward and
// nexttowardf are two functions computing in `long double`).
inline SoftFloat soft_lib_nan2_by(::target::LibmTwoNan choice, ::target::LibmFn fn,
                                  ::target::FloatFormat f, const SoftParams& P,
                                  const SoftUnpacked& a, const SoftUnpacked& b) {
    if (!soft_nan_or_invalid(a) || !soft_nan_or_invalid(b))
        return soft_propagate_nan(f, P, a, b);
    // glibc's `x op y`: fdim's is `x - y`; every other function's NaN
    // path is `x + y` or `(x * y) / (x * y)`, which choose alike
    const char op = fn == ::target::LibmFn::Fdim ? '-' : '+';
    switch (choice) {
    case ::target::LibmTwoNan::Arithmetic: return soft_propagate_nan(f, P, a, b, op);
    case ::target::LibmTwoNan::Swapped: return soft_propagate_nan(f, P, b, a, op);
    case ::target::LibmTwoNan::First: return soft_propagate_nan(f, P, a, a);
    case ::target::LibmTwoNan::X87LoadedFirst:
        if (a.cls == SoftClass::Invalid) return soft_propagate_nan(f, P, a, b);
        return soft_propagate_nan(f, P, soft_unpack(soft_pack_nan(f, P, a), P), b);
    case ::target::LibmTwoNan::SignalingArithmeticElseFirst:
        if (!soft_is_quiet(a) || !soft_is_quiet(b)) return soft_propagate_nan(f, P, a, b);
        return soft_propagate_nan(f, P, a, a);
    case ::target::LibmTwoNan::Unset:
        break;
    }
    throw std::logic_error("soft <cmath>: unset two-NaN rule (a description bug)");
}
inline SoftFloat soft_lib_nan2(::target::LibmFn fn, ::target::FloatFormat f,
                               const SoftParams& P, const SoftUnpacked& a,
                               const SoftUnpacked& b) {
    return soft_lib_nan2_by(soft_nan_rules(P).fn(fn).two_nan, fn, f, P, a, b);
}

// The transcendental ops alone (softtrans.cpp).
SoftFloat soft_transcendental(SoftMathOp op, const SoftFloat& a,
                              const SoftFloat& b, const SoftFloat& c,
                              const ::target::NanRules& nan);

}  // namespace ir
