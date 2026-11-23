// tools/nan-oracle.cpp (#2300 T6 S2) — the MODEL leg of tools/nan-oracle.sh:
// tools/nan-oracle-probe.cpp recompiled with every operation routed to
// the executor's own code under ONE target's NaN rules —
//   + - * / of binary32 / binary64: the host's result through
//              ir::target_nan (ir/nan_result.h), as interp_ops does;
//   + - * / of the x87 format and every <cmath> function: the soft engine
//              (ir/softfloat.h, ir/softmath.cpp) with the rules;
//   conversions: the host's, as interp_ops does.
// Its output is compared with the probe run on the target's own hardware.
// The rule set is NAN_ORACLE_RULES: a canonical triple of the registry
// (`target::lookup`), or `aarch64-candidate` — the AArch64 rules measured
// under qemu, which move into the aarch64-unknown-linux-gnu description
// with T6 S5 (and are then read from it). Only FLT_EVAL_METHOD 0 targets:
// i386's float / double are evaluated in x87 by the executor, a path this
// model does not reproduce — its leg is cpplet itself
// (`cpplet --target=i386-unknown-linux-gnu --execute`).
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "ir/nan_result.h"
#include "ir/softfloat.h"
#include "ir/softmath.h"
#include "target/target.h"

namespace model {

using target::FloatFormat;
using target::NanRules;

inline NanRules aarch64_candidate() {
    // Measured under qemu-aarch64 (FPCR.DN = 0) with glibc 2.39's aarch64
    // libm; tools/nan-oracle.sh's aarch64 leg holds them to it.
    NanRules r;
    r.propagation = target::NanPropagation::SignalingFirst;
    r.default_negative = false;
    r.fma = target::FmaNanOrder::AddendFirst;
    // glibc's generic `x op y` for every two-NaN function, atan2's `y op x`
    for (target::LibmNanFn& e : r.libm) e = target::LibmNanFn{target::LibmTwoNan::Arithmetic, false};
    r.fn(target::LibmFn::Atan2).two_nan = target::LibmTwoNan::Swapped;
    r.libm_minmax_equal = target::MinMaxEqual::OrderedZeros;
    r.libm_x87 = false;
    r.libm_quiets_args = false;
    r.libm_log_nan_generated = true;     // the default NaN: positive here
    r.libm_log10_nan_generated = false;
    r.libm_asin_acos_nan_generated = false;   // positive either way here
    r.libm_tgamma_nan_generated = false;
    r.libm_log1p_nan_unsigned = false;
    return r;
}

inline const NanRules& rules(FloatFormat f) {
    static NanRules table[target::kFloatFormatCount];
    static bool init = false;
    if (!init) {
        const char* sel = std::getenv("NAN_ORACLE_RULES");
        const std::string name = sel ? sel : "";
        if (name == "aarch64-candidate") {
            for (auto& r : table) r = aarch64_candidate();
            if (const char* unset = table[0].first_unset()) {
                std::cerr << "nan-oracle model: the aarch64 candidate rules leave '" << unset
                          << "' unset\n";
                std::exit(2);
            }
        } else {
            const target::Target* t = target::lookup(name);
            if (!t) {
                std::cerr << "nan-oracle model: NAN_ORACLE_RULES='" << name
                          << "' is neither a registered triple nor aarch64-candidate\n";
                std::exit(2);
            }
            if (t->info.flt_eval_method != 0) {
                std::cerr << "nan-oracle model: " << name
                          << " evaluates in a wider format; its leg is cpplet itself\n";
                std::exit(2);
            }
            for (std::size_t i = 0; i < target::kFloatFormatCount; ++i)
                table[i] = t->info.nan_rules(static_cast<FloatFormat>(i));
        }
        init = true;
    }
    return table[static_cast<std::size_t>(f)];
}

// ---- values <-> soft
inline ir::SoftFloat S(double d) {
    std::uint64_t b; std::memcpy(&b, &d, 8);
    return ir::soft_from_ieee_bits(FloatFormat::IEEEDouble, ir::soft_params(FloatFormat::IEEEDouble), b);
}
inline ir::SoftFloat S(float x) {
    std::uint32_t b; std::memcpy(&b, &x, 4);
    return ir::soft_from_ieee_bits(FloatFormat::IEEESingle, ir::soft_params(FloatFormat::IEEESingle), b);
}
inline ir::SoftFloat S(long double v) {
    unsigned char b[sizeof(long double)] = {0};
    std::memcpy(b, &v, sizeof v);
    ir::SoftFloat s; s.fmt = FloatFormat::X87DoubleExtended;
    std::memcpy(&s.sig, b, 8); std::memcpy(&s.se, b + 8, 2);
    return s;
}
// A conversion of the host's x87 `long double` reads it as the host's
// description says (#2300 T6 S4): the source IS the host's x87 value,
// whatever rules the model's arithmetic follows.
inline target::X87Reading host_reading(FloatFormat to) {
    return target::default_target().info.x87_conversion_reading(to);
}
inline double D(const ir::SoftFloat& s) {
    const std::uint64_t b = ir::soft_to_ieee(s, FloatFormat::IEEEDouble, host_reading(FloatFormat::IEEEDouble));
    double d; std::memcpy(&d, &b, 8); return d;
}
inline float F(const ir::SoftFloat& s) {
    const std::uint32_t b = static_cast<std::uint32_t>(ir::soft_to_ieee(s, FloatFormat::IEEESingle, host_reading(FloatFormat::IEEESingle)));
    float f; std::memcpy(&f, &b, 4); return f;
}
inline long double L(const ir::SoftFloat& s) {
    unsigned char b[sizeof(long double)] = {0};
    std::memcpy(b, &s.sig, 8); std::memcpy(b + 8, &s.se, 2);
    long double v; std::memcpy(&v, b, sizeof v); return v;
}

// ---- the operators
template <typename T> T host_op(char op, T a, T b) {
    switch (op) { case '+': return a + b; case '-': return a - b; case '*': return a * b; default: return a / b; }
}
inline double op(char o, double a, double b) {
    return ir::target_nan(rules(FloatFormat::IEEEDouble), a, b, host_op(o, a, b));
}
inline float op(char o, float a, float b) {
    return ir::target_nan(rules(FloatFormat::IEEESingle), a, b, host_op(o, a, b));
}
inline long double op(char o, long double a, long double b) {
    const FloatFormat f = FloatFormat::X87DoubleExtended;
    const ir::SoftFloat x = S(a), y = S(b);
    switch (o) {
    case '+': return L(ir::soft_add(f, rules(f), x, y, false));
    case '-': return L(ir::soft_add(f, rules(f), x, y, true));
    case '*': return L(ir::soft_mul(f, rules(f), x, y));
    default: return L(ir::soft_div(f, rules(f), x, y));
    }
}

// ---- <cmath>, as std/cmath dispatches it (one SoftMathOp per name)
template <typename T> T conv(const ir::SoftFloat& s);
template <> inline double conv<double>(const ir::SoftFloat& s) { return D(s); }
template <> inline float conv<float>(const ir::SoftFloat& s) { return F(s); }
template <> inline long double conv<long double>(const ir::SoftFloat& s) { return L(s); }

template <typename T> T m(ir::SoftMathOp o, T a, T b = 0, T c = 0) {
    const ir::SoftFloat x = S(a);
    ir::SoftMathResult r;
    if (!ir::soft_math(static_cast<int>(o), x, S(b), S(c), 0, rules(x.fmt), r)) std::abort();
    return conv<T>(r.f);
}

#define M1(name, OP) \
    inline double name(double a) { return m(ir::SoftMathOp::OP, a); } \
    inline float name(float a) { return m(ir::SoftMathOp::OP, a); } \
    inline long double name(long double a) { return m(ir::SoftMathOp::OP, a); }
#define M2(name, OP) \
    inline double name(double a, double b) { return m(ir::SoftMathOp::OP, a, b); } \
    inline float name(float a, float b) { return m(ir::SoftMathOp::OP, a, b); } \
    inline long double name(long double a, long double b) { return m(ir::SoftMathOp::OP, a, b); }
M1(floor, Floor) M1(ceil, Ceil) M1(trunc, Trunc) M1(round, Round) M1(rint, Rint)
M1(nearbyint, Rint) M1(logb, Logb) M1(sqrt, Sqrt) M1(fabs, Fabs) M1(nextup, NextUp)
M1(nextdown, NextDown) M1(exp, Exp) M1(exp2, Exp2) M1(expm1, Expm1) M1(log, Log)
M1(log10, Log10) M1(log2, Log2) M1(log1p, Log1p) M1(cbrt, Cbrt) M1(sin, Sin) M1(cos, Cos)
M1(tan, Tan) M1(asin, Asin) M1(acos, Acos) M1(atan, Atan) M1(sinh, Sinh) M1(cosh, Cosh)
M1(tanh, Tanh) M1(asinh, Asinh) M1(acosh, Acosh) M1(atanh, Atanh) M1(erf, Erf)
M1(erfc, Erfc) M1(tgamma, Tgamma) M1(lgamma, Lgamma)
M2(nextafter, NextAfter) M2(fmod, Fmod) M2(remainder, Remainder) M2(copysign, Copysign)
M2(fmin, Fmin) M2(fmax, Fmax) M2(fdim, Fdim) M2(fmaximum, Fmaximum) M2(fminimum, Fminimum)
M2(fmaximum_num, FmaximumNum) M2(fminimum_num, FminimumNum) M2(fmaximum_mag, FmaximumMag)
M2(fminimum_mag, FminimumMag) M2(fmaximum_mag_num, FmaximumMagNum)
M2(fminimum_mag_num, FminimumMagNum) M2(pow, Pow) M2(hypot, Hypot)
inline double atan2(double y, double x) { return m(ir::SoftMathOp::Atan2, y, x); }
inline float atan2(float y, float x) { return m(ir::SoftMathOp::Atan2, y, x); }
inline long double atan2(long double y, long double x) { return m(ir::SoftMathOp::Atan2, y, x); }
template <typename T> T mq(T a, T b, int* q) {
    const ir::SoftFloat x = S(a);
    ir::SoftMathResult r;
    if (!ir::soft_math(static_cast<int>(ir::SoftMathOp::Remquo), x, S(b), x, 0, rules(x.fmt), r))
        std::abort();
    *q = static_cast<int>(r.i);
    return conv<T>(r.f);
}
inline double remquo(double a, double b, int* q) { return mq(a, b, q); }
inline float remquo(float a, float b, int* q) { return mq(a, b, q); }
inline long double remquo(long double a, long double b, int* q) { return mq(a, b, q); }
// std/cmath's nexttoward: a NaN is `x + y` in long double, narrowed (the
// x87 format's soft add; the conversions as interp_ops does them).
inline long double widen(double x) {
    std::uint64_t b; std::memcpy(&b, &x, 8);
    return L(ir::soft_from_ieee(FloatFormat::X87DoubleExtended, b, ir::soft_binary64_params(),
                                FloatFormat::IEEEDouble));
}
inline long double widen(float x) {
    std::uint32_t b; std::memcpy(&b, &x, 4);
    return L(ir::soft_from_ieee(FloatFormat::X87DoubleExtended, b, ir::soft_binary32_params(),
                                FloatFormat::IEEESingle));
}
template <typename T> long double toward_nan(T x, long double y) {
    const ir::SoftFloat sx = S(x);
    ir::SoftMathResult sig, r;
    if (!ir::soft_math(static_cast<int>(ir::SoftMathOp::TowardSignaling), sx, sx, sx, 0,
                       rules(sx.fmt), sig))
        std::abort();
    const ir::SoftFloat wx = S(widen(x)), wy = S(y);
    if (!ir::soft_math(static_cast<int>(ir::SoftMathOp::TowardNan), wx, wy, wy, sig.i,
                       rules(FloatFormat::X87DoubleExtended), r))
        std::abort();
    return L(r.f);
}
inline double nexttoward(double x, long double y) {
    if (x != x || y != y) return D(S(toward_nan(x, y)));
    if (widen(x) == y) return D(S(y));
    return nextafter(x, widen(x) < y ? __builtin_huge_val() : -__builtin_huge_val());
}
inline float nexttoward(float x, long double y) {
    if (x != x || y != y) return F(S(toward_nan(x, y)));
    if (widen(x) == y) return F(S(y));
    return nextafter(x, widen(x) < y ? (float)__builtin_huge_val() : -(float)__builtin_huge_val());
}
inline long double nexttoward(long double x, long double y) { return nextafter(x, y); }
// std/cmath's three-operand hypot (libstdc++'s `__hypot3`), its
// arithmetic routed as the executor routes it.
template <typename T> T hypot3(T x, T y, T z) {
    x = fabs(x);
    y = fabs(y);
    z = fabs(z);
    const T a = x < y ? (y < z ? z : y) : (x < z ? z : x);
    if (a != T(0)) {
        const T px = op('/', x, a), py = op('/', y, a), pz = op('/', z, a);
        const T s = op('+', op('+', op('*', px, px), op('*', py, py)), op('*', pz, pz));
        return op('*', a, sqrt(s));
    }
    return T(0);
}
inline double fma(double a, double b, double c) { return m(ir::SoftMathOp::Fma, a, b, c); }
inline float fma(float a, float b, float c) { return m(ir::SoftMathOp::Fma, a, b, c); }
inline long double fma(long double a, long double b, long double c) { return m(ir::SoftMathOp::Fma, a, b, c); }

}  // namespace model

#define NAN_ORACLE_MODEL 1
#define HYPOT3(x, y, z) model::hypot3((x), (y), (z))
#define OP_ADD(a, b) model::op('+', (a), (b))
#define OP_SUB(a, b) model::op('-', (a), (b))
#define OP_MUL(a, b) model::op('*', (a), (b))
#define OP_DIV(a, b) model::op('/', (a), (b))
// Conversions are the host's in interp_ops (float_as_double / …); the
// x87 ones go through the engine, as interp_ops does.
#define TO_D(x) model_to_d(x)
#define TO_F(x) ((float)(x))
#define TO_L(x) model::L(ir::soft_from_ieee(target::FloatFormat::X87DoubleExtended, \
    model_bits(x), ir::soft_binary64_params(), target::FloatFormat::IEEEDouble))
inline double model_to_d(float x) { return (double)x; }
inline double model_to_d(long double x) { return model::D(model::S(x)); }
inline unsigned long long model_bits(double d) { unsigned long long b; std::memcpy(&b, &d, 8); return b; }

#include "nan-oracle-probe.cpp"
