#pragma once

// #2300 T5 review round 1 (B1) — <cmath> for the SOFT floating formats
// (x87 double-extended `long double`, and every other format of
// ir/softfloat.h): the executor computes each function in the format of
// its operands, never through binary64.
//
// One entry, `soft_math(op, a, b, c, n, out)`, behind the executor's
// `__cpplet_ldmath` / `__cpplet_ldmath_i` intrinsics (std/cmath). The op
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
    Fpclassify = 22,       // i: FP_ZERO 0, FP_INFINITE 1, FP_NAN 2, FP_SUBNORMAL 3, FP_NORMAL 4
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

// The NaN a two-operand <cmath> function returns when an operand is a
// NaN, by the target's C library (`NanRules::libm_two_nan`): glibc's
// generic `x op y` — the arithmetic propagation rule over (x, y): the x87
// format's (glibc's x87 code, bit-exact) and aarch64's; or glibc on x86
// for binary32 / binary64: the second if it is a NaN, else the first.
// Which one is not a rule IEEE 754 fixes (6.2.3), and glibc varies by
// function, build and version (fmod returns the first on glibc 2.39, the
// second on the build the oracle first measured; fma, pow and remainder
// differ again), so the oracle only checks that the payload is an
// input's. The ARITHMETIC operators are different: see soft_propagate_nan.
inline SoftFloat soft_lib_nan2(::target::FloatFormat f, const SoftParams& P,
                               const SoftUnpacked& a, const SoftUnpacked& b) {
    if (soft_nan_rules(P).libm_two_nan == ::target::LibmTwoNan::Arithmetic)
        return soft_propagate_nan(f, P, a, b);
    return soft_pack_nan(f, P, soft_nan_or_invalid(b) ? b : a);
}

// The transcendental ops alone (softtrans.cpp).
SoftFloat soft_transcendental(SoftMathOp op, const SoftFloat& a,
                              const SoftFloat& b, const SoftFloat& c,
                              const ::target::NanRules& nan);

}  // namespace ir
