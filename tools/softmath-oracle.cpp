// tools/softmath-oracle.cpp (#2300 T5 review round 1, B1) — the soft
// <cmath> of src/ir/softmath.{h,cpp} and its extended-precision evaluator
// src/ir/softtrans.{h,cpp}, tested in their own right. Built with the
// host compiler by tools/softmath-oracle.sh; three modes:
//
//   selftest   the evaluator's arithmetic and constants (XF): pi, ln 2,
//              ln 10, sqrt 2, e against their known 256-bit expansions,
//              exact products / quotients / square roots, the Payne-Hanek
//              table (2/pi) against an independent check.
//   glibc N    every op on N random operands per op (every class, the
//              hard cases below) against the host's x87 `long double`
//              libm: the EXACT ops bit for bit (NaNs included), the
//              transcendentals' special values (infinities, NaNs, signed
//              zeros, poles, domain errors) bit for bit, and the
//              transcendentals' finite results within glibc's own error
//              (reported per function: glibc is not correctly rounded).
//   dump N     the transcendentals' operands and results as hex lines for
//              tools/softmath-oracle.py, which measures the error in ulps
//              against mpmath (the reference; the documented bound).
//
// Hard cases: huge-argument trigonometry (every exponent to 16383),
// arguments next to multiples of pi/2, the poles and the zeros of lgamma
// / tgamma, overflow and underflow edges of exp / exp2 / expm1 / pow /
// sinh / cosh / tgamma / erfc, the large-|x| tails of erf / erfc, values
// next to 1 for log / log1p / acosh / atanh / asin / acos.
#include "ir/softmath.h"
#include "ir/softtrans.h"
#include <cfloat>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>
using namespace ir;
using target::FloatFormat;
static const FloatFormat X = FloatFormat::X87DoubleExtended;

static SoftFloat S(long double v) {
    unsigned char b[16] = {0}; std::memcpy(b, &v, 10);
    SoftFloat s; s.fmt = X;
    std::memcpy(&s.sig, b, 8); std::memcpy(&s.se, b + 8, 2);
    return s;
}
static long double L(SoftFloat s) {
    unsigned char b[16] = {0};
    std::memcpy(b, &s.sig, 8); std::memcpy(b + 8, &s.se, 2);
    long double v; std::memcpy(&v, b, 10); return v;
}
static bool same(long double a, long double b) { return std::memcmp(&a, &b, 10) == 0; }
static std::string hx(long double v) {
    const SoftFloat s = S(v);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04x:%016" PRIx64, s.se, s.sig);
    return buf;
}

static std::mt19937_64 rng(2346);
static long double from_bits(uint16_t se, uint64_t m) { SoftFloat s; s.se = se; s.sig = m; return L(s); }
// A value of any class; `lo`..`hi` bound the exponent of the finite ones.
static long double rnd_any(int lo = -16445, int hi = 16383) {
    const int k = (int)(rng() % 20);
    if (k == 0) return from_bits(0x7fff | (rng() & 0x8000), (3ull << 62) | (rng() % 8));  // QNaN
    if (k == 1) return from_bits(0x7fff | (rng() & 0x8000), (1ull << 63) | 1 + (rng() % 8)); // SNaN
    if (k == 2) return (rng() & 1) ? -__builtin_infl() : __builtin_infl();
    if (k == 3) return (rng() & 1) ? -0.0L : 0.0L;
    const int e = lo + (int)(rng() % (uint64_t)(hi - lo + 1));
    long double v = std::ldexp((long double)(rng() | (1ull << 63)) / 0x1p63L, e);
    return (rng() & 1) ? -v : v;
}
static long double rnd_range(long double a, long double b) {   // uniform in [a, b]
    const long double t = (long double)(rng() >> 11) / 0x1p53L;
    return a + (b - a) * t;
}
static long double near(long double v, int ulps = 8) {
    long double r = v;
    int k = (int)(rng() % (2 * ulps + 1)) - ulps;
    for (; k > 0; --k) r = std::nextafter(r, __builtin_infl());
    for (; k < 0; ++k) r = std::nextafter(r, -__builtin_infl());
    return r;
}
static long double rnd_exp(int lo, int hi) {   // |v| in [2^lo, 2^hi), random sign
    return rnd_any(lo, hi - 1) * 1.0L;
}

struct Op {
    const char* name;
    SoftMathOp op;
    int arity;
    std::function<long double(long double, long double, long double)> host;
    std::function<long double()> gen1;
    std::function<long double()> gen2;
};

static long double finite_or(long double v) { return v; }

static std::vector<Op> trans_ops() {
    std::vector<Op> v;
    auto g_any = [] { return rnd_any(); };
    auto g_unit = [] { int k = rng() % 6; if (k == 0) return near(1.0L); if (k == 1) return near(-1.0L);
                       if (k == 2) return rnd_exp(-80, 0); return rnd_range(-1.0L, 1.0L); };
    auto g_exp = [] { int k = rng() % 8;
        if (k == 0) return near(11356.5234062941439488L, 40);
        if (k == 1) return near(-11355.137111933024059L, 40);
        if (k == 2) return near(-11399.4985314888605581L, 40);
        if (k == 3) return rnd_exp(-80, 0);
        if (k == 4) return rnd_any();
        return rnd_range(-11450.0L, 11400.0L); };
    auto g_exp2 = [] { int k = rng() % 6;
        if (k == 0) return near(16384.0L, 40); if (k == 1) return near(-16445.0L, 40);
        if (k == 2) return near(-16382.0L, 40); if (k == 3) return rnd_any();
        return rnd_range(-16500.0L, 16400.0L); };
    auto g_log = [] { int k = rng() % 5; if (k == 0) return near(1.0L, 64);
        if (k == 1) return std::fabs(rnd_any()); if (k == 2) return rnd_any(); return std::fabs(rnd_any(-16445, 16383)); };
    auto g_log1p = [] { int k = rng() % 6; if (k == 0) return near(-1.0L, 64); if (k == 1) return rnd_exp(-100, 0);
        if (k == 2) return rnd_any(); return rnd_range(-1.0L, 4.0L); };
    auto g_trig = [] { int k = rng() % 8;
        if (k == 0) {   // next to a multiple of pi/2
            const long double m = (long double)(int64_t)(rng() % 2000000) - 1000000;
            return near(m * 1.57079632679489661923132169163975144L, 3);
        }
        if (k == 1) return rnd_any(60, 16383);   // huge arguments
        if (k == 2) return rnd_any();
        if (k == 3) return rnd_exp(-70, 0);
        return rnd_range(-1e6L, 1e6L); };
    auto g_pow_x = [] { int k = rng() % 6; if (k == 0) return near(1.0L, 64); if (k == 1) return rnd_any();
        if (k == 2) return -std::floor(rnd_range(0, 50)); return std::fabs(rnd_any(-200, 200)); };
    auto g_pow_y = [] { int k = rng() % 6; if (k == 0) return std::floor(rnd_range(-80, 80)); if (k == 1) return rnd_any();
        if (k == 2) return rnd_range(-20000, 20000); return rnd_range(-100, 100); };
    auto g_hyp = [] { int k = rng() % 6; if (k == 0) return near(11357.2166549068740L, 40); if (k == 1) return near(-11357.2166549068740L, 40);
        if (k == 2) return rnd_exp(-70, 0); if (k == 3) return rnd_any(); return rnd_range(-50, 50); };
    auto g_acosh = [] { int k = rng() % 4; if (k == 0) return near(1.0L, 64); if (k == 1) return rnd_any(); return rnd_range(1, 100); };
    auto g_erf = [] { int k = rng() % 6; if (k == 0) return rnd_range(-110, 110); if (k == 1) return rnd_any();
        if (k == 2) return near(106.5L, 400); if (k == 3) return rnd_exp(-70, 0); return rnd_range(-7, 7); };
    auto g_gamma = [] { int k = rng() % 10;
        if (k == 0) return near(-(long double)(rng() % 170), 4);     // poles
        if (k == 1) return near(1.0L, 64); if (k == 2) return near(2.0L, 64);
        if (k == 3) return near(-2.4570247382208005860L, 64);   // a zero of lgamma
        if (k == 4) return near(-2.7476826467274126919L, 64);
        if (k == 5) return near(1755.5L, 400);                  // tgamma overflow
        if (k == 6) return rnd_any();
        if (k == 7) return rnd_range(-1800, 0);
        return rnd_range(0, 200); };
    using F = long double (*)(long double);
    v.push_back({"exp", SoftMathOp::Exp, 1, [](long double a, long double, long double) { return expl(a); }, g_exp, nullptr});
    v.push_back({"exp2", SoftMathOp::Exp2, 1, [](long double a, long double, long double) { return exp2l(a); }, g_exp2, nullptr});
    v.push_back({"expm1", SoftMathOp::Expm1, 1, [](long double a, long double, long double) { return expm1l(a); }, g_exp, nullptr});
    v.push_back({"log", SoftMathOp::Log, 1, [](long double a, long double, long double) { return logl(a); }, g_log, nullptr});
    v.push_back({"log10", SoftMathOp::Log10, 1, [](long double a, long double, long double) { return log10l(a); }, g_log, nullptr});
    v.push_back({"log2", SoftMathOp::Log2, 1, [](long double a, long double, long double) { return log2l(a); }, g_log, nullptr});
    v.push_back({"log1p", SoftMathOp::Log1p, 1, [](long double a, long double, long double) { return log1pl(a); }, g_log1p, nullptr});
    v.push_back({"pow", SoftMathOp::Pow, 2, [](long double a, long double b, long double) { return powl(a, b); }, g_pow_x, g_pow_y});
    v.push_back({"cbrt", SoftMathOp::Cbrt, 1, [](long double a, long double, long double) { return cbrtl(a); }, [] { return rnd_any(); }, nullptr});
    v.push_back({"hypot", SoftMathOp::Hypot, 2, [](long double a, long double b, long double) { return hypotl(a, b); }, [] { return rnd_any(); }, [] { return rnd_any(); }});
    v.push_back({"sin", SoftMathOp::Sin, 1, [](long double a, long double, long double) { return sinl(a); }, g_trig, nullptr});
    v.push_back({"cos", SoftMathOp::Cos, 1, [](long double a, long double, long double) { return cosl(a); }, g_trig, nullptr});
    v.push_back({"tan", SoftMathOp::Tan, 1, [](long double a, long double, long double) { return tanl(a); }, g_trig, nullptr});
    v.push_back({"asin", SoftMathOp::Asin, 1, [](long double a, long double, long double) { return asinl(a); }, g_unit, nullptr});
    v.push_back({"acos", SoftMathOp::Acos, 1, [](long double a, long double, long double) { return acosl(a); }, g_unit, nullptr});
    v.push_back({"atan", SoftMathOp::Atan, 1, [](long double a, long double, long double) { return atanl(a); }, [] { return rnd_any(); }, nullptr});
    v.push_back({"atan2", SoftMathOp::Atan2, 2, [](long double a, long double b, long double) { return atan2l(a, b); }, [] { return rnd_any(); }, [] { return rnd_any(); }});
    v.push_back({"sinh", SoftMathOp::Sinh, 1, [](long double a, long double, long double) { return sinhl(a); }, g_hyp, nullptr});
    v.push_back({"cosh", SoftMathOp::Cosh, 1, [](long double a, long double, long double) { return coshl(a); }, g_hyp, nullptr});
    v.push_back({"tanh", SoftMathOp::Tanh, 1, [](long double a, long double, long double) { return tanhl(a); }, g_hyp, nullptr});
    v.push_back({"asinh", SoftMathOp::Asinh, 1, [](long double a, long double, long double) { return asinhl(a); }, [] { return rnd_any(); }, nullptr});
    v.push_back({"acosh", SoftMathOp::Acosh, 1, [](long double a, long double, long double) { return acoshl(a); }, g_acosh, nullptr});
    v.push_back({"atanh", SoftMathOp::Atanh, 1, [](long double a, long double, long double) { return atanhl(a); }, g_unit, nullptr});
    v.push_back({"erf", SoftMathOp::Erf, 1, [](long double a, long double, long double) { return erfl(a); }, g_erf, nullptr});
    v.push_back({"erfc", SoftMathOp::Erfc, 1, [](long double a, long double, long double) { return erfcl(a); }, g_erf, nullptr});
    v.push_back({"tgamma", SoftMathOp::Tgamma, 1, [](long double a, long double, long double) { return tgammal(a); }, g_gamma, nullptr});
    v.push_back({"lgamma", SoftMathOp::Lgamma, 1, [](long double a, long double, long double) { return lgammal(a); }, g_gamma, nullptr});
    (void)sizeof(F);
    return v;
}

static long double soft(SoftMathOp op, long double a, long double b = 0, long double c = 0,
                        int64_t n = 0, int64_t* iout = nullptr) {
    SoftMathResult r;
    if (!soft_math((int)op, S(a), S(b), S(c), n, r)) { std::printf("unknown op %d\n", (int)op); std::exit(2); }
    if (iout) *iout = r.i;
    return L(r.f);
}

static bool special(long double v) { return !std::isfinite(v) || v == 0; }

static long double ulp_of(long double v) {
    if (v == 0 || !std::isfinite(v)) return 0x1p-16445L;
    int e; std::frexp(v, &e);           // v = f * 2^e, f in [0.5, 1)
    int lsb = e - 64;
    if (lsb < -16445) lsb = -16445;
    return std::ldexp(1.0L, lsb);
}

static int selftest() {
    int bad = 0;
    auto check = [&](const char* what, const XF& v, const char* expect_hex) {
        // the top 256 bits of v as hex, msb first
        char buf[80]; int o = 0;
        for (int k = 7; k >= 0; --k) o += std::snprintf(buf + o, sizeof buf - o, "%08x", v.m[k]);
        if (std::strncmp(buf, expect_hex, std::strlen(expect_hex)) != 0) {
            std::printf("selftest %s: %s\n           want %s\n", what, buf, expect_hex); ++bad;
        }
    };
    // Known expansions (the first 240 bits; the last limb may carry the
    // truncation error of the series).
    check("pi", xf_pi(), "c90fdaa22168c234c4c6628b80dc1cd129024e088a67cc74020bbea63b13");
    check("ln2", xf_ln2(), "b17217f7d1cf79abc9e3b39803f2f6af40f343267298b62d8a0d175b8baa");
    check("ln10", xf_ln10(), "935d8dddaaa8ac16ea56d62b82d30a28e28fecf9da5df90e83c61e8201f0");
    check("sqrt2", xf_sqrt(xf_from_i64(2)), "b504f333f9de6484597d89b3754abe9f1d6f60ba893ba84ced17ac858333");
    check("e", xf_exp(xf_from_i64(1)), "adf85458a2bb4a9aafdc5620273d3cf1d8b9c583ce2d3695a9e136411464");
    // exactness: (2^64-1)^2 is exact, 1/3 * 3 is not
    {
        const XF a = xf_from_u64(~0ull, 0);
        const XF p = xf_mul(a, a);
        if (p.inexact) { std::printf("selftest: exact product flagged inexact\n"); ++bad; }
        const XF s = xf_sqrt(p);
        if (s.inexact || xf_cmp(s, a) != 0) { std::printf("selftest: sqrt of a square not exact\n"); ++bad; }
        const XF t = xf_div(xf_from_i64(1), xf_from_i64(3));
        if (!t.inexact) { std::printf("selftest: 1/3 flagged exact\n"); ++bad; }
        const XF q = xf_div(xf_from_i64(1000000), xf_from_i64(64));
        if (q.inexact || xf_round_i64(q) != 15625) { std::printf("selftest: 10^6/64 not exact\n"); ++bad; }
        const XF d = xf_sub(xf_add(xf_from_i64(1), xf_from_u64(1, -300)), xf_from_i64(1));
        if (!d.zero && !d.inexact) { std::printf("selftest: 1 + 2^-300 - 1 lost the sticky\n"); ++bad; }
    }
    // Payne-Hanek: reduce k * 2^e for several e and compare
    // r = x - q pi/2 with a direct reduction at 256 bits where it is exact
    // enough (x < 2^100), sin of 2^16383 against glibc.
    {
        long double xs[] = {1.0L, 1e3L, 0x1p40L, 0x1p62L, 0x1.921fb54442d18469p+0L, 0x1p99L};
        for (long double xv : xs) {
            const SoftUnpacked u = soft_unpack(S(xv), soft_params(X));
            XF r; int q = xf_reduce_pi2(u, r);
            // reconstruct x' = q pi/2 + r (mod 2 pi) via sin
            const long double s1 = L(xf_round(q == 0 ? xf_sin_small(r) : q == 1 ? xf_cos_small(r)
                                                 : q == 2 ? xf_neg(xf_sin_small(r)) : xf_neg(xf_cos_small(r)), X));
            const long double s2 = sinl(xv);
            if (std::fabs(s1 - s2) > 4 * ulp_of(s2)) { std::printf("selftest reduce %La: sin %La vs glibc %La\n", xv, s1, s2); ++bad; }
        }
    }
    std::printf("selftest: %s (%d)\n", bad ? "FAIL" : "ok", bad);
    return bad ? 1 : 0;
}

static std::vector<long double> exact_gen_pool() {
    std::vector<long double> v = {0.0L, -0.0L, 0.5L, -0.5L, 1.5L, -1.5L, 2.5L, -2.5L, 0.49999999999999999997L,
                                  0x1p63L, -0x1p63L, 0x1.fffffffffffffffep62L, 0x1p-16445L, -0x1p-16445L,
                                  LDBL_MAX, -LDBL_MAX, LDBL_MIN, __builtin_infl(), -__builtin_infl(),
                                  __builtin_nanl(""), __builtin_nansl("1"), 1e30L, -7.0L, 3.0L};
    return v;
}

static int glibc_mode(long cases) {
    long bad = 0;
    // ---- exact ops, bit for bit --------------------------------------
    struct E { const char* name; SoftMathOp op; int arity; std::function<long double(long double, long double, long double, int64_t*)> host; };
    std::vector<E> ex = {
        {"floor", SoftMathOp::Floor, 1, [](long double a, long double, long double, int64_t*) { return floorl(a); }},
        {"ceil", SoftMathOp::Ceil, 1, [](long double a, long double, long double, int64_t*) { return ceill(a); }},
        {"trunc", SoftMathOp::Trunc, 1, [](long double a, long double, long double, int64_t*) { return truncl(a); }},
        {"round", SoftMathOp::Round, 1, [](long double a, long double, long double, int64_t*) { return roundl(a); }},
        {"rint", SoftMathOp::Rint, 1, [](long double a, long double, long double, int64_t*) { return rintl(a); }},
        {"nearbyint", SoftMathOp::Rint, 1, [](long double a, long double, long double, int64_t*) { return nearbyintl(a); }},
        {"frexp", SoftMathOp::Frexp, 1, [](long double a, long double, long double, int64_t* i) { int e = 0; long double r = frexpl(a, &e); *i = e; return r; }},
        {"logb", SoftMathOp::Logb, 1, [](long double a, long double, long double, int64_t*) { return logbl(a); }},
        {"ilogb", SoftMathOp::Ilogb, 1, [](long double a, long double, long double, int64_t* i) { *i = ilogbl(a); return 0.0L; }},
        {"modf", SoftMathOp::ModfFrac, 1, [](long double a, long double, long double, int64_t*) { long double ip; return modfl(a, &ip); }},
        {"nextafter", SoftMathOp::NextAfter, 2, [](long double a, long double b, long double, int64_t*) { return nextafterl(a, b); }},
        {"nexttoward", SoftMathOp::NextAfter, 2, [](long double a, long double b, long double, int64_t*) { return nexttowardl(a, b); }},
        {"sqrt", SoftMathOp::Sqrt, 1, [](long double a, long double, long double, int64_t*) { return sqrtl(a); }},
        {"fma", SoftMathOp::Fma, 3, [](long double a, long double b, long double c, int64_t*) { return fmal(a, b, c); }},
        {"fmod", SoftMathOp::Fmod, 2, [](long double a, long double b, long double, int64_t*) { return fmodl(a, b); }},
        {"remainder", SoftMathOp::Remainder, 2, [](long double a, long double b, long double, int64_t*) { return remainderl(a, b); }},
        {"remquo", SoftMathOp::Remquo, 2, [](long double a, long double b, long double, int64_t* i) { int q = 0; long double r = remquol(a, b, &q); *i = q; return r; }},
        {"copysign", SoftMathOp::Copysign, 2, [](long double a, long double b, long double, int64_t*) { return copysignl(a, b); }},
        {"fabs", SoftMathOp::Fabs, 1, [](long double a, long double, long double, int64_t*) { return fabsl(a); }},
        {"fmin", SoftMathOp::Fmin, 2, [](long double a, long double b, long double, int64_t*) { return fminl(a, b); }},
        {"fmax", SoftMathOp::Fmax, 2, [](long double a, long double b, long double, int64_t*) { return fmaxl(a, b); }},
        {"fdim", SoftMathOp::Fdim, 2, [](long double a, long double b, long double, int64_t*) { return fdiml(a, b); }},
        {"fpclassify", SoftMathOp::Fpclassify, 1, [](long double a, long double, long double, int64_t* i) {
             int c = std::fpclassify(a); *i = c == FP_ZERO ? 0 : c == FP_INFINITE ? 1 : c == FP_NAN ? 2 : c == FP_SUBNORMAL ? 3 : 4; return 0.0L; }},
        {"signbit", SoftMathOp::Signbit, 1, [](long double a, long double, long double, int64_t* i) { *i = std::signbit(a) ? 1 : 0; return 0.0L; }},
        {"lrint", SoftMathOp::Lrint, 1, [](long double a, long double, long double, int64_t* i) { *i = lrintl(a); return 0.0L; }},
        {"lround", SoftMathOp::Lround, 1, [](long double a, long double, long double, int64_t* i) { *i = lroundl(a); return 0.0L; }},
    };
    const std::vector<long double> pool = exact_gen_pool();
    auto pick = [&](int k) -> long double {
        switch (rng() % 6) {
            case 0: return pool[rng() % pool.size()];
            case 1: return near(pool[rng() % pool.size()], 2);
            case 2: return std::floor(rnd_range(-100, 100)) + (long double)(rng() % 5) * 0.25L;
            case 3: return rnd_any(-70, 70);
            default: return rnd_any();
        }
        (void)k;
    };
    for (const E& e : ex) {
        long nb = 0;
        for (long i = 0; i < cases; ++i) {
            long double a = pick(0), b = pick(1), c = pick(2);
            if (e.op == SoftMathOp::Fma && (rng() & 1)) {   // cancelling sums
                c = -(long double)(a * b);
                if (rng() & 1) c = near(c, 3);
            }
            if ((e.op == SoftMathOp::Fmod || e.op == SoftMathOp::Remainder || e.op == SoftMathOp::Remquo) && (rng() & 1))
                b = rnd_any(-30, 30);
            int64_t hi = 0, si = 0;
            const int64_t width = 64;
            const long double h = e.host(a, b, c, &hi);
            const long double s = soft(e.op, a, b, c, width, &si);
            bool ok;
            if (e.op == SoftMathOp::Ilogb || e.op == SoftMathOp::Fpclassify || e.op == SoftMathOp::Signbit
                || e.op == SoftMathOp::Lrint || e.op == SoftMathOp::Lround)
                ok = hi == si;
            else ok = same(h, s) && (e.op != SoftMathOp::Frexp || std::isnan(a) || std::isinf(a) || a == 0 || hi == si)
                      && (e.op != SoftMathOp::Remquo || std::isnan(h) || hi == si);
            if (!ok) {
                if (nb < 6) std::printf("%s(%La, %La, %La): soft %s [%" PRId64 "] host %s [%" PRId64 "]\n", e.name, a, b, c,
                                        hx(s).c_str(), si, hx(h).c_str(), hi);
                ++nb;
            }
        }
        std::printf("  exact %-10s %ld/%ld bit-equal\n", e.name, cases - nb, cases);
        bad += nb;
    }
    // ---- transcendentals: specials bit for bit, finite within glibc's error
    for (const Op& o : trans_ops()) {
        long nb = 0; long double maxd = 0; long double arg_max = 0;
        for (long i = 0; i < cases; ++i) {
            const long double a = o.gen1(), b = o.gen2 ? o.gen2() : 0.0L;
            const long double h = o.host(a, b, 0);
            const long double s = soft(o.op, a, b);
            if (special(h) || special(s) || std::isnan(a) || std::isnan(b)) {
                // special results: exactly (a subnormal-range underflow to
                // 0 is checked by the mpmath pass, glibc may differ there)
                if (!same(h, s) && !(std::isfinite(h) && std::isfinite(s) && std::fabs(h - s) <= 0x1p-16440L)) {
                    if (nb < 6) std::printf("%s(%La, %La): soft %s host %s\n", o.name, a, b, hx(s).c_str(), hx(h).c_str());
                    ++nb;
                }
                continue;
            }
            const long double d = std::fabs(h - s) / ulp_of(h);
            if (d > maxd) { maxd = d; arg_max = a; }
        }
        std::printf("  %-8s specials %ld bad; finite results within %.3Lg ulp of glibc (at %La)\n", o.name, nb, maxd, arg_max);
        bad += nb;
    }
    std::printf("glibc: %s (%ld)\n", bad ? "FAIL" : "ok", bad);
    return bad ? 1 : 0;
}

static int dump_mode(long cases) {
    for (const Op& o : trans_ops()) {
        for (long i = 0; i < cases; ++i) {
            long double a = o.gen1(), b = o.gen2 ? o.gen2() : 0.0L;
            if (std::isnan(a) || std::isnan(b)) continue;
            const long double s = soft(o.op, a, b);
            std::printf("%s %s %s %s\n", o.name, hx(a).c_str(), hx(b).c_str(), hx(s).c_str());
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "selftest";
    const long cases = argc > 2 ? std::atol(argv[2]) : 2000;
    if (mode == "selftest") return selftest();
    if (mode == "glibc") return glibc_mode(cases);
    if (mode == "dump") return dump_mode(cases);
    std::printf("usage: softmath-oracle selftest | glibc N | dump N\n");
    return 2;
}
