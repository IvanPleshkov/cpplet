// #2300 T5 review round 1 (B1) — the exact <cmath> operations of the soft
// formats, and the one dispatcher (ir/softmath.h). Integer arithmetic on
// the encoding; the square root and the fused multiply-add go through the
// evaluator of ir/softtrans.h, whose results are exact or carry their
// sticky bit, so each rounds exactly once.

#include "ir/softmath.h"

#include "ir/softtrans.h"

namespace ir {

namespace {


bool is_snan(const SoftUnpacked& u) {
    return u.cls == SoftClass::Invalid || (u.cls == SoftClass::NaN && !soft_is_quiet(u));
}

// A NaN or invalid operand, quieted (invalid -> the real indefinite).
SoftFloat quiet(::target::FloatFormat f, const SoftParams& P, const SoftUnpacked& u) {
    return u.cls == SoftClass::Invalid ? soft_indefinite(f, P) : soft_pack_nan(f, P, u);
}

// A domain error's NaN: the target's default NaN (#2300 T6 S2).
SoftFloat dnan(::target::FloatFormat f, const SoftParams& P) {
    return soft_default_nan(f, P);
}

// Rounding of a finite value to an integral one.
enum class RMode { Floor, Ceil, Trunc, Away, Even };

SoftFloat round_int(::target::FloatFormat f, const SoftParams& P,
                    const SoftFloat& x, RMode mode) {
    const SoftUnpacked u = soft_unpack(x, P);
    if (soft_nan_or_invalid(u)) {
        // Every implementation measured quiets a signalling NaN: x87
        // frndint, SSE4.1 roundsd, glibc's generic `x + x`, AArch64
        // frint* (tools/nan-oracle.sh).
        return quiet(f, P, u);
    }
    if (u.cls != SoftClass::Finite || u.exp >= 127) return soft_from_unpacked(f, P, u);
    Wide ip, fb = u.sig;
    int sh = 128;
    if (u.exp >= 0) {
        sh = static_cast<int>(127 - u.exp);
        ip = wide_lshr(u.sig, static_cast<unsigned>(sh));
        fb = wide_and(u.sig, soft_mask(sh));
    }
    if (fb.is_zero()) return soft_from_unpacked(f, P, u);
    // fb / 2^sh is the fraction (sh == 128: fb is the whole significand
    // and the value is below 1/2 unless exp == -1).
    bool up = false;
    switch (mode) {
        case RMode::Floor: up = u.neg; break;
        case RMode::Ceil:  up = !u.neg; break;
        case RMode::Trunc: up = false; break;
        case RMode::Away:
        case RMode::Even: {
            // compare the fraction with 1/2
            // (sh == 128: fb is the whole significand of a value below 1,
            // in [1/2, 1) exactly when exp == -1)
            int c;
            if (sh == 128) c = u.exp == -1 ? (fb == soft_bit(127) ? 0 : 1) : -1;
            else {
                const Wide half = soft_bit(sh - 1);
                c = wide_ult(fb, half) ? -1 : (fb == half ? 0 : 1);
            }
            if (c > 0) up = true;
            else if (c == 0) up = mode == RMode::Away || (ip.lo & 1);
            break;
        }
    }
    if (up) ip = wide_add(ip, Wide::from_u64(1));
    if (ip.is_zero()) return soft_zero(f, u.neg);
    return soft_round_pack(f, P, u.neg, ip, 0, false);
}

// The next encoding away from zero / toward zero of a finite or infinite
// non-NaN value, by significand steps.
SoftFloat step_mag(const SoftFloat& x, const SoftParams& P, bool up) {
    SoftFloat r = x;
    const std::uint16_t sign = static_cast<std::uint16_t>(x.se & 0x8000);
    int E = x.se & 0x7fff;
    const Wide lead = soft_bit(P.p - 1);
    const Wide all = soft_mask(P.p);
    const Wide one = Wide::from_u64(1);
    Wide s = x.sig;
    if (up) {
        if (E == 0) {
            s = wide_add(s, one);
            if (s == lead) E = 1;
        } else if (s == all) {
            s = lead;
            ++E;
        } else {
            s = wide_add(s, one);
        }
        if (E == 2 * P.emax + 1) s = lead;   // infinity
    } else {
        if (E == 0) {
            s = wide_sub(s, one);
        } else if (s == lead) {
            if (E == 1) {
                E = 0;
                s = wide_sub(lead, one);
            } else {
                --E;
                s = all;
            }
        } else {
            s = wide_sub(s, one);
        }
    }
    r.sig = s;
    r.se = static_cast<std::uint16_t>(sign | E);
    return r;
}

SoftFloat next_after(::target::FloatFormat f, const SoftParams& P,
                     const SoftFloat& x, const SoftFloat& y) {
    const SoftUnpacked u = soft_unpack(x, P), v = soft_unpack(y, P);
    if (soft_nan_or_invalid(u) || soft_nan_or_invalid(v))
        return soft_lib_nan2(::target::LibmFn::NextAfter, f, P, u, v);
    const int c = soft_compare(x, y);
    if (c == 0) return y;
    if (u.cls == SoftClass::Zero) {
        SoftFloat r = soft_zero(f, c > 0);
        r.sig = Wide::from_u64(1);
        return r;
    }
    // toward y: away from zero iff (x < y) == (x > 0)
    const bool up = (c < 0) == !u.neg;
    return step_mag(soft_from_unpacked(f, P, u), P, up);
}

// |x| mod |y| for finite x, y != 0 with |x| >= |y| (exact), and the low
// bits of the truncated quotient.
void mod_core(const SoftUnpacked& a, const SoftUnpacked& b, Wide& r,
              std::uint64_t& q) {
    const Wide my = b.sig;
    Wide x = a.sig;
    q = 0;
    if (!wide_ult(x, my)) { x = wide_sub(x, my); q = 1; }
    for (std::int64_t d = a.exp - b.exp; d > 0; --d) {
        // x = 2x mod my, without overflowing 128 bits (x < my)
        q <<= 1;
        const Wide rest = wide_sub(my, x);
        if (!wide_ult(x, rest)) {
            x = wide_sub(x, rest);
            q |= 1;
        } else {
            x = wide_add(x, x);
        }
        q &= 7;
    }
    r = x;
}

SoftFloat fmod_rem(::target::FloatFormat f, const SoftParams& P,
                   const SoftFloat& x, const SoftFloat& y, bool nearest,
                   std::int64_t* quo,
                   ::target::LibmFn fn = ::target::LibmFn::Remainder) {
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    if (quo) *quo = 0;
    if (soft_nan_or_invalid(a) || soft_nan_or_invalid(b))
        return soft_lib_nan2(nearest ? fn : ::target::LibmFn::Fmod, f, P, a, b);
    if (a.cls == SoftClass::Inf || b.cls == SoftClass::Zero) {
        // remquo (`quo`) is computed apart and generates its NaN; fmod and
        // remainder follow the target's library
        if (quo || ::target::nan_fact(soft_nan_rules(P).libm_fmod_remainder_nan_generated,
                                      "libm_fmod_remainder_nan_generated"))
            return dnan(f, P);
        return soft_glibc_nan_constant(f, P);
    }
    if (a.cls == SoftClass::Zero || b.cls == SoftClass::Inf)
        return soft_from_unpacked(f, P, a);
    const bool qneg = a.neg != b.neg;
    Wide r;
    std::uint64_t q = 0;
    std::int64_t rexp = b.exp;   // r is in units of 2^(b.exp - 127)
    if (a.exp < b.exp || (a.exp == b.exp && wide_ult(a.sig, b.sig))) {
        // |x| < |y|: quotient 0, remainder |x|
        if (!nearest) return soft_from_unpacked(f, P, a);
        // 2|x| vs |y|
        int c;
        if (a.exp + 1 < b.exp) c = -1;
        else if (a.exp + 1 > b.exp) c = 1;
        else c = wide_ult(a.sig, b.sig) ? -1 : (a.sig == b.sig ? 0 : 1);
        if (c <= 0) return soft_from_unpacked(f, P, a);
        // |x| - |y| (exact: |y|/2 < |x| < |y|), sign flipped
        SoftUnpacked ap = a, bp = b;
        ap.neg = false;
        bp.neg = false;
        SoftFloat d = soft_add(f, soft_nan_rules(P), soft_from_unpacked(f, P, ap),
                               soft_from_unpacked(f, P, bp), true);
        if (a.neg) d = soft_neg(d);
        if (quo) *quo = qneg ? -1 : 1;
        return d;
    }
    mod_core(a, b, r, q);
    bool neg_r = false;
    if (nearest) {
        // r vs |y| / 2: 2r > my, or == and q odd -> r - my, q + 1
        const Wide my = b.sig;
        const Wide rest = wide_sub(my, r);
        const bool gt = wide_ult(rest, r);
        const bool eq = r == rest;
        if (gt || (eq && (q & 1))) {
            r = rest;
            neg_r = true;
            q = q + 1;   // glibc: 8 when the low bits were 7
        }
    }
    if (quo) {
        // glibc's remquol: the truncated quotient's low three bits (C's
        // minimum), plus one when the remainder rounded to nearest — 0..8
        const std::int64_t qq = static_cast<std::int64_t>(q);
        *quo = qneg ? -qq : qq;
    }
    const bool rsign = a.neg != neg_r;
    if (r.is_zero()) return soft_zero(f, a.neg);
    return soft_round_pack(f, P, rsign, r, rexp - 127, false);
}

int classify(const SoftFloat& x, const SoftParams& P) {
    const SoftUnpacked u = soft_unpack(x, P);
    switch (u.cls) {
        case SoftClass::Zero: return 0;
        case SoftClass::Inf: return 1;
        case SoftClass::NaN:
        case SoftClass::Invalid: return 2;
        case SoftClass::Finite: return (x.se & 0x7fff) == 0 ? 3 : 4;
    }
    return 2;
}

// The C23 maximum / minimum family. `num`: a NaN loses to a number;
// `mag`: compare magnitudes first.
SoftFloat minmax23(::target::FloatFormat f, const SoftParams& P,
                   const SoftFloat& x, const SoftFloat& y, bool want_max,
                   bool num, bool mag) {
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    const bool an = soft_nan_or_invalid(a), bn = soft_nan_or_invalid(b);
    if (an || bn) {
        if (num && !(an && bn)) {
            // a NaN, signalling or quiet, loses to a number (C23
            // fmaximum_num; glibc's x87, SSE and aarch64 code alike,
            // measured: tools/nan-oracle.sh)
            return an ? y : x;
        }
        return soft_lib_nan2(::target::LibmFn::MinMax23, f, P, a, b);
    }
    if (mag) {
        SoftFloat ax = x, ay = y;
        ax.se = static_cast<std::uint16_t>(ax.se & 0x7fff);
        ay.se = static_cast<std::uint16_t>(ay.se & 0x7fff);
        const int c = soft_compare(ax, ay);
        if (c != 0) return (c > 0) == want_max ? x : y;
    }
    const int c = soft_compare(x, y);
    if (c == 0) {   // equal: +0 above -0
        const bool xneg = (x.se & 0x8000) != 0;
        if (want_max) return xneg ? y : x;
        return xneg ? x : y;
    }
    return (c > 0) == want_max ? x : y;
}

// Integer conversion of an integral-valued x to an n-bit signed integer;
// outside the range (or NaN / infinity): the x86 "integer indefinite",
// the most negative value.
// `x` (integral already, or a NaN / infinity) as a `bits`-bit integer;
// out of range, the target's choice (`NanRules::libm_lrint_out_of_range`).
// `x_in` is the value BEFORE rounding: SaturateBySign tells a value that
// was already >= 2^(bits-1) from one that only rounded there.
std::int64_t to_int_bits(const SoftFloat& x, const SoftFloat& x_in, const SoftParams& P,
                         std::int64_t bits, const ::target::NanRules& nan) {
    if (bits <= 0 || bits > 64) bits = 64;
    const std::int64_t lo = bits == 64 ? (-9223372036854775807LL - 1)
                                       : -(std::int64_t{1} << (bits - 1));
    const std::int64_t hi = bits == 64 ? 9223372036854775807LL
                                       : (std::int64_t{1} << (bits - 1)) - 1;
    const SoftUnpacked u = soft_unpack(x, P);
    if (u.cls == SoftClass::Zero) return 0;
    // |x| >= 2^(bits-1) (-2^(bits-1) itself fits), a NaN or an infinity
    const bool out = u.cls != SoftClass::Finite
                     || (u.exp >= bits - 1
                         && !(u.neg && u.exp == bits - 1 && u.sig == soft_bit(127)));
    if (out) {
        const bool is_nan = u.cls == SoftClass::NaN || u.cls == SoftClass::Invalid;
        switch (nan.libm_lrint_out_of_range) {
        case ::target::IntOutOfRange::Indefinite:
            return lo;
        case ::target::IntOutOfRange::Saturate:
            if (is_nan) return 0;
            return u.neg ? lo : hi;
        case ::target::IntOutOfRange::SaturateBySign: {
            if (is_nan || u.neg) return u.neg ? lo : hi;
            // positive: past the bound before rounding saturates; a value
            // that only rounded there wraps
            const SoftUnpacked v = soft_unpack(x_in, P);
            const bool was_out = v.cls != SoftClass::Finite || v.exp >= bits - 1;
            return was_out ? hi : lo;
        }
        case ::target::IntOutOfRange::Unset:
            break;
        }
        throw std::logic_error("soft <cmath>: lrint's out-of-range result is unset (a description bug)");
    }
    const std::uint64_t mag = u.exp < 0 ? 0 : wide_lshr(u.sig, static_cast<unsigned>(127 - u.exp)).lo;
    return u.neg ? static_cast<std::int64_t>(0 - mag) : static_cast<std::int64_t>(mag);
}

// The two-NaN <cmath> entry of an op (`NanRules::libm`), if it has one.
bool libm_fn_of(SoftMathOp op, ::target::LibmFn& fn) {
    using ::target::LibmFn;
    switch (op) {
    case SoftMathOp::NextAfter: fn = LibmFn::NextAfter; return true;
    case SoftMathOp::TowardSignaling:
    case SoftMathOp::TowardNan: fn = LibmFn::NextToward; return true;
    case SoftMathOp::Fmod: fn = LibmFn::Fmod; return true;
    case SoftMathOp::Remainder: fn = LibmFn::Remainder; return true;
    case SoftMathOp::Remquo: fn = LibmFn::Remquo; return true;
    case SoftMathOp::Atan2: fn = LibmFn::Atan2; return true;
    case SoftMathOp::Pow: fn = LibmFn::Pow; return true;
    case SoftMathOp::Hypot: fn = LibmFn::Hypot; return true;
    case SoftMathOp::Fmin:
    case SoftMathOp::Fmax: fn = LibmFn::FminFmax; return true;
    case SoftMathOp::Fdim: fn = LibmFn::Fdim; return true;
    case SoftMathOp::Fmaximum:
    case SoftMathOp::Fminimum:
    case SoftMathOp::FmaximumNum:
    case SoftMathOp::FminimumNum:
    case SoftMathOp::FmaximumMag:
    case SoftMathOp::FminimumMag:
    case SoftMathOp::FmaximumMagNum:
    case SoftMathOp::FminimumMagNum: fn = LibmFn::MinMax23; return true;
    default: return false;
    }
}

// A signalling NaN argument as the library sees it when its code quiets
// it on the way in (i386: loaded into x87).
SoftFloat quiet_arg(::target::FloatFormat f, const SoftParams& P, const SoftFloat& x) {
    const SoftUnpacked w = soft_unpack(x, P);
    return is_snan(w) && w.cls == SoftClass::NaN ? soft_pack_nan(f, P, w) : x;
}

bool soft_math_args(int op_number, const SoftFloat& a, const SoftFloat& b,
                    const SoftFloat& c, std::int64_t n, const ::target::NanRules& nan,
                    SoftMathResult& out);

}  // namespace

bool soft_math(int op_number, const SoftFloat& a, const SoftFloat& b,
               const SoftFloat& c, std::int64_t n, const ::target::NanRules& nan,
               SoftMathResult& out) {
    // Does the library see a signalling NaN argument as such? Per
    // function where the target's library differs (`NanRules::libm`),
    // else the format's rule (i386: every float loaded into x87, quieted).
    ::target::LibmFn fn{};
    const bool quiets =
        libm_fn_of(static_cast<SoftMathOp>(op_number), fn)
            ? ::target::nan_fact(nan.fn(fn).quiets_args, "libm[fn].quiets_args")
            : ::target::nan_fact(nan.libm_quiets_args, "libm_quiets_args");
    if (!quiets) return soft_math_args(op_number, a, b, c, n, nan, out);
    const ::target::FloatFormat f = a.fmt;
    const SoftParams P = soft_params(f, nan);
    return soft_math_args(op_number, quiet_arg(f, P, a), quiet_arg(f, P, b),
                          quiet_arg(f, P, c), n, nan, out);
}

namespace {

bool soft_math_args(int op_number, const SoftFloat& a, const SoftFloat& b,
                    const SoftFloat& c, std::int64_t n, const ::target::NanRules& nan,
                    SoftMathResult& out) {
    const ::target::FloatFormat f = a.fmt;
    const SoftParams P = soft_params(f, nan);
    const SoftUnpacked u = soft_unpack(a, P);
    out = SoftMathResult{};
    out.f = a;
    const SoftMathOp op = static_cast<SoftMathOp>(op_number);
    switch (op) {
    case SoftMathOp::Floor: out.f = round_int(f, P, a, RMode::Floor); return true;
    case SoftMathOp::Ceil:  out.f = round_int(f, P, a, RMode::Ceil); return true;
    case SoftMathOp::Trunc: out.f = round_int(f, P, a, RMode::Trunc); return true;
    case SoftMathOp::Round: out.f = round_int(f, P, a, RMode::Away); return true;
    case SoftMathOp::Rint:  out.f = round_int(f, P, a, RMode::Even); return true;
    case SoftMathOp::Lrint:
    case SoftMathOp::Lround: {
        if (soft_nan_or_invalid(u)) { out.i = to_int_bits(a, a, P, n, nan); return true; }
        const SoftFloat r = round_int(f, P, a, op == SoftMathOp::Lrint ? RMode::Even
                                                                      : RMode::Away);
        out.i = to_int_bits(r, a, P, n, nan);
        return true;
    }
    case SoftMathOp::Ldexp: {
        if (u.cls != SoftClass::Finite) {
            out.f = soft_nan_or_invalid(u) ? quiet(f, P, u) : a;
            return true;
        }
        std::int64_t k = n;
        if (k > 100000) k = 100000;
        if (k < -100000) k = -100000;
        out.f = soft_round_pack(f, P, u.neg, u.sig, u.exp - 127 + k, false);
        return true;
    }
    case SoftMathOp::Frexp:
        if (u.cls != SoftClass::Finite) {
            out.f = soft_nan_or_invalid(u) ? quiet(f, P, u) : a;
            return true;
        }
        out.f = soft_round_pack(f, P, u.neg, u.sig, -128, false);
        out.i = u.exp + 1;
        return true;
    case SoftMathOp::Logb:
        if (soft_nan_or_invalid(u)) { out.f = quiet(f, P, u); return true; }
        if (u.cls == SoftClass::Zero) { out.f = soft_inf(f, P, true); return true; }
        if (u.cls == SoftClass::Inf) { out.f = soft_inf(f, P, false); return true; }
        out.f = soft_from_wide(f, Wide::from_i64(u.exp), true);
        return true;
    case SoftMathOp::Ilogb:
        // FP_ILOGB0 / FP_ILOGBNAN: INT_MIN both, or -INT_MAX / INT_MAX
        // (`NanRules::libm_ilogb_int_min`)
        if (u.cls == SoftClass::Finite) out.i = u.exp;
        else if (u.cls == SoftClass::Inf) out.i = 2147483647;
        else if (::target::nan_fact(soft_nan_rules(P).libm_ilogb_int_min,
                                    "libm_ilogb_int_min"))
            out.i = -2147483647 - 1;
        else
            out.i = u.cls == SoftClass::Zero ? -2147483647 : 2147483647;
        return true;
    case SoftMathOp::ModfFrac: {
        if (soft_nan_or_invalid(u)) { out.f = quiet(f, P, u); return true; }
        if (u.cls == SoftClass::Inf) { out.f = soft_zero(f, u.neg); return true; }
        const SoftFloat t = round_int(f, P, a, RMode::Trunc);
        SoftFloat r = soft_add(f, soft_nan_rules(P), a, t, true);   // exact
        if (soft_is_zero(r)) r = soft_zero(f, u.neg);
        out.f = r;
        return true;
    }
    case SoftMathOp::NextAfter: out.f = next_after(f, P, a, b); return true;
    case SoftMathOp::NextUp:
    case SoftMathOp::NextDown: {
        const bool upw = op == SoftMathOp::NextUp;
        if (soft_nan_or_invalid(u)) { out.f = quiet(f, P, u); return true; }
        if (u.cls == SoftClass::Inf && u.neg != upw) { out.f = a; return true; }
        out.f = next_after(f, P, a, soft_inf(f, P, !upw));
        return true;
    }
    case SoftMathOp::Sqrt:
        if (soft_nan_or_invalid(u)) { out.f = quiet(f, P, u); return true; }
        if (u.cls == SoftClass::Zero) { out.f = a; return true; }
        if (u.neg) {
            out.f = ::target::nan_fact(nan.libm_sqrt_nan_generated, "libm_sqrt_nan_generated")
                        ? dnan(f, P) : soft_glibc_nan_constant(f, P);
            return true;
        }
        if (u.cls == SoftClass::Inf) { out.f = a; return true; }
        out.f = xf_round(xf_sqrt(xf_from_unpacked(u)), f);
        return true;
    case SoftMathOp::Fma: {
        const SoftUnpacked v = soft_unpack(b, P), w = soft_unpack(c, P);
        const bool pneg = u.neg != v.neg;
        const bool inf0 = (u.cls == SoftClass::Inf && v.cls == SoftClass::Zero)
                          || (u.cls == SoftClass::Zero && v.cls == SoftClass::Inf);
        switch (soft_nan_rules(P).fma) {
        case ::target::FmaNanOrder::AddendFirst: {
            // AArch64 FMADD (FPProcessNaNs3(addend, op1, op2)): the first
            // signalling NaN of addend, op1, op2, else the first quiet
            // one; a quiet NaN addend of an `inf * 0` product is the
            // default NaN (the product's invalid operation wins).
            const SoftUnpacked* ops[3] = {&w, &u, &v};
            const SoftUnpacked* pick = nullptr;
            for (const SoftUnpacked* o : ops)
                if (!pick && is_snan(*o)) pick = o;
            if (!pick && inf0 && w.cls == SoftClass::NaN) { out.f = dnan(f, P); return true; }
            for (const SoftUnpacked* o : ops)
                if (!pick && soft_nan_or_invalid(*o)) pick = o;
            if (pick) { out.f = quiet(f, P, *pick); return true; }
            break;
        }
        case ::target::FmaNanOrder::FirstOfBAC: {
            // x86's binary32 / binary64 fma (FMA3's operand order): the
            // first NaN of b, a, c, signalling or not.
            const SoftUnpacked* ops[3] = {&v, &u, &w};
            for (const SoftUnpacked* o : ops)
                if (soft_nan_or_invalid(*o)) { out.f = quiet(f, P, *o); return true; }
            break;
        }
        case ::target::FmaNanOrder::SoftFp: {
            // libgcc soft-fp's FP_FMA (glibc's fmaf128): the product's NaN
            // (two NaN factors by `_FP_CHOOSENAN` '*', one quieted, an
            // invalid `inf * 0` the default NaN) meets a NaN addend by '+'
            const bool un = soft_nan_or_invalid(u), vn = soft_nan_or_invalid(v);
            const bool wn = soft_nan_or_invalid(w);
            if (!un && !vn && !(inf0 && wn)) break;
            SoftFloat t;
            if (un && vn) t = soft_propagate_nan(f, P, u, v, '*');
            else if (un) t = quiet(f, P, u);
            else if (vn) t = quiet(f, P, v);
            else t = dnan(f, P);
            out.f = wn ? soft_propagate_nan(f, P, soft_unpack(t, P), w, '+') : t;
            return true;
        }
        case ::target::FmaNanOrder::ProductFirst:
            break;
        case ::target::FmaNanOrder::Unset:
            throw std::logic_error("soft fma: unset FmaNanOrder rule");
        }
        if (soft_nan_or_invalid(u) || soft_nan_or_invalid(v)) {
            SoftFloat r = soft_propagate_nan(f, P, u, v, '*');
            if (soft_nan_or_invalid(w))
                r = soft_propagate_nan(f, P, soft_unpack(r, P), w);
            out.f = r;
            return true;
        }
        if (inf0) {
            // invalid (`inf * 0`), the product-first order's last case: a
            // QUIET NaN addend survives, a signalling one gives the default
            // NaN — glibc's x87 fmal (measured: tools/nan-oracle.sh); the
            // other orders returned above
            out.f = (w.cls == SoftClass::NaN && !is_snan(w)) ? quiet(f, P, w) : dnan(f, P);
            return true;
        }
        if (soft_nan_or_invalid(w)) { out.f = quiet(f, P, w); return true; }
        const bool pinf = u.cls == SoftClass::Inf || v.cls == SoftClass::Inf;
        if (pinf) {
            if (w.cls == SoftClass::Inf && w.neg != pneg) { out.f = dnan(f, P); return true; }
            out.f = soft_inf(f, P, pneg);
            return true;
        }
        if (w.cls == SoftClass::Inf) { out.f = c; return true; }
        const bool pzero = u.cls == SoftClass::Zero || v.cls == SoftClass::Zero;
        if (pzero) {
            if (w.cls == SoftClass::Zero) { out.f = soft_zero(f, pneg && w.neg); return true; }
            out.f = c;
            return true;
        }
        XF prod = xf_mul(xf_from_unpacked(u), xf_from_unpacked(v));   // exact
        XF s = xf_add(prod, xf_from_unpacked(w));
        if (s.zero && !s.inexact) { out.f = soft_zero(f, false); return true; }
        out.f = xf_round(s, f);
        return true;
    }
    case SoftMathOp::Fmod: out.f = fmod_rem(f, P, a, b, false, nullptr); return true;
    case SoftMathOp::Remainder: out.f = fmod_rem(f, P, a, b, true, nullptr); return true;
    case SoftMathOp::Remquo:
        out.f = fmod_rem(f, P, a, b, true, &out.i, ::target::LibmFn::Remquo);
        return true;
    case SoftMathOp::Copysign:
        out.f = a;
        out.f.se = static_cast<std::uint16_t>((a.se & 0x7fff) | (b.se & 0x8000));
        return true;
    case SoftMathOp::Fabs:
        out.f = a;
        out.f.se = static_cast<std::uint16_t>(a.se & 0x7fff);
        return true;
    case SoftMathOp::Fmin:
    case SoftMathOp::Fmax: {
        // glibc's x86-64 fmaxl / fminl (fucomi + fcmov): fmax is x when
        // y < x, else y (so of two equal values, -0 and +0 included, y);
        // fmin is x when x <= y, else y. A NaN: when both are NaNs, or the
        // NaN is signalling, x + y (the x87 propagation); else the other
        // operand.
        const SoftUnpacked v = soft_unpack(b, P);
        const int cmp = soft_compare(a, b);
        // AArch64's FMAXNM / FMINNM order the zeros (-0 < +0); x86's
        // maxsd / minsd and fcmov return an operand of an equal pair.
        if (cmp == 0) {
            // two equal operands (+0 and -0 among them): the library's
            // choice (`target::MinMaxEqual`)
            switch (soft_nan_rules(P).libm_minmax_equal) {
            case ::target::MinMaxEqual::OrderedZeros:
                out.f = (u.cls == SoftClass::Zero && u.neg != v.neg)
                            ? soft_zero(f, op == SoftMathOp::Fmin) : a;
                return true;
            case ::target::MinMaxEqual::First: out.f = a; return true;
            case ::target::MinMaxEqual::Second: out.f = b; return true;
            case ::target::MinMaxEqual::X87Fcmov:
                out.f = op == SoftMathOp::Fmax ? b : a;
                return true;
            case ::target::MinMaxEqual::Unset:
                throw std::logic_error("soft fmin / fmax: unset MinMaxEqual rule");
            }
        }
        if (cmp != 2) {
            out.f = (cmp > 0) == (op == SoftMathOp::Fmax) ? a : b;
            return true;
        }
        const bool an = soft_nan_or_invalid(u), bn = soft_nan_or_invalid(v);
        if ((an && bn) || is_snan(u) || is_snan(v)) {
            out.f = soft_lib_nan2(::target::LibmFn::FminFmax, f, P, u, v);
            return true;
        }
        out.f = bn ? a : b;
        return true;
    }
    case SoftMathOp::Fdim: {
        const SoftUnpacked v = soft_unpack(b, P);
        if (soft_nan_or_invalid(u) || soft_nan_or_invalid(v)) {
            out.f = soft_lib_nan2(::target::LibmFn::Fdim, f, P, u, v);
            return true;
        }
        const int cmp = soft_compare(a, b);
        if (cmp == 0 || cmp == -1) { out.f = soft_zero(f, false); return true; }
        out.f = soft_add(f, soft_nan_rules(P), a, b, true);
        return true;
    }
    case SoftMathOp::Nan: {
        // as soft_parse spells `nan(seq)`: quiet, the payload OR'ed into
        // the fraction below the quiet bit's field
        SoftFloat q = soft_inf(f, P, false);
        q.sig = wide_or(q.sig, soft_bit(P.p - 2));
        q.sig = wide_or(q.sig, wide_and(Wide::from_u64(static_cast<std::uint64_t>(n)),
                                        soft_mask(P.p - 1)));
        out.f = q;
        return true;
    }
    case SoftMathOp::Fpclassify: out.i = classify(a, P); return true;
    case SoftMathOp::Signbit: out.i = (a.se & 0x8000) ? 1 : 0; return true;
    case SoftMathOp::GammaSign: out.i = soft_gamma_sign(a); return true;
    case SoftMathOp::TowardSignaling:
        // (soft_math quieted x first when the entry says it arrives quiet)
        out.i = ((u.cls == SoftClass::NaN && is_snan(u)) ? 1 : 0)
                | (static_cast<std::int64_t>(nan.fn(::target::LibmFn::NextToward).two_nan) << 1);
        return true;
    case SoftMathOp::TowardNan: {
        SoftUnpacked x = u;
        const SoftUnpacked y = soft_unpack(b, P);
        // the widening quieted x; put back the signalling bit it kept
        if ((n & 1) && x.cls == SoftClass::NaN)
            x.sig = wide_and(x.sig, wide_not(soft_bit(126)));
        static_assert(static_cast<int>(::target::LibmTwoNan::SignalingArithmeticElseFirst) < 8,
                      "TowardSignaling carries the entry in 3 bits");
        out.f = soft_lib_nan2_by(static_cast<::target::LibmTwoNan>((n >> 1) & 7),
                                 ::target::LibmFn::NextToward, f, P, x, y);
        return true;
    }
    case SoftMathOp::Fmaximum: out.f = minmax23(f, P, a, b, true, false, false); return true;
    case SoftMathOp::Fminimum: out.f = minmax23(f, P, a, b, false, false, false); return true;
    case SoftMathOp::FmaximumNum: out.f = minmax23(f, P, a, b, true, true, false); return true;
    case SoftMathOp::FminimumNum: out.f = minmax23(f, P, a, b, false, true, false); return true;
    case SoftMathOp::FmaximumMag: out.f = minmax23(f, P, a, b, true, false, true); return true;
    case SoftMathOp::FminimumMag: out.f = minmax23(f, P, a, b, false, false, true); return true;
    case SoftMathOp::FmaximumMagNum: out.f = minmax23(f, P, a, b, true, true, true); return true;
    case SoftMathOp::FminimumMagNum: out.f = minmax23(f, P, a, b, false, true, true); return true;
    default:
        break;
    }
    if (op_number >= static_cast<int>(SoftMathOp::Exp)
        && op_number <= static_cast<int>(SoftMathOp::Lgamma)) {
        out.f = soft_transcendental(op, a, b, c, nan);
        return true;
    }
    return false;
}

}  // namespace

}  // namespace ir
