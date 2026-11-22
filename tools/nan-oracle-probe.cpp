// tools/nan-oracle-probe.cpp (#2300 T6 S2) — the ONE probe of
// tools/nan-oracle.sh. Every binary32 / binary64 operation whose NaN
// result (sign, payload, which operand survives) or signed-zero choice is
// a TARGET fact: the arithmetic operators, fma, the float <-> double
// conversions and the <cmath> functions cpplet's soft engine implements,
// over special operands (quiet and signalling NaNs of both signs with
// distinct payloads, the infinities, the zeros, two finite values). One
// line per result: `<fmt> <op>(<operands>) <bits in hex>`.
//
// The same source is
//   * compiled by each triple's real toolchain and RUN on that target
//     (natively, as i686, under qemu-aarch64) — the oracle;
//   * run by `cpplet --target=<triple> --execute` — the subject;
//   * re-computed by tools/nan-oracle.cpp, the soft engine and
//     ir/nan_result.h under each triple's NaN rules — the model.
// Plain C++17 over <cmath> / <cstring> / <iostream> / <string>, so cpplet
// compiles it too; under cpplet the C library's names are std::'s.
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>

#if defined(NAN_ORACLE_MODEL)
#define CD(n) model::n
#define CF(n) model::n
#define CL(n) model::n
#elif defined(__cpplet__)
#define CD(n) std::n
#define CF(n) std::n
#define CL(n) std::n
#else
#define CD(n) ::n
#define CF(n) ::n##f
#define CL(n) ::n##l
#endif
// The x87 `long double` (the x86 descriptions) is probed too; binary128
// (aarch64's) joins when the engine computes it (#2300 T6 S3 / S4).
#ifndef PROBE_X87
#if __LDBL_MANT_DIG__ == 64
#define PROBE_X87 1
#else
#define PROBE_X87 0
#endif
#endif
// The operators and conversions, spelled through macros so that
// tools/nan-oracle.cpp (`NAN_ORACLE_MODEL`) can compute them with the
// engine; everywhere else they are the plain operators.
#ifndef NAN_ORACLE_MODEL
#define OP_ADD(a, b) ((a) + (b))
#define OP_SUB(a, b) ((a) - (b))
#define OP_MUL(a, b) ((a) * (b))
#define OP_DIV(a, b) ((a) / (b))
#define TO_D(x) ((double)(x))
#define TO_F(x) ((float)(x))
#define TO_L(x) ((long double)(x))
#endif

typedef unsigned long long u64;
typedef unsigned int u32;

static std::string out;

static void hex(u64 v, int digits) {
    char b[17];
    for (int i = digits - 1; i >= 0; --i) {
        const int d = (int)(v & 15);
        b[i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    }
    out.append(b, (unsigned)digits);
}
static u64 bd(double d) { u64 u; std::memcpy(&u, &d, 8); return u; }
static u32 bf(float f) { u32 u; std::memcpy(&u, &f, 4); return u; }
static double dd(u64 u) { double d; std::memcpy(&d, &u, 8); return d; }
static float ff(u32 u) { float f; std::memcpy(&f, &u, 4); return f; }

#if PROBE_X87
// x87 bits: the 64-bit significand, then sign and exponent.
static long double ldv(unsigned short se, u64 sig) {
    unsigned char b[sizeof(long double)] = {0};
    std::memcpy(b, &sig, 8); std::memcpy(b + 8, &se, 2);
    long double v; std::memcpy(&v, b, sizeof v); return v;
}
static void hex_l(long double v) {
    unsigned char b[sizeof(long double)];
    std::memcpy(b, &v, sizeof v);
    unsigned short se; u64 sig;
    std::memcpy(&sig, b, 8); std::memcpy(&se, b + 8, 2);
    hex(se, 4); out += ':'; hex(sig, 16);
}
#endif

static const int N = 10;
static const char* const nm[N] = {"qn+5", "-qn+7", "sn+3", "-sn+9", "inf", "-inf", "0", "-0", "-1.5", "2.5"};
static const u64 dv[N] = {0x7ff8000000000005ull, 0xfff8000000000007ull, 0x7ff0000000000003ull,
                          0xfff0000000000009ull, 0x7ff0000000000000ull, 0xfff0000000000000ull,
                          0ull, 0x8000000000000000ull, 0xbff8000000000000ull, 0x4004000000000000ull};
static const u32 fv[N] = {0x7fc00005u, 0xffc00007u, 0x7f800003u, 0xff800009u, 0x7f800000u,
                          0xff800000u, 0u, 0x80000000u, 0xbfc00000u, 0x40200000u};

static void line_d(const char* op, int i, int j, int k, double r) {
    out += "d ";
    out += op;
    out += '(';
    out += nm[i];
    if (j >= 0) { out += ','; out += nm[j]; }
    if (k >= 0) { out += ','; out += nm[k]; }
    out += ") ";
    hex(bd(r), 16);
    out += '\n';
}
#if PROBE_X87
static const unsigned short lse[10] = {0x7fff, 0xffff, 0x7fff, 0xffff, 0x7fff, 0xffff, 0, 0x8000, 0xbfff, 0x4000};
static const u64 lsig[10] = {0xc000000000000005ull, 0xc000000000000007ull, 0x8000000000000003ull,
                             0x8000000000000009ull, 0x8000000000000000ull, 0x8000000000000000ull,
                             0, 0, 0xc000000000000000ull, 0xa000000000000000ull};
static void line_l(const char* op, int i, int j, int k, long double r) {
    out += "l ";
    out += op;
    out += '(';
    out += nm[i];
    if (j >= 0) { out += ','; out += nm[j]; }
    if (k >= 0) { out += ','; out += nm[k]; }
    out += ") ";
    hex_l(r);
    out += '\n';
}
#endif
static void line_f(const char* op, int i, int j, int k, float r) {
    out += "f ";
    out += op;
    out += '(';
    out += nm[i];
    if (j >= 0) { out += ','; out += nm[j]; }
    if (k >= 0) { out += ','; out += nm[k]; }
    out += ") ";
    hex(bf(r), 8);
    out += '\n';
}

// Every operand through a volatile, so no compiler folds a NaN result
// with its own rules.
static volatile double vd[N];
static volatile float vf[N];
#if PROBE_X87
static volatile long double vl[N];
#define LONE(name) line_l(#name, i, -1, -1, CL(name)(vl[i]));
#define LTWO(name) line_l(#name, i, j, -1, CL(name)(vl[i], vl[j]));
#else
#define LONE(name)
#define LTWO(name)
#endif

#define ONE(name)                                                               \
    for (int i = 0; i < N; ++i) {                                                \
        line_d(#name, i, -1, -1, CD(name)(vd[i]));                               \
        line_f(#name, i, -1, -1, CF(name)(vf[i]));                               \
        LONE(name)                                                               \
    }
#define TWO(name)                                                               \
    for (int i = 0; i < N; ++i)                                                  \
        for (int j = 0; j < N; ++j) {                                            \
            line_d(#name, i, j, -1, CD(name)(vd[i], vd[j]));                     \
            line_f(#name, i, j, -1, CF(name)(vf[i], vf[j]));                     \
            LTWO(name)                                                           \
        }

int main() {
    for (int i = 0; i < N; ++i) { vd[i] = dd(dv[i]); vf[i] = ff(fv[i]); }
#if PROBE_X87
    for (int i = 0; i < N; ++i) vl[i] = ldv(lse[i], lsig[i]);
#endif
    // The operators.
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j) {
            const double a = vd[i], b = vd[j];
            const float x = vf[i], y = vf[j];
            double r;
            float s;
            r = OP_ADD(a, b); line_d("+", i, j, -1, r);
            r = OP_SUB(a, b); line_d("-", i, j, -1, r);
            r = OP_MUL(a, b); line_d("*", i, j, -1, r);
            if (b != 0) { r = OP_DIV(a, b); line_d("/", i, j, -1, r); }
            s = OP_ADD(x, y); line_f("+", i, j, -1, s);
            s = OP_SUB(x, y); line_f("-", i, j, -1, s);
            s = OP_MUL(x, y); line_f("*", i, j, -1, s);
            if (y != 0) { s = OP_DIV(x, y); line_f("/", i, j, -1, s); }
#if PROBE_X87
            const long double p = vl[i], q = vl[j];
            long double t;
            t = OP_ADD(p, q); line_l("+", i, j, -1, t);
            t = OP_SUB(p, q); line_l("-", i, j, -1, t);
            t = OP_MUL(p, q); line_l("*", i, j, -1, t);
            if (q != 0) { t = OP_DIV(p, q); line_l("/", i, j, -1, t); }
#endif
        }
    for (int i = 0; i < N; ++i) {
        const double a = vd[i];
        const float x = vf[i];
        line_d("cvt", i, -1, -1, TO_D(x));
        line_f("cvt", i, -1, -1, TO_F(a));
#if PROBE_X87
        line_l("cvt", i, -1, -1, TO_L(a));
        line_d("cvtl", i, -1, -1, TO_D(vl[i]));
#endif
    }
    // <cmath>.
    ONE(floor) ONE(ceil) ONE(trunc) ONE(round) ONE(rint) ONE(nearbyint) ONE(logb)
    ONE(sqrt) ONE(fabs) ONE(nextup) ONE(nextdown) ONE(exp) ONE(exp2) ONE(expm1)
    ONE(log) ONE(log10) ONE(log2) ONE(log1p) ONE(cbrt) ONE(sin) ONE(cos) ONE(tan)
    ONE(asin) ONE(acos) ONE(atan) ONE(sinh) ONE(cosh) ONE(tanh) ONE(asinh) ONE(acosh)
    ONE(atanh) ONE(erf) ONE(erfc) ONE(tgamma) ONE(lgamma)
    TWO(nextafter) TWO(fmod) TWO(remainder) TWO(copysign) TWO(fmin) TWO(fmax) TWO(fdim)
    TWO(fmaximum) TWO(fminimum) TWO(fmaximum_num) TWO(fminimum_num) TWO(fmaximum_mag)
    TWO(fminimum_mag) TWO(fmaximum_mag_num) TWO(fminimum_mag_num) TWO(pow) TWO(hypot)
    TWO(atan2)
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j)
            for (int k = 0; k < N; ++k) {
                line_d("fma", i, j, k, CD(fma)(vd[i], vd[j], vd[k]));
                line_f("fma", i, j, k, CF(fma)(vf[i], vf[j], vf[k]));
#if PROBE_X87
                line_l("fma", i, j, k, CL(fma)(vl[i], vl[j], vl[k]));
#endif
            }
    std::cout << out;
    return 0;
}
