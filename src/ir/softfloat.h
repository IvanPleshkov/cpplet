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
// An x87 value is therefore stored bit-for-bit as the hardware stores it.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ir/wide.h"
#include "target/target.h"

namespace ir {

// The engine's value of a soft format: `sig` the p-bit significand with
// its leading bit STORED (as x87 stores it; an IEEE format's leading bit
// is implied in its encoding — soft_ieee_wide / soft_from_ieee_wide),
// up to 126 bits (#2300 T6 S3: binary128's 113); `se` sign << 15 |
// biased exponent. 24 bytes: the executor's registers keep the 16-byte
// `SoftReg` of a format of at most 64 significand bits (soft_reg /
// soft_of_reg below).
struct SoftFloat {
    Wide sig;
    std::uint16_t se = 0;
    ::target::FloatFormat fmt = ::target::FloatFormat::X87DoubleExtended;
};

// The executor's REGISTER form of a soft value (ir::Payload's 16 bytes):
// a format of at most 64 significand digits (x87, binary16, bfloat16),
// the significand in one word. binary128's register form is #2300 T6 S4's.
struct SoftReg {
    std::uint64_t sig = 0;
    std::uint16_t se = 0;
    ::target::FloatFormat fmt = ::target::FloatFormat::X87DoubleExtended;
};
inline SoftFloat soft_of_reg(const SoftReg& r) {
    SoftFloat x;
    x.sig = Wide::from_u64(r.sig);
    x.se = r.se;
    x.fmt = r.fmt;
    return x;
}
inline SoftReg soft_reg(const SoftFloat& x) {
    // By the FORMAT, never by the value: a binary128 zero has a zero high
    // word too, and must not become a SoftReg (#2300 T6 S4).
    if (::target::format_params(x.fmt).mant_dig > 64 || x.sig.hi != 0)
        throw std::logic_error("soft float: a format of more than 64 significand digits"
                               " has no SoftReg register form (#2300 T6 S4)");
    SoftReg r;
    r.sig = x.sig.lo;
    r.se = x.se;
    r.fmt = x.fmt;
    return r;
}

// #2300 T6 S4 — the register form of an IEEE binary128 value: its 16-byte
// interchange encoding. The FORMAT is this alternative's identity — the
// payload's discriminant says "binary128" — never inferred from the
// encoding's width: another 128-bit format (IBM double-double, an x87
// value stored in 16 bytes) gets an alternative of its own. Every reader
// goes through soft_of_binary128, every writer through soft_binary128,
// which refuses any other format loudly.
struct SoftBinary128 {
    Wide bits;
};

inline bool operator==(const SoftFloat& a, const SoftFloat& b) {
    return a.sig.lo == b.sig.lo && a.sig.hi == b.sig.hi && a.se == b.se && a.fmt == b.fmt;
}

// The binary parameters of a format: p significand digits (leading bit
// included), emax, emin (the exponent of the smallest normal).
struct SoftParams {
    int p = 0;
    int emax = 0;
    int emin = 0;
    // The leading significand bit is STORED (x87) rather than implied by
    // the exponent (the IEEE interchange formats): derived from the
    // format's width (sign + exponent field + p bits, or p - 1). Such a
    // format has encodings no value has — unnormals, pseudo-zero,
    // pseudo-NaN, pseudo-infinity — which the hardware rejects as
    // invalid operands (`SoftClass::Invalid`), every one read as the
    // format's "real indefinite" (`soft_indefinite`).
    bool explicit_lead = false;
    // #2300 T6 S2 — the TARGET's NaN rules for this format
    // (`TargetInfo::nan_rules`): the sign of the default NaN and which NaN
    // operand survives. Unset in a layout-only `soft_params(f)`: an
    // operation that needs them throws (`soft_nan_rules`) rather than
    // guess. Never derived from the format: aarch64 and x86 compute the
    // same binary64 with different rules. A pointer, not a copy: the
    // parameters are built per operation, and the rules (a target's, or
    // the caller's for the call) outlive them.
    const ::target::NanRules* nan = nullptr;
};

inline int soft_bits_for(std::uint64_t v) {   // bit length
    int n = 0;
    while (v) { ++n; v >>= 1; }
    return n;
}

inline SoftParams soft_params(::target::FloatFormat f) {
    const ::target::FormatParams fp = ::target::format_params(f);
    SoftParams s;
    s.p = fp.mant_dig;
    s.emax = fp.max_exp - 1;
    s.emin = fp.min_exp - 1;
    const int ebits = soft_bits_for(static_cast<std::uint64_t>(2 * s.emax + 1));
    s.explicit_lead = ::target::format_width_bits(f) == 1 + ebits + s.p;
    return s;
}

// The parameters with the target's NaN rules for f — what every
// operation that can produce a NaN takes.
inline SoftParams soft_params(::target::FloatFormat f, const ::target::NanRules& nan) {
    SoftParams s = soft_params(f);
    s.nan = &nan;
    return s;
}
// (never from a temporary: the parameters keep a pointer to the rules)
SoftParams soft_params(::target::FloatFormat f, const ::target::NanRules&& nan) = delete;

// The NaN rules of P, or a loud internal error: a NaN-producing operation
// reached with layout-only parameters (a call site that forgot the
// target), never a silently chosen sign.
inline const ::target::NanRules& soft_nan_rules(const SoftParams& P) {
    if (!P.nan || !P.nan->set())
        throw std::logic_error("soft float: a NaN result without the target's NaN rules"
                               " (internal: soft_params(f) where soft_params(f, nan) was needed)");
    return *P.nan;
}

// A format the engine implements: binary, at most 126 significand digits
// (the 128-bit significand keeps a guard and a round bit), an exponent
// field of at most 15 bits. The formats of at most 64 digits run the
// 64-bit kernels; wider ones (binary128) compute through XF (T6 S3).
inline bool soft_supports(::target::FloatFormat f) {
    const SoftParams s = soft_params(f);
    return s.p > 1 && s.p <= 126 && s.emax > 0 && 2 * s.emax + 1 <= 0x7fff;
}

// ---- 128-bit significand helpers
inline Wide soft_bit(int k) { return wide_shl(Wide::from_u64(1), static_cast<unsigned>(k)); }
inline Wide soft_mask(int k) {    // the low k bits
    return k >= 128 ? Wide::from_words(~std::uint64_t{0}, ~std::uint64_t{0})
                    : wide_sub(soft_bit(k), Wide::from_u64(1));
}
inline bool soft_test(const Wide& w, int k) {
    return k < 64 ? ((w.lo >> k) & 1) != 0 : ((w.hi >> (k - 64)) & 1) != 0;
}

// ---- unpacked values -------------------------------------------------------

// Invalid: an encoding of an explicit-leading-bit format that is no
// value (an unnormal or pseudo-zero: a non-zero exponent with the leading
// bit clear; a pseudo-NaN / pseudo-infinity: the all-ones exponent with
// it clear). x87 treats it as an invalid operand: an arithmetic result is
// the real indefinite, a comparison is unordered.
enum class SoftClass : std::uint8_t { Zero, Finite, Inf, NaN, Invalid };

// Finite: value = (-1)^neg * sig * 2^(exp - 127), bit 127 of sig set
// (so `exp` is the exponent of the leading bit, and a format of at most
// 64 digits has its whole significand in `sig.hi`, `sig.lo` zero).
// NaN: `sig` = the NaN's significand left-aligned to bit 127 (leading bit
// set; bit 126 = quiet), the payload a conversion carries.
struct SoftUnpacked {
    bool neg = false;
    SoftClass cls = SoftClass::Zero;
    std::int64_t exp = 0;
    Wide sig;
};

inline int soft_msb64(std::uint64_t v) {   // index of the top set bit, -1 for 0
    int n = -1;
    while (v) { ++n; v >>= 1; }
    return n;
}

// The binary128 half of soft_unpack: the significand in both words.
inline SoftUnpacked soft_unpack_wide(const SoftFloat& x, const SoftParams& P) {
    SoftUnpacked u;
    u.neg = (x.se >> 15) != 0;
    const int E = x.se & 0x7fff;
    const int emask = 2 * P.emax + 1;
    const Wide frac = wide_and(x.sig, soft_mask(P.p - 1));
    const bool lead_bit = soft_test(x.sig, P.p - 1);
    if (P.explicit_lead && E != 0 && !lead_bit) {
        u.cls = SoftClass::Invalid;
        return u;
    }
    if (E == emask) {
        if (frac.is_zero()) {
            u.cls = SoftClass::Inf;
        } else {
            u.cls = SoftClass::NaN;
            u.sig = wide_or(wide_shl(x.sig, static_cast<unsigned>(128 - P.p)), soft_bit(127));
        }
        return u;
    }
    if (x.sig.is_zero()) {
        u.cls = SoftClass::Zero;
        return u;
    }
    // value = sig * 2^(base) with the leading bit's weight 2^(E - bias)
    // for a normal (E >= 1) and 2^emin for a subnormal (E == 0).
    const std::int64_t lead = E == 0 ? P.emin : (E - P.emax);
    const std::int64_t base = lead - (P.p - 1);
    const int msb = static_cast<int>(wide_bit_length(x.sig)) - 1;
    u.cls = SoftClass::Finite;
    u.sig = wide_shl(x.sig, static_cast<unsigned>(127 - msb));
    u.exp = base + msb;
    return u;
}

inline SoftUnpacked soft_unpack(const SoftFloat& x, const SoftParams& P) {
    SoftUnpacked u;
    u.neg = (x.se >> 15) != 0;
    const int E = x.se & 0x7fff;
    const int emask = 2 * P.emax + 1;
    if (P.p <= 64) {
        // Every format but binary128: the significand is sig.lo, and the
        // same steps in 64-bit words keep x87's cost what it was before
        // the significand widened (#2300 T6 S3, callgrind).
        const std::uint64_t s = x.sig.lo;
        const std::uint64_t fmask = (std::uint64_t{1} << (P.p - 1)) - 1;
        if (P.explicit_lead && E != 0 && !((s >> (P.p - 1)) & 1)) {
            u.cls = SoftClass::Invalid;
            return u;
        }
        if (E == emask) {
            if ((s & fmask) == 0) {
                u.cls = SoftClass::Inf;
            } else {
                u.cls = SoftClass::NaN;
                u.sig = Wide::from_words(0, (s << (64 - P.p)) | (std::uint64_t{1} << 63));
            }
            return u;
        }
        if (s == 0) {
            u.cls = SoftClass::Zero;
            return u;
        }
        const int msb = soft_msb64(s);
        u.cls = SoftClass::Finite;
        u.sig = Wide::from_words(0, s << (63 - msb));
        u.exp = (E == 0 ? P.emin : (E - P.emax)) - (P.p - 1) + msb;
        return u;
    }
    return soft_unpack_wide(x, P);
}

// The infinity / zero / default NaN of a format.
inline SoftFloat soft_inf(::target::FloatFormat f, const SoftParams& P,
                          bool neg) {
    SoftFloat r;
    r.fmt = f;
    r.se = static_cast<std::uint16_t>((neg ? 0x8000 : 0) | (2 * P.emax + 1));
    r.sig = soft_bit(P.p - 1);
    return r;
}
inline SoftFloat soft_zero(::target::FloatFormat f, bool neg) {
    SoftFloat r;
    r.fmt = f;
    r.se = neg ? 0x8000 : 0;
    return r;
}
// The NaN an invalid operation produces (`inf - inf`, `0 * inf`,
// `0 / 0`): quiet, with the sign and the payload the TARGET gives it —
// x86's "real indefinite" is negative, aarch64's default NaN positive; its
// binary128 one (libgcc soft-fp) has every fraction bit set.
inline SoftFloat soft_default_nan(::target::FloatFormat f,
                                  const SoftParams& P) {
    const ::target::NanRules& rules = soft_nan_rules(P);
    SoftFloat r = soft_inf(f, P, ::target::nan_fact(rules.default_negative, "default_negative"));
    if (::target::nan_fact(rules.default_payload_all_ones, "default_payload_all_ones")) {
        // Every fraction bit below the leading (explicit or implied) one.
        Wide all = Wide::from_u64(0);
        for (int i = 0; i < P.p - 1; ++i) all = wide_or(all, soft_bit(i));
        r.sig = wide_or(r.sig, all);
    } else {
        r.sig = wide_or(r.sig, soft_bit(P.p - 2));
    }
    return r;
}
// glibc's `NAN` constant in format f: positive, quiet, no payload — what
// its wrappers return for some domain errors instead of generating the
// default NaN (`NanRules::libm_*_nan_generated`).
inline SoftFloat soft_glibc_nan_constant(::target::FloatFormat f, const SoftParams& P) {
    SoftFloat r = soft_inf(f, P, false);
    r.sig = wide_or(r.sig, soft_bit(P.p - 2));
    return r;
}
// The value an INVALID encoding of an explicit-leading-bit format reads
// as (an unnormal, pseudo-zero, pseudo-NaN, pseudo-infinity): the x87
// "real indefinite" — negative, quiet, no payload. A property of the
// format (only x87 has such encodings), so conversions need no rules.
inline SoftFloat soft_indefinite(::target::FloatFormat f, const SoftParams& P) {
    SoftFloat r = soft_inf(f, P, true);
    r.sig = wide_or(r.sig, soft_bit(P.p - 2));
    return r;
}
// A NaN of format f carrying `u`'s payload, made quiet.
inline SoftFloat soft_pack_nan(::target::FloatFormat f, const SoftParams& P,
                               const SoftUnpacked& u) {
    SoftFloat r = soft_inf(f, P, u.neg);
    const Wide frac = wide_lshr(wide_shl(u.sig, 1), static_cast<unsigned>(128 - (P.p - 1)));
    r.sig = wide_or(wide_or(r.sig, frac), soft_bit(P.p - 2));    // quiet
    return r;
}

// #2574 — the NaN GCC folds `__builtin_nan*(s)` / `__builtin_nans*(s)` to,
// in format f (gcc/real.cc `real_nan` + the format's encoder): positive;
// `s` read like strtol — leading white space and one sign skipped, `0x`
// hexadecimal, a leading `0` octal, else decimal — and the WHOLE string
// must be that number (empty: 0); the value modulo 2^(p-1) is the fraction
// (the bit at the leading digit's place is cleared); the quiet bit (the
// fraction's top) is then forced on for `nan` and off for `nans`, and a
// signaling NaN whose fraction is left zero gets the bit below the quiet
// one (an all-zero fraction would be an infinity). An explicit-leading-bit
// format (x87) has its integer bit set. A string GCC cannot read is not
// folded: the call reaches the C library, whose `nan(s)` is a quiet NaN
// with no payload — that value, and the signaling one for `nans`.
inline bool soft_gcc_nan_payload(std::string_view s, Wide& out) {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || (s[i] >= '\t' && s[i] <= '\r'))) ++i;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
    unsigned base = 10;
    if (i < s.size() && s[i] == '0') {
        ++i;
        if (i < s.size() && (s[i] == 'x' || s[i] == 'X')) { base = 16; ++i; }
        else base = 8;
    }
    Wide v = Wide::from_u64(0);
    for (; i < s.size(); ++i) {
        const char c = s[i];
        unsigned d = 99;
        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
        if (d >= base) return false;
        // modulo 2^128: every format keeps fewer low bits than that
        v = wide_add(wide_mul(v, Wide::from_u64(base)), Wide::from_u64(d));
    }
    out = v;
    return true;
}
inline SoftFloat soft_builtin_nan(::target::FloatFormat f, std::string_view s,
                                  bool signaling) {
    const SoftParams P = soft_params(f);
    Wide payload = Wide::from_u64(0);
    if (!soft_gcc_nan_payload(s, payload)) payload = Wide::from_u64(0);
    Wide frac = wide_and(payload, soft_mask(P.p - 1));
    if (signaling) {
        frac = wide_and(frac, wide_not(soft_bit(P.p - 2)));
        if (frac.is_zero()) frac = soft_bit(P.p - 3);
    } else {
        frac = wide_or(frac, soft_bit(P.p - 2));
    }
    SoftFloat r = soft_inf(f, P, false);   // exponent all ones, leading bit
    r.sig = wide_or(r.sig, frac);
    return r;
}
// The SPELLING a folded `__builtin_nan*` / `__builtin_nans*` constant
// carries as its value's source (a FloatLit's `float_spelling`, its IR
// FloatConst's `text`), the way a decimal literal carries its digits:
// `__builtin_nan(<s>)` / `__builtin_nans(<s>)`, `<s>` the argument
// string verbatim. No literal spelling starts with `_`. False for any
// other text.
inline bool soft_builtin_nan_spelling(std::string_view t, bool& signaling,
                                      std::string_view& payload) {
    constexpr std::string_view kQuiet = "__builtin_nan(";
    constexpr std::string_view kSignaling = "__builtin_nans(";
    if (t.empty() || t.back() != ')') return false;
    for (const std::string_view head : {kSignaling, kQuiet}) {
        if (t.size() > head.size() && t.substr(0, head.size()) == head) {
            signaling = head == kSignaling;
            payload = t.substr(head.size(), t.size() - head.size() - 1);
            return true;
        }
    }
    return false;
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
    const bool normal = soft_test(q, P.p - 1);
    if (!normal) {
        fl.tiny = true;
        r.se = static_cast<std::uint16_t>(neg ? 0x8000 : 0);
        r.sig = q;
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
    r.sig = q;
    if (flags) *flags = fl;
    return r;
}

// An unpacked finite value re-rounded to format f.
inline SoftFloat soft_from_unpacked(::target::FloatFormat f,
                                    const SoftParams& P,
                                    const SoftUnpacked& u,
                                    SoftFlags* flags = nullptr) {
    switch (u.cls) {
        case SoftClass::Invalid: return soft_indefinite(f, P);
        case SoftClass::Zero: return soft_zero(f, u.neg);
        case SoftClass::Inf:  return soft_inf(f, P, u.neg);
        case SoftClass::NaN:  return soft_pack_nan(f, P, u);
        case SoftClass::Finite: break;
    }
    return soft_round_pack(f, P, u.neg, u.sig, u.exp - 127, false, flags);
}

// ---- the IEEE interchange formats as bits ----------------------------------

// Bits of an IEEE format value given as p / emax (the leading bit
// hidden): binary16 / bfloat16 / binary32 / binary64 / binary128 storage.
inline Wide soft_ieee_wide(const SoftFloat& x, const SoftParams& P) {
    const std::uint64_t E = x.se & 0x7fff;
    const int ebits = soft_msb64(static_cast<std::uint64_t>(2 * P.emax + 1)) + 1;
    const std::uint64_t sign = (x.se >> 15) & 1;
    Wide r = wide_and(x.sig, soft_mask(P.p - 1));
    r = wide_or(r, wide_shl(Wide::from_u64(E), static_cast<unsigned>(P.p - 1)));
    return wide_or(r, wide_shl(Wide::from_u64(sign), static_cast<unsigned>(ebits + P.p - 1)));
}
inline SoftFloat soft_from_ieee_wide(::target::FloatFormat f,
                                     const SoftParams& P, const Wide& b) {
    const int ebits = soft_msb64(static_cast<std::uint64_t>(2 * P.emax + 1)) + 1;
    SoftFloat r;
    r.fmt = f;
    const std::uint64_t E = wide_lshr(b, static_cast<unsigned>(P.p - 1)).lo
                            & ((std::uint64_t{1} << ebits) - 1);
    const std::uint64_t sign = wide_lshr(b, static_cast<unsigned>(ebits + P.p - 1)).lo & 1;
    r.se = static_cast<std::uint16_t>((sign << 15) | E);
    r.sig = wide_and(b, soft_mask(P.p - 1));
    if (E != 0) r.sig = wide_or(r.sig, soft_bit(P.p - 1));
    return r;
}
// The same for a format of at most 64 bits (binary16 … binary64).
inline std::uint64_t soft_ieee_bits(const SoftFloat& x, const SoftParams& P) {
    return soft_ieee_wide(x, P).lo;
}
inline SoftFloat soft_from_ieee_bits(::target::FloatFormat f,
                                     const SoftParams& P, std::uint64_t b) {
    return soft_from_ieee_wide(f, P, Wide::from_u64(b));
}
// The binary128 register form (SoftBinary128, above) <-> the engine's
// value. A value of any other format refuses: the alternative names
// binary128, and nothing else may be stored in it.
inline SoftBinary128 soft_binary128(const SoftFloat& x) {
    if (x.fmt != ::target::FloatFormat::IEEEQuad)
        throw std::logic_error("soft float: only an IEEE binary128 value has the"
                               " SoftBinary128 register form (#2300 T6 S4)");
    SoftBinary128 r;
    r.bits = soft_ieee_wide(x, soft_params(x.fmt));
    return r;
}
inline SoftFloat soft_of_binary128(const SoftBinary128& r) {
    return soft_from_ieee_wide(::target::FloatFormat::IEEEQuad,
                               soft_params(::target::FloatFormat::IEEEQuad), r.bits);
}
// The x87 80-bit encoding IS the storage: sig, then se.
inline Wide soft_x87_bits(const SoftFloat& x) {
    return Wide::from_words(x.sig.lo, x.se);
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

// #2300 T6 S3 — the finite core of `+ - * /` for a format of more than 64
// significand digits (binary128): through XF (ir/softtrans.h), whose
// sums and products are exact within 256 bits and whose quotient keeps
// its sticky bit, rounded once by soft_round_pack. The special values
// (NaN, infinity, zero) are the callers' — the same code for every
// format. `op` is '+' (b already carries a subtraction's sign), '*', '/';
// a and b are finite. Defined in softtrans.cpp.
struct SoftUnpacked;
SoftFloat soft_wide_arith(char op, ::target::FloatFormat f, const SoftParams& P,
                          const SoftUnpacked& a, const SoftUnpacked& b);

inline bool soft_is_nan(const SoftUnpacked& u) { return u.cls == SoftClass::NaN; }
inline bool soft_nan_or_invalid(const SoftUnpacked& u) {
    return u.cls == SoftClass::NaN || u.cls == SoftClass::Invalid;
}
inline bool soft_is_quiet(const SoftUnpacked& u) {   // a NaN's quiet bit
    return soft_test(u.sig, 126);
}

// The result of an operation with a NaN or invalid operand (`a` the
// FIRST source operand, before any sign change of a subtrahend: the
// hardware never flips a NaN's sign), by the target's rule
// (`target::NanPropagation`):
//   X87 (Intel SDM vol. 1, table 4-7, measured): an invalid encoding ->
//   the default NaN; one NaN -> it, quieted; an SNaN and a QNaN -> the
//   QNaN; two of the same kind -> the larger significand, quieted, and of
//   two equal significands the positive one.
//   FirstNaN (SSE): the first operand if it is a NaN, else the second.
//   SignalingFirst (AArch64): the first signalling NaN, else the first
//   quiet one.
//   SoftFp (x86's libgcc soft-fp, binary128 — `_FP_CHOOSENAN`): as X87,
//   but of two equal significands the operation decides: `+` and `*` the
//   first, `-` and `/` the second (measured, tools/quad-oracle.sh).
// `op` is the operation ('+', '-', '*', '/'); only SoftFp reads it.
// (the rule over the operands in the order the unit sees them)
inline SoftFloat soft_propagate_nan_in_order(::target::FloatFormat f, const SoftParams& P,
                                             const SoftUnpacked& a,
                                             const SoftUnpacked& b, char op) {
    if (a.cls == SoftClass::Invalid || b.cls == SoftClass::Invalid)
        return soft_default_nan(f, P);
    switch (soft_nan_rules(P).propagation) {
    case ::target::NanPropagation::FirstNaN:
        return soft_pack_nan(f, P, soft_is_nan(a) ? a : b);
    case ::target::NanPropagation::SignalingFirst: {
        const bool sa = soft_is_nan(a) && !soft_is_quiet(a);
        const bool sb = soft_is_nan(b) && !soft_is_quiet(b);
        if (sa) return soft_pack_nan(f, P, a);
        if (sb) return soft_pack_nan(f, P, b);
        return soft_pack_nan(f, P, soft_is_nan(a) ? a : b);
    }
    case ::target::NanPropagation::X87:
    case ::target::NanPropagation::SoftFp:
        break;
    case ::target::NanPropagation::Unset:
        throw std::logic_error("soft float: unset NaN propagation rule");
    }
    if (soft_is_nan(a) && soft_is_nan(b)) {
        if (soft_is_quiet(a) != soft_is_quiet(b))
            return soft_pack_nan(f, P, soft_is_quiet(a) ? a : b);
        const Wide ma = wide_and(a.sig, wide_not(soft_bit(126)));
        const Wide mb = wide_and(b.sig, wide_not(soft_bit(126)));
        if (ma != mb) return soft_pack_nan(f, P, wide_ult(mb, ma) ? a : b);
        if (soft_nan_rules(P).propagation == ::target::NanPropagation::SoftFp)
            return soft_pack_nan(f, P, (op == '+' || op == '*') ? a : b);
        return soft_pack_nan(f, P, a.neg ? b : a);
    }
    return soft_pack_nan(f, P, soft_is_nan(a) ? a : b);
}
inline SoftFloat soft_propagate_nan(::target::FloatFormat f, const SoftParams& P,
                                    const SoftUnpacked& a,
                                    const SoftUnpacked& b, char op = '+') {
    // the target's operand order for a commutative operator
    // (`NanRules::commutative_operands_swapped`: x86_64 g++'s `_Float16`)
    if ((op == '+' || op == '*')
        && ::target::nan_fact(soft_nan_rules(P).commutative_operands_swapped,
                              "commutative_operands_swapped"))
        return soft_propagate_nan_in_order(f, P, b, a, op);
    return soft_propagate_nan_in_order(f, P, a, b, op);
}

// a + b (sub flips b's sign).
inline SoftFloat soft_add(::target::FloatFormat f, const ::target::NanRules& nan,
                          const SoftFloat& x, const SoftFloat& y, bool sub) {
    const SoftParams P = soft_params(f, nan);
    SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    if (soft_nan_or_invalid(a) || soft_nan_or_invalid(b))
        return soft_propagate_nan(f, P, a, b, sub ? '-' : '+');
    if (sub) b.neg = !b.neg;
    if (a.cls == SoftClass::Inf || b.cls == SoftClass::Inf) {
        if (a.cls == SoftClass::Inf && b.cls == SoftClass::Inf && a.neg != b.neg)
            return soft_default_nan(f, P);
        return soft_inf(f, P, a.cls == SoftClass::Inf ? a.neg : b.neg);
    }
    if (a.cls == SoftClass::Zero && b.cls == SoftClass::Zero)
        return soft_zero(f, a.neg && b.neg);   // -0 only for -0 + -0
    if (a.cls == SoftClass::Zero) return soft_from_unpacked(f, P, b);
    if (b.cls == SoftClass::Zero) return soft_from_unpacked(f, P, a);
    if (P.p > 64) return soft_wide_arith('+', f, P, a, b);
    if (a.exp < b.exp || (a.exp == b.exp && wide_ult(a.sig, b.sig))) {
        const SoftUnpacked t = a; a = b; b = t;
    }
    // |a| >= |b|. Each significand (64 digits at most: `sig.hi`) at bits
    // 126..63 (63 guard bits below, a carry bit above); b shifted by the
    // exponent difference, whatever falls off jammed into bit 0 — below
    // every rounding position of a 64-bit significand, so the jam rounds
    // exactly as the lost bits.
    const Wide A = wide_shl(Wide::from_u64(a.sig.hi), 63);
    Wide B = wide_shl(Wide::from_u64(b.sig.hi), 63);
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

inline SoftFloat soft_mul(::target::FloatFormat f, const ::target::NanRules& nan,
                          const SoftFloat& x, const SoftFloat& y) {
    const SoftParams P = soft_params(f, nan);
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    const bool neg = a.neg != b.neg;
    if (soft_nan_or_invalid(a) || soft_nan_or_invalid(b))
        return soft_propagate_nan(f, P, a, b, '*');
    if (a.cls == SoftClass::Inf || b.cls == SoftClass::Inf) {
        if (a.cls == SoftClass::Zero || b.cls == SoftClass::Zero)
            return soft_default_nan(f, P);
        return soft_inf(f, P, neg);
    }
    if (a.cls == SoftClass::Zero || b.cls == SoftClass::Zero)
        return soft_zero(f, neg);
    if (P.p > 64) return soft_wide_arith('*', f, P, a, b);
    const Wide m = wide_mul_u64(a.sig.hi, b.sig.hi);
    return soft_round_pack(f, P, neg, m, (a.exp - 63) + (b.exp - 63), false);
}

// a / b; the caller has refused b == 0 if it traps on it.
inline SoftFloat soft_div(::target::FloatFormat f, const ::target::NanRules& nan,
                          const SoftFloat& x, const SoftFloat& y) {
    const SoftParams P = soft_params(f, nan);
    const SoftUnpacked a = soft_unpack(x, P), b = soft_unpack(y, P);
    const bool neg = a.neg != b.neg;
    if (soft_nan_or_invalid(a) || soft_nan_or_invalid(b))
        return soft_propagate_nan(f, P, a, b, '/');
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
    if (P.p > 64) return soft_wide_arith('/', f, P, a, b);
    // q = floor(a.sig * 2^66 / b.sig): 66 or 67 bits, enough for a 64-bit
    // significand plus its guard bit; the remainder is the sticky bit.
    Wide r = Wide::from_u64(a.sig.hi);
    const Wide d = Wide::from_u64(b.sig.hi);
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
    if (soft_nan_or_invalid(a) || soft_nan_or_invalid(b)) return 2;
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
        if (p.sig != q.sig) return wide_ult(p.sig, q.sig) ? -1 : 1;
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
    return (x.se & 0x7fff) == 0 && x.sig.is_zero();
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
    if (u.cls == SoftClass::NaN || u.cls == SoftClass::Inf
        || u.cls == SoftClass::Invalid) return false;
    if (u.cls == SoftClass::Zero || u.exp < 0) { out = Wide{}; return true; }
    if (u.exp > 127) return false;
    const Wide m = wide_lshr(u.sig, static_cast<unsigned>(127 - u.exp));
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
// #2300 T6 S4 — how a conversion READS a source with an explicit leading
// bit (x87's J). Not a fact of the format but of the operation the target
// emits for that conversion, so every conversion of such a source names
// its reading (the target says which: TargetInfo::x87_conversion_reading):
//   Unit     the x87 unit's (FLD / FSTP: x87 -> binary32 / binary64): J
//            must agree with the exponent; an unnormal, a pseudo-NaN or
//            pseudo-infinity is an invalid operand (the real indefinite),
//            and a pseudo-denormal (E 0, J 1) counts its J.
//   IgnoreJ  libgcc soft-fp's (__extendxftf2, __truncxfhf2,
//            __truncxfbf2: x87 -> binary128 / binary16 / bfloat16 on x86):
//            J is ignored and the value read from the exponent and the
//            63-bit fraction as an IEEE format's — an unnormal is a normal,
//            a pseudo-denormal a denormal of its fraction alone, a
//            pseudo-infinity an infinity, a pseudo-NaN a NaN (measured,
//            every class).
using X87Reading = ::target::X87Reading;

// The canonical encoding an x87 value reads as under IgnoreJ.
inline SoftFloat soft_x87_ignoring_j(const SoftFloat& x) {
    SoftFloat c = x;
    const unsigned E = x.se & 0x7fff;
    const std::uint64_t frac = x.sig.lo & ~(std::uint64_t{1} << 63);
    const std::uint64_t J = std::uint64_t{1} << 63;
    c.sig = Wide::from_u64(E == 0 ? frac : (J | frac));
    return c;
}
inline SoftFloat soft_read_source(const SoftFloat& x, X87Reading r) {
    if (!soft_params(x.fmt).explicit_lead) return x;
    if (r == X87Reading::Unset)
        throw std::logic_error("soft float: an x87 conversion's reading is unset (a description"
                               " bug: TargetInfo::x87_conversion_reading)");
    return r == X87Reading::IgnoreJ ? soft_x87_ignoring_j(x) : x;
}
// An IEEE source has one reading; an explicit-leading-bit source must
// name its own (the three-argument forms), or this refuses: a conversion
// that forgot whose operation it models is loud, never the unit's by
// default.
inline void soft_require_ieee_source(const SoftFloat& x) {
    if (soft_params(x.fmt).explicit_lead)
        throw std::logic_error("soft float: a conversion of an x87 value must name its"
                               " reading (X87Reading, #2300 T6 S4)");
}
inline SoftFloat soft_convert(const SoftFloat& x, ::target::FloatFormat to, X87Reading r) {
    if (x.fmt == to) return x;
    const SoftFloat s = soft_read_source(x, r);
    const SoftParams Pf = soft_params(s.fmt), Pt = soft_params(to);
    return soft_from_unpacked(to, Pt, soft_unpack(s, Pf));
}
inline SoftFloat soft_convert(const SoftFloat& x, ::target::FloatFormat to) {
    if (x.fmt != to) soft_require_ieee_source(x);
    return soft_convert(x, to, X87Reading::Unit);
}
inline SoftFloat soft_from_ieee(::target::FloatFormat to, std::uint64_t bits,
                                const SoftParams& Psrc,
                                ::target::FloatFormat src) {
    const SoftFloat s = soft_from_ieee_bits(src, Psrc, bits);
    if (src == to) return s;
    return soft_from_unpacked(to, soft_params(to), soft_unpack(s, Psrc));
}
// x rounded to an IEEE format of at most 64 bits given by its own
// FloatFormat, as its bits (binary128's are a Wide: soft_ieee_wide).
inline std::uint64_t soft_to_ieee(const SoftFloat& x, ::target::FloatFormat to, X87Reading r) {
    if (::target::format_width_bits(to) > 64)
        throw std::logic_error("soft_to_ieee: a format wider than 64 bits has no 64-bit encoding");
    // The same format: the encoding itself — a signalling NaN stays
    // signalling (#2300 T6 S2: `copysign` / `fabs` of an SNaN are bit
    // operations, [c.math]/IEEE 754 5.5.1).
    if (x.fmt == to) return soft_ieee_bits(x, soft_params(to));
    const SoftParams Pt = soft_params(to);
    const SoftFloat s = soft_read_source(x, r);
    const SoftFloat out = soft_from_unpacked(to, Pt, soft_unpack(s, soft_params(s.fmt)));
    return soft_ieee_bits(out, Pt);
}
inline std::uint64_t soft_to_ieee(const SoftFloat& x, ::target::FloatFormat to) {
    if (x.fmt != to) soft_require_ieee_source(x);
    return soft_to_ieee(x, to, X87Reading::Unit);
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
        // Exactly `nan` or `nan(n-char-sequence)` (C 7.24.1.5/3, the
        // sequence [A-Za-z0-9_]*): a quiet NaN, sign as spelled. The
        // payload is glibc's: the sequence read as strtoull(seq, 0)
        // (0x / 0 prefixes, saturating) when the WHOLE sequence is that
        // number, else 0; it is OR'ed into the significand below the
        // quiet bit's field (masked to the format's p - 1 fraction bits).
        std::size_t k = i + 3;
        std::uint64_t payload = 0;
        if (k != s.size()) {
            if (s[k] != '(' || s.back() != ')') return false;
            const std::string_view seq = s.substr(k + 1, s.size() - k - 2);
            for (char c : seq) {
                const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')
                                || (c >= 'A' && c <= 'Z') || c == '_';
                if (!ok) return false;
            }
            unsigned base = 10;
            std::size_t j = 0;
            if (seq.size() >= 2 && seq[0] == '0' && (seq[1] == 'x' || seq[1] == 'X')) {
                base = 16;
                j = 2;
            } else if (!seq.empty() && seq[0] == '0') {
                base = 8;
            }
            bool all = j < seq.size() || base == 8;
            bool sat = false;
            std::uint64_t v = 0;
            for (; j < seq.size(); ++j) {
                const int c = soft_lower(seq[j]);
                unsigned d = 99;
                if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
                else if (c >= 'a' && c <= 'z') d = static_cast<unsigned>(c - 'a' + 10);
                if (d >= base) { all = false; break; }
                const Wide t = wide_add(wide_mul(Wide::from_u64(v), Wide::from_u64(base)),
                                        Wide::from_u64(d));
                if (!t.fits_u64()) sat = true;
                v = t.lo;
            }
            if (all) payload = sat ? ~std::uint64_t{0} : v;
        }
        SoftFloat q = soft_inf(f, P, neg);
        q.sig = wide_or(q.sig, soft_bit(P.p - 2));
        q.sig = wide_or(q.sig, wide_and(Wide::from_u64(payload), soft_mask(P.p - 1)));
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
        // D * 2^k / Q with k such that the quotient has nb or nb + 1
        // bits — p plus guard digits, 68 at least (k < 0 for a digit
        // string far longer than the exponent: then the divisor is
        // scaled instead).
        const std::int64_t nb = P.p + 4 > 68 ? P.p + 4 : 68;
        const std::int64_t k = nb + Q.bit_length() - D.bit_length();
        if (k > 0) D.shl(k);
        else if (k < 0) Q.shl(-k);
        Wide q;
        for (std::int64_t b = nb + 2; b >= 0; --b) {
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

// The value of a CONSTANT's spelling in format f (the format of the
// constant's own type): a literal body (`soft_parse`) or a folded builtin
// NaN (`soft_builtin_nan_spelling`, #2574) — the one reader the front
// end's literal identity and the executor's constants share.
inline bool soft_parse_constant(std::string_view s, ::target::FloatFormat f,
                                SoftFloat& out) {
    bool signaling = false;
    std::string_view payload;
    if (soft_builtin_nan_spelling(s, signaling, payload)) {
        out = soft_builtin_nan(f, payload, signaling);
        return true;
    }
    return soft_parse(s, f, out);
}


// ---- soft -> text, exactly ------------------------------------------------
//
// #2300 T5 review B1 — the decimal and hexadecimal spellings of a value,
// from its EXACT binary value (every binary fraction has a finite decimal
// expansion), rounded once, ties to even: printf's %e / %f / %g / %a and
// the shortest round-trip forms of to_chars. Never through binary64.

// The exact value as decimal: digits d1 d2 ... dn (no leading or
// trailing zeros) with value d1.d2...dn * 10^x. Empty digits = zero.
struct SoftDecimal {
    std::string dig;
    std::int64_t x = 0;
};

// q = b / d, returning the remainder (d < 2^32).
inline std::uint32_t soft_big_divmod_small(SoftBig& b, std::uint32_t d) {
    std::uint64_t rem = 0;
    for (std::size_t i = b.w.size(); i-- > 0;) {
        const std::uint64_t cur = (rem << 32) | b.w[i];
        b.w[i] = static_cast<std::uint32_t>(cur / d);
        rem = cur % d;
    }
    b.trim();
    return static_cast<std::uint32_t>(rem);
}

inline std::string soft_big_to_decimal(SoftBig b) {
    std::string out;
    if (b.is_zero()) return "0";
    std::vector<std::uint32_t> chunks;
    while (!b.is_zero()) chunks.push_back(soft_big_divmod_small(b, 1000000000u));
    out = std::to_string(chunks.back());
    for (std::size_t i = chunks.size() - 1; i-- > 0;) {
        std::string c = std::to_string(chunks[i]);
        out += std::string(9 - c.size(), '0') + c;
    }
    return out;
}

// |x| of a finite value as exact decimal.
inline SoftDecimal soft_exact_decimal(const SoftUnpacked& u) {
    SoftDecimal d;
    if (u.cls != SoftClass::Finite) return d;
    Wide sig = u.sig;
    std::int64_t e = u.exp - 127;        // value = sig * 2^e
    while ((sig.lo & 1) == 0) { sig = wide_lshr(sig, 1); ++e; }
    SoftBig n;
    n.w.push_back(static_cast<std::uint32_t>(sig.lo));
    n.w.push_back(static_cast<std::uint32_t>(sig.lo >> 32));
    n.w.push_back(static_cast<std::uint32_t>(sig.hi));
    n.w.push_back(static_cast<std::uint32_t>(sig.hi >> 32));
    n.trim();
    std::int64_t x10 = 0;
    if (e >= 0) {
        n.shl(e);
    } else {
        for (std::int64_t k = 0; k < -e; ++k) n.mul_add(5, 0);   // sig * 5^-e
        x10 = e;                                                  // * 10^e
    }
    std::string s = soft_big_to_decimal(n);
    // value = s * 10^x10 ; normalise to d1.d2... * 10^x
    std::size_t end = s.size();
    while (end > 1 && s[end - 1] == '0') --end;
    d.x = x10 + static_cast<std::int64_t>(s.size()) - 1;
    d.dig = s.substr(0, end);
    return d;
}

// `d` rounded to keep `pos` digits (pos may be <= 0: a value below the
// rounding position), ties to even. The result keeps the d1.d2... form.
inline SoftDecimal soft_decimal_round(const SoftDecimal& d, std::int64_t pos) {
    if (d.dig.empty() || pos >= static_cast<std::int64_t>(d.dig.size())) return d;
    SoftDecimal r;
    if (pos < 0) return r;                       // below half the unit: 0
    std::string kept = d.dig.substr(0, static_cast<std::size_t>(pos));
    const std::string rest = d.dig.substr(static_cast<std::size_t>(pos));
    bool up;
    if (rest[0] > '5') up = true;
    else if (rest[0] < '5') up = false;
    else if (rest.size() > 1) up = true;         // 5 then something nonzero
    else up = !kept.empty() && ((kept.back() - '0') & 1);   // a tie: to even
    r.x = d.x;
    if (up) {
        std::int64_t i = static_cast<std::int64_t>(kept.size()) - 1;
        while (i >= 0 && kept[static_cast<std::size_t>(i)] == '9') {
            kept[static_cast<std::size_t>(i)] = '0';
            --i;
        }
        if (i < 0) {
            kept.insert(kept.begin(), '1');
            r.x += 1;
            kept.pop_back();
            if (pos == 0) kept = "1";
        } else {
            kept[static_cast<std::size_t>(i)] =
                static_cast<char>(kept[static_cast<std::size_t>(i)] + 1);
        }
        if (kept.empty()) kept = "1";
    }
    while (!kept.empty() && kept.back() == '0') kept.pop_back();
    r.dig = kept;
    if (r.dig.empty()) r.x = 0;
    return r;
}
inline SoftDecimal soft_round_sig(const SoftDecimal& d, std::int64_t n) {
    return soft_decimal_round(d, n);
}
inline SoftDecimal soft_round_frac(const SoftDecimal& d, std::int64_t k) {
    return soft_decimal_round(d, d.x + 1 + k);
}

inline std::string soft_e_text(const SoftDecimal& d, std::int64_t frac,
                               bool alt, bool upper) {
    std::string s;
    s += d.dig.empty() ? '0' : d.dig[0];
    if (frac > 0 || alt) s += '.';
    for (std::int64_t i = 1; i <= frac; ++i)
        s += i < static_cast<std::int64_t>(d.dig.size())
                 ? d.dig[static_cast<std::size_t>(i)] : '0';
    s += upper ? 'E' : 'e';
    std::int64_t x = d.dig.empty() ? 0 : d.x;
    s += x < 0 ? '-' : '+';
    if (x < 0) x = -x;
    std::string xs = std::to_string(x);
    if (xs.size() < 2) xs = "0" + xs;
    return s + xs;
}
inline std::string soft_f_text(const SoftDecimal& d, std::int64_t frac, bool alt) {
    std::string s;
    auto digit = [&](std::int64_t power) -> char {   // the digit of 10^power
        if (d.dig.empty()) return '0';
        const std::int64_t i = d.x - power;
        return (i >= 0 && i < static_cast<std::int64_t>(d.dig.size()))
                   ? d.dig[static_cast<std::size_t>(i)] : '0';
    };
    const std::int64_t top = (d.dig.empty() || d.x < 0) ? 0 : d.x;
    for (std::int64_t p = top; p >= 0; --p) s += digit(p);
    if (frac > 0 || alt) s += '.';
    for (std::int64_t j = 1; j <= frac; ++j) s += digit(-j);
    return s;
}
inline void soft_strip_zeros(std::string& s) {      // %g without '#'
    const std::size_t dot = s.find('.');
    if (dot == std::string::npos) return;
    std::size_t epos = s.find_first_of("eE");
    std::string tail = epos == std::string::npos ? "" : s.substr(epos);
    std::string head = epos == std::string::npos ? s : s.substr(0, epos);
    while (!head.empty() && head.back() == '0') head.pop_back();
    if (!head.empty() && head.back() == '.') head.pop_back();
    s = head + tail;
}

// The fewest significant digits that read back as the same value.
inline std::int64_t soft_shortest_digits(const SoftFloat& x, const SoftParams& P,
                                         const SoftDecimal& d) {
    const std::int64_t bound = static_cast<std::int64_t>(P.p) * 30103 / 100000 + 2;
    for (std::int64_t n = 1; n < bound; ++n) {
        const SoftDecimal r = soft_round_sig(d, n);
        SoftFloat back;
        std::string t = r.dig.empty() ? std::string("0") : r.dig;
        t = t.substr(0, 1) + (t.size() > 1 ? "." + t.substr(1) : "")
            + "e" + std::to_string(r.x);
        SoftFloat ax = x;
        ax.se = static_cast<std::uint16_t>(ax.se & 0x7fff);
        if (soft_parse(t, x.fmt, back) && back == ax) return n;
    }
    return bound;
}

enum : unsigned {
    kSoftFmtAlt = 1,      // '#'
    kSoftFmtPlus = 2,     // '+'
    kSoftFmtSpace = 4,    // ' '
    kSoftFmtUpper = 8,
    kSoftFmtHexPrefix = 16,   // "0x" (printf's %a; to_chars has none)
    kSoftFmtHexRaw = 32,      // a subnormal as its raw significand (printf)
};

// The hexadecimal significand and binary exponent of |x| for %a: x87
// (explicit leading bit) as glibc spells it — the 64-bit significand's
// top nibble leads (8..f), exponent - 3; the hidden-bit formats lead with
// 1 (0 for a subnormal) and the fraction's nibbles. `prec` < 0: every
// nibble, trailing zeros trimmed.
inline std::string soft_hex_text(const SoftFloat& x, const SoftParams& P,
                                 const SoftUnpacked& u, int prec, unsigned flags) {
    const bool upper = (flags & kSoftFmtUpper) != 0;
    const char* hexd = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    std::string s = (flags & kSoftFmtHexPrefix) ? (upper ? "0X" : "0x") : "";
    if (u.cls == SoftClass::Zero) {
        s += '0';
        if (prec > 0 || (flags & kSoftFmtAlt)) s += '.';
        for (int i = 0; i < prec; ++i) s += '0';
        return s + (upper ? "P+0" : "p+0");
    }
    // The significand as `lead` + `nfrac` nibbles below it, and the
    // exponent of the lead nibble's unit. The fraction is a Wide: binary128
    // has 112 fraction bits, 28 nibbles.
    std::uint64_t lead = 0;
    Wide frac;
    int nfrac = 0;
    std::int64_t ex = 0;
    const bool subnormal = (x.se & 0x7fff) == 0;
    if (P.explicit_lead) {
        // x87: the 64-bit significand (`x.sig.lo` as stored, `u.sig.hi`
        // normalised)
        std::uint64_t sig = (subnormal && (flags & kSoftFmtHexRaw)) ? x.sig.lo : u.sig.hi;
        ex = (subnormal && (flags & kSoftFmtHexRaw)) ? (P.emin - 3) : (u.exp - 3);
        lead = sig >> 60;
        frac = Wide::from_u64(sig & ((std::uint64_t{1} << 60) - 1));
        nfrac = 15;
    } else {
        const int fbits = P.p - 1;
        nfrac = (fbits + 3) / 4;
        const Wide f = wide_and(x.sig, soft_mask(fbits));
        frac = wide_shl(f, static_cast<unsigned>(nfrac * 4 - fbits));
        lead = subnormal ? 0 : 1;
        ex = subnormal ? P.emin : ((x.se & 0x7fff) - P.emax);
        if (subnormal && !(flags & kSoftFmtHexRaw)) {
            // to_chars' shortest hex form normalises a subnormal
            // (libstdc++: 1.2e148674fb3ep-1023); printf's %a keeps it raw.
            const Wide below = wide_lshr(wide_shl(u.sig, 1), static_cast<unsigned>(128 - fbits));
            frac = wide_shl(below, static_cast<unsigned>(nfrac * 4 - fbits));
            lead = 1;
            ex = u.exp;
        }
    }
    if (prec >= 0 && prec < nfrac) {
        const int drop = (nfrac - prec) * 4;
        const Wide keep = wide_lshr(frac, static_cast<unsigned>(drop));
        const Wide rest = wide_and(frac, soft_mask(drop));
        const Wide half = soft_bit(drop - 1);
        Wide k = keep;
        const bool odd = ((prec == 0 ? lead : keep.lo) & 1) != 0;
        if (wide_ult(half, rest) || (rest == half && odd)) {
            if (prec == 0) ++lead; else k = wide_add(k, Wide::from_u64(1));
        }
        if (prec > 0 && !wide_lshr(k, static_cast<unsigned>(prec * 4)).is_zero()) {
            k = Wide{};                                // carry into the lead
            ++lead;
        }
        if (lead >= 16) {                              // 0xf.8 -> 0x1p+4
            lead = 1;
            k = Wide{};
            ex += 4;
        }
        frac = k;
        nfrac = prec;
    } else if (prec < 0) {
        while (nfrac > 0 && (frac.lo & 0xf) == 0) { frac = wide_lshr(frac, 4); --nfrac; }
    }
    s += hexd[lead];
    const int shown = prec > nfrac ? prec : nfrac;
    if (shown > 0 || (flags & kSoftFmtAlt)) s += '.';
    for (int i = nfrac - 1; i >= 0; --i)
        s += hexd[wide_lshr(frac, static_cast<unsigned>(4 * i)).lo & 0xf];
    for (int i = nfrac; i < shown; ++i) s += '0';
    s += upper ? 'P' : 'p';
    s += ex < 0 ? '-' : '+';
    return s + std::to_string(ex < 0 ? -ex : ex);
}

// printf / to_chars text of `x`:
//   conv 'e' 'f' 'g' 'a' with prec >= 0: %.<prec><conv> (prec < 0 for
//   'e' / 'f' / 'g' / 'a': the shortest round-trip form of that style,
//   as to_chars(first, last, v, fmt) — 'g' with libstdc++'s choice,
//   fixed for an exponent in [-4, 6), else scientific);
//   conv 's': to_chars(first, last, v) — the shortest of the fixed and
//   scientific shortest forms (a tie to fixed).
inline std::string soft_format(const SoftFloat& x, char conv, int prec,
                               unsigned flags) {
    const SoftParams P = soft_params(x.fmt);
    const SoftUnpacked u = soft_unpack(x, P);
    const bool upper = (flags & kSoftFmtUpper) != 0;
    const bool alt = (flags & kSoftFmtAlt) != 0;
    std::string sign;
    if (x.se & 0x8000) sign = "-";
    else if (flags & kSoftFmtPlus) sign = "+";
    else if (flags & kSoftFmtSpace) sign = " ";
    if (u.cls == SoftClass::NaN || u.cls == SoftClass::Invalid)
        return sign + (upper ? "NAN" : "nan");
    if (u.cls == SoftClass::Inf) return sign + (upper ? "INF" : "inf");
    if (conv == 'a') return sign + soft_hex_text(x, P, u, prec, flags);
    const SoftDecimal d = soft_exact_decimal(u);
    if (prec >= 0) {
        if (conv == 'e') return sign + soft_e_text(soft_round_sig(d, prec + 1), prec, alt, upper);
        if (conv == 'f') return sign + soft_f_text(soft_round_frac(d, prec), prec, alt);
        // %g
        const std::int64_t Pg = prec == 0 ? 1 : prec;
        const SoftDecimal r = soft_round_sig(d, Pg);
        const std::int64_t X = r.dig.empty() ? 0 : r.x;
        std::string s;
        const std::int64_t X0 = d.dig.empty() ? 0 : d.x;   // before rounding
        if (Pg > X && X >= -4) s = soft_f_text(soft_round_frac(d, Pg - 1 - X), Pg - 1 - X, alt);
        else if (alt && Pg > X0 && X0 >= -4)
            // glibc: the rounding carried a value that chose the fixed
            // style into the exponential one (%#.2g of 99.92); glibc
            // prints it with the fixed style's fraction digits, none
            // left: "1.e+02" (C would print "1.0e+02"). Without '#' the
            // two agree.
            s = soft_e_text(r, 0, alt, upper);
        else s = soft_e_text(r, Pg - 1, alt, upper);
        if (!alt) soft_strip_zeros(s);
        return sign + s;
    }
    // Shortest forms.
    const std::int64_t n = d.dig.empty() ? 1 : soft_shortest_digits(x, P, d);
    const SoftDecimal r = soft_round_sig(d, n);
    const std::int64_t X = r.dig.empty() ? 0 : r.x;
    auto sci = [&]() { return soft_e_text(r, n - 1, false, upper); };
    auto fix = [&]() {
        // An integer prints exactly (every fixed spelling of it is as
        // long, and the exact one is the closest); otherwise the fewest
        // fractional digits, which are the shortest significant ones.
        if (!d.dig.empty() && d.x >= static_cast<std::int64_t>(d.dig.size()) - 1)
            return soft_f_text(d, 0, false);
        std::int64_t k = n - 1 - X;
        if (k < 0) k = 0;
        return soft_f_text(soft_round_frac(d, k), k, false);
    };
    if (conv == 'e') return sign + sci();
    if (conv == 'f') return sign + fix();
    if (conv == 'g') return sign + ((X >= -4 && X < 6) ? fix() : sci());
    const std::string f = fix(), e = sci();
    return sign + (e.size() < f.size() ? e : f);
}

}  // namespace ir
