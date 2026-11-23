// tools/quad-oracle.cpp (#2300 T6 S3) — the soft engine's IEEE binary128
// against the host's: GCC's `__float128`, whose arithmetic is libgcc's
// soft-fp (correctly rounded, the reference IEEE implementation) and
// whose library is libquadmath. Built by tools/quad-oracle.sh with the
// host compiler against src/ir/softfloat.h, softmath.cpp, softtrans.cpp
// and the target description (the NaN rules of x86_64's `__float128`:
// target::NanRules for IEEEQuad).
//
//   arith N   + - * / and the comparison on N random operand pairs of
//             every class (zeros, subnormals, normals of every binade,
//             the largest finites, infinities, quiet and signalling
//             NaNs), bit for bit, NaNs included;
//   conv N    binary128 <-> binary64 / binary32 / x87 / 64- and 128-bit
//             integers (signed and unsigned), both ways, bit for bit;
//   math N    the exact <cmath> operations (sqrt, fma, fmod, remainder,
//             floor / ceil / trunc / round / rint, nextafter, ldexp,
//             frexp, logb, ilogb, copysign, fabs, fmin, fmax, fdim)
//             against GLIBC's *f128 functions, bit for bit, NaNs and
//             signed zeros included: the C library's <cmath> for this
//             format (the same ldbl-128 code is aarch64's `long double`),
//             whose choices the description states (target::NanRules
//             for IEEEQuad). libquadmath — GCC's own *q library, a
//             second implementation — is compared too: where it agrees
//             with glibc the engine must equal it. The two libraries
//             differ in TWO documented ways — libquadmath's sqrtq returns
//             a signalling NaN unquieted, its hypotq a NaN without its
//             sign — each checked as an exact transform of glibc's
//             result, counted and printed; any other difference fails.
//             atan2 / pow / hypot are compared where an operand is a NaN
//             or an infinity (the special results); C23's eight
//             fmaximum / fminimum against glibc alone (libquadmath has
//             none);
//   text N    strtoflt128 against soft_parse on random decimal and
//             hexadecimal spellings (round trip and near-halfway), and
//             quadmath_snprintf %.Ne / %.Nf / %.Ng / %a against
//             soft_format, string for string.
// Exit 0 when every case agrees.
#include <quadmath.h>
#include <math.h>   // glibc's *f128 (_GNU_SOURCE, which g++ defines)

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>

#include "ir/softfloat.h"
#include "ir/softmath.h"
#include "target/target.h"

using namespace ir;
using target::FloatFormat;
typedef __float128 Q;

static const FloatFormat QF = FloatFormat::IEEEQuad;
static std::mt19937_64 rng(0x2294);
static long bad = 0, cases = 0;
// math mode: per operation, the cases where libquadmath's result differs
// from glibc's (the engine equal to glibc's), and one example of each.
static std::map<std::string, long> quadmath_differs;
static std::map<std::string, std::string> quadmath_example;
// Per operation: how many disagreed, and the first three of each.
static std::map<std::string, long> bad_by_op;

static const target::NanRules& rules(FloatFormat f) {
    return target::default_target().info.nan_rules(f);
}
static Wide qbits(Q v) { Wide w; std::memcpy(&w.lo, &v, 8); std::memcpy(&w.hi, reinterpret_cast<const char*>(&v) + 8, 8); return w; }
static Q qof(const Wide& w) { Q v; std::memcpy(&v, &w.lo, 8); std::memcpy(reinterpret_cast<char*>(&v) + 8, &w.hi, 8); return v; }
static SoftFloat S(Q v) { return soft_from_ieee_wide(QF, soft_params(QF), qbits(v)); }
static Q L(const SoftFloat& s) { return qof(soft_ieee_wide(s, soft_params(QF))); }
static std::string hx(Q v) {
    const Wide w = qbits(v);
    char b[40];
    std::snprintf(b, sizeof b, "%016" PRIx64 "%016" PRIx64, w.hi, w.lo);
    return b;
}
static bool same(Q a, Q b) { return qbits(a) == qbits(b); }

// A random binary128 of any class.
static Q any() {
    const unsigned k = static_cast<unsigned>(rng() % 24);
    Wide w = Wide::from_words(rng(), rng() & ((std::uint64_t{1} << 48) - 1));   // fraction
    std::uint64_t sign = rng() & 1, E;
    switch (k) {
    case 0: E = 0; w = Wide{}; break;                                         // zero
    case 1: E = 0; break;                                                     // subnormal
    case 2: E = 0; w = Wide::from_u64(1 + rng() % 7); break;                  // tiny subnormal
    case 3: E = 0x7fff; w = Wide{}; break;                                    // infinity
    case 4: E = 0x7fff; w.hi |= std::uint64_t{1} << 47; break;                // quiet NaN
    case 5: E = 0x7fff; w.hi &= ~(std::uint64_t{1} << 47); if (w.is_zero()) w.lo = 1; break; // SNaN
    case 6: E = 0x7ffe; break;                                                // huge
    case 7: E = 1; break;                                                     // smallest normals
    case 8: E = 16383 + rng() % 8; w = Wide::from_words(rng() & 0xffff0000ull, 0); break; // short
    case 9: E = 16383 + rng() % 128 - 64; w.lo |= 1; break;
    default: E = 1 + rng() % 0x7ffe; break;
    }
    w.hi |= (E << 48) | (sign << 63);
    return qof(w);
}

static bool is_nan(Q v) { return __builtin_isnan(v); }


static void check(const char* what, Q got, Q want, Q a, Q b, Q c = 0) {
    ++cases;
    if (same(got, want)) return;
    if (bad_by_op[what]++ < 3)
        std::printf("  %s(%s, %s, %s): engine %s, host %s\n", what, hx(a).c_str(), hx(b).c_str(),
                    hx(c).c_str(), hx(got).c_str(), hx(want).c_str());
    ++bad;
}

// A binary128 from its fields (fraction masked to 112 bits).
static Q mk(int sign, int E, Wide frac) {
    frac.hi &= (std::uint64_t{1} << 48) - 1;
    frac.hi |= (static_cast<std::uint64_t>(E) << 48) | (static_cast<std::uint64_t>(sign) << 63);
    return qof(frac);
}
// A random fraction, often with structured low bits (zero, all-ones,
// a set last bit): where rounding and sticky bits are decided.
static Wide rfrac() {
    Wide w = Wide::from_words(rng(), rng());
    switch (rng() % 6) {
    case 0: w.lo = 0; break;
    case 1: w.lo &= ~0xffffffffull; break;
    case 2: w.lo |= 1; break;
    case 3: w = Wide::from_words(rng() % 4 ? ~0ull : 0, ~0ull); break;
    default: break;
    }
    return w;
}
// The same NaN with its sign and / or quiet bit changed: two NaN operands
// of EQUAL payload, where the propagation rule's tie decides (#2300 T6
// S3 review: random payloads never tie, and the tie rule went unchecked).
static Q nan_twin(Q a) {
    Wide w = qbits(a);
    if (rng() & 1) w.hi ^= std::uint64_t{1} << 63;
    if (rng() & 1) w.hi ^= std::uint64_t{1} << 47;
    if ((w.hi & ((std::uint64_t{1} << 48) - 1)) == 0 && w.lo == 0) w.hi |= std::uint64_t{1} << 47;
    return qof(w);
}
static void check_bits(const char* what, std::uint64_t got, std::uint64_t want, Q a) {
    ++cases;
    if (got == want) return;
    if (bad_by_op[what]++ < 3)
        std::printf("  %s(%s): engine %016" PRIx64 ", host %016" PRIx64 "\n", what, hx(a).c_str(), got, want);
    ++bad;
}

// The exact truncation of a finite a and whether it fits 128 bits of the
// signedness — the contract of soft_to_wide ([conv.fpint]/1), computed
// from the encoding, not through a host conversion (UB out of range).
static bool trunc_fits(Q a, bool sgn, Wide& out) {
    const Wide w = qbits(a);
    const int E = static_cast<int>((w.hi >> 48) & 0x7fff);
    const bool neg = (w.hi >> 63) != 0;
    if (E < 16383) { out = Wide{}; return true; }   // |a| < 1
    const int e = E - 16383;                         // the leading bit's weight
    if (e > 127) return false;
    Wide m = Wide::from_words(w.lo, (w.hi & ((std::uint64_t{1} << 48) - 1)) | (std::uint64_t{1} << 48));
    m = e >= 112 ? wide_shl(m, static_cast<unsigned>(e - 112)) : wide_lshr(m, static_cast<unsigned>(112 - e));
    if (neg) {
        if (!sgn) return false;                        // |a| >= 1, negative
        const Wide lim = Wide::from_words(0, std::uint64_t{1} << 63);
        if (wide_ult(lim, m)) return false;
        out = wide_neg(m);
        return true;
    }
    if (sgn && m.is_negative()) return false;
    out = m;
    return true;
}

static int run_conv(long n) {
    for (long i = 0; i < n; ++i) {
        // a binary128 of any class, NaNs one draw in five
        volatile Q a = (rng() % 5 == 0) ? mk(rng() & 1, 0x7fff, rfrac()) : any();
        if (rng() % 3 == 0) a = mk(rng() & 1, static_cast<int>(rng() % 0x7fff), rfrac());
        const SoftFloat sa = S(a);
        // to binary64 / binary32 / x87, rounded once — every bit, NaNs
        // (sign, quiet bit, payload) included
        const double d = (double)a;
        std::uint64_t db; std::memcpy(&db, &d, 8);
        check_bits("to_double", soft_to_ieee(sa, FloatFormat::IEEEDouble), db, a);
        const float f = (float)a;
        std::uint32_t fb; std::memcpy(&fb, &f, 4);
        check_bits("to_float", soft_to_ieee(sa, FloatFormat::IEEESingle), fb, a);
        const long double ld = (long double)a;
        unsigned char lb[16] = {0}; std::memcpy(lb, &ld, 10);
        std::uint64_t lsig; std::uint16_t lse; std::memcpy(&lsig, lb, 8); std::memcpy(&lse, lb + 8, 2);
        const SoftFloat sx = soft_convert(sa, FloatFormat::X87DoubleExtended);
        check_bits("to_x87.sig", sx.sig.lo, lsig, a);
        check_bits("to_x87.se", sx.se, lse, a);
        // from binary32 / binary64: any bits, NaNs included (exact)
        const std::uint32_t r32 = static_cast<std::uint32_t>(rng()) | ((rng() % 4 == 0) ? 0x7f800000u : 0u);
        float f2; std::memcpy(&f2, &r32, 4);
        check("from_float", L(soft_from_ieee(QF, r32, soft_binary32_params(), FloatFormat::IEEESingle)), (Q)f2, 0, 0);
        std::uint64_t r64 = rng();
        if (rng() % 4 == 0) r64 |= 0x7ff0000000000000ull;
        double d2; std::memcpy(&d2, &r64, 8);
        check("from_double", L(soft_from_ieee(QF, r64, soft_binary64_params(), FloatFormat::IEEEDouble)), (Q)d2, 0, 0);
        // from x87: EVERY encoding — normals, denormals, zeros,
        // infinities, NaNs and the non-canonical ones (pseudo-denormal,
        // unnormal, pseudo-zero, pseudo-infinity, pseudo-NaN), J drawn
        // independently of the exponent. libgcc's __extendxftf2 ignores
        // J; the engine reads the source as the host description says
        // (X87Reading, #2300 T6 S4, target-abi.md §8.1).
        std::uint64_t xs = rng();
        std::uint16_t xe = static_cast<std::uint16_t>(rng());
        switch (rng() % 6) {
            case 0: xe = static_cast<std::uint16_t>((xe & 0x8000) | 0x7fff); break;   // E max
            case 1: xe &= 0x8000; break;                                               // E 0
            case 2: xs = (rng() & 1) ? (std::uint64_t{1} << 63) : 0; break;            // zero fraction
            case 3: xs >>= rng() % 64; break;
            default: break;
        }
        long double x; unsigned char xb[16] = {0};
        std::memcpy(xb, &xs, 8); std::memcpy(xb + 8, &xe, 2); std::memcpy(&x, xb, 16);
        SoftReg xr; xr.sig = xs; xr.se = xe; xr.fmt = FloatFormat::X87DoubleExtended;
        check("from_x87", L(soft_convert(soft_of_reg(xr), QF,
                                         target::default_target().info.x87_conversion_reading(QF))),
              (Q)x, 0, 0);
        // integers -> binary128, every width and signedness (rounded once)
        const std::int64_t i64 = (std::int64_t)rng() >> (rng() % 64);
        check("from_i64", L(soft_from_wide(QF, Wide::from_i64(i64), true)), (Q)i64, 0, 0);
        const std::uint64_t u64 = rng() >> (rng() % 64);
        check("from_u64", L(soft_from_wide(QF, Wide::from_u64(u64), false)), (Q)u64, 0, 0);
        const __int128 i128 = (__int128)(((unsigned __int128)rng() << 64) | rng()) >> (rng() % 128);
        Wide wi; std::memcpy(&wi, &i128, 16);
        check("from_i128", L(soft_from_wide(QF, wi, true)), (Q)i128, 0, 0);
        const unsigned __int128 u128 = (((unsigned __int128)rng() << 64) | rng()) >> (rng() % 128);
        Wide wu; std::memcpy(&wu, &u128, 16);
        check("from_u128", L(soft_from_wide(QF, wu, false)), (Q)u128, 0, 0);
        // binary128 -> integers: the exact truncation where it fits, a
        // refusal where it does not (NaN, infinity, out of range), both
        // signednesses; the 64-bit conversions are the 128-bit one's low
        // word where the value fits 64 bits (checked against the host)
        const Q t = (rng() % 3 == 0) ? (Q)(rng() % 2 ? 1 : -1) * ldexpq(1, (int)(rng() % 130)) + (Q)((int)(rng() % 5) - 2)
                                     : (Q)a;
        const SoftFloat st = S(t);
        for (int sg = 0; sg < 2; ++sg) {
            Wide want, got;
            const bool fin = !is_nan(t) && !__builtin_isinf(t);
            const bool fits = fin && trunc_fits(t, sg != 0, want);
            const bool ok = soft_to_wide(st, sg != 0, got);
            ++cases;
            if (ok != fits || (fits && got != want)) {
                if (bad_by_op[sg ? "to_i128" : "to_u128"]++ < 3)
                    std::printf("  %s(%s): engine %s %016" PRIx64 "%016" PRIx64 ", want %s %016" PRIx64 "%016" PRIx64 "\n",
                                sg ? "to_i128" : "to_u128", hx(t).c_str(), ok ? "ok" : "refused", got.hi, got.lo,
                                fits ? "ok" : "refused", want.hi, want.lo);
                ++bad;
            }
            if (fits && sg && fabsq(t) < 0x1p63Q) check_bits("to_i64", got.lo, (std::uint64_t)(long long)t, t);
            if (fits && !sg && t < 0x1p64Q) check_bits("to_u64", got.lo, (unsigned long long)t, t);
        }
    }
    return 0;
}

static int run_arith(long n) {
    const target::NanRules R = rules(QF);
    for (long i = 0; i < n; ++i) {
        volatile Q a = any(), b = any();
        if (is_nan(a) && rng() % 3 == 0) b = nan_twin(a);   // a payload tie
        const SoftFloat sa = S(a), sb = S(b);
        check("add", L(soft_add(QF, R, sa, sb, false)), a + b, a, b);
        check("sub", L(soft_add(QF, R, sa, sb, true)), a - b, a, b);
        check("mul", L(soft_mul(QF, R, sa, sb)), a * b, a, b);
        check("div", L(soft_div(QF, R, sa, sb)), a / b, a, b);
        const int c = soft_compare(sa, sb);
        const int h = a < b ? -1 : a > b ? 1 : a == b ? 0 : 2;
        ++cases;
        if (c != h) { if (bad < 25) std::printf("  cmp(%s, %s): %d vs %d\n", hx(a).c_str(), hx(b).c_str(), c, h); ++bad; }
    }
    return 0;
}

static Q soft1(SoftMathOp op, Q a, std::int64_t n = 0, std::int64_t* iout = nullptr) {
    SoftMathResult r;
    soft_math((int)op, S(a), S(a), S(a), n, rules(QF), r);
    if (iout) *iout = r.i;
    return L(r.f);
}
static Q soft2(SoftMathOp op, Q a, Q b) {
    SoftMathResult r;
    soft_math((int)op, S(a), S(b), S(a), 0, rules(QF), r);
    return L(r.f);
}
static Q soft3(SoftMathOp op, Q a, Q b, Q c) {
    SoftMathResult r;
    soft_math((int)op, S(a), S(b), S(c), 0, rules(QF), r);
    return L(r.f);
}

// glibc's _Float128 and GCC's __float128 are one format, two C++ types.
typedef _Float128 G;
static G g(Q v) { G r; std::memcpy(&r, &v, sizeof r); return r; }
static Q q(G v) { Q r; std::memcpy(&r, &v, sizeof r); return r; }

// A signalling NaN of the format (quiet bit, bit 111, clear).
static bool is_snan(Q v) { return is_nan(v) && !((qbits(v).hi >> 47) & 1); }

// The engine against glibc, bit for bit; then libquadmath against glibc.
// The two libraries differ in exactly TWO documented ways, measured on
// glibc 2.39 / GCC 13's libquadmath, each checked as an exact transform
// of glibc's result:
//   sqrt    sqrtq returns a signalling NaN operand UNQUIETED (glibc's
//           sqrtf128, like every IEEE operation, quiets it);
//   hypot   hypotq of a NaN returns it WITHOUT its sign (it takes fabsq
//           first; glibc's hypotf128 keeps the sign).
// Those cases are counted; any other difference fails — a library that
// changed is a new fact to measure, not a pass.
static Q unsigned_q(Q v) { Wide w = qbits(v); w.hi &= ~(std::uint64_t{1} << 63); return qof(w); }
static void check_lib(const char* what, Q got, Q glibc, Q quadmath, Q a, Q b, Q c = 0) {
    check(what, got, glibc, a, b, c);
    if (same(quadmath, glibc)) return;
    const std::string w = what;
    const bool documented = (w == "sqrt" && is_snan(a) && same(quadmath, a))
                            || (w == "hypot" && is_nan(glibc) && same(quadmath, unsigned_q(glibc)));
    if (!documented) {
        if (bad_by_op[std::string(what) + "-libquadmath"]++ < 3)
            std::printf("  %s(%s, %s, %s): libquadmath %s differs from glibc %s (undocumented)\n", what,
                        hx(a).c_str(), hx(b).c_str(), hx(c).c_str(), hx(quadmath).c_str(), hx(glibc).c_str());
        ++bad;
        return;
    }
    if (quadmath_differs[what]++ == 0)
        quadmath_example[what] = "(" + hx(a) + "): glibc " + hx(glibc) + ", libquadmath " + hx(quadmath);
}

static int run_math(long n) {
    for (long i = 0; i < n; ++i) {
        const Q a = any();
        Q b = any(), c = any();
        if (is_nan(a) && rng() % 3 == 0) b = nan_twin(a);   // a payload tie
        if (is_nan(a) && rng() % 3 == 0) c = nan_twin(a);
        const G ga = g(a), gb = g(b), gc = g(c);
        check_lib("sqrt", soft1(SoftMathOp::Sqrt, a), q(sqrtf128(ga)), sqrtq(a), a, 0);
        check_lib("fma", soft3(SoftMathOp::Fma, a, b, c), q(fmaf128(ga, gb, gc)), fmaq(a, b, c), a, b, c);
        check_lib("fmod", soft2(SoftMathOp::Fmod, a, b), q(fmodf128(ga, gb)), fmodq(a, b), a, b);
        check_lib("remainder", soft2(SoftMathOp::Remainder, a, b), q(remainderf128(ga, gb)),
                  remainderq(a, b), a, b);
        {
            int qg = 0, qq = 0;
            SoftMathResult r;
            soft_math((int)SoftMathOp::Remquo, S(a), S(b), S(a), 0, rules(QF), r);
            check_lib("remquo", L(r.f), q(remquof128(ga, gb, &qg)), remquoq(a, b, &qq), a, b);
            if (!is_nan(a) && !is_nan(b) && !__builtin_isinf(a) && b != 0) {
                ++cases;
                if (r.i != qg) {
                    if (bad_by_op["remquo-quotient"]++ < 3)
                        std::printf("  remquo quotient(%s, %s): engine %" PRId64 ", glibc %d\n",
                                    hx(a).c_str(), hx(b).c_str(), r.i, qg);
                    ++bad;
                }
            }
        }
        check_lib("floor", soft1(SoftMathOp::Floor, a), q(floorf128(ga)), floorq(a), a, 0);
        check_lib("ceil", soft1(SoftMathOp::Ceil, a), q(ceilf128(ga)), ceilq(a), a, 0);
        check_lib("trunc", soft1(SoftMathOp::Trunc, a), q(truncf128(ga)), truncq(a), a, 0);
        check_lib("round", soft1(SoftMathOp::Round, a), q(roundf128(ga)), roundq(a), a, 0);
        check_lib("rint", soft1(SoftMathOp::Rint, a), q(rintf128(ga)), rintq(a), a, 0);
        check_lib("nextafter", soft2(SoftMathOp::NextAfter, a, b), q(nextafterf128(ga, gb)),
                  nextafterq(a, b), a, b);
        const int k = (int)(rng() % 400) - 200;
        check_lib("ldexp", soft1(SoftMathOp::Ldexp, a, k), q(ldexpf128(ga, k)), ldexpq(a, k), a, 0);
        int e = 0, eq = 0;
        const Q fr = q(frexpf128(ga, &e));
        const Q frq = frexpq(a, &eq);
        std::int64_t se = 0;
        check_lib("frexp", soft1(SoftMathOp::Frexp, a, 0, &se), fr, frq, a, 0);
        if (!is_nan(a) && !__builtin_isinf(a) && a != 0) {
            ++cases;
            if (se != e) {
                if (bad_by_op["frexp-exponent"]++ < 3)
                    std::printf("  frexp exponent(%s): engine %" PRId64 ", glibc %d\n", hx(a).c_str(), se, e);
                ++bad;
            }
        }
        check_lib("logb", soft1(SoftMathOp::Logb, a), q(logbf128(ga)), logbq(a), a, 0);
        check_lib("copysign", soft2(SoftMathOp::Copysign, a, b), q(copysignf128(ga, gb)), copysignq(a, b),
                  a, b);
        check_lib("fabs", soft1(SoftMathOp::Fabs, a), q(fabsf128(ga)), fabsq(a), a, 0);
        check_lib("fmin", soft2(SoftMathOp::Fmin, a, b), q(fminf128(ga, gb)), fminq(a, b), a, b);
        check_lib("fmax", soft2(SoftMathOp::Fmax, a, b), q(fmaxf128(ga, gb)), fmaxq(a, b), a, b);
        check_lib("fdim", soft2(SoftMathOp::Fdim, a, b), q(fdimf128(ga, gb)), fdimq(a, b), a, b);
        // C23's eight (glibc only: libquadmath has none)
        check("fmaximum", soft2(SoftMathOp::Fmaximum, a, b), q(fmaximumf128(ga, gb)), a, b);
        check("fminimum", soft2(SoftMathOp::Fminimum, a, b), q(fminimumf128(ga, gb)), a, b);
        check("fmaximum_num", soft2(SoftMathOp::FmaximumNum, a, b), q(fmaximum_numf128(ga, gb)), a, b);
        check("fminimum_num", soft2(SoftMathOp::FminimumNum, a, b), q(fminimum_numf128(ga, gb)), a, b);
        check("fmaximum_mag", soft2(SoftMathOp::FmaximumMag, a, b), q(fmaximum_magf128(ga, gb)), a, b);
        check("fminimum_mag", soft2(SoftMathOp::FminimumMag, a, b), q(fminimum_magf128(ga, gb)), a, b);
        check("fmaximum_mag_num", soft2(SoftMathOp::FmaximumMagNum, a, b),
              q(fmaximum_mag_numf128(ga, gb)), a, b);
        check("fminimum_mag_num", soft2(SoftMathOp::FminimumMagNum, a, b),
              q(fminimum_mag_numf128(ga, gb)), a, b);
        // Transcendentals with a NaN or infinite operand: a special result,
        // exact — which NaN, its sign, the infinity (the finite values are
        // the softmath oracle's mpmath leg)
        if (is_nan(a) || is_nan(b) || __builtin_isinf(a) || __builtin_isinf(b)) {
            check_lib("atan2", soft2(SoftMathOp::Atan2, a, b), q(atan2f128(ga, gb)), atan2q(a, b), a, b);
            check_lib("pow", soft2(SoftMathOp::Pow, a, b), q(powf128(ga, gb)), powq(a, b), a, b);
            check_lib("hypot", soft2(SoftMathOp::Hypot, a, b), q(hypotf128(ga, gb)), hypotq(a, b), a, b);
        }
    }
    return 0;
}

static std::string qfmt(const char* f, Q v) {
    char b[256];
    quadmath_snprintf(b, sizeof b, f, v);
    return b;
}

static int run_text(long n) {
    char buf[200];
    for (long i = 0; i < n; ++i) {
        Q a = any();
        if (is_nan(a)) continue;
        // round trip of %.36Qg / %Qa / near-halfway decimal strings
        for (int form = 0; form < 3; ++form) {
            std::string t;
            if (form == 0) t = qfmt("%.36Qg", a);
            else if (form == 1) t = qfmt("%Qa", a);
            else {
                // 40 significant digits, the last ones random: often near a halfway point
                t = qfmt("%.38Qe", a);
                const std::size_t ep = t.find('e');
                if (ep != std::string::npos && ep > 4) t[ep - 1] = (char)('0' + rng() % 10);
            }
            SoftFloat s;
            const bool ok = soft_parse(t, QF, s);
            const Q want = strtoflt128(t.c_str(), nullptr);
            ++cases;
            if (!ok || !same(L(s), want)) {
                if (bad < 25) std::printf("  parse(%s): %s vs %s\n", t.c_str(), ok ? hx(L(s)).c_str() : "refused", hx(want).c_str());
                ++bad;
            }
        }
        // printf forms
        const SoftFloat sa = S(a);
        const int prec = (int)(rng() % 40);
        struct F { char conv; const char* spec; } fs[] = {{'e', "e"}, {'f', "f"}, {'g', "g"}, {'a', "a"}};
        for (const F& f : fs) {
            if (f.conv == 'f' && fabsq(a) > 1e60Q) continue;
            std::snprintf(buf, sizeof buf, "%%.%dQ%s", prec, f.spec);
            const std::string want = qfmt(buf, a);
            const std::string got = soft_format(sa, f.conv, prec, f.conv == 'a' ? kSoftFmtHexPrefix | kSoftFmtHexRaw : 0);
            ++cases;
            if (got != want) {
                if (bad < 25) std::printf("  %s of %s: '%s' vs '%s'\n", buf, hx(a).c_str(), got.c_str(), want.c_str());
                ++bad;
            }
        }
    }
    return 0;
}

// ---- targeted cases (#2300 T6 S3 review: the reviewer's probe, folded
// in — random operands of every class rarely reach a sticky bit 200
// binades down, a subnormal boundary or an fma midpoint)

// + - * / where rounding is decided: exponent differences 0..261 (every
// alignment shift, past the 113-bit significand and its guard bits),
// operands near the subnormal range, products and quotients whose result
// exponent sits at the subnormal and overflow boundaries, exact
// quotients, and sqrt of the same operands against glibc.
static void arith_edges(long n) {
    const target::NanRules& R = rules(QF);
    for (long i = 0; i < n; ++i) {
        int Ea = 1 + static_cast<int>(rng() % 0x7ffe);
        if (rng() % 4 == 0) Ea = 1 + static_cast<int>(rng() % 300);   // near subnormal
        const int d = static_cast<int>(rng() % 262);
        int Eb = Ea - d; if (Eb < 0) Eb = 0;
        volatile Q a = mk(rng() & 1, Ea, rfrac()), b = mk(rng() & 1, Eb, rfrac());
        if (rng() & 1) { volatile Q t = a; a = b; b = t; }
        check("add.edge", L(soft_add(QF, R, S(a), S(b), false)), a + b, a, b);
        check("sub.edge", L(soft_add(QF, R, S(a), S(b), true)), a - b, a, b);
    }
    for (long i = 0; i < n; ++i) {
        const int target = (rng() & 1) ? static_cast<int>(rng() % 260) - 130 : 0x7ffe - static_cast<int>(rng() % 6) + 3;
        const int Ea = 1 + static_cast<int>(rng() % 0x7ffe);
        int Eb = target - Ea + 16383; if (Eb < 0) Eb = 0; if (Eb > 0x7ffe) Eb = 0x7ffe;
        volatile Q a = mk(rng() & 1, Ea, rfrac()), b = mk(rng() & 1, Eb, rfrac());
        check("mul.edge", L(soft_mul(QF, R, S(a), S(b))), a * b, a, b);
        int Ec = Ea + 16383 - target; if (Ec < 0) Ec = 0; if (Ec > 0x7ffe) Ec = 0x7ffe;
        volatile Q c = mk(rng() & 1, Ec, rfrac());
        check("div.edge", L(soft_div(QF, R, S(a), S(c))), a / c, a, c);
        volatile Q p = a * b;
        check("div.exact", L(soft_div(QF, R, S(p), S(b))), p / b, p, b);
        SoftMathResult r;
        soft_math(static_cast<int>(SoftMathOp::Sqrt), S(a), S(a), S(a), 0, R, r);
        G ga; std::memcpy(&ga, (const void*)&a, 16);
        G gs = sqrtf128(ga); Q qs; std::memcpy(&qs, &gs, 16);
        check("sqrt.edge", L(r.f), qs, a, 0);
    }
}

// fma: x * y an exact midpoint between two binary128 values (x = 1 +
// 2^-k, y = 1 + 2^-(113-k)) with an addend of ±tiny or 0, and products
// nearly cancelled by the addend; against glibc's fmaf128, through a
// volatile pointer (the compiler may swap a commutative call's factors).
static void fma_edges(long n) {
    static _Float128 (*volatile fmaf)(_Float128, _Float128, _Float128) = ::fmaf128;
    for (long i = 0; i < n; ++i) {
        const int k = 1 + static_cast<int>(rng() % 111);
        volatile Q x = 1 + ldexpq(1, -k), y = 1 + ldexpq(1, -(113 - k));
        if (rng() & 1) x = -x;
        x = ldexpq(x, static_cast<int>(rng() % 200) - 100);
        volatile Q z = (rng() % 3 == 0) ? (Q)0
                                        : ldexpq((Q)(1 + rng() % 1000), -static_cast<int>(rng() % 400) - 150);
        if (rng() & 1) z = -z;
        G gx, gy, gz; std::memcpy(&gx, (const void*)&x, 16); std::memcpy(&gy, (const void*)&y, 16);
        std::memcpy(&gz, (const void*)&z, 16);
        check("fma.midpoint", soft3(SoftMathOp::Fma, x, y, z), q(fmaf(gx, gy, gz)), x, y, z);
        volatile Q a = mk(rng() & 1, 16383 + static_cast<int>(rng() % 64), rfrac());
        volatile Q b = mk(rng() & 1, 16383 - static_cast<int>(rng() % 64), rfrac());
        volatile Q pr = a * b;
        volatile Q c = -pr + ((rng() & 1) ? ldexpq(1, -static_cast<int>(rng() % 260)) : (Q)0);
        G ga, gb, gc; std::memcpy(&ga, (const void*)&a, 16); std::memcpy(&gb, (const void*)&b, 16);
        std::memcpy(&gc, (const void*)&c, 16);
        check("fma.cancel", soft3(SoftMathOp::Fma, a, b, c), q(fmaf(ga, gb, gc)), a, b, c);
    }
}

// Every domain error and special operand of the <cmath> functions, bit
// for bit against glibc's *f128: which NaN, its sign (glibc's ldbl-128
// code GENERATES the default NaN — negative on x86 — where its other
// formats return the positive constant), its quietness.
static void domain_cases() {
    const Q inf = __builtin_infq(), z = 0;
    const Q snan = qof(Wide::from_words(1, 0x7fff000000000000ull));
    const Q qnan = qof(Wide::from_words(5, 0x7fff800000000000ull));
    // `NAN` itself (payload 0): where an invalid operation's default NaN
    // meets a NaN operand of the SAME payload, the tie rule decides
    const Q nan0 = qof(Wide::from_words(0, 0x7fff800000000000ull));
    const Q xs[] = {-1, -2, 2, -inf, inf, z, -z, snan, -snan, qnan, -qnan, nan0, -nan0, 0.5Q, -0.5Q, -1.5Q};
    struct F1 { const char* name; SoftMathOp op; _Float128 (*f)(_Float128); };
    const F1 fs[] = {{"log", SoftMathOp::Log, logf128}, {"log2", SoftMathOp::Log2, log2f128},
                     {"log10", SoftMathOp::Log10, log10f128}, {"log1p", SoftMathOp::Log1p, log1pf128},
                     {"sqrt", SoftMathOp::Sqrt, sqrtf128}, {"asin", SoftMathOp::Asin, asinf128},
                     {"acos", SoftMathOp::Acos, acosf128}, {"acosh", SoftMathOp::Acosh, acoshf128},
                     {"atanh", SoftMathOp::Atanh, atanhf128}, {"sin", SoftMathOp::Sin, sinf128},
                     {"cos", SoftMathOp::Cos, cosf128}, {"tan", SoftMathOp::Tan, tanf128},
                     {"tgamma", SoftMathOp::Tgamma, tgammaf128}, {"lgamma", SoftMathOp::Lgamma, lgammaf128},
                     {"exp", SoftMathOp::Exp, expf128}, {"erf", SoftMathOp::Erf, erff128},
                     {"atan", SoftMathOp::Atan, atanf128}, {"cbrt", SoftMathOp::Cbrt, cbrtf128}};
    for (const F1& f : fs)
        for (Q x : xs) {
            const Q want = q(f.f(g(x)));
            const Q got = soft1(f.op, x);
            // a finite value is the softmath oracle's (ulps against mpmath);
            // a special result — NaN, infinity, zero — is exact
            if (!is_nan(want) && !__builtin_isinf(want) && want != 0 && !is_nan(got)) continue;
            check((std::string("domain.") + f.name).c_str(), got, want, x, 0);
        }
    const Q ys[] = {-2, 0.5Q, 2, z, -z, inf, -inf, snan, qnan, -qnan, nan0, -nan0};
    for (Q x : xs)
        for (Q y : ys) {
            check("domain.pow", soft2(SoftMathOp::Pow, x, y), q(powf128(g(x), g(y))), x, y);
            check("domain.fmod", soft2(SoftMathOp::Fmod, x, y), q(fmodf128(g(x), g(y))), x, y);
            check("domain.remainder", soft2(SoftMathOp::Remainder, x, y), q(remainderf128(g(x), g(y))), x, y);
            if (is_nan(x) || is_nan(y) || __builtin_isinf(x) || __builtin_isinf(y))
                check("domain.atan2", soft2(SoftMathOp::Atan2, x, y), q(atan2f128(g(x), g(y))), x, y);
            for (Q w : {(Q)1, z, inf, -inf, qnan, snan, nan0, -nan0})
                check("domain.fma", soft3(SoftMathOp::Fma, x, y, w), q(fmaf128(g(x), g(y), g(w))), x, y, w);
        }
}

// llrint / llround around ±2^63: LLONG_MIN and values that round to
// LLONG_MAX, and past it — C leaves those unspecified (7.12.9.5); since
// #2300 T6 S5 they are the target's fact (`NanRules::libm_lrint_out_of_
// range`, SaturateBySign here): a NaN and an infinity by sign, a value
// that only ROUNDS to 2^63 wrapped to LLONG_MIN.
static void llrint_edges() {
    const Q inf = __builtin_inff128(), qnan = __builtin_nanf128("");
    const Q xs[] = {-0x1p63Q, -0x1p63Q + 0.25Q, -0x1p63Q + 0.5Q, -0x1p63Q + 1, 0x1p63Q - 1, 0x1p63Q - 1.25Q,
                    0x1p63Q - 1.5Q, 0x1p63Q - 1 + 0.25Q, 0x1p63Q - 2, 0.5Q, -0.5Q, 1.5Q, 2.5Q, -2.5Q,
                    0x1p63Q, -0x1p63Q - 1, 0x1p63Q - 0.5Q, 0x1p63Q - 0x1p-49Q, -0x1p63Q - 0.5Q, -0x1p63Q - 0.25Q,
                    0x1p64Q, -0x1p64Q, 1e30Q, -1e30Q, inf, -inf, qnan, -qnan};
    for (Q x : xs)
        for (int op : {static_cast<int>(SoftMathOp::Lrint), static_cast<int>(SoftMathOp::Lround)}) {
            SoftMathResult r;
            soft_math(op, S(x), S(x), S(x), 64, rules(QF), r);
            const long long want = op == static_cast<int>(SoftMathOp::Lrint) ? llrintf128(g(x)) : llroundf128(g(x));
            ++cases;
            if (r.i != want) {
                if (bad_by_op["llrint.edge"]++ < 3)
                    std::printf("  %s(%s): engine %" PRId64 ", glibc %lld\n",
                                op == static_cast<int>(SoftMathOp::Lrint) ? "llrint" : "llround", hx(x).c_str(),
                                r.i, want);
                ++bad;
            }
        }
}

// Decimal and hexadecimal spellings at the edges: the subnormal and
// overflow boundaries, exact halfway points (decimal and hex), long
// digit strings, NaN payloads; and the printf forms of the special and
// boundary values at every precision class.
static void text_edges() {
    const char* strs[] = {
        "1e-4966", "6.4751751194380251109244389582276465524996e-4966", "3.2375875597190125554622194791138232762e-4966",
        "3.2375875597190125554622194791138232763e-4966", "1.18973149535723176508575932662800702e4932",
        "1.189731495357231765085759326628007016196e4932", "1.1897314953572317650857593266280071308e4932",
        "0x1.ffffffffffffffffffffffffffff8p16383", "0x1.ffffffffffffffffffffffffffff7ffffp16383", "0x1p-16494",
        "0x1p-16495", "0x1.0000000000000000000000000000000001p-16495", "0x0.8p-16494",
        "3.36210314311209350626267781732175260e-4932", "0.1", "1.000000000000000000000000000000000096296",
        "1.0000000000000000000000000000000000962964972193617926527988971292463659",
        "1.00000000000000000000000000000000009629649721936179265279889712924636592690955115", "-0", "inf", "-nan",
        "nan(0x1234)", "nan(0xffffffffffffffffffffffffffff)", "123456789012345678901234567890123456789",
        "340282366920938463463374607431768211455", "1e400", "1e-400", "2.5", "0x1.8p0",
        "0x1.00000000000000000000000000008p0", "0x1.000000000000000000000000000080000001p0",
        "0x1.00000000000000000000000000018p0", "0x0.000000000000000000000000000000000000001p0",
        "0x00000.0000000000000000000000000000000000000000000000000000000000000000001ffffffffffffffffffffffffffff8p0",
        "0x0.00008000000000000000000000000000000004p0", "0x0.0000800000000000000000000000000000000p0",
        "0x123456789abcdef0123456789abcdef0123456789p0", "0x0.0000000000000000000000000000000000000000000000000001p-16380",
        "0x1.ffffffffffffffffffffffffffff7p-16383", "0x1.ffffffffffffffffffffffffffff8p-16383",
        "0.000000000000000000000000000000000000000001e-4900"};
    for (const char* s : strs) {
        SoftFloat v;
        const bool ok = soft_parse(s, QF, v);
        const Q want = strtoflt128(s, nullptr);
        ++cases;
        if (!ok || !same(L(v), want)) {
            if (bad_by_op["parse.edge"]++ < 3)
                std::printf("  parse(%s): %s vs %s\n", s, ok ? hx(L(v)).c_str() : "refused", hx(want).c_str());
            ++bad;
        }
    }
    const Q vs[] = {0, -0.0Q, __builtin_infq(), -__builtin_infq(), __builtin_nanq(""), -__builtin_nanq(""),
                    ldexpq(1, -16494), ldexpq(3, -16494), FLT128_MAX, FLT128_MIN, 0.1Q, 1e4000Q, 9.5Q, 0.5Q, 1.5Q, 2.5Q};
    for (Q v : vs)
        for (const char* fm : {"e", "f", "g", "a"})
            for (int p : {0, 1, 3, 17, 33, 36, 40, 60}) {
                if (fm[0] == 'f' && fabsq(v) > 1e60Q && !__builtin_isinf(v)) continue;
                char spec[32];
                std::snprintf(spec, sizeof spec, "%%.%dQ%s", p, fm);
                const std::string want = qfmt(spec, v);
                const std::string got = soft_format(S(v), fm[0], p, fm[0] == 'a' ? kSoftFmtHexPrefix | kSoftFmtHexRaw : 0);
                ++cases;
                if (got != want) {
                    if (bad_by_op["format.edge"]++ < 3)
                        std::printf("  %s of %s: '%s' vs '%s'\n", spec, hx(v).c_str(), got.c_str(), want.c_str());
                    ++bad;
                }
            }
}

// Exact decimal halfway points: for a binary128 a and its successor b,
// the exact decimal (a + b) / 2, and the same a unit in its last place
// above and below. Where rounding is decided by a sticky bit hundreds of
// digits down (#2300 T6 S3 review: random 40-digit strings never land
// there). a's exponent stays within ±60, so %.Ne prints a and b exactly.
static bool digits_of(Q v, std::string& mant, int& exp10) {
    const std::string t = qfmt("%.220Qe", v);          // d.ddd…e±XX, exact
    const std::size_t e = t.find('e');
    if (e == std::string::npos || t.size() < 4) return false;
    mant = t.substr(0, 1) + t.substr(2, e - 2);           // drop the point
    exp10 = std::atoi(t.c_str() + e + 1);
    return true;
}
static void text_ties(long n) {
    for (long i = 0; i < n; ++i) {
        Q a = mk(0, 16383 + static_cast<int>(rng() % 121) - 60, rfrac());
        const Q b = nextafterq(a, __builtin_infq());
        std::string ma, mb;
        int ea, eb;
        if (!digits_of(a, ma, ea) || !digits_of(b, mb, eb) || ea != eb || ma.size() != mb.size()) continue;
        // (A + B) / 2 on the digit strings: the sum, then halved
        std::string sum(ma.size() + 1, '0');
        int carry = 0;
        for (std::size_t k = ma.size(); k-- > 0;) {
            const int d = (ma[k] - '0') + (mb[k] - '0') + carry;
            sum[k + 1] = static_cast<char>('0' + d % 10);
            carry = d / 10;
        }
        sum[0] = static_cast<char>('0' + carry);
        std::string half;
        int rem = 0;
        for (char c : sum) {
            const int d = rem * 10 + (c - '0');
            half.push_back(static_cast<char>('0' + d / 2));
            rem = d % 2;
        }
        if (rem) half.push_back('5');
        // half holds the digits of (A + B) / 2 with one leading position
        // for the sum's carry: its value is 0.half * 10^(ea + 1) * … — spell
        // it as an integer digit string times a power of ten
        const int scale = ea - static_cast<int>(ma.size()) + 1;   // A = ma * 10^scale
        std::string mid = half;
        int mid_scale = scale;
        if (static_cast<int>(half.size()) > static_cast<int>(sum.size())) --mid_scale;   // the appended 5
        // above and below: one more digit, ±1
        std::string up = mid + "1", down = mid;
        int k = static_cast<int>(down.size()) - 1;
        while (k >= 0 && down[k] == '0') { down[k] = '9'; --k; }
        if (k < 0) continue;
        down[k] = static_cast<char>(down[k] - 1);
        down += "9";
        const std::string forms[3] = {mid + "e" + std::to_string(mid_scale), up + "e" + std::to_string(mid_scale - 1),
                                      down + "e" + std::to_string(mid_scale - 1)};
        for (const std::string& s : forms) {
            SoftFloat v;
            const bool ok = soft_parse(s, QF, v);
            const Q want = strtoflt128(s.c_str(), nullptr);
            ++cases;
            if (!ok || !same(L(v), want)) {
                if (bad_by_op["parse.tie"]++ < 3)
                    std::printf("  parse(%s…): %s vs %s\n", s.substr(0, 60).c_str(), ok ? hx(L(v)).c_str() : "refused",
                                hx(want).c_str());
                ++bad;
            }
        }
    }
}

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "arith";
    const long n = argc > 2 ? std::atol(argv[2]) : 100000;
    if (mode == "arith") { run_arith(n); arith_edges(n); }
    else if (mode == "conv") run_conv(n);
    else if (mode == "math") { run_math(n); fma_edges(n / 4); domain_cases(); llrint_edges(); }
    else if (mode == "text") { run_text(n); text_edges(); text_ties(n / 10); }
    else { std::printf("unknown mode %s\n", mode.c_str()); return 2; }
    for (const auto& kv : bad_by_op) std::printf("  %-10s %ld disagree\n", kv.first.c_str(), kv.second);
    long differs = 0;
    for (const auto& kv : quadmath_differs) {
        std::printf("  libquadmath differs from glibc: %-10s %ld  e.g. %s\n", kv.first.c_str(), kv.second,
                    quadmath_example[kv.first].c_str());
        differs += kv.second;
    }
    if (mode == "math")
        std::printf("quad oracle math: %ld cases, bad=%ld (the engine is glibc's everywhere; "
                    "libquadmath's own choices: %ld)\n", cases, bad, differs);
    else
        std::printf("quad oracle %s: %ld cases, bad=%ld\n", mode.c_str(), cases, bad);
    return bad ? 1 : 0;
}
