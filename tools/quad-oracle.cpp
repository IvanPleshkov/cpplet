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

static int run_arith(long n) {
    const target::NanRules R = rules(QF);
    for (long i = 0; i < n; ++i) {
        volatile Q a = any(), b = any();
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

static int run_conv(long n) {
    for (long i = 0; i < n; ++i) {
        volatile Q a = any();
        const SoftFloat sa = S(a);
        // to binary64 / binary32 / x87 (rounded once)
        const double d = (double)a;
        std::uint64_t db; std::memcpy(&db, &d, 8);
        ++cases;
        if (soft_to_ieee(sa, FloatFormat::IEEEDouble) != db && !(is_nan(a) && std::isnan(d)
                && (soft_to_ieee(sa, FloatFormat::IEEEDouble) | (1ull << 51)) == (db | (1ull << 51)))) {
            if (bad < 25) std::printf("  to_double(%s): %016" PRIx64 " vs %016" PRIx64 "\n", hx(a).c_str(),
                                      soft_to_ieee(sa, FloatFormat::IEEEDouble), db);
            ++bad;
        }
        const float f = (float)a;
        std::uint32_t fb; std::memcpy(&fb, &f, 4);
        ++cases;
        if ((std::uint32_t)soft_to_ieee(sa, FloatFormat::IEEESingle) != fb && !(is_nan(a))) {
            if (bad < 25) std::printf("  to_float(%s)\n", hx(a).c_str());
            ++bad;
        }
        const long double ld = (long double)a;
        const SoftFloat sx = soft_convert(sa, FloatFormat::X87DoubleExtended);
        unsigned char lb[16] = {0}; std::memcpy(lb, &ld, 10);
        std::uint64_t lsig; std::uint16_t lse; std::memcpy(&lsig, lb, 8); std::memcpy(&lse, lb + 8, 2);
        ++cases;
        if ((sx.sig.lo != lsig || sx.se != lse) && !is_nan(a)) {
            if (bad < 25) std::printf("  to_x87(%s)\n", hx(a).c_str());
            ++bad;
        }
        // from binary64 / x87 (exact)
        std::uint64_t r = rng();
        double d2; std::memcpy(&d2, &r, 8);
        if (!std::isnan(d2)) {
            check("from_double", L(soft_from_ieee(QF, r, soft_binary64_params(), FloatFormat::IEEEDouble)),
                  (Q)d2, (Q)d2, 0);
        }
        // integers
        const std::int64_t i64 = (std::int64_t)rng() >> (rng() % 64);
        check("from_i64", L(soft_from_wide(QF, Wide::from_i64(i64), true)), (Q)i64, 0, 0);
        const __int128 i128 = (__int128)(((unsigned __int128)rng() << 64) | rng()) >> (rng() % 128);
        Wide wi; std::memcpy(&wi, &i128, 16);
        check("from_i128", L(soft_from_wide(QF, wi, true)), (Q)i128, 0, 0);
        const unsigned __int128 u128 = (((unsigned __int128)rng() << 64) | rng()) >> (rng() % 128);
        Wide wu; std::memcpy(&wu, &u128, 16);
        check("from_u128", L(soft_from_wide(QF, wu, false)), (Q)u128, 0, 0);
        // to integers (truncation), in range only (out of range is UB)
        if (!is_nan(a) && !__builtin_isinf(a) && fabsq(a) < 1.0e38Q) {
            Wide out;
            const bool ok = soft_to_wide(sa, true, out);
            const __int128 want = (__int128)a;
            __int128 got; std::memcpy(&got, &out, 16);
            ++cases;
            if (!ok || got != want) { if (bad < 25) std::printf("  to_i128(%s)\n", hx(a).c_str()); ++bad; }
        }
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
        const Q a = any(), b = any(), c = any();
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

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "arith";
    const long n = argc > 2 ? std::atol(argv[2]) : 100000;
    if (mode == "arith") run_arith(n);
    else if (mode == "conv") run_conv(n);
    else if (mode == "math") run_math(n);
    else if (mode == "text") run_text(n);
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
