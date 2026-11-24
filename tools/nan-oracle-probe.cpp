// tools/nan-oracle-probe.cpp (#2300 T6 S2) — the ONE probe of
// tools/nan-oracle.sh. Every binary32 / binary64 operation whose NaN
// result (sign, payload, which operand survives) or signed-zero choice is
// a TARGET fact: the arithmetic operators, fma, the float <-> double
// conversions, the <cmath> functions cpplet's soft engine implements,
// remquo, nexttoward (where the probe has a `long double` operand) and
// C++17's three-operand hypot, over special operands (quiet and signalling NaNs of both signs with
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
//
// What the operator lines measure is THIS code pattern (`r = a op b`
// over two locals read from volatiles, g++ -O0): which of two NaN
// operands of `+` or `*` survives depends on the order the compiler
// hands the operands to the unit, and that is the compiler's choice for
// a commutative operator (g++ -O2 and clang may swap them; SSE's and
// x87's rules are not symmetric). The oracle has no allowance for the
// operators because, for this pattern, both g++ and cpplet give the
// unit `a` first; it pins the target's rule over (a, b), not every
// compiler's operand order.
//
// Every operand reaches the operation as its exact bits (#2300 T6 S2
// review F5): the volatiles are written with memcpy, never through a
// function returning a float — on i386 that return comes back in x87's
// st(0), and loading a binary32 / binary64 signalling NaN into x87
// quiets it. For the same reason i386 calls the C library through a
// pointer typed with the operands' BITS (`CALL_*`): its convention
// passes a float on the stack, where an integer of the same width lies
// bit for bit, while `f(vd[i])` would `fld` / `fstp` it through x87 on
// the way. So a signalling NaN really reaches the i386 library, and what
// the library does with it (glibc's i386 code loads every operand into
// x87) is what the probe measures.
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
// `long double` is probed too, in its own format: x87 (the x86
// descriptions; lines `l`) or binary128 (aarch64's, #2300 T6 S5; lines
// `q`). PROBE_LDBL is that format's significand digits, 0 for none (the
// model leg of a binary128 target: its host `long double` is x87).
#ifndef PROBE_LDBL
#if __LDBL_MANT_DIG__ == 64
#define PROBE_LDBL 64
#elif __LDBL_MANT_DIG__ == 113
#define PROBE_LDBL 113
#else
#define PROBE_LDBL 0
#endif
#endif
// binary16 / bfloat16 (`_Float16`, `__bf16`; lines `h` / `b`) where the
// target has them — x86_64 and aarch64, not i386 (#2300 T6 S4 review
// B2): the operators and the conversions to and from binary32. Never in
// the model (its leg is cpplet's).
#ifndef PROBE_H16
#if defined(__x86_64__) || defined(__aarch64__)
#define PROBE_H16 1
#else
#define PROBE_H16 0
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
// An integer result (lrint / llrint / lround / llround): its 64 bits.
static void line_i(const char* op, const char* name, long long v) {
    out += "i ";
    out += op;
    out += '(';
    out += name;
    out += ") ";
    hex((u64)v, 16);
    out += '\n';
}

#if PROBE_LDBL
// x87 bits: sign and exponent, then the 64-bit significand. binary128
// bits: the high word (sign, exponent, the fraction's top 48 bits), then
// the low word.
static void hex_l(long double v) {
    unsigned char b[sizeof(long double)];
    std::memcpy(b, &v, sizeof v);
#if PROBE_LDBL == 64
    unsigned short se; u64 sig;
    std::memcpy(&sig, b, 8); std::memcpy(&se, b + 8, 2);
    hex(se, 4); out += ':'; hex(sig, 16);
#else
    u64 lo, hi;
    std::memcpy(&lo, b, 8); std::memcpy(&hi, b + 8, 8);
    hex(hi, 16); out += ':'; hex(lo, 16);
#endif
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
#if PROBE_LDBL
#if PROBE_LDBL == 64
static const unsigned short lse[10] = {0x7fff, 0xffff, 0x7fff, 0xffff, 0x7fff, 0xffff, 0, 0x8000, 0xbfff, 0x4000};
static const u64 lsig[10] = {0xc000000000000005ull, 0xc000000000000007ull, 0x8000000000000003ull,
                             0x8000000000000009ull, 0x8000000000000000ull, 0x8000000000000000ull,
                             0, 0, 0xc000000000000000ull, 0xa000000000000000ull};
#else
// binary128: the same ten operands (the quiet bit is the fraction's top).
static const u64 lhi[10] = {0x7fff800000000000ull, 0xffff800000000000ull, 0x7fff000000000000ull,
                            0xffff000000000000ull, 0x7fff000000000000ull, 0xffff000000000000ull,
                            0, 0x8000000000000000ull, 0xbfff800000000000ull, 0x4000400000000000ull};
static const u64 llo[10] = {5, 7, 3, 9, 0, 0, 0, 0, 0, 0};
#endif
static void line_l(const char* op, int i, int j, int k, long double r) {
    out += PROBE_LDBL == 64 ? "l " : "q ";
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
#if PROBE_H16
typedef unsigned short u16;
static const u16 hv[N] = {0x7e05, 0xfe07, 0x7c03, 0xfc09, 0x7c00, 0xfc00, 0, 0x8000, 0xbe00, 0x4100};
static const u16 bv[N] = {0x7fc5, 0xffc7, 0x7f83, 0xff89, 0x7f80, 0xff80, 0, 0x8000, 0xbfc0, 0x4020};
static volatile _Float16 vh[N];
static volatile __bf16 vb[N];
template <class T> static void line_16(char fmt, const char* op, int i, int j, T r) {
    u16 u;
    std::memcpy(&u, &r, 2);
    out += fmt;
    out += ' ';
    out += op;
    out += '(';
    out += nm[i];
    if (j >= 0) { out += ','; out += nm[j]; }
    out += ") ";
    hex(u, 4);
    out += '\n';
}
#endif
// lrint / llrint / lround / llround past the destination (#2300 T6 S5
// review S1: the out-of-range result is a per-target fact,
// `NanRules::libm_lrint_out_of_range`): the ten operands and six more.
static const int NX = 6;
static const char* const xnm[NX] = {"1e30", "-1e30", "2^63", "-2^63", "2^63-ulp", "2^32"};
static const double xv[NX] = {1e30, -1e30, 9223372036854775808.0, -9223372036854775808.0,
                              9223372036854774784.0, 4294967296.0};
#define LR4(T, tag, name, x)                                                    \
    do {                                                                        \
        volatile T lrv = (x);                                                   \
        line_i("llrint." tag, name, (long long)CALLR(llrint, T, lrv));          \
        line_i("llround." tag, name, (long long)CALLR(llround, T, lrv));        \
        line_i("lrint." tag, name, (long long)CALLR(lrint, T, lrv));            \
        line_i("lround." tag, name, (long long)CALLR(lround, T, lrv));          \
    } while (0)
#if PROBE_LDBL
static volatile long double vl[N];
#define LONE(name) line_l(#name, i, -1, -1, CL(name)(vl[i]));
#define LTWO(name) line_l(#name, i, j, -1, CL(name)(vl[i], vl[j]));
#else
#define LONE(name)
#define LTWO(name)
#endif

// A C library call with the operands i, j, k of the tables (see the
// header: on i386 through a pointer typed with the operands' bits).
#if defined(__i386__) && !defined(__cpplet__) && !defined(NAN_ORACLE_MODEL)
#define CALL_D1(name, i) \
    (reinterpret_cast<double (*)(u64)>(static_cast<double (*)(double)>(&CD(name)))(dv[i]))
#define CALL_F1(name, i) \
    (reinterpret_cast<float (*)(u32)>(static_cast<float (*)(float)>(&CF(name)))(fv[i]))
#define CALL_D2(name, i, j) \
    (reinterpret_cast<double (*)(u64, u64)>( \
        static_cast<double (*)(double, double)>(&CD(name)))(dv[i], dv[j]))
#define CALL_F2(name, i, j) \
    (reinterpret_cast<float (*)(u32, u32)>( \
        static_cast<float (*)(float, float)>(&CF(name)))(fv[i], fv[j]))
#define CALL_D3(name, i, j, k) \
    (reinterpret_cast<double (*)(u64, u64, u64)>( \
        static_cast<double (*)(double, double, double)>(&CD(name)))(dv[i], dv[j], dv[k]))
#define CALL_F3(name, i, j, k) \
    (reinterpret_cast<float (*)(u32, u32, u32)>( \
        static_cast<float (*)(float, float, float)>(&CF(name)))(fv[i], fv[j], fv[k]))
#define CALL_DQ(name, i, j, q) \
    (reinterpret_cast<double (*)(u64, u64, int*)>( \
        static_cast<double (*)(double, double, int*)>(&CD(name)))(dv[i], dv[j], q))
#define CALL_FQ(name, i, j, q) \
    (reinterpret_cast<float (*)(u32, u32, int*)>( \
        static_cast<float (*)(float, float, int*)>(&CF(name)))(fv[i], fv[j], q))
#define CALL_DT(name, i, j) \
    (reinterpret_cast<double (*)(u64, long double)>( \
        static_cast<double (*)(double, long double)>(&CD(name)))(dv[i], vl[j]))
#define CALL_FT(name, i, j) \
    (reinterpret_cast<float (*)(u32, long double)>( \
        static_cast<float (*)(float, long double)>(&CF(name)))(fv[i], vl[j]))
#else
#define CALL_D1(name, i) CD(name)(vd[i])
#define CALL_F1(name, i) CF(name)(vf[i])
#define CALL_D2(name, i, j) CD(name)(vd[i], vd[j])
#define CALL_F2(name, i, j) CF(name)(vf[i], vf[j])
#define CALL_D3(name, i, j, k) CD(name)(vd[i], vd[j], vd[k])
#define CALL_F3(name, i, j, k) CF(name)(vf[i], vf[j], vf[k])
#define CALL_DQ(name, i, j, q) CD(name)(vd[i], vd[j], q)
#define CALL_FQ(name, i, j, q) CF(name)(vf[i], vf[j], q)
#define CALL_DT(name, i, j) CD(name)(vd[i], vl[j])
#define CALL_FT(name, i, j) CF(name)(vf[i], vl[j])
#endif
// (the overload of T: std::'s, or the model's)
#if defined(NAN_ORACLE_MODEL)
#define CALLR(name, T, x) model::name((T)(x))
#else
#define CALLR(name, T, x) std::name((T)(x))
#endif
// C++17's three-operand hypot: the C++ library's own code (libstdc++'s
// `__hypot3`, cpplet's std/cmath), not a C library function.
#ifndef NAN_ORACLE_MODEL
#define HYPOT3(x, y, z) std::hypot((x), (y), (z))
#endif

#define ONE(name)                                                               \
    for (int i = 0; i < N; ++i) {                                                \
        line_d(#name, i, -1, -1, CALL_D1(name, i));                              \
        line_f(#name, i, -1, -1, CALL_F1(name, i));                              \
        LONE(name)                                                               \
    }
#define TWO(name)                                                               \
    for (int i = 0; i < N; ++i)                                                  \
        for (int j = 0; j < N; ++j) {                                            \
            line_d(#name, i, j, -1, CALL_D2(name, i, j));                        \
            line_f(#name, i, j, -1, CALL_F2(name, i, j));                        \
            LTWO(name)                                                           \
        }
// remquo: the remainder line (its quotient is unspecified with a NaN).
#if PROBE_LDBL
#define LTWOQ(name) line_l(#name, i, j, -1, CL(name)(vl[i], vl[j], &q));
#else
#define LTWOQ(name)
#endif
#define TWOQ(name)                                                              \
    for (int i = 0; i < N; ++i)                                                  \
        for (int j = 0; j < N; ++j) {                                            \
            int q = 0;                                                           \
            line_d(#name, i, j, -1, CALL_DQ(name, i, j, &q));                    \
            line_f(#name, i, j, -1, CALL_FQ(name, i, j, &q));                    \
            LTWOQ(name)                                                          \
        }
// nexttoward(x, long double y): only where the probe has `long double`
// operands.
#define TOWARD(name)                                                            \
    for (int i = 0; i < N; ++i)                                                  \
        for (int j = 0; j < N; ++j) {                                            \
            line_d(#name, i, j, -1, CALL_DT(name, i, j));                        \
            line_f(#name, i, j, -1, CALL_FT(name, i, j));                        \
            line_l(#name, i, j, -1, CL(name)(vl[i], vl[j]));                     \
        }
// hypot(x, y, z) over every triple.
#if PROBE_LDBL
#define LTHREE line_l("hypot3", i, j, k, HYPOT3(vl[i], vl[j], vl[k]));
#else
#define LTHREE
#endif
#define THREE(name)                                                             \
    for (int i = 0; i < N; ++i)                                                  \
        for (int j = 0; j < N; ++j)                                              \
            for (int k = 0; k < N; ++k) {                                        \
                line_d(#name, i, j, k, HYPOT3(vd[i], vd[j], vd[k]));             \
                line_f(#name, i, j, k, HYPOT3(vf[i], vf[j], vf[k]));             \
                LTHREE                                                           \
            }

int main() {
    // The bits, by memcpy (header: never through a returned float).
    for (int i = 0; i < N; ++i) {
        std::memcpy(const_cast<double*>(&vd[i]), &dv[i], 8);
        std::memcpy(const_cast<float*>(&vf[i]), &fv[i], 4);
    }
#if PROBE_LDBL
    for (int i = 0; i < N; ++i) {
        unsigned char b[sizeof(long double)] = {0};
#if PROBE_LDBL == 64
        std::memcpy(b, &lsig[i], 8); std::memcpy(b + 8, &lse[i], 2);
#else
        std::memcpy(b, &llo[i], 8); std::memcpy(b + 8, &lhi[i], 8);
#endif
        std::memcpy(const_cast<long double*>(&vl[i]), b, sizeof b);
    }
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
#if PROBE_LDBL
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
#if PROBE_LDBL
        line_l("cvt", i, -1, -1, TO_L(a));
        line_d("cvtl", i, -1, -1, TO_D(vl[i]));
#endif
    }
#if PROBE_H16
    for (int i = 0; i < N; ++i) {
        std::memcpy(const_cast<_Float16*>(&vh[i]), &hv[i], 2);
        std::memcpy(const_cast<__bf16*>(&vb[i]), &bv[i], 2);
    }
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j) {
            const _Float16 a = vh[i], b = vh[j];
            const __bf16 x = vb[i], y = vb[j];
            line_16('h', "+", i, j, (_Float16)(a + b));
            line_16('h', "-", i, j, (_Float16)(a - b));
            line_16('h', "*", i, j, (_Float16)(a * b));
            if (!(b == 0)) line_16('h', "/", i, j, (_Float16)(a / b));
            line_16('b', "+", i, j, (__bf16)(x + y));
            line_16('b', "-", i, j, (__bf16)(x - y));
            line_16('b', "*", i, j, (__bf16)(x * y));
            if (!(y == 0)) line_16('b', "/", i, j, (__bf16)(x / y));
        }
    for (int i = 0; i < N; ++i) {
        line_16('h', "cvt", i, -1, (_Float16)vf[i]);
        line_16('b', "cvt", i, -1, (__bf16)vf[i]);
        line_f("cvth", i, -1, -1, (float)vh[i]);
        line_f("cvtb", i, -1, -1, (float)vb[i]);
    }
#endif
    // The integer roundings past the destination.
    for (int i = 0; i < N; ++i) {
        LR4(double, "d", nm[i], vd[i]);
        LR4(float, "f", nm[i], vf[i]);
#if PROBE_LDBL
        LR4(long double, "l", nm[i], vl[i]);
#endif
    }
    for (int k = 0; k < NX; ++k) {
        LR4(double, "d", xnm[k], xv[k]);
        LR4(float, "f", xnm[k], (float)xv[k]);
#if PROBE_LDBL
        LR4(long double, "l", xnm[k], (long double)xv[k]);
#endif
    }
#if PROBE_LDBL == 113
    LR4(long double, "l", "2^63-tiny", 0x1p63L - 0x1p-49L);   // rounds to 2^63
#elif PROBE_LDBL == 64
    LR4(long double, "l", "2^63-tiny", 0x1p63L - 0.5L);       // rounds to 2^63
#endif
    // <cmath>.
    ONE(floor) ONE(ceil) ONE(trunc) ONE(round) ONE(rint) ONE(nearbyint) ONE(logb)
    ONE(sqrt) ONE(fabs) ONE(nextup) ONE(nextdown) ONE(exp) ONE(exp2) ONE(expm1)
    ONE(log) ONE(log10) ONE(log2) ONE(log1p) ONE(cbrt) ONE(sin) ONE(cos) ONE(tan)
    ONE(asin) ONE(acos) ONE(atan) ONE(sinh) ONE(cosh) ONE(tanh) ONE(asinh) ONE(acosh)
    ONE(atanh) ONE(erf) ONE(erfc) ONE(tgamma) ONE(lgamma)
    TWO(nextafter) TWO(fmod) TWO(remainder) TWO(copysign) TWO(fmin) TWO(fmax) TWO(fdim)
    TWO(fmaximum) TWO(fminimum) TWO(fmaximum_num) TWO(fminimum_num) TWO(fmaximum_mag)
    TWO(fminimum_mag) TWO(fmaximum_mag_num) TWO(fminimum_mag_num) TWO(pow) TWO(hypot)
    TWO(atan2) TWOQ(remquo)
#if PROBE_LDBL
    TOWARD(nexttoward)
#endif
    THREE(hypot3)
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j)
            for (int k = 0; k < N; ++k) {
                line_d("fma", i, j, k, CALL_D3(fma, i, j, k));
                line_f("fma", i, j, k, CALL_F3(fma, i, j, k));
#if PROBE_LDBL
                line_l("fma", i, j, k, CL(fma)(vl[i], vl[j], vl[k]));
#endif
            }
    // The end mark: a run that stopped early (a trap, a crash after a
    // flush) cannot pass as a complete one (review F3).
    out += "end\n";
    std::cout << out;
    return 0;
}
