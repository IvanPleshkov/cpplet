#pragma once

// #2300 T5 (owner decision: T6's soft x87 pulled into T5) — the executor's
// SOFT floating formats: x87 double-extended, IEEE binary16 and bfloat16,
// computed in pure integer arithmetic (docs/design/target-abi.md §6).
//
// A floating format is a target fact (decision 5); a format the host has
// no exact type for gets its own implementation here, never a host
// substitute: no host `long double` anywhere (the host's may not be x87 —
// or cpplet may be running itself), no host floating arithmetic in a soft
// operation, no builtins. Plain C++17 over `ir::Wide` (ir/wide.h), so it
// self-hosts.
//
// ONE engine for every binary format of at most 64 significand bits,
// parameterised by `SoftParams` (the significand digits p, emin, emax —
// read from `target::format_params`, never spelled per format):
//   unpack     a stored value -> sign, class, a normalised 64-bit
//              significand and its exponent;
//   round_pack an exact value m * 2^e (m up to 128 bits, plus a sticky
//              bit for what was cut below m) -> the nearest value of the
//              format, round-to-nearest-ties-to-even, with subnormals,
//              overflow to infinity and the inexact / tiny flags;
//   add / mul / div / compare / int <-> soft / soft <-> soft / decimal and
//              hexadecimal text -> soft, all exactly or correctly rounded.
// IEEE binary32 / binary64 stay host `float` / `double` (exact by the
// is_iec559 assertion); the engine also rounds INTO them (a soft value
// converted to `double` goes through `round_pack` with binary64's
// parameters, then is packed to its bits), so no conversion double-rounds.
//
// STORAGE (`SoftFloat`): the format's own encoding, the x87 one made
// uniform — `se` = sign << 15 | biased exponent (bias = emax; 0 = zero or
// subnormal; 2 * emax + 1 = infinity / NaN) and `sig` = the p-bit
// significand WITH its leading (integer) bit explicit, as x87 stores it
// (for binary16 / bfloat16 the IEEE bits drop that bit: `soft_to_bits`).
// NaN: the leading bit set, the quiet bit (p - 2) set for a quiet NaN.
// (A `x |= (T{1} << n)` below keeps its parentheses: cpplet leaves the
// unparenthesised shape unparsed, #2345, and this header must compile
// under cpplet.)
// An x87 value is therefore stored bit-for-bit as the hardware stores it.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ir/wide.h"
#include "target/target.h"

namespace ir {

struct SoftFloat {
    std::uint64_t sig = 0;
    std::uint16_t se = 0;
    ::target::FloatFormat fmt = ::target::FloatFormat::X87DoubleExtended;
};

inline bool operator==(const SoftFloat& a, const SoftFloat& b) {
    return a.sig == b.sig && a.se == b.se && a.fmt == b.fmt;
}

// The binary parameters of a format: p significand digits (leading bit
// included), emax, emin (the exponent of the smallest normal).
struct SoftParams {
    int p = 0;
    int emax = 0;
    int emin = 0;
};

inline SoftParams soft_params(::target::FloatFormat f) {
    const ::target::FormatParams fp = ::target::format_params(f);
    SoftParams s;
    s.p = fp.mant_dig;
    s.emax = fp.max_exp - 1;
    s.emin = fp.min_exp - 1;
    return s;
}

// A format the engine implements: binary, at most 64 significand digits,
// an exponent field of at most 15 bits.
inline bool soft_supports(::target::FloatFormat f) {
    const SoftParams s = soft_params(f);
    return s.p > 1 && s.p <= 64 && s.emax > 0 && 2 * s.emax + 1 <= 0x7fff;
}

// ---- unpacked values -------------------------------------------------------

enum class SoftClass : std::uint8_t { Zero, Finite, Inf, NaN };

// Finite: value = (-1)^neg * sig * 2^(exp - 63), bit 63 of sig set.
// NaN: `sig` = the NaN's significand left-aligned to bit 63 (leading bit
// set; bit 62 = quiet), the payload a conversion carries.
struct SoftUnpacked {
    bool neg = false;
    SoftClass cls = SoftClass::Zero;
    std::int64_t exp = 0;
    std::uint64_t sig = 0;
};

inline int soft_msb64(std::uint64_t v) {   // index of the top set bit, -1 for 0
    int n = -1;
    while (v) { ++n; v >>= 1; }
    return n;
}

inline SoftUnpacked soft_unpack(const SoftFloat& x, const SoftParams& P) {
    SoftUnpacked u;
    u.neg = (x.se >> 15) != 0;
    const int E = x.se & 0x7fff;
    const int emask = 2 * P.emax + 1;
    const std::uint64_t frac_mask =
        P.p >= 64 ? ~std::uint64_t{0} >> 1
                  : ((std::uint64_t{1} << (P.p - 1)) - 1);
    if (E == emask) {
        if ((x.sig & frac_mask) == 0) {
            u.cls = SoftClass::Inf;
        } else {
            u.cls = SoftClass::NaN;
            u.sig = x.sig << (64 - P.p);
            u.sig |= (std::uint64_t{1} << 63);
        }
        return u;
    }
    if (x.sig == 0) {
        u.cls = SoftClass::Zero;
        return u;
    }
    // value = sig * 2^(base) with the leading bit's weight 2^(E - bias)
    // for a normal (E >= 1) and 2^emin for a subnormal (E == 0).
    const std::int64_t lead = E == 0 ? P.emin : (E - P.emax);
    const std::int64_t base = lead - (P.p - 1);
    const int msb = soft_msb64(x.sig);
    u.cls = SoftClass::Finite;
    u.sig = x.sig << (63 - msb);
    u.exp = base + msb;
    return u;
}

// The infinity / zero / default NaN of a format.
inline SoftFloat soft_inf(::target::FloatFormat f, const SoftParams& P,
                          bool neg) {
    SoftFloat r;
    r.fmt = f;
    r.se = static_cast<std::uint16_t>((neg ? 0x8000 : 0) | (2 * P.emax + 1));
    r.sig = std::uint64_t{1} << (P.p - 1);
    return r;
}
inline SoftFloat soft_zero(::target::FloatFormat f, bool neg) {
    SoftFloat r;
    r.fmt = f;
    r.se = neg ? 0x8000 : 0;
    r.sig = 0;
    return r;
}
// The NaN an invalid operation produces: x86's "real indefinite" (sign
// set, quiet, no payload) — what g++ / clang on x86 produce for
// `inf - inf`, `0 * inf`, `0 / 0`.
inline SoftFloat soft_default_nan(::target::FloatFormat f,
                                  const SoftParams& P) {
    SoftFloat r = soft_inf(f, P, true);
    r.sig |= (std::uint64_t{1} << (P.p - 2));
    return r;
}
// A NaN of format f carrying `u`'s payload, made quiet.
inline SoftFloat soft_pack_nan(::target::FloatFormat f, const SoftParams& P,
                               const SoftUnpacked& u) {
    SoftFloat r = soft_inf(f, P, u.neg);
    const std::uint64_t frac = (u.sig << 1) >> (64 - (P.p - 1));
    r.sig |= frac;
    r.sig |= (std::uint64_t{1} << (P.p - 2));    // quiet
    return r;
}

// ---- rounding --------------------------------------------------------------

struct SoftFlags {
    bool inexact = false;
    bool overflow = false;
    bool tiny = false;     // the rounded result is subnormal or zero
};

// The value (-1)^neg * m * 2^e, plus `sticky` (something nonzero below
// m's last bit was cut off), rounded to format f (ties to even).
inline SoftFloat soft_round_pack(::target::FloatFormat f, const SoftParams& P,
                                 bool neg, Wide m, std::int64_t e,
                                 bool sticky, SoftFlags* flags = nullptr) {
    SoftFlags fl;
    if (m.is_zero()) {
        fl.inexact = sticky;
        fl.tiny = true;
        if (flags) *flags = fl;
        return soft_zero(f, neg);
    }
    const std::int64_t L = wide_bit_length(m);
    std::int64_t lead = e + L - 1;                 // exponent of m's top bit
    const bool subnormal = lead < P.emin;
    const std::int64_t lsb = (subnormal ? P.emin : lead) - (P.p - 1);
    const std::int64_t shift = lsb - e;
    Wide q;
    if (shift <= 0) {
        q = wide_shl(m, static_cast<unsigned>(-shift));   // exact: L <= p
    } else {
        bool guard = false, rest = sticky;
        if (shift > 128) {
            q = Wide{};
            rest = true;
        } else {
            q = wide_lshr(m, static_cast<unsigned>(shift));
            const Wide back = wide_shl(q, static_cast<unsigned>(shift));
            const Wide cut = wide_sub(m, back);
            const Wide half = wide_shl(Wide::from_u64(1),
                                       static_cast<unsigned>(shift - 1));
            guard = !wide_ult(cut, half);
            const Wide below = guard ? wide_sub(cut, half) : cut;
            rest = rest || !below.is_zero();
        }
        fl.inexact = guard || rest;
        if (guard && (rest || (q.lo & 1))) q = wide_add(q, Wide::from_u64(1));
    }
    // The rounded significand may have carried into a new top bit.
    std::int64_t E = subnormal ? P.emin : lead;
    const Wide top = wide_shl(Wide::from_u64(1), static_cast<unsigned>(P.p));
    if (!wide_ult(q, top)) {
        q = wide_lshr(q, 1);
        ++E;
    }
    SoftFloat r;
    r.fmt = f;
    const bool normal = ((q.lo >> (P.p - 1)) & 1) != 0;
    if (!normal) {
        fl.tiny = true;
        r.se = static_cast<std::uint16_t>(neg ? 0x8000 : 0);
        r.sig = q.lo;
        if (flags) *flags = fl;
        return r;
    }
    if (E > P.emax) {
        fl.overflow = true;
        fl.inexact = true;
        if (flags) *flags = fl;
        return soft_inf(f, P, neg);
    }
    r.se = static_cast<std::uint16_t>((neg ? 0x8000 : 0) | (E + P.emax));
    r.sig = q.lo;
    if (flags) *flags = fl;
    return r;
}

// An unpacked finite value re-rounded to format f.
inline SoftFloat soft_from_unpacked(::target::FloatFormat f,
                                    const SoftParams& P,
                                    const SoftUnpacked& u,
                                    SoftFlags* flags = nullptr) {
    switch (u.cls) {
        case SoftClass::Zero: return soft_zero(f, u.neg);
        case SoftClass::Inf:  return soft_inf(f, P, u.neg);
        case SoftClass::NaN:  return soft_pack_nan(f, P, u);
        case SoftClass::Finite: break;
    }
    return soft_round_pack(f, P, u.neg, Wide::from_u64(u.sig), u.exp - 63,
                           false, flags);
}

// ---- the IEEE interchange formats as bits ----------------------------------

// Bits of an IEEE format value given as p / emax (the leading bit
// hidden): binary16 / bfloat16 / binary32 / binary64 storage.
inline std::uint64_t soft_ieee_bits(const SoftFloat& x, const SoftParams& P) {
    const std::uint64_t frac_mask = (std::uint64_t{1} << (P.p - 1)) - 1;
    const std::uint64_t E = x.se & 0x7fff;
    const int ebits = soft_msb64(static_cast<std::uint64_t>(2 * P.emax + 1)) + 1;
    const std::uint64_t sign = (x.se >> 15) & 1;
    return (sign << (ebits + P.p - 1)) | (E << (P.p - 1)) | (x.sig & frac_mask);
}
inline SoftFloat soft_from_ieee_bits(::target::FloatFormat f,
                                     const SoftParams& P, std::uint64_t b) {
    const int ebits = soft_msb64(static_cast<std::uint64_t>(2 * P.emax + 1)) + 1;
    const std::uint64_t frac_mask = (std::uint64_t{1} << (P.p - 1)) - 1;
    SoftFloat r;
    r.fmt = f;
    const std::uint64_t E = (b >> (P.p - 1)) & ((std::uint64_t{1} << ebits) - 1);
    const std::uint64_t sign = (b >> (ebits + P.p - 1)) & 1;
    r.se = static_cast<std::uint16_t>((sign << 15) | E);
    r.sig = (b & frac_mask) | (E != 0 ? (std::uint64_t{1} << (P.p - 1)) : 0);
    return r;
}
// The x87 80-bit encoding IS the storage: sig, then se.
inline Wide soft_x87_bits(const SoftFloat& x) {
    return Wide::from_words(x.sig, x.se);
}

// Host binary64 / binary32 <-> soft, exactly (the host value's bits).
inline SoftParams soft_binary64_params() {
    return soft_params(::target::FloatFormat::IEEEDouble);
}
inline SoftParams soft_binary32_params() {
    return soft_params(::target::FloatFormat::IEEESingle);
}
inline SoftUnpacked soft_unpack_ieee(std::uint64_t bits, const SoftParams& P) {
    return soft_unpack(soft_from_ieee_bits(::target::FloatFormat::IEEEDouble,
                                           P, bits), P);
}

// ---- arithmetic -------------------------------------------------------------

inline bool soft_is_nan(const SoftUnpacked& u) { return u.cls == SoftClass::NaN; }

// A NaN operand's result (x87: the NaN of larger significand, quieted).
inline SoftFloat soft_propagate_nan(::target::FloatFormat f, const SoftParams& P,
                                    const SoftUnpacked& a,
                                    const SoftUnpacked& b) {
    if (soft_is_nan(a) && soft_is_nan(b)) {
        const std::uint64_t qa = a.sig | (std::uint64_t{1} << 62);
        const std::uint64_t qb = b.sig | (std::uint64_t{1} << 62);
        if (qa != qb) return soft_pack_nan(f, P, qa > qb ? a : b);
        return soft_pack_nan(f, P, a.neg ? b : a);
    }
    return soft_pack_nan(f, P, soft_is_nan(a) ? a : b);
}

// a + b (sub flips b's sign).
inline SoftFloat soft_add(::target::FloatFormat f, const SoftFloat& x,
                          const SoftFloat& y, bool sub) {
    const SoftParams P = soft_params(f);
    SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    if (sub) b.neg = !b.neg;
    if (soft_is_nan(a) || soft_is_nan(b)) return soft_propagate_nan(f, P, a, b);
    if (a.cls == SoftClass::Inf || b.cls == SoftClass::Inf) {
        if (a.cls == SoftClass::Inf && b.cls == SoftClass::Inf && a.neg != b.neg)
            return soft_default_nan(f, P);
        return soft_inf(f, P, a.cls == SoftClass::Inf ? a.neg : b.neg);
    }
    if (a.cls == SoftClass::Zero && b.cls == SoftClass::Zero)
        return soft_zero(f, a.neg && b.neg);   // -0 only for -0 + -0
    if (a.cls == SoftClass::Zero) return soft_from_unpacked(f, P, b);
    if (b.cls == SoftClass::Zero) return soft_from_unpacked(f, P, a);
    if (a.exp < b.exp || (a.exp == b.exp && a.sig < b.sig)) {
        const SoftUnpacked t = a; a = b; b = t;
    }
    // |a| >= |b|. Each significand at bits 126..63 (63 guard bits below,
    // a carry bit above); b shifted by the exponent difference, whatever
    // falls off jammed into bit 0 — below every rounding position of a
    // 64-bit significand, so the jam rounds exactly as the lost bits.
    const Wide A = wide_shl(Wide::from_u64(a.sig), 63);
    Wide B = wide_shl(Wide::from_u64(b.sig), 63);
    const std::int64_t d = a.exp - b.exp;
    if (d > 0) {
        if (d >= 127) {
            B = Wide::from_u64(1);
        } else {
            const Wide sh = wide_lshr(B, static_cast<unsigned>(d));
            const bool lost = wide_shl(sh, static_cast<unsigned>(d)) != B;
            B = sh;
            if (lost) B.lo |= 1;
        }
    }
    Wide S;
    bool neg = a.neg;
    if (a.neg == b.neg) {
        S = wide_add(A, B);
    } else {
        S = wide_sub(A, B);
        if (S.is_zero()) return soft_zero(f, false);   // x - x = +0
    }
    return soft_round_pack(f, P, neg, S, a.exp - 126, false);
}

inline SoftFloat soft_mul(::target::FloatFormat f, const SoftFloat& x,
                          const SoftFloat& y) {
    const SoftParams P = soft_params(f);
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    const bool neg = a.neg != b.neg;
    if (soft_is_nan(a) || soft_is_nan(b)) return soft_propagate_nan(f, P, a, b);
    if (a.cls == SoftClass::Inf || b.cls == SoftClass::Inf) {
        if (a.cls == SoftClass::Zero || b.cls == SoftClass::Zero)
            return soft_default_nan(f, P);
        return soft_inf(f, P, neg);
    }
    if (a.cls == SoftClass::Zero || b.cls == SoftClass::Zero)
        return soft_zero(f, neg);
    const Wide m = wide_mul_u64(a.sig, b.sig);
    return soft_round_pack(f, P, neg, m, (a.exp - 63) + (b.exp - 63), false);
}

// a / b; the caller has refused b == 0 if it traps on it.
inline SoftFloat soft_div(::target::FloatFormat f, const SoftFloat& x,
                          const SoftFloat& y) {
    const SoftParams P = soft_params(f);
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    const bool neg = a.neg != b.neg;
    if (soft_is_nan(a) || soft_is_nan(b)) return soft_propagate_nan(f, P, a, b);
    if (a.cls == SoftClass::Inf) {
        if (b.cls == SoftClass::Inf) return soft_default_nan(f, P);
        return soft_inf(f, P, neg);
    }
    if (b.cls == SoftClass::Inf) return soft_zero(f, neg);
    if (b.cls == SoftClass::Zero) {
        if (a.cls == SoftClass::Zero) return soft_default_nan(f, P);
        return soft_inf(f, P, neg);
    }
    if (a.cls == SoftClass::Zero) return soft_zero(f, neg);
    // q = floor(a.sig * 2^66 / b.sig): 66 or 67 bits, enough for a 64-bit
    // significand plus its guard bit; the remainder is the sticky bit.
    Wide r = Wide::from_u64(a.sig);
    const Wide d = Wide::from_u64(b.sig);
    Wide q = Wide::from_u64(0);
    if (!wide_ult(r, d)) { r = wide_sub(r, d); q.lo = 1; }
    for (int i = 0; i < 66; ++i) {
        r = wide_shl(r, 1);
        q = wide_shl(q, 1);
        if (!wide_ult(r, d)) { r = wide_sub(r, d); q.lo |= 1; }
    }
    return soft_round_pack(f, P, neg, q, a.exp - b.exp - 66, !r.is_zero());
}

// -1 / 0 / 1 for an ordered pair, 2 when unordered (a NaN).
inline int soft_compare(const SoftFloat& x, const SoftFloat& y) {
    const SoftParams P = soft_params(x.fmt);
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    if (soft_is_nan(a) || soft_is_nan(b)) return 2;
    const bool az = a.cls == SoftClass::Zero, bz = b.cls == SoftClass::Zero;
    if (az && bz) return 0;
    // Order by sign, then magnitude (infinity above every finite value).
    auto mag_cmp = [](const SoftUnpacked& p, const SoftUnpacked& q) {
        auto rank = [](const SoftUnpacked& u) {
            return u.cls == SoftClass::Zero ? 0 : u.cls == SoftClass::Finite ? 1 : 2;
        };
        if (rank(p) != rank(q)) return rank(p) < rank(q) ? -1 : 1;
        if (p.cls != SoftClass::Finite) return 0;
        if (p.exp != q.exp) return p.exp < q.exp ? -1 : 1;
        if (p.sig != q.sig) return p.sig < q.sig ? -1 : 1;
        return 0;
    };
    const bool an = a.neg && !az, bn = b.neg && !bz;
    if (an != bn) return an ? -1 : 1;
    const int c = mag_cmp(a, b);
    return an ? -c : c;
}

inline SoftFloat soft_neg(SoftFloat x) {
    x.se = static_cast<std::uint16_t>(x.se ^ 0x8000);
    return x;
}

inline bool soft_is_zero(const SoftFloat& x) {
    return (x.se & 0x7fff) == 0 && x.sig == 0;
}

// ---- conversions ------------------------------------------------------------

// The integer `v` (signed reading iff `sgn`) rounded to format f.
inline SoftFloat soft_from_wide(::target::FloatFormat f, Wide v, bool sgn) {
    const SoftParams P = soft_params(f);
    const bool neg = sgn && v.is_negative();
    return soft_round_pack(f, P, neg, neg ? wide_neg(v) : v, 0, false);
}

// [conv.fpint]/1: truncated toward zero. False for NaN / infinity and for
// a value whose truncation does not fit 128 bits of that signedness.
inline bool soft_to_wide(const SoftFloat& x, bool sgn, Wide& out) {
    const SoftParams P = soft_params(x.fmt);
    const SoftUnpacked u = soft_unpack(x, P);
    if (u.cls == SoftClass::NaN || u.cls == SoftClass::Inf) return false;
    if (u.cls == SoftClass::Zero || u.exp < 0) { out = Wide{}; return true; }
    if (u.exp > 127) return false;
    Wide m = Wide::from_u64(u.sig);
    if (u.exp <= 63) m = wide_lshr(m, static_cast<unsigned>(63 - u.exp));
    else             m = wide_shl(m, static_cast<unsigned>(u.exp - 63));
    if (u.neg) {
        if (!sgn) {
            if (!m.is_zero()) return false;
            out = Wide{};
            return true;
        }
        const Wide lim = Wide::from_words(0, std::uint64_t{1} << 63);   // 2^127
        if (wide_ult(lim, m)) return false;
        out = wide_neg(m);
        return true;
    }
    if (sgn && m.is_negative()) return false;
    out = m;
    return true;
}

// Soft <-> another soft format (or the binary32 / binary64 encodings, as
// IEEE bits): through the unpacked value, rounded once.
inline SoftFloat soft_convert(const SoftFloat& x, ::target::FloatFormat to) {
    if (x.fmt == to) return x;
    const SoftParams Pf = soft_params(x.fmt), Pt = soft_params(to);
    return soft_from_unpacked(to, Pt, soft_unpack(x, Pf));
}
inline SoftFloat soft_from_ieee(::target::FloatFormat to, std::uint64_t bits,
                                const SoftParams& Psrc,
                                ::target::FloatFormat src) {
    const SoftFloat s = soft_from_ieee_bits(src, Psrc, bits);
    if (src == to) return s;
    return soft_from_unpacked(to, soft_params(to), soft_unpack(s, Psrc));
}
// x rounded to an IEEE format given by its own FloatFormat, as its bits.
inline std::uint64_t soft_to_ieee(const SoftFloat& x, ::target::FloatFormat to) {
    const SoftParams Pt = soft_params(to);
    const SoftFloat r = soft_from_unpacked(to, Pt,
                                           soft_unpack(x, soft_params(x.fmt)));
    return soft_ieee_bits(r, Pt);
}

// ---- text -> soft, exactly rounded -----------------------------------------
//
// A small arbitrary-precision unsigned integer (base 2^32 words, least
// significant first) — only what the decimal conversion needs.
struct SoftBig {
    std::vector<std::uint32_t> w;

    bool is_zero() const {
        for (std::uint32_t x : w) if (x) return false;
        return true;
    }
    void trim() { while (!w.empty() && w.back() == 0) w.pop_back(); }
    void mul_add(std::uint32_t m, std::uint32_t a) {
        std::uint64_t carry = a;
        for (std::uint32_t& x : w) {
            const std::uint64_t t = static_cast<std::uint64_t>(x) * m + carry;
            x = static_cast<std::uint32_t>(t);
            carry = t >> 32;
        }
        if (carry) w.push_back(static_cast<std::uint32_t>(carry));
    }
    std::int64_t bit_length() const {
        for (std::size_t i = w.size(); i-- > 0;)
            if (w[i]) return static_cast<std::int64_t>(i) * 32 + soft_msb64(w[i]) + 1;
        return 0;
    }
    bool bit(std::int64_t i) const {
        const std::size_t k = static_cast<std::size_t>(i / 32);
        return k < w.size() && ((w[k] >> (i % 32)) & 1);
    }
    void shl(std::int64_t n) {
        if (n <= 0) return;
        const std::size_t words = static_cast<std::size_t>(n / 32);
        const unsigned bits = static_cast<unsigned>(n % 32);
        std::vector<std::uint32_t> r(w.size() + words + 1, 0);
        for (std::size_t i = 0; i < w.size(); ++i) {
            const std::uint64_t v = static_cast<std::uint64_t>(w[i]) << bits;
            r[i + words] |= static_cast<std::uint32_t>(v);
            r[i + words + 1] |= static_cast<std::uint32_t>(v >> 32);
        }
        w.swap(r);
        trim();
    }
    // Compare with b shifted left by s bits.
    int cmp_shifted(const SoftBig& b, std::int64_t s) const {
        const std::int64_t la = bit_length(), lb = b.bit_length();
        const std::int64_t lbs = lb == 0 ? 0 : lb + s;
        if (la != lbs) return la < lbs ? -1 : 1;
        for (std::int64_t i = la - 1; i >= 0; --i) {
            const bool x = bit(i), y = i - s >= 0 && b.bit(i - s);
            if (x != y) return x ? 1 : -1;
        }
        return 0;
    }
    // *this -= b << s (requires *this >= b << s).
    void sub_shifted(const SoftBig& b, std::int64_t s) {
        SoftBig t = b;
        t.shl(s);
        std::int64_t borrow = 0;
        for (std::size_t i = 0; i < w.size(); ++i) {
            const std::int64_t bv = i < t.w.size() ? t.w[i] : 0;
            std::int64_t d = static_cast<std::int64_t>(w[i]) - bv - borrow;
            borrow = d < 0 ? 1 : 0;
            if (d < 0) d += (std::int64_t{1} << 32);
            w[i] = static_cast<std::uint32_t>(d);
        }
        trim();
    }
    // The top 128 bits as a Wide, the exponent of its last bit, and
    // whether any bit below was set.
    void top128(Wide& m, std::int64_t& e, bool& sticky) const {
        const std::int64_t L = bit_length();
        const std::int64_t lo = L > 128 ? L - 128 : 0;
        m = Wide{};
        for (std::int64_t i = L - 1; i >= lo; --i) {
            m = wide_shl(m, 1);
            if (bit(i)) m.lo |= 1;
        }
        e = lo;
        sticky = false;
        for (std::int64_t i = 0; i < lo && !sticky; ++i) sticky = bit(i);
    }
};

inline int soft_lower(char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

// The value of a floating-point SPELLING — a C++ literal body (digit
// separators allowed, no suffix) or a strtod subject sequence (an
// optional sign, `inf` / `infinity`, `nan` / `nan(…)`, decimal or `0x`
// hexadecimal) — correctly rounded to format f. False when `s` is not
// such a spelling in full. `flags` reports overflow / inexact / tiny (the
// caller's ERANGE).
inline bool soft_parse(std::string_view s, ::target::FloatFormat f,
                       SoftFloat& out, SoftFlags* flags = nullptr) {
    const SoftParams P = soft_params(f);
    std::size_t i = 0;
    bool neg = false;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }
    auto rest_is = [&](const char* w) {
        std::size_t k = 0;
        for (; w[k]; ++k)
            if (i + k >= s.size() || soft_lower(s[i + k]) != w[k]) return false;
        return i + k == s.size();
    };
    auto starts = [&](const char* w) {
        std::size_t k = 0;
        for (; w[k]; ++k)
            if (i + k >= s.size() || soft_lower(s[i + k]) != w[k]) return false;
        return true;
    };
    if (rest_is("inf") || rest_is("infinity")) {
        out = soft_inf(f, P, neg);
        if (flags) *flags = SoftFlags{};
        return true;
    }
    if (starts("nan")) {
        // `nan` / `nan(n-char-sequence)`: a quiet NaN, sign as spelled
        // (the payload of the n-char sequence is implementation-defined;
        // glibc's strtold ignores a non-numeric one — so do we).
        SoftFloat q = soft_inf(f, P, neg);
        q.sig |= (std::uint64_t{1} << (P.p - 2));
        out = q;
        if (flags) *flags = SoftFlags{};
        return true;
    }
    const bool hex = i + 1 < s.size() && s[i] == '0'
                     && (s[i + 1] == 'x' || s[i + 1] == 'X');
    if (hex) i += 2;
    // Significand digits.
    SoftBig D;
    std::int64_t frac_digits = 0, dropped = 0;
    bool seen_dot = false, any_digit = false;
    Wide hm;                 // hexadecimal: the first 30 digits
    int hdigits = 0;
    bool hsticky = false;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\'') continue;
        if (c == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        int dv = -1;
        if (c >= '0' && c <= '9') dv = c - '0';
        else if (hex && soft_lower(c) >= 'a' && soft_lower(c) <= 'f')
            dv = soft_lower(c) - 'a' + 10;
        if (dv < 0) break;
        any_digit = true;
        if (hex) {
            if (hdigits < 30) {
                hm = wide_add(wide_shl(hm, 4), Wide::from_u64(static_cast<std::uint64_t>(dv)));
                if (!hm.is_zero()) ++hdigits;
                if (seen_dot) ++frac_digits;
            } else {
                if (dv) hsticky = true;
                if (!seen_dot) ++dropped;
            }
        } else {
            D.mul_add(10, static_cast<std::uint32_t>(dv));
            if (seen_dot) ++frac_digits;
        }
    }
    if (!any_digit) return false;
    // Exponent.
    std::int64_t ex = 0;
    if (i < s.size() && ((!hex && (s[i] == 'e' || s[i] == 'E'))
                         || (hex && (s[i] == 'p' || s[i] == 'P')))) {
        ++i;
        bool eneg = false;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) { eneg = s[i] == '-'; ++i; }
        bool edig = false;
        for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
            edig = true;
            if (ex < 100000000) ex = ex * 10 + (s[i] - '0');
        }
        if (!edig) return false;
        if (eneg) ex = -ex;
    }
    if (i != s.size()) return false;
    SoftFlags fl;
    if (hex) {
        // value = hm * 16^(dropped - frac_digits) * 2^ex.
        const std::int64_t e2 = ex + 4 * (dropped - frac_digits);
        out = soft_round_pack(f, P, neg, hm, e2, hsticky, &fl);
        if (flags) *flags = fl;
        return true;
    }
    D.trim();
    if (D.is_zero()) {
        out = soft_zero(f, neg);
        if (flags) *flags = SoftFlags{};
        return true;
    }
    std::int64_t e10 = ex - frac_digits;
    // Out-of-range magnitudes need no bignum: 10^k with k beyond the
    // format's exponent range by a margin overflows / underflows.
    const std::int64_t digits =
        static_cast<std::int64_t>(D.bit_length() * 30103 / 100000) + 1;
    const std::int64_t max10 = static_cast<std::int64_t>(P.emax) * 30103 / 100000 + 2;
    const std::int64_t min10 =
        static_cast<std::int64_t>(P.emin - P.p) * 30103 / 100000 - 2;
    if (digits + e10 > max10 + 1) {
        out = soft_round_pack(f, P, neg, Wide::from_u64(1),
                              static_cast<std::int64_t>(P.emax) + 2, false, &fl);
        if (flags) *flags = fl;
        return true;
    }
    if (digits + e10 < min10 - 1) {
        out = soft_round_pack(f, P, neg, Wide{}, 0, true, &fl);
        if (flags) *flags = fl;
        return true;
    }
    Wide m;
    std::int64_t e2 = 0;
    bool sticky = false;
    if (e10 >= 0) {
        for (std::int64_t k = 0; k < e10; ++k) D.mul_add(10, 0);
        D.top128(m, e2, sticky);
    } else {
        SoftBig Q;
        Q.w.push_back(1);
        for (std::int64_t k = 0; k < -e10; ++k) Q.mul_add(10, 0);
        // D * 2^k / Q with k such that the quotient has 68 or 69 bits
        // (k < 0 for a digit string far longer than the exponent: then
        // the divisor is scaled instead).
        const std::int64_t k = 68 + Q.bit_length() - D.bit_length();
        if (k > 0) D.shl(k);
        else if (k < 0) Q.shl(-k);
        Wide q;
        for (std::int64_t b = 70; b >= 0; --b) {
            q = wide_shl(q, 1);
            if (D.cmp_shifted(Q, b) >= 0) {
                D.sub_shifted(Q, b);
                q.lo |= 1;
            }
        }
        m = q;
        e2 = -k;
        sticky = !D.is_zero();
    }
    out = soft_round_pack(f, P, neg, m, e2, sticky, &fl);
    if (flags) *flags = fl;
    return true;
}

}  // namespace ir
