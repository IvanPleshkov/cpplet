// tools/softmath-oracle.cpp (#2300 T5 review round 1 B1, round 2 B5) —
// the soft <cmath> of src/ir/softmath.{h,cpp} and its extended-precision
// evaluator src/ir/softtrans.{h,cpp}, tested in their own right, in EVERY
// format std/cmath computes with them: x87 double-extended (`long
// double`), binary64 (`double`) and binary32 (`float`). Built with the
// host compiler by tools/softmath-oracle.sh; three modes:
//
//   selftest   the evaluator's arithmetic and constants (XF): pi, ln 2,
//              ln 10, sqrt 2, e against their known expansions, exact
//              products / quotients / square roots, the Payne-Hanek
//              reduction against glibc.
//   glibc N    every op on N random operands per op and format (every
//              class, the hard cases below) against the host's glibc —
//              sinl / sin / sinf …: the EXACT ops bit for bit (NaNs
//              included), the transcendentals' special values
//              (infinities, NaNs, signed zeros, poles, domain errors) bit
//              for bit, and the transcendentals' finite results' distance
//              from glibc (reported: glibc is not correctly rounded).
//   dump N     the transcendentals' operands and results, per format, as
//              hex lines for tools/softmath-oracle.py, which measures the
//              error in ulps against mpmath (the reference).
//
// Hard cases: huge-argument trigonometry (every exponent of the format),
// arguments next to multiples of pi/2, the poles and the zeros of lgamma /
// tgamma, overflow and underflow edges of exp / exp2 / expm1 / pow / sinh
// / cosh / tgamma / erfc, the large-|x| tails of erf / erfc, values next
// to 1 for log / log1p / acosh / atanh / asin / acos.
#include "ir/softmath.h"
#include "ir/softtrans.h"
#include "target/target.h"
#include <cfloat>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <random>
#if __has_include(<stdfloat>)
#include <stdfloat>
#endif
#include <string>
#include <vector>
using namespace ir;
using target::FloatFormat;

// ---- the three host types as soft values -------------------------------------
template <class T> struct Fmt;
template <> struct Fmt<long double> {
    static constexpr FloatFormat f = FloatFormat::X87DoubleExtended;
    static constexpr const char* tag = "x87";
    static SoftFloat S(long double v) {
        unsigned char b[16] = {0}; std::memcpy(b, &v, 10);
        SoftFloat s; s.fmt = f;
        std::memcpy(&s.sig, b, 8); std::memcpy(&s.se, b + 8, 2);
        return s;
    }
    static long double L(SoftFloat s) {
        unsigned char b[16] = {0};
        std::memcpy(b, &s.sig, 8); std::memcpy(b + 8, &s.se, 2);
        long double v; std::memcpy(&v, b, 10); return v;
    }
    static std::string hex(long double v) {
        const SoftFloat s = S(v);
        char buf[64];
        std::snprintf(buf, sizeof buf, "%04x:%016" PRIx64, s.se, s.sig.lo);
        return buf;
    }
    static long double qnan(uint64_t payload, bool neg) {
        SoftFloat s; s.fmt = f; s.se = (uint16_t)(0x7fff | (neg ? 0x8000 : 0)); s.sig = Wide::from_u64((3ull << 62) | payload); return L(s);
    }
    static long double snan(uint64_t payload, bool neg) {
        SoftFloat s; s.fmt = f; s.se = (uint16_t)(0x7fff | (neg ? 0x8000 : 0)); s.sig = Wide::from_u64((1ull << 63) | (payload ? payload : 1)); return L(s);
    }
};
template <class T, class U, FloatFormat F, int EB, int MB>
struct IeeeFmt {
    static constexpr FloatFormat f = F;
    static SoftFloat S(T v) { U b; std::memcpy(&b, &v, sizeof b); return soft_from_ieee_bits(f, soft_params(f), b); }
    static T L(SoftFloat s) { U b = (U)soft_ieee_bits(s, soft_params(f)); T v; std::memcpy(&v, &b, sizeof v); return v; }
    static std::string hex(T v) {
        U b; std::memcpy(&b, &v, sizeof b);
        char buf[32];
        std::snprintf(buf, sizeof buf, "%0*" PRIx64, (int)(2 * sizeof(U)), (uint64_t)b);
        return buf;
    }
    static T mk(uint64_t bits) { U b = (U)bits; T v; std::memcpy(&v, &b, sizeof v); return v; }
    static T qnan(uint64_t payload, bool neg) {
        return mk(((uint64_t)neg << (EB + MB)) | (((1ull << EB) - 1) << MB) | (1ull << (MB - 1)) | payload);
    }
    static T snan(uint64_t payload, bool neg) {
        return mk(((uint64_t)neg << (EB + MB)) | (((1ull << EB) - 1) << MB) | (payload ? payload : 1));
    }
};
template <> struct Fmt<double> : IeeeFmt<double, uint64_t, FloatFormat::IEEEDouble, 11, 52> {
    static constexpr const char* tag = "f64";
};
template <> struct Fmt<float> : IeeeFmt<float, uint32_t, FloatFormat::IEEESingle, 8, 23> {
    static constexpr const char* tag = "f32";
};
#if defined(__STDCPP_FLOAT128_T__)
// #2300 T6 S3 — IEEE binary128 (aarch64's `long double`): the host's
// std::float128_t, whose <cmath> is glibc's *f128 functions — the same
// ldbl-128 code as aarch64's `long double` library.
#define SOFTMATH_Q128 1
template <> struct Fmt<std::float128_t> {
    using T = std::float128_t;
    static constexpr FloatFormat f = FloatFormat::IEEEQuad;
    static constexpr const char* tag = "q128";
    static Wide bits(T v) { Wide w; std::memcpy(&w.lo, &v, 8); std::memcpy(&w.hi, reinterpret_cast<const char*>(&v) + 8, 8); return w; }
    static T of(const Wide& w) { T v; std::memcpy(&v, &w.lo, 8); std::memcpy(reinterpret_cast<char*>(&v) + 8, &w.hi, 8); return v; }
    static SoftFloat S(T v) { return soft_from_ieee_wide(f, soft_params(f), bits(v)); }
    static T L(SoftFloat s) { return of(soft_ieee_wide(s, soft_params(f))); }
    static std::string hex(T v) {
        const Wide w = bits(v);
        char buf[40];
        std::snprintf(buf, sizeof buf, "%016" PRIx64 "%016" PRIx64, w.hi, w.lo);
        return buf;
    }
    static T qnan(uint64_t payload, bool neg) {
        return of(Wide::from_words(payload, (neg ? 1ull << 63 : 0) | (0x7fffull << 48) | (1ull << 47)));
    }
    static T snan(uint64_t payload, bool neg) {
        return of(Wide::from_words(payload ? payload : 1, (neg ? 1ull << 63 : 0) | (0x7fffull << 48)));
    }
};
#endif

// The C library's fma, called through a volatile pointer: `std::fma`
// lets the compiler swap the two factors (multiplication commutes — g++
// -O2 does for binary128), and of two NaN factors with equal payloads
// the library returns the FIRST, so the swap changes the answer. The
// oracle measures the library, not the compiler's operand order.
static float host_fma(float a, float b, float c) {
    static float (*volatile f)(float, float, float) = ::fmaf;
    return f(a, b, c);
}
static double host_fma(double a, double b, double c) {
    static double (*volatile f)(double, double, double) = ::fma;
    return f(a, b, c);
}
static long double host_fma(long double a, long double b, long double c) {
    static long double (*volatile f)(long double, long double, long double) = ::fmal;
    return f(a, b, c);
}
#ifdef SOFTMATH_Q128
static std::float128_t host_fma(std::float128_t a, std::float128_t b, std::float128_t c) {
    static _Float128 (*volatile f)(_Float128, _Float128, _Float128) = ::fmaf128;
    return f(a, b, c);
}
#endif

template <class T> static bool same(T a, T b) {
    const SoftFloat x = Fmt<T>::S(a), y = Fmt<T>::S(b);
    return x.se == y.se && x.sig == y.sig;
}
// The fraction of a NaN below its quiet bit (its payload), every width
// (binary128's is 111 bits: a 64-bit mask would be a shift past its width).
template <class T> static Wide payload(T v) {
    const SoftFloat x = Fmt<T>::S(v);
    const int p = std::numeric_limits<T>::digits;
    return wide_and(x.sig, soft_mask(p - 2));
}
// A result agrees with glibc's. x87 and binary128: bit for bit, a NaN's
// sign, quietness and payload included — glibc's x87 code and its ldbl-128
// *f128 code are the C library each target's description states
// (target::NanRules; binary128's measured against glibc by
// tools/quad-oracle.sh). binary32 / binary64: bit
// for bit unless glibc's result is a NaN — glibc's SSE code picks a NaN's
// sign, its quietness and which of two NaN operands survives by the
// compiled operand order (pow keeps or drops the sign by path, nearbyint
// quiets where rint does not, fmod(qNaN, -qNaN) drops the sign), which
// IEEE 754 leaves unspecified (6.2.3). There the soft result must be a NaN
// carrying the payload of one NaN operand (0 when none was a NaN).
template <class T> static bool agrees(T h, T s, T a, T b, T c) {
    if (same(h, s)) return true;
    if (Fmt<T>::f == FloatFormat::X87DoubleExtended || Fmt<T>::f == FloatFormat::IEEEQuad
        || !std::isnan(h) || !std::isnan(s))
        return false;
    const Wide ps = payload(s);
    bool any = false;
    for (T in : {a, b, c})
        if (std::isnan(in)) { any = true; if (payload(in) == ps) return true; }
    return !any && ps.is_zero();
}

static std::mt19937_64 rng(2346);

template <class T> struct Gen {
    using lim = std::numeric_limits<T>;
    static constexpr int P = lim::digits;
    static constexpr int EMAX = lim::max_exponent - 1;          // largest unbiased exponent
    static constexpr int EMIN_SUB = lim::min_exponent - 1 - (P - 1);   // smallest subnormal's
    // A value of any class; lo..hi bound the exponent of the finite ones.
    static T any(int lo = EMIN_SUB, int hi = EMAX) {
        const int k = (int)(rng() % 20);
        if (k == 0) return Fmt<T>::qnan(rng() % 8, rng() & 1);
        if (k == 1) return Fmt<T>::snan(1 + rng() % 8, rng() & 1);
        if (k == 2) return (rng() & 1) ? -lim::infinity() : lim::infinity();
        if (k == 3) return (rng() & 1) ? -T(0) : T(0);
        const int e = lo + (int)(rng() % (uint64_t)(hi - lo + 1));
        T m = (T)((long double)(rng() | (1ull << 63)) / 0x1p63L);   // [1, 2), rounded to T
        if (P > 64) m = m + std::ldexp((T)(long double)(rng() >> 1), -126);   // binary128: every bit
        T v = std::ldexp(m, e);
        return (rng() & 1) ? -v : v;
    }
    static T range(long double a, long double b) {
        const long double t = (long double)(rng() >> 11) / 0x1p53L;
        T v = (T)(a + (b - a) * t);
        // binary128: random bits below the long double's 64
        if (P > 64 && v != 0) v = v + std::ldexp((T)(long double)(rng() >> 1), std::ilogb(v) - 126);
        return v;
    }
    static T near(T v, int ulps = 8) {
        T r = v;
        int k = (int)(rng() % (2 * ulps + 1)) - ulps;
        for (; k > 0; --k) r = std::nextafter(r, lim::infinity());
        for (; k < 0; ++k) r = std::nextafter(r, -lim::infinity());
        return r;
    }
    static T ulp_of(T v) {
        const T tiny = lim::denorm_min();
        if (v == 0 || !std::isfinite(v)) return tiny;
        int e; std::frexp(v, &e);
        T u = std::ldexp(T(1), e - P);
        return u < tiny ? tiny : u;
    }
};

template <class T> static T soft(SoftMathOp op, T a, T b = 0, T c = 0, int64_t n = 0, int64_t* iout = nullptr) {
    SoftMathResult r;
    if (!soft_math((int)op, Fmt<T>::S(a), Fmt<T>::S(b), Fmt<T>::S(c), n,
                   target::default_target().info.nan_rules(Fmt<T>::f), r)) {
        std::printf("unknown op %d\n", (int)op);
        std::exit(2);
    }
    if (iout) *iout = r.i;
    return Fmt<T>::L(r.f);
}

template <class T> struct Op {
    const char* name;
    SoftMathOp op;
    std::function<T(T, T)> host;
    std::function<T()> gen1;
    std::function<T()> gen2;
};

template <class T> static std::vector<Op<T>> trans_ops() {
    using G = Gen<T>;
    using lim = std::numeric_limits<T>;
    const T lmax = std::log(lim::max());                       // exp overflow
    const T lmin = std::log(lim::min());                       // exp: the normal range ends
    const T lsub = std::log(lim::denorm_min());                // exp underflows to 0
    const T e2max = (T)lim::max_exponent;
    const T e2sub = (T)(G::EMIN_SUB);
    const T hmax = lmax + std::log(T(2));                       // sinh / cosh overflow
    const T pi2 = (T)1.57079632679489661923132169163975144L;
    std::vector<Op<T>> v;
    auto any = [] { return G::any(); };
    auto g_unit = [] { int k = rng() % 6; if (k == 0) return G::near(T(1)); if (k == 1) return G::near(T(-1));
                       if (k == 2) return G::any(-80, -1); return G::range(-1.0L, 1.0L); };
    auto g_exp = [=] { int k = rng() % 8;
        if (k == 0) return G::near(lmax, 40); if (k == 1) return G::near(lmin, 40);
        if (k == 2) return G::near(lsub, 40); if (k == 3) return G::any(-80, -1);
        if (k == 4) return G::any(); return G::range(lsub - 40, lmax + 2); };
    auto g_exp2 = [=] { int k = rng() % 6;
        if (k == 0) return G::near(e2max, 40); if (k == 1) return G::near(e2sub, 40);
        if (k == 2) return G::near(e2sub + G::P, 40); if (k == 3) return G::any();
        return G::range(e2sub - 40, e2max + 10); };
    auto g_log = [] { int k = rng() % 5; if (k == 0) return G::near(T(1), 64);
        if (k == 1) return std::fabs(G::any()); if (k == 2) return G::any(); return std::fabs(G::any()); };
    auto g_log1p = [] { int k = rng() % 6; if (k == 0) return G::near(T(-1), 64); if (k == 1) return G::any(-100, -1);
        if (k == 2) return G::any(); return G::range(-1.0L, 4.0L); };
    auto g_trig = [=] { int k = rng() % 8;
        if (k == 0) {   // next to a multiple of pi/2
            const T m = (T)((long double)(int64_t)(rng() % 2000000) - 1000000);
            return G::near(m * pi2, 3);
        }
        if (k == 1) return G::any(G::P, G::EMAX);   // huge arguments
        if (k == 2) return G::any();
        if (k == 3) return G::any(-70, -1);
        return G::range(-1e6L, 1e6L); };
    auto g_pow_x = [] { int k = rng() % 6; if (k == 0) return G::near(T(1), 64); if (k == 1) return G::any();
        if (k == 2) return -std::floor(G::range(0, 50)); return std::fabs(G::any(-200, 200)); };
    auto g_pow_y = [=] { int k = rng() % 6; if (k == 0) return std::floor(G::range(-80, 80)); if (k == 1) return G::any();
        if (k == 2) return G::range(-(long double)e2max * 1.3L, (long double)e2max * 1.3L); return G::range(-100, 100); };
    auto g_hyp = [=] { int k = rng() % 6; if (k == 0) return G::near(hmax, 40); if (k == 1) return G::near(-hmax, 40);
        if (k == 2) return G::any(-70, -1); if (k == 3) return G::any(); return G::range(-50, 50); };
    auto g_acosh = [] { int k = rng() % 4; if (k == 0) return G::near(T(1), 64); if (k == 1) return G::any(); return G::range(1, 100); };
    const T erfc_tail = (T)std::sqrt(-(long double)lsub);   // erfc underflows near here
    auto g_erf = [=] { int k = rng() % 6; if (k == 0) return G::range(-(long double)erfc_tail - 4, (long double)erfc_tail + 4);
        if (k == 1) return G::any(); if (k == 2) return G::near(erfc_tail, 400); if (k == 3) return G::any(-70, -1);
        return G::range(-7, 7); };
    const T gmax = (T)(sizeof(T) == 4 ? 35.04L : sizeof(T) == 8 ? 171.62L : 1755.45L);
    auto g_gamma = [=] { int k = rng() % 10;
        if (k == 0) return G::near(-(T)(rng() % 170), 4);     // poles
        if (k == 1) return G::near(T(1), 64); if (k == 2) return G::near(T(2), 64);
        if (k == 3) return G::near((T)-2.4570247382208005860L, 64);   // a zero of lgamma
        if (k == 4) return G::near((T)-2.7476826467274126919L, 64);
        if (k == 5) return G::near(gmax, 400);               // tgamma overflow
        if (k == 6) return G::any();
        if (k == 7) return G::range(-(long double)gmax - 20, 0);
        return G::range(0, 200); };
#define OP1(nm, OPK, GEN) v.push_back({#nm, SoftMathOp::OPK, [](T a, T) { return std::nm(a); }, GEN, nullptr})
#define OP2(nm, OPK, G1, G2) v.push_back({#nm, SoftMathOp::OPK, [](T a, T b) { return std::nm(a, b); }, G1, G2})
    OP1(exp, Exp, g_exp); OP1(exp2, Exp2, g_exp2); OP1(expm1, Expm1, g_exp);
    OP1(log, Log, g_log); OP1(log10, Log10, g_log); OP1(log2, Log2, g_log); OP1(log1p, Log1p, g_log1p);
    OP2(pow, Pow, g_pow_x, g_pow_y); OP1(cbrt, Cbrt, any); OP2(hypot, Hypot, any, any);
    OP1(sin, Sin, g_trig); OP1(cos, Cos, g_trig); OP1(tan, Tan, g_trig);
    OP1(asin, Asin, g_unit); OP1(acos, Acos, g_unit); OP1(atan, Atan, any); OP2(atan2, Atan2, any, any);
    OP1(sinh, Sinh, g_hyp); OP1(cosh, Cosh, g_hyp); OP1(tanh, Tanh, g_hyp);
    OP1(asinh, Asinh, any); OP1(acosh, Acosh, g_acosh); OP1(atanh, Atanh, g_unit);
    OP1(erf, Erf, g_erf); OP1(erfc, Erfc, g_erf); OP1(tgamma, Tgamma, g_gamma); OP1(lgamma, Lgamma, g_gamma);
#undef OP1
#undef OP2
    return v;
}

static bool special_ld(long double v) { return !std::isfinite(v) || v == 0; }
// A special value of T itself (binary128's largest finites are past
// long double's: they would read as infinities through it).
template <class T> static bool special(T v) { return !std::isfinite(v) || v == 0; }

static int selftest() {
    int bad = 0;
    auto check = [&](const char* what, const XF& v, const char* expect_hex) {
        char buf[80]; int o = 0;
        for (int k = 7; k >= 0; --k) o += std::snprintf(buf + o, sizeof buf - o, "%08x", v.m[k]);
        if (std::strncmp(buf, expect_hex, std::strlen(expect_hex)) != 0) {
            std::printf("selftest %s: %s\n           want %s\n", what, buf, expect_hex); ++bad;
        }
    };
    // Known expansions (the first 240 bits).
    check("pi", xf_pi(), "c90fdaa22168c234c4c6628b80dc1cd129024e088a67cc74020bbea63b13");
    check("ln2", xf_ln2(), "b17217f7d1cf79abc9e3b39803f2f6af40f343267298b62d8a0d175b8baa");
    check("ln10", xf_ln10(), "935d8dddaaa8ac16ea56d62b82d30a28e28fecf9da5df90e83c61e8201f0");
    check("sqrt2", xf_sqrt(xf_from_i64(2)), "b504f333f9de6484597d89b3754abe9f1d6f60ba893ba84ced17ac858333");
    check("e", xf_exp(xf_from_i64(1)), "adf85458a2bb4a9aafdc5620273d3cf1d8b9c583ce2d3695a9e136411464");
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
    {
        long double xs[] = {1.0L, 1e3L, 0x1p40L, 0x1p62L, 0x1.921fb54442d18469p+0L, 0x1p99L};
        for (long double xv : xs) {
            const SoftUnpacked u = soft_unpack(Fmt<long double>::S(xv), soft_params(Fmt<long double>::f));
            XF r; int q = xf_reduce_pi2(u, r);
            const long double s1 = Fmt<long double>::L(xf_round(q == 0 ? xf_sin_small(r) : q == 1 ? xf_cos_small(r)
                                                 : q == 2 ? xf_neg(xf_sin_small(r)) : xf_neg(xf_cos_small(r)),
                                                 Fmt<long double>::f));
            const long double s2 = sinl(xv);
            if (std::fabs(s1 - s2) > 4 * Gen<long double>::ulp_of(s2)) {
                std::printf("selftest reduce %La: sin %La vs glibc %La\n", xv, s1, s2); ++bad;
            }
        }
    }
    std::printf("selftest: %s (%d)\n", bad ? "FAIL" : "ok", bad);
    return bad ? 1 : 0;
}

template <class T> struct EOp {
    const char* name;
    SoftMathOp op;
    bool int_result;
    std::function<T(T, T, T, int64_t*)> host;
};

template <class T> static long exact_ops(long cases) {
    using G = Gen<T>;
    using lim = std::numeric_limits<T>;
    long bad = 0;
#define E1(nm, OPK) {#nm, SoftMathOp::OPK, false, [](T a, T, T, int64_t*) { return std::nm(a); }}
#define E2(nm, OPK) {#nm, SoftMathOp::OPK, false, [](T a, T b, T, int64_t*) { return std::nm(a, b); }}
    std::vector<EOp<T>> ex = {
        E1(floor, Floor), E1(ceil, Ceil), E1(trunc, Trunc), E1(round, Round), E1(rint, Rint),
        E1(nearbyint, Rint), E1(logb, Logb), E1(sqrt, Sqrt), E1(fabs, Fabs),
        E2(nextafter, NextAfter), E2(fmod, Fmod), E2(remainder, Remainder), E2(copysign, Copysign),
        E2(fmin, Fmin), E2(fmax, Fmax), E2(fdim, Fdim),
        {"frexp", SoftMathOp::Frexp, false, [](T a, T, T, int64_t* i) { int e = 0; T r = std::frexp(a, &e); *i = e; return r; }},
        {"ilogb", SoftMathOp::Ilogb, true, [](T a, T, T, int64_t* i) { *i = std::ilogb(a); return T(0); }},
        {"modf", SoftMathOp::ModfFrac, false, [](T a, T, T, int64_t*) { T ip; return std::modf(a, &ip); }},
        {"fma", SoftMathOp::Fma, false, [](T a, T b, T c, int64_t*) { return host_fma(a, b, c); }},
        {"remquo", SoftMathOp::Remquo, false, [](T a, T b, T, int64_t* i) { int q = 0; T r = std::remquo(a, b, &q); *i = q; return r; }},
        {"fpclassify", SoftMathOp::Fpclassify, true, [](T a, T, T, int64_t* i) {
             int c = std::fpclassify(a); *i = c == FP_ZERO ? 0 : c == FP_INFINITE ? 1 : c == FP_NAN ? 2 : c == FP_SUBNORMAL ? 3 : 4; return T(0); }},
        {"signbit", SoftMathOp::Signbit, true, [](T a, T, T, int64_t* i) { *i = std::signbit(a) ? 1 : 0; return T(0); }},
        {"llrint", SoftMathOp::Lrint, true, [](T a, T, T, int64_t* i) { *i = std::llrint(a); return T(0); }},
        {"llround", SoftMathOp::Lround, true, [](T a, T, T, int64_t* i) { *i = std::llround(a); return T(0); }},
    };
#undef E1
#undef E2
    std::vector<T> pool = {T(0), -T(0), T(0.5), T(-0.5), T(1.5), T(-1.5), T(2.5), T(-2.5),
                           std::nextafter(T(0.5), T(0)), lim::max(), -lim::max(), lim::min(),
                           lim::denorm_min(), -lim::denorm_min(), lim::infinity(), -lim::infinity(),
                           lim::quiet_NaN(), lim::signaling_NaN(), T(1e30), T(-7), T(3),
                           std::ldexp(T(1), G::P - 1), std::ldexp(T(1), G::P)};
    auto pick = [&]() -> T {
        switch (rng() % 6) {
            case 0: return pool[rng() % pool.size()];
            case 1: return G::near(pool[rng() % pool.size()], 2);
            case 2: return std::floor(G::range(-100, 100)) + (T)(rng() % 5) * T(0.25);
            case 3: return G::any(-70, 70);
            default: return G::any();
        }
    };
    for (const EOp<T>& e : ex) {
        long nb = 0;
        for (long i = 0; i < cases; ++i) {
            T a = pick(), b = pick(), c = pick();
            if (e.op == SoftMathOp::Fma && (rng() & 1)) {   // cancelling sums
                volatile T p = a * b;
                c = -p;
                if (rng() & 1) c = G::near(c, 3);
            }
            if ((e.op == SoftMathOp::Fmod || e.op == SoftMathOp::Remainder || e.op == SoftMathOp::Remquo) && (rng() & 1))
                b = G::any(-30, 30);
            int64_t hi = 0, si = 0;
            const T h = e.host(a, b, c, &hi);
            const T s = soft<T>(e.op, a, b, c, 64, &si);
            bool ok;
            // llrint / llround whose correctly rounded value does not fit
            // `long long` (a NaN, an infinity, or |round(a)| > 2^63): C
            // leaves the value unspecified (7.12.9.5). glibc's binary128
            // code saturates by sign — except that a value which only
            // rounds past 2^63 wraps to LLONG_MIN — where x87's integer
            // indefinite is always LLONG_MIN; which a target gives is
            // T6 S5's per-target fact. Every result that fits, LLONG_MIN
            // and LLONG_MAX themselves included, is compared.
            bool unspecified_int = false;
            if (Fmt<T>::f == FloatFormat::IEEEQuad
                && (e.op == SoftMathOp::Lrint || e.op == SoftMathOp::Lround)) {
                const T r = e.op == SoftMathOp::Lrint ? std::rint(a) : std::round(a);
                unspecified_int = !std::isfinite(a) || r < -std::ldexp(T(1), 63)
                                  || r >= std::ldexp(T(1), 63);
            }
            if (unspecified_int) ok = true;
            else if (e.int_result) ok = hi == si;
            else ok = agrees(h, s, a, b, c) && (e.op != SoftMathOp::Frexp || std::isnan(a) || std::isinf(a) || a == 0 || hi == si)
                      && (e.op != SoftMathOp::Remquo || std::isnan(h) || hi == si);
            if (!ok) {
                if (nb < 6) std::printf("%s %s(%s, %s, %s): soft %s [%" PRId64 "] host %s [%" PRId64 "]\n", Fmt<T>::tag, e.name,
                                        Fmt<T>::hex(a).c_str(), Fmt<T>::hex(b).c_str(), Fmt<T>::hex(c).c_str(),
                                        Fmt<T>::hex(s).c_str(), si, Fmt<T>::hex(h).c_str(), hi);
                ++nb;
            }
        }
        std::printf("  %s exact %-10s %ld/%ld bit-equal\n", Fmt<T>::tag, e.name, cases - nb, cases);
        bad += nb;
    }
    return bad;
}

template <class T> static long trans_glibc(long cases) {
    using G = Gen<T>;
    long bad = 0;
    for (const Op<T>& o : trans_ops<T>()) {
        long nb = 0; long double maxd = 0, arg_max = 0;
        for (long i = 0; i < cases; ++i) {
            const T a = o.gen1(), b = o.gen2 ? o.gen2() : T(0);
            const T h = o.host(a, b);
            const T s = soft<T>(o.op, a, b);
            if (special(h) || special(s) || std::isnan(a) || std::isnan(b)) {
                if (!agrees(h, s, a, b, T(0)) && !(std::isfinite(h) && std::isfinite(s)
                                     && std::fabs(h - s) <= 64 * std::numeric_limits<T>::denorm_min())) {
                    if (nb < 6) std::printf("%s %s(%La, %La): soft %s host %s\n", Fmt<T>::tag, o.name, (long double)a,
                                            (long double)b, Fmt<T>::hex(s).c_str(), Fmt<T>::hex(h).c_str());
                    ++nb;
                }
                continue;
            }
            const long double d = (long double)(std::fabs(h - s) / G::ulp_of(h));
            if (d > maxd) { maxd = d; arg_max = a; }
        }
        std::printf("  %s %-8s specials %ld bad; finite results within %.3Lg ulp of glibc (at %La)\n", Fmt<T>::tag,
                    o.name, nb, maxd, arg_max);
        bad += nb;
    }
    return bad;
}

// lgamma's hardest arguments: within a few ulps of its zeros, where the
// result is as small as the format's spacing there and any absolute error
// in the evaluator is many ulps (#2300 T6 S3: q128 lgamma near 1, 2 and
// -2.457… was 6551 ulp off). The zeros below 1 to 45 digits (mpmath).
static const char* const kLgammaZeros[] = {
    "1", "2",
    "-2.45702473822080062303945414765117954323659791",
    "-2.7476826467274126013914884826914996958616394",
    "-3.1435808883499800586943587818202278995666696",
    "-3.95529428485859792853279728324720842355947559",
    "-4.03936183974053687423457709637535461968952725",
    "-4.99154464056004772234526012280646572166742781",
    "-5.00821816832259352155236813739136970956390268",
    "-5.9986074800808756294424079113719197389388672",
    "-6.00138529445315509726198165374177207978896914",
    "-6.99980150789063769789209741186807985054104262",
    "-7.000198333407324751606981046444172378330484",
    "-7.99997519709582066415433614716680737246305805",
    "-8.00002480027068195969771010379478867737069723",
    "-8.99999724425097746819435742391477975598565889"};
static float parse_as(const char* s, float*) { return std::strtof(s, nullptr); }
static double parse_as(const char* s, double*) { return std::strtod(s, nullptr); }
static long double parse_as(const char* s, long double*) { return std::strtold(s, nullptr); }
#ifdef SOFTMATH_Q128
static std::float128_t parse_as(const char* s, std::float128_t*) { return strtof128(s, nullptr); }
#endif

template <class T> static void dump_lgamma_hard() {
    for (const char* z : kLgammaZeros) {
        const T x0 = parse_as(z, static_cast<T*>(nullptr));
        T lo = x0, hi = x0;
        for (int k = 0; k < 4; ++k) {
            lo = std::nextafter(lo, T(-1e9));
            hi = std::nextafter(hi, T(1e9));
        }
        for (T x = lo; x <= hi; x = std::nextafter(x, T(1e9))) {
            const T s = soft<T>(SoftMathOp::Lgamma, x, T(0));
            std::printf("lgamma %s %s %s %s\n", Fmt<T>::tag, Fmt<T>::hex(x).c_str(), Fmt<T>::hex(T(0)).c_str(),
                        Fmt<T>::hex(s).c_str());
        }
    }
}

template <class T> static void dump(long cases) {
    dump_lgamma_hard<T>();
    for (const Op<T>& o : trans_ops<T>()) {
        for (long i = 0; i < cases; ++i) {
            T a = o.gen1(), b = o.gen2 ? o.gen2() : T(0);
            if (std::isnan(a) || std::isnan(b)) continue;
            const T s = soft<T>(o.op, a, b);
            std::printf("%s %s %s %s %s\n", o.name, Fmt<T>::tag, Fmt<T>::hex(a).c_str(), Fmt<T>::hex(b).c_str(),
                        Fmt<T>::hex(s).c_str());
        }
    }
}

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "selftest";
    const long cases = argc > 2 ? std::atol(argv[2]) : 2000;
    if (mode == "selftest") return selftest();
    if (mode == "glibc") {
        long bad = exact_ops<long double>(cases) + exact_ops<double>(cases) + exact_ops<float>(cases);
        bad += trans_glibc<long double>(cases) + trans_glibc<double>(cases) + trans_glibc<float>(cases);
#ifdef SOFTMATH_Q128
        bad += exact_ops<std::float128_t>(cases) + trans_glibc<std::float128_t>(cases);
#endif
        std::printf("glibc: %s (%ld)\n", bad ? "FAIL" : "ok", bad);
        return bad ? 1 : 0;
    }
    if (mode == "dump") {
        dump<long double>(cases);
        dump<double>(cases);
        dump<float>(cases);
#ifdef SOFTMATH_Q128
        dump<std::float128_t>(cases);
#endif
        return 0;
    }
    std::printf("usage: softmath-oracle selftest | glibc N | dump N\n");
    return 2;
}
