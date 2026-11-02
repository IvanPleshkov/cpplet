#pragma once

// #2300 T5 — `Wide`: the executor's integer REGISTER value (design
// docs/design/target-abi.md §6 "Scalars").
//
// A target integer is at most 128 bits wide (`IntKind::Int128` /
// `UInt128` are the widest kinds a `TargetInfo` can describe), so the one
// carrier is 128 bits, held as two `uint64_t` words. It is plain C++17 —
// no host `__int128`, no compiler builtins — because cpplet compiles and
// runs its own sources (§2).
//
// THE REPRESENTATION INVARIANT. A `Wide` that is the value of an integer
// of a kind of `w` value bits and signedness `s` holds that value's `w`-bit
// pattern EXTENDED to 128 bits per `s` (sign-extended for a signed kind,
// zero-extended for an unsigned one) — `wrap(v, w, s)` is the one place
// that establishes it, and every producer of an integer value calls it.
// So for every kind narrower than 128 bits the 128-bit two's-complement
// reading of a `Wide` IS the mathematical value: `(unsigned long)-1` is
// `{lo = ~0, hi = 0}` and `(long)-1` is `{lo = ~0, hi = ~0}`, and a
// conversion between such kinds, or to floating point, needs nothing but
// the value. Only a 128-bit UNSIGNED kind's upper half (values >= 2^127)
// reads differently signed and unsigned; the operations below that care
// take the signedness explicitly.
//
// Width is never assumed: every operation that depends on it takes the
// kind's `width_bits` (1..128). The `w <= 64` fast paths are an
// implementation detail of the host word size, not a cap — every
// operation has its full 128-bit arm.

#include <cstdint>
#include <string>

namespace ir {

struct Wide {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;

    static constexpr unsigned kBits = 128;

    static Wide from_i64(std::int64_t v) {
        Wide w;
        w.lo = static_cast<std::uint64_t>(v);
        w.hi = v < 0 ? ~std::uint64_t{0} : 0;
        return w;
    }
    static Wide from_u64(std::uint64_t v) {
        Wide w;
        w.lo = v;
        w.hi = 0;
        return w;
    }
    static Wide from_words(std::uint64_t lo, std::uint64_t hi) {
        Wide w;
        w.lo = lo;
        w.hi = hi;
        return w;
    }

    // The low 64 bits, as the host's signed 64-bit integer — what a
    // HOST-side consumer (an index, a count, a handle) reads.
    std::int64_t low_i64() const { return static_cast<std::int64_t>(lo); }
    bool is_zero() const { return lo == 0 && hi == 0; }
    bool is_negative() const { return (hi >> 63) != 0; }  // signed reading
    // The value fits the host's int64 (signed reading).
    bool fits_i64() const {
        return hi == ((lo >> 63) ? ~std::uint64_t{0} : 0);
    }
    // The value fits the host's uint64 (unsigned reading).
    bool fits_u64() const { return hi == 0; }
};

inline bool operator==(const Wide& a, const Wide& b) {
    return a.lo == b.lo && a.hi == b.hi;
}
inline bool operator!=(const Wide& a, const Wide& b) { return !(a == b); }

// ---- the representation invariant -----------------------------------------

// Keep the low `bits` (1..128) bits of `v` and extend them to 128 per
// `sgn`. `bits == 0` (no integer type) and `bits >= 128` leave `v` as is.
inline Wide wide_wrap(Wide v, unsigned bits, bool sgn) {
    if (bits == 0 || bits >= 128) return v;
    if (bits <= 64) {
        std::uint64_t lo = v.lo;
        if (bits < 64) {
            const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
            lo &= mask;
            if (sgn && ((lo >> (bits - 1)) & 1)) lo |= ~mask;
        }
        const bool neg = sgn && (lo >> 63);
        return Wide::from_words(lo, neg ? ~std::uint64_t{0} : 0);
    }
    const unsigned hb = bits - 64;          // 1..63 value bits in `hi`
    const std::uint64_t mask = (std::uint64_t{1} << hb) - 1;
    std::uint64_t hi = v.hi & mask;
    if (sgn && ((hi >> (hb - 1)) & 1)) hi |= ~mask;
    return Wide::from_words(v.lo, hi);
}

// ---- modular arithmetic (mod 2^128; the caller wraps to its kind) -------

inline Wide wide_add(Wide a, Wide b) {
    const std::uint64_t lo = a.lo + b.lo;
    const std::uint64_t carry = lo < a.lo ? 1 : 0;
    return Wide::from_words(lo, a.hi + b.hi + carry);
}
inline Wide wide_sub(Wide a, Wide b) {
    const std::uint64_t lo = a.lo - b.lo;
    const std::uint64_t borrow = a.lo < b.lo ? 1 : 0;
    return Wide::from_words(lo, a.hi - b.hi - borrow);
}
inline Wide wide_neg(Wide a) { return wide_sub(Wide{}, a); }
inline Wide wide_not(Wide a) { return Wide::from_words(~a.lo, ~a.hi); }
inline Wide wide_and(Wide a, Wide b) {
    return Wide::from_words(a.lo & b.lo, a.hi & b.hi);
}
inline Wide wide_or(Wide a, Wide b) {
    return Wide::from_words(a.lo | b.lo, a.hi | b.hi);
}
inline Wide wide_xor(Wide a, Wide b) {
    return Wide::from_words(a.lo ^ b.lo, a.hi ^ b.hi);
}

// The full 128-bit product of two 64-bit words, by 32-bit limbs.
inline Wide wide_mul_u64(std::uint64_t a, std::uint64_t b) {
    const std::uint64_t a0 = a & 0xffffffffu, a1 = a >> 32;
    const std::uint64_t b0 = b & 0xffffffffu, b1 = b >> 32;
    const std::uint64_t p00 = a0 * b0;
    const std::uint64_t p01 = a0 * b1;
    const std::uint64_t p10 = a1 * b0;
    const std::uint64_t p11 = a1 * b1;
    const std::uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffu)
                              + (p10 & 0xffffffffu);
    const std::uint64_t lo = (p00 & 0xffffffffu) | (mid << 32);
    const std::uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return Wide::from_words(lo, hi);
}
// Low 128 bits of the product — the same bits for a signed and an
// unsigned reading (two's complement).
inline Wide wide_mul(Wide a, Wide b) {
    Wide p = wide_mul_u64(a.lo, b.lo);
    p.hi += a.lo * b.hi + a.hi * b.lo;
    return p;
}

// Shifts by `n` bits; `n >= 128` shifts everything out (the arithmetic
// right shift fills with the sign).
inline Wide wide_shl(Wide a, unsigned n) {
    if (n == 0) return a;
    if (n >= 128) return Wide{};
    if (n >= 64) return Wide::from_words(0, a.lo << (n - 64));
    return Wide::from_words(a.lo << n, (a.hi << n) | (a.lo >> (64 - n)));
}
inline Wide wide_lshr(Wide a, unsigned n) {
    if (n == 0) return a;
    if (n >= 128) return Wide{};
    if (n >= 64) return Wide::from_words(a.hi >> (n - 64), 0);
    return Wide::from_words((a.lo >> n) | (a.hi << (64 - n)), a.hi >> n);
}
inline Wide wide_ashr(Wide a, unsigned n) {
    const std::uint64_t fill = a.is_negative() ? ~std::uint64_t{0} : 0;
    if (n == 0) return a;
    if (n >= 128) return Wide::from_words(fill, fill);
    if (n >= 64) {
        const unsigned k = n - 64;
        const std::uint64_t lo = k == 0 ? a.hi
            : ((a.hi >> k) | (fill << (64 - k)));
        return Wide::from_words(lo, fill);
    }
    return Wide::from_words((a.lo >> n) | (a.hi << (64 - n)),
                            (a.hi >> n) | (fill << (64 - n)));
}

// ---- comparison ------------------------------------------------------------

inline bool wide_ult(Wide a, Wide b) {
    return a.hi != b.hi ? a.hi < b.hi : a.lo < b.lo;
}
inline bool wide_slt(Wide a, Wide b) {
    const bool an = a.is_negative(), bn = b.is_negative();
    if (an != bn) return an;
    return wide_ult(a, b);
}
inline bool wide_lt(Wide a, Wide b, bool sgn) {
    return sgn ? wide_slt(a, b) : wide_ult(a, b);
}

// ---- division (the divisor is non-zero; the caller checks) ---------------

// Unsigned 128-bit quotient and remainder.
inline void wide_udivmod(Wide a, Wide b, Wide& q, Wide& r) {
    if (a.hi == 0 && b.hi == 0) {
        q = Wide::from_u64(a.lo / b.lo);
        r = Wide::from_u64(a.lo % b.lo);
        return;
    }
    q = Wide{};
    r = Wide{};
    for (int i = 127; i >= 0; --i) {
        r = wide_shl(r, 1);
        const std::uint64_t bit = i >= 64 ? (a.hi >> (i - 64)) & 1
                                          : (a.lo >> i) & 1;
        r.lo |= bit;
        if (!wide_ult(r, b)) {
            r = wide_sub(r, b);
            // The quotient bit as a named word: `q.hi |= T{1} << n` is
            // left unparsed by cpplet's own parser (#2345), and this
            // header must compile under cpplet.
            const std::uint64_t one = 1;
            if (i >= 64) q.hi |= one << (i - 64);
            else         q.lo |= one << i;
        }
    }
}
// Signed: truncating quotient, remainder with the dividend's sign
// ([expr.mul]/4). Computed on magnitudes, so the one 128-bit overflow
// (INT128_MIN / -1) wraps instead of trapping the host.
inline void wide_sdivmod(Wide a, Wide b, Wide& q, Wide& r) {
    const bool an = a.is_negative(), bn = b.is_negative();
    Wide qa, ra;
    wide_udivmod(an ? wide_neg(a) : a, bn ? wide_neg(b) : b, qa, ra);
    q = (an != bn) ? wide_neg(qa) : qa;
    r = an ? wide_neg(ra) : ra;
}

// ---- floating point --------------------------------------------------------

// The number of significant bits of an unsigned magnitude (0 for zero).
inline unsigned wide_bit_length(Wide a) {
    unsigned n = 0;
    std::uint64_t w = a.hi;
    unsigned base = 64;
    if (w == 0) { w = a.lo; base = 0; }
    while (w) { ++n; w >>= 1; }
    return n == 0 ? 0 : base + n;
}

// A magnitude rounded to 64 significant bits with a STICKY bit: the top
// 64 bits of `m`, the lowest of them OR'ed with "any bit below was set",
// and the power of two they are scaled by. The host's correctly rounded
// uint64 -> float / double conversion of that word, scaled exactly by
// 2^shift, is then the correctly rounded conversion of `m` (64 bits
// keep more than the 53 + 2 a binary64 rounding looks at).
inline std::uint64_t wide_sticky_top64(Wide m, unsigned& shift) {
    const unsigned len = wide_bit_length(m);
    if (len <= 64) { shift = 0; return m.lo; }
    shift = len - 64;
    const Wide top = wide_lshr(m, shift);
    const Wide back = wide_shl(top, shift);
    const bool sticky = back != m;
    return top.lo | (sticky ? 1 : 0);
}

// 2^n for 0 <= n <= 64, exactly.
inline double wide_pow2(unsigned n) {
    double p = 1.0;
    while (n >= 32) { p *= 4294967296.0; n -= 32; }
    while (n > 0) { p *= 2.0; --n; }
    return p;
}

// [conv.fpint]/3: the integer `v` (signed reading iff `sgn`) as the
// nearest binary64 (round-to-nearest-even, the host's mode).
inline double wide_to_double(Wide v, bool sgn) {
    const bool neg = sgn && v.is_negative();
    if (sgn ? v.fits_i64() : v.fits_u64()) {
        return sgn ? static_cast<double>(static_cast<std::int64_t>(v.lo))
                   : static_cast<double>(v.lo);
    }
    const Wide m = neg ? wide_neg(v) : v;
    unsigned shift = 0;
    const std::uint64_t top = wide_sticky_top64(m, shift);
    const double d = static_cast<double>(top) * wide_pow2(shift);
    return neg ? -d : d;
}
// The same as the nearest binary32. Rounded ONCE from the integer (the
// sticky word), never through binary64: a double rounding could land on
// the wrong side of a binary32 tie.
inline float wide_to_float(Wide v, bool sgn) {
    const bool neg = sgn && v.is_negative();
    const Wide m = neg ? wide_neg(v) : v;
    unsigned shift = 0;
    const std::uint64_t top = wide_sticky_top64(m, shift);
    const float f = static_cast<float>(top)
                    * static_cast<float>(wide_pow2(shift));
    return neg ? -f : f;
}

// [conv.fpint]/1: `d` truncated toward zero, as a 128-bit integer. False
// when `d` is not finite or its truncation does not fit 128 bits of the
// given signedness; the caller then decides (the destination kind's own
// range is checked by the caller too).
inline bool wide_from_double(double d, bool sgn, Wide& out) {
    if (!(d == d)) return false;                       // NaN
    const double two64 = 18446744073709551616.0;       // 2^64
    const double two63 = 9223372036854775808.0;        // 2^63
    const double two127 = two64 * two63;
    const bool neg = d < 0;
    const double a = neg ? -d : d;
    if (sgn) {
        if (neg ? a > two127 : a >= two127) return false;
    } else {
        if (neg ? a >= 1.0 : a >= two64 * two64) return false;
    }
    Wide m;
    if (a < two64) {
        m = Wide::from_u64(static_cast<std::uint64_t>(a));
    } else {
        // `a` is an integer here (>= 2^64 > 2^53); split it exactly.
        const std::uint64_t hi = static_cast<std::uint64_t>(a / two64);
        const double rest = a - static_cast<double>(hi) * two64;
        m = Wide::from_words(static_cast<std::uint64_t>(rest), hi);
    }
    out = neg ? wide_neg(m) : m;
    return true;
}

// Decimal spelling (signed reading iff `sgn`) — diagnostics and dumps.
inline std::string wide_to_string(Wide v, bool sgn) {
    const bool neg = sgn && v.is_negative();
    Wide m = neg ? wide_neg(v) : v;
    if (m.is_zero()) return "0";
    std::string s;
    const Wide ten = Wide::from_u64(10);
    while (!m.is_zero()) {
        Wide q, r;
        wide_udivmod(m, ten, q, r);
        s.push_back(static_cast<char>('0' + r.lo));
        m = q;
    }
    if (neg) s.push_back('-');
    return std::string(s.rbegin(), s.rend());
}

}  // namespace ir
