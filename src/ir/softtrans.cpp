// #2300 T5 review round 1 (B1) — the extended-precision evaluator
// (ir/softtrans.h) and the soft-format transcendentals of <cmath>.
// Integer-only; see the header for the contract.

#include "ir/softtrans.h"

#include <vector>

#include "ir/softmath.h"

namespace ir {

namespace {

int msb32(std::uint32_t v) {
    int n = -1;
    while (v) { ++n; v >>= 1; }
    return n;
}

// The value buf[0..n) * 2^(e - 32 n) (little-endian limbs, n >= 8),
// normalised and truncated to 256 bits. `sticky`: bits below buf were
// already cut.
XF pack(bool neg, const std::uint32_t* buf, int n, std::int64_t e, bool sticky) {
    XF r;
    r.neg = neg;
    int top = n - 1;
    while (top >= 0 && buf[top] == 0) --top;
    if (top < 0) {
        r.zero = true;
        r.inexact = sticky;
        return r;
    }
    const int lz = 31 - msb32(buf[top]);
    const int ls = n - 1 - top;
    auto src = [&](int k) -> std::uint32_t {
        return (k >= 0 && k < n) ? buf[k] : 0u;
    };
    auto shifted = [&](int k) -> std::uint32_t {
        const int s = k - ls;
        std::uint32_t v = src(s) << lz;
        if (lz) v |= src(s - 1) >> (32 - lz);
        return v;
    };
    for (int k = 0; k < 8; ++k) r.m[k] = shifted(n - 8 + k);
    bool lost = sticky;
    for (int k = 0; k < n - 8 && !lost; ++k)
        if (shifted(k)) lost = true;
    r.zero = false;
    r.exp = e - (32 * static_cast<std::int64_t>(ls) + lz);
    r.inexact = lost;
    return r;
}

int cmp_n(const std::uint32_t* a, const std::uint32_t* b, int n) {
    for (int k = n - 1; k >= 0; --k)
        if (a[k] != b[k]) return a[k] < b[k] ? -1 : 1;
    return 0;
}
void sub_n(std::uint32_t* a, const std::uint32_t* b, int n) {   // a -= b
    std::uint64_t borrow = 0;
    for (int k = 0; k < n; ++k) {
        const std::uint64_t d = static_cast<std::uint64_t>(a[k]) - b[k] - borrow;
        a[k] = static_cast<std::uint32_t>(d);
        borrow = (d >> 32) & 1;
    }
}
void shl1_n(std::uint32_t* a, int n) {
    for (int k = n - 1; k > 0; --k) a[k] = (a[k] << 1) | (a[k - 1] >> 31);
    a[0] <<= 1;
}
bool nonzero_n(const std::uint32_t* a, int n) {
    for (int k = 0; k < n; ++k)
        if (a[k]) return true;
    return false;
}

bool m_bit(const XF& a, int i) {   // bit i of the 256-bit significand
    return ((a.m[i / 32] >> (i % 32)) & 1) != 0;
}

}  // namespace

// ---- XF arithmetic ---------------------------------------------------------

XF xf_zero(bool neg) {
    XF r;
    r.neg = neg;
    return r;
}

XF xf_from_u64(std::uint64_t m, std::int64_t e, bool neg) {
    std::uint32_t buf[8] = {0, 0, 0, 0, 0, 0, static_cast<std::uint32_t>(m),
                            static_cast<std::uint32_t>(m >> 32)};
    // buf = m * 2^192: value m * 2^e = buf * 2^(e - 192) = buf * 2^(E - 256).
    return pack(neg, buf, 8, e + 64, false);
}

XF xf_from_i64(std::int64_t v) {
    const bool neg = v < 0;
    const std::uint64_t a = neg ? (~static_cast<std::uint64_t>(v) + 1)
                                : static_cast<std::uint64_t>(v);
    return xf_from_u64(a, 0, neg);
}

// m * 2^e exactly, m up to 128 bits (#2300 T6 S3).
XF xf_from_wide(const Wide& m, std::int64_t e, bool neg) {
    if (m.hi == 0) return m.lo ? xf_from_u64(m.lo, e, neg) : xf_zero(neg);
    const XF h = xf_from_u64(m.hi, e + 64, neg);
    return m.lo ? xf_add(h, xf_from_u64(m.lo, e, neg)) : h;   // exact: 128 bits
}

XF xf_from_unpacked(const SoftUnpacked& u) {
    if (u.cls != SoftClass::Finite) return xf_zero(u.neg);
    return xf_from_wide(u.sig, u.exp - 127, u.neg);
}

SoftFloat soft_wide_arith(char op, ::target::FloatFormat f, const SoftParams& P,
                          const SoftUnpacked& a, const SoftUnpacked& b) {
    const XF x = xf_from_unpacked(a), y = xf_from_unpacked(b);
    XF r;
    if (op == '+') r = xf_add(x, y);
    else if (op == '*') r = xf_mul(x, y);
    else r = xf_div(x, y);
    // x - x is +0 in round-to-nearest (IEEE 754 6.3); a zero product or
    // quotient of finite non-zero operands cannot occur.
    if (r.zero && !r.inexact) return soft_zero(f, op == '+' ? false : a.neg != b.neg);
    const Wide m = Wide::from_words(
        static_cast<std::uint64_t>(r.m[4]) | (static_cast<std::uint64_t>(r.m[5]) << 32),
        static_cast<std::uint64_t>(r.m[6]) | (static_cast<std::uint64_t>(r.m[7]) << 32));
    const bool sticky = r.inexact || r.m[0] || r.m[1] || r.m[2] || r.m[3];
    std::int64_t e = r.exp - 128;
    if (e > 100000) e = 100000;
    if (e < -100000) e = -100000;
    return soft_round_pack(f, P, r.neg, m, e, sticky);
}

XF xf_neg(XF a) {
    a.neg = !a.neg;
    return a;
}
XF xf_abs(XF a) {
    a.neg = false;
    return a;
}
XF xf_ldexp(XF a, std::int64_t n) {
    if (!a.zero) a.exp += n;
    return a;
}

int xf_cmp_abs(const XF& a, const XF& b) {
    if (a.zero || b.zero) {
        if (a.zero && b.zero) return 0;
        return a.zero ? -1 : 1;
    }
    if (a.exp != b.exp) return a.exp < b.exp ? -1 : 1;
    return cmp_n(a.m.data(), b.m.data(), 8);
}

int xf_cmp(const XF& a, const XF& b) {
    const bool an = a.neg && !a.zero, bn = b.neg && !b.zero;
    if (an != bn) return an ? -1 : 1;
    const int c = xf_cmp_abs(a, b);
    return an ? -c : c;
}

XF xf_add(const XF& a0, const XF& b0) {
    const bool in = a0.inexact || b0.inexact;
    if (b0.zero) {
        XF r = a0;
        if (a0.zero) r.neg = a0.neg && b0.neg;
        r.inexact = in;
        return r;
    }
    if (a0.zero) {
        XF r = b0;
        r.inexact = in;
        return r;
    }
    const bool swap = xf_cmp_abs(a0, b0) < 0;
    const XF& a = swap ? b0 : a0;
    const XF& b = swap ? a0 : b0;
    // Both significands at limbs 2..9 of a 320-bit buffer; b shifted
    // right by the exponent difference, what falls off jammed into bit 0
    // (64 bits below the 256 kept, so it only ever decides `inexact`).
    std::uint32_t A[11] = {0}, B[11] = {0}, Bs[10] = {0};
    for (int k = 0; k < 8; ++k) {
        A[2 + k] = a.m[k];
        Bs[2 + k] = b.m[k];
    }
    const std::int64_t d = a.exp - b.exp;
    bool lost = false;
    if (d >= 320) {
        lost = true;
    } else {
        const int ls = static_cast<int>(d / 32), bs = static_cast<int>(d % 32);
        auto bsrc = [&](int j) -> std::uint32_t { return (j >= 0 && j < 10) ? Bs[j] : 0u; };
        for (int k = 0; k < 10; ++k) {
            std::uint32_t v = bsrc(k + ls) >> bs;
            if (bs) v |= bsrc(k + ls + 1) << (32 - bs);
            B[k] = v;
        }
        for (int j = 0; j < ls && !lost; ++j) lost = Bs[j] != 0;
        if (!lost && bs && ls < 10)
            lost = (Bs[ls] & ((std::uint32_t{1} << bs) - 1)) != 0;
    }
    if (lost) B[0] |= 1;
    if (a.neg == b.neg) {
        std::uint64_t carry = 0;
        for (int k = 0; k < 10; ++k) {
            const std::uint64_t t = static_cast<std::uint64_t>(A[k]) + B[k] + carry;
            A[k] = static_cast<std::uint32_t>(t);
            carry = t >> 32;
        }
        A[10] = static_cast<std::uint32_t>(carry);
        return pack(a.neg, A, 11, a.exp + 32, in);
    }
    sub_n(A, B, 10);
    if (!nonzero_n(A, 10)) {
        XF r = xf_zero(false);
        r.inexact = in;
        return r;
    }
    return pack(a.neg, A, 10, a.exp, in);
}

XF xf_sub(const XF& a, const XF& b) { return xf_add(a, xf_neg(b)); }

XF xf_mul(const XF& a, const XF& b) {
    if (a.zero || b.zero) {
        XF r = xf_zero(a.neg != b.neg);
        r.inexact = a.inexact || b.inexact;
        return r;
    }
    std::uint32_t P[16] = {0};
    for (int i = 0; i < 8; ++i) {
        std::uint64_t carry = 0;
        for (int j = 0; j < 8; ++j) {
            const std::uint64_t t = static_cast<std::uint64_t>(a.m[i]) * b.m[j]
                                    + P[i + j] + carry;
            P[i + j] = static_cast<std::uint32_t>(t);
            carry = t >> 32;
        }
        P[i + 8] = static_cast<std::uint32_t>(carry);
    }
    return pack(a.neg != b.neg, P, 16, a.exp + b.exp, a.inexact || b.inexact);
}

XF xf_div(const XF& a, const XF& b) {
    if (a.zero) {
        XF r = xf_zero(a.neg != b.neg);
        r.inexact = a.inexact;
        return r;
    }
    // Q = floor(Ma / Mb * 2^257), 257 or 258 bits, by restoring division.
    std::uint32_t R[9] = {0}, D[9] = {0}, Q[9] = {0};
    for (int k = 0; k < 8; ++k) {
        R[k] = a.m[k];
        D[k] = b.m[k];
    }
    for (int i = 0; i < 258; ++i) {
        shl1_n(Q, 9);
        if (cmp_n(R, D, 9) >= 0) {
            sub_n(R, D, 9);
            Q[0] |= 1;
        }
        shl1_n(R, 9);
    }
    return pack(a.neg != b.neg, Q, 9, a.exp - b.exp + 31,
                nonzero_n(R, 9) || a.inexact || b.inexact);
}

XF xf_div_small(const XF& a, std::uint32_t d) {
    if (a.zero) return a;
    std::uint32_t buf[9] = {0}, q[9] = {0};
    for (int k = 0; k < 8; ++k) buf[k + 1] = a.m[k];
    std::uint64_t rem = 0;
    for (int k = 8; k >= 0; --k) {
        const std::uint64_t cur = (rem << 32) | buf[k];
        q[k] = static_cast<std::uint32_t>(cur / d);
        rem = cur % d;
    }
    return pack(a.neg, q, 9, a.exp, rem != 0 || a.inexact);
}

XF xf_sqrt(const XF& a) {
    if (a.zero) return a;
    // a = M * 2^E; N = M * 2^s with E - s even; sqrt(a) = isqrt(N) *
    // 2^((E - s) / 2), the remainder deciding `inexact`.
    const std::int64_t E = a.exp - 256;
    const int s = ((E % 2) == 0) ? 256 : 257;
    std::uint32_t N[17] = {0};
    for (int k = 0; k < 8; ++k) N[8 + k] = a.m[k];
    if (s == 257) shl1_n(N, 17);
    std::uint32_t rem[10] = {0}, res[10] = {0}, trial[10] = {0};
    for (int i = 17 * 16 - 1; i >= 0; --i) {
        // rem = rem * 4 + the next two bits of N
        shl1_n(rem, 10);
        shl1_n(rem, 10);
        rem[0] |= (N[(2 * i) / 32] >> ((2 * i) % 32)) & 3u;
        for (int k = 0; k < 10; ++k) trial[k] = res[k];
        shl1_n(trial, 10);
        shl1_n(trial, 10);
        trial[0] |= 1;
        shl1_n(res, 10);
        if (cmp_n(rem, trial, 10) >= 0) {
            sub_n(rem, trial, 10);
            res[0] |= 1;
        }
    }
    return pack(false, res, 10, (E - s) / 2 + 320,
                nonzero_n(rem, 10) || a.inexact);
}

std::int64_t xf_round_i64(const XF& a) {
    if (a.zero || a.exp <= -1) return 0;
    const int ex = static_cast<int>(a.exp > 62 ? 62 : a.exp);
    std::uint64_t v = 0;
    for (int i = 255; i >= 256 - ex; --i) v = (v << 1) | (m_bit(a, i) ? 1u : 0u);
    if (m_bit(a, 255 - ex)) ++v;
    const std::int64_t s = static_cast<std::int64_t>(v);
    return a.neg ? -s : s;
}

SoftFloat xf_round(const XF& a, ::target::FloatFormat f, SoftFlags* flags) {
    const SoftParams P = soft_params(f);
    if (a.zero) {
        if (flags) *flags = SoftFlags{};
        return soft_zero(f, a.neg);
    }
    const Wide m = Wide::from_words(
        static_cast<std::uint64_t>(a.m[4]) | (static_cast<std::uint64_t>(a.m[5]) << 32),
        static_cast<std::uint64_t>(a.m[6]) | (static_cast<std::uint64_t>(a.m[7]) << 32));
    const bool sticky = a.inexact || a.m[0] || a.m[1] || a.m[2] || a.m[3];
    // Far outside every format: keep the exponent arithmetic in range.
    std::int64_t e = a.exp - 128;
    if (e > 100000) e = 100000;
    if (e < -100000) e = -100000;
    return soft_round_pack(f, P, a.neg, m, e, sticky, flags);
}

// ---- constants -------------------------------------------------------------

namespace {

XF xf_one() { return xf_from_i64(1); }

// sum_{k>=0} sgn^k x^(2k+1) / (2k+1) for a small x (atan: sgn = -1,
// atanh: sgn = +1), to 2^-272 relative.
XF odd_series(const XF& x, bool alternate) {
    if (x.zero) return x;
    const XF x2 = xf_mul(x, x);
    XF sum = x, term = x;
    for (std::uint32_t k = 1; k < 100000; ++k) {
        term = xf_mul(term, x2);
        const XF t = xf_div_small(term, 2 * k + 1);
        if (t.zero || t.exp < sum.exp - 272) break;
        sum = (alternate && (k & 1)) ? xf_sub(sum, t) : xf_add(sum, t);
    }
    return sum;
}

XF compute_pi() {
    // Machin: pi = 16 atan(1/5) - 4 atan(1/239).
    const XF a5 = odd_series(xf_div_small(xf_one(), 5), true);
    const XF a239 = odd_series(xf_div_small(xf_one(), 239), true);
    return xf_sub(xf_ldexp(a5, 4), xf_ldexp(a239, 2));
}

XF compute_ln2() {   // 2 atanh(1/3)
    return xf_ldexp(odd_series(xf_div_small(xf_one(), 3), false), 1);
}

}  // namespace

const XF& xf_pi() {
    static const XF v = compute_pi();
    return v;
}
const XF& xf_ln2() {
    static const XF v = compute_ln2();
    return v;
}
const XF& xf_ln10() {
    static const XF v = xf_log(xf_from_i64(10));
    return v;
}

// ---- elementary functions on XF --------------------------------------------

XF xf_exp(const XF& x) {
    if (x.zero) return xf_one();
    const std::int64_t k = xf_round_i64(xf_div(x, xf_ln2()));
    XF r = xf_sub(x, xf_mul(xf_from_i64(k), xf_ln2()));
    r = xf_ldexp(r, -8);
    XF sum = xf_one(), term = xf_one();
    for (std::uint32_t n = 1; n < 1000; ++n) {
        term = xf_div_small(xf_mul(term, r), n);
        if (term.zero || term.exp < sum.exp - 272) break;
        sum = xf_add(sum, term);
    }
    for (int i = 0; i < 8; ++i) sum = xf_mul(sum, sum);
    return xf_ldexp(sum, k);
}

XF xf_expm1(const XF& x) {
    if (x.zero) return x;
    if (x.exp > -1) return xf_sub(xf_exp(x), xf_one());
    // |x| < 1/2: the series itself, every term relative to x.
    XF sum = x, term = x;
    for (std::uint32_t n = 2; n < 1000; ++n) {
        term = xf_div_small(xf_mul(term, x), n);
        if (term.zero || term.exp < sum.exp - 272) break;
        sum = xf_add(sum, term);
    }
    return sum;
}

XF xf_log(const XF& x) {
    // x = m * 2^k with m in [1/sqrt 2, sqrt 2): log x = k ln 2 + 2 atanh(s),
    // s = (m - 1) / (m + 1), |s| <= 0.172.
    XF m = x;
    m.neg = false;
    m.exp = (m.m[7] < 0xB504F334u) ? 1 : 0;
    const std::int64_t k = x.exp - m.exp;
    const XF s = xf_div(xf_sub(m, xf_one()), xf_add(m, xf_one()));
    const XF lm = xf_ldexp(odd_series(s, false), 1);
    if (k == 0) return lm;
    return xf_add(xf_mul(xf_from_i64(k), xf_ln2()), lm);
}

XF xf_log1p(const XF& x) {
    if (x.zero) return x;
    if (x.exp <= -1) {   // |x| < 1/2: 2 atanh(x / (2 + x)), no cancellation
        const XF s = xf_div(x, xf_add(xf_from_i64(2), x));
        return xf_ldexp(odd_series(s, false), 1);
    }
    return xf_log(xf_add(xf_one(), x));
}

XF xf_atan(const XF& x) {
    if (x.zero) return x;
    XF a = xf_abs(x);
    const bool invert = xf_cmp(a, xf_one()) > 0;
    if (invert) a = xf_div(xf_one(), a);
    // atan(a) = 2 atan(a / (1 + sqrt(1 + a^2))) until a < 2^-6.
    int halvings = 0;
    while (!a.zero && a.exp > -6) {
        a = xf_div(a, xf_add(xf_one(), xf_sqrt(xf_add(xf_one(), xf_mul(a, a)))));
        ++halvings;
    }
    XF r = xf_ldexp(odd_series(a, true), halvings);
    if (invert) r = xf_sub(xf_ldexp(xf_pi(), -1), r);
    r.neg = x.neg;
    return r;
}

XF xf_sin_small(const XF& r) {
    if (r.zero) return r;
    const XF r2 = xf_mul(r, r);
    XF sum = r, term = r;
    for (std::uint32_t n = 1; n < 10000; ++n) {
        term = xf_div_small(xf_mul(term, r2), (2 * n) * (2 * n + 1));
        if (term.zero || term.exp < sum.exp - 272) break;
        sum = (n & 1) ? xf_sub(sum, term) : xf_add(sum, term);
    }
    return sum;
}

XF xf_cos_small(const XF& r) {
    const XF r2 = xf_mul(r, r);
    XF sum = xf_one(), term = xf_one();
    if (r.zero) return sum;
    for (std::uint32_t n = 1; n < 10000; ++n) {
        term = xf_div_small(xf_mul(term, r2), (2 * n - 1) * (2 * n));
        if (term.zero || term.exp < sum.exp - 272) break;
        sum = (n & 1) ? xf_sub(sum, term) : xf_add(sum, term);
    }
    return sum;
}

// ---- Payne-Hanek reduction ---------------------------------------------------

namespace {

// 2/pi * 2^kTwoOverPiBits, floor, as little-endian 32-bit words. The
// width covers the largest finite exponent of every soft format (x87:
// lsb exponent 16320) plus the 464 bits a reduction keeps.
constexpr int kTwoOverPiBits = 16832;
// fractional bits of x * 2/pi kept: the dropped bits of 2/pi move y by
// less than m * 2^-464 < 2^(128 - 464) = 2^-336, m the 128-bit stored
// significand (#2300 T6 S3; it was 64 bits and 2^-400)
constexpr int kReduceFrac = 464;

using Big = std::vector<std::uint32_t>;

std::uint32_t big_div_small(Big& v, std::uint32_t d) {
    std::uint64_t rem = 0;
    for (std::size_t k = v.size(); k-- > 0;) {
        const std::uint64_t cur = (rem << 32) | v[k];
        v[k] = static_cast<std::uint32_t>(cur / d);
        rem = cur % d;
    }
    return static_cast<std::uint32_t>(rem);
}
void big_add(Big& a, const Big& b) {
    std::uint64_t carry = 0;
    for (std::size_t k = 0; k < a.size(); ++k) {
        const std::uint64_t t = static_cast<std::uint64_t>(a[k])
                                + (k < b.size() ? b[k] : 0u) + carry;
        a[k] = static_cast<std::uint32_t>(t);
        carry = t >> 32;
    }
}
void big_sub(Big& a, const Big& b) {
    std::uint64_t borrow = 0;
    for (std::size_t k = 0; k < a.size(); ++k) {
        const std::uint64_t d = static_cast<std::uint64_t>(a[k])
                                - (k < b.size() ? b[k] : 0u) - borrow;
        a[k] = static_cast<std::uint32_t>(d);
        borrow = (d >> 32) & 1;
    }
}
void big_mul_small(Big& a, std::uint32_t m) {
    std::uint64_t carry = 0;
    for (std::size_t k = 0; k < a.size(); ++k) {
        const std::uint64_t t = static_cast<std::uint64_t>(a[k]) * m + carry;
        a[k] = static_cast<std::uint32_t>(t);
        carry = t >> 32;
    }
}
bool big_is_zero(const Big& a) {
    for (std::uint32_t w : a)
        if (w) return false;
    return true;
}
Big big_pow2(int bit, std::size_t words) {
    Big v(words, 0);
    v[static_cast<std::size_t>(bit / 32)] = std::uint32_t{1} << (bit % 32);
    return v;
}

// atan(1/n) * 2^bits, to a few units.
Big big_atan_inv(std::uint32_t n, int bits, std::size_t words) {
    Big power = big_pow2(bits, words);
    big_div_small(power, n);
    Big sum = power;
    const std::uint32_t n2 = n * n;
    for (std::uint32_t k = 1;; ++k) {
        big_div_small(power, n2);
        if (big_is_zero(power)) break;
        Big t = power;
        big_div_small(t, 2 * k + 1);
        if (k & 1) big_sub(sum, t);
        else       big_add(sum, t);
    }
    return sum;
}

Big compute_two_over_pi() {
    // pi * 2^G by Machin, G = Nb + 64; then floor(2^(Nb + G + 1) / that)
    // by restoring division (its top quotient bit is 2^(Nb - 1)).
    const int Nb = kTwoOverPiBits;
    const int G = Nb + 64;
    const std::size_t words = static_cast<std::size_t>(G / 32 + 3);
    Big a5 = big_atan_inv(5, G, words);
    Big a239 = big_atan_inv(239, G, words);
    big_mul_small(a5, 16);
    big_mul_small(a239, 4);
    big_sub(a5, a239);
    const Big& piB = a5;
    // R = 2^(G + 2) - piB (the first quotient bit, 1).
    Big R = big_pow2(G + 2, words);
    big_sub(R, piB);
    Big tp(static_cast<std::size_t>(Nb / 32), 0);
    tp[static_cast<std::size_t>((Nb - 1) / 32)] |= std::uint32_t{1} << ((Nb - 1) % 32);
    for (int bit = Nb - 2; bit >= 0; --bit) {
        shl1_n(R.data(), static_cast<int>(R.size()));
        if (cmp_n(R.data(), piB.data(), static_cast<int>(R.size())) >= 0) {
            sub_n(R.data(), piB.data(), static_cast<int>(R.size()));
            tp[static_cast<std::size_t>(bit / 32)] |= std::uint32_t{1} << (bit % 32);
        }
    }
    return tp;
}

const Big& two_over_pi() {
    static const Big v = compute_two_over_pi();
    return v;
}

bool big_bit(const Big& v, std::int64_t i) {
    if (i < 0) return false;
    const std::size_t k = static_cast<std::size_t>(i / 32);
    return k < v.size() && ((v[k] >> (i % 32)) & 1);
}

}  // namespace

int xf_reduce_pi2(const SoftUnpacked& u, XF& r) {
    XF ax = xf_from_unpacked(u);
    ax.neg = false;
    if (xf_cmp(ax, xf_ldexp(xf_pi(), -2)) <= 0) {
        r = xf_from_unpacked(u);
        return 0;
    }
    // x = m * 2^e (m < 2^128, the significand normalised at bit 127);
    // y = x * 2/pi = m * TP * 2^(e - Nb). Bits of TP worth a multiple of 4
    // drop out (i >= Nb - e + 2); bits below Nb - e - s move y by less
    // than m * 2^-s < 2^(128 - s) — under 2^-336.
    const Big& TP = two_over_pi();
    const std::int64_t Nb = kTwoOverPiBits;
    const std::int64_t e = u.exp - 127;
    const std::int64_t s = kReduceFrac;
    std::int64_t i_hi = Nb - e + 2;
    if (i_hi > Nb) i_hi = Nb;
    const std::int64_t i_lo = Nb - e - s;   // >= 0 for every soft format
    const std::int64_t width = i_hi - i_lo;
    const std::size_t nw = static_cast<std::size_t>(width / 32 + 1);
    Big W(nw, 0);
    for (std::int64_t i = 0; i < width; ++i)
        if (big_bit(TP, i_lo + i))
            W[static_cast<std::size_t>(i / 32)] |= std::uint32_t{1} << (i % 32);
    // Pm = W * m
    Big Pm(nw + 5, 0);
    const std::uint32_t ml[4] = {static_cast<std::uint32_t>(u.sig.lo),
                                 static_cast<std::uint32_t>(u.sig.lo >> 32),
                                 static_cast<std::uint32_t>(u.sig.hi),
                                 static_cast<std::uint32_t>(u.sig.hi >> 32)};
    for (int j = 0; j < 4; ++j) {
        std::uint64_t carry = 0;
        for (std::size_t k = 0; k < nw; ++k) {
            const std::uint64_t t = static_cast<std::uint64_t>(W[k]) * ml[j]
                                    + Pm[k + static_cast<std::size_t>(j)] + carry;
            Pm[k + static_cast<std::size_t>(j)] = static_cast<std::uint32_t>(t);
            carry = t >> 32;
        }
        std::size_t k = nw + static_cast<std::size_t>(j);
        while (carry) {
            const std::uint64_t t = static_cast<std::uint64_t>(Pm[k]) + carry;
            Pm[k] = static_cast<std::uint32_t>(t);
            carry = t >> 32;
            ++k;
        }
    }
    // y mod 4 = bits [s, s+2) . bits [0, s)
    int j = (big_bit(Pm, s) ? 1 : 0) + (big_bit(Pm, s + 1) ? 2 : 0);
    const std::size_t fw = static_cast<std::size_t>(s / 32 + 1);
    Big frac(fw, 0);
    for (std::int64_t i = 0; i < s; ++i)
        if (big_bit(Pm, i))
            frac[static_cast<std::size_t>(i / 32)] |= std::uint32_t{1} << (i % 32);
    bool rneg = false;
    if (big_bit(Pm, s - 1)) {     // frac >= 1/2: round j up, r' = frac - 1
        j += 1;
        Big one = big_pow2(static_cast<int>(s), fw);
        big_sub(one, frac);
        frac = one;
        rneg = true;
    }
    XF rp = pack(rneg, frac.data(), static_cast<int>(fw), 32 * static_cast<std::int64_t>(fw) - s, false);
    r = xf_mul(rp, xf_ldexp(xf_pi(), -1));
    int q = j & 3;
    if (u.neg) {
        r = xf_neg(r);
        q = (4 - q) & 3;
    }
    return q;
}

// ---- the soft-format functions -------------------------------------------------

namespace {

// The exact split of a finite value into its nearest integer's parity
// and the remainder x - n (|x - n| <= 1/2), for the gamma reflection.
void split_nearest(const SoftUnpacked& u, bool& odd, XF& frac, bool& integral) {
    integral = false;
    odd = false;
    if (u.cls != SoftClass::Finite) {
        frac = xf_zero(u.neg);
        integral = true;
        return;
    }
    if (u.exp >= 127) {
        integral = true;
        odd = u.exp == 127 && (u.sig.lo & 1);
        frac = xf_zero(false);
        return;
    }
    bool ip_odd = false;
    Wide fb = u.sig;
    if (u.exp >= 0) {
        const int sh = static_cast<int>(127 - u.exp);
        ip_odd = soft_test(u.sig, sh);
        fb = wide_and(u.sig, soft_mask(sh));
    }
    // frac = fb * 2^(u.exp - 127) (exponent of fb's unit)
    XF f = fb.is_zero() ? xf_zero(false) : xf_from_wide(fb, u.exp - 127, false);
    integral = fb.is_zero();
    // round to nearest: f >= 1/2 -> ip + 1, f - 1
    const bool half_up = !fb.is_zero() && xf_cmp(f, xf_ldexp(xf_one(), -1)) >= 0;
    if (half_up) {
        ip_odd = !ip_odd;
        f = xf_sub(f, xf_one());
    }
    odd = ip_odd;
    if (u.neg) f = xf_neg(f);
    frac = f;
}

// Stirling's series of log Gamma(z), z >= the format's `gamma_shift_limit`:
// (z - 1/2) log z - z + log(2 pi)/2 + sum_{k=1}^{15} B_2k / (2k (2k-1)
// z^(2k-1)); the first omitted term is below 2^-213 at z >= 200 and
// 2^-244 at z >= 400.
XF stirling(const XF& z) {
    static const std::int64_t num[15] = {
        1, -1, 1, -1, 5, -691, 7, -3617, 43867, -174611, 854513,
        -236364091, 8553103, -23749461029LL, 8615841276005LL};
    static const std::int64_t den[15] = {
        6, 30, 42, 30, 66, 2730, 6, 510, 798, 330, 138, 2730, 6, 870, 14322};
    static const XF half_log_2pi =
        xf_ldexp(xf_log(xf_ldexp(xf_pi(), 1)), -1);
    XF r = xf_sub(xf_mul(xf_sub(z, xf_ldexp(xf_one(), -1)), xf_log(z)), z);
    r = xf_add(r, half_log_2pi);
    const XF inv = xf_div(xf_one(), z);
    const XF inv2 = xf_mul(inv, inv);
    XF zp = inv;   // z^-(2k-1)
    for (int k = 1; k <= 15; ++k) {
        const std::int64_t d = den[k - 1] * (2 * k) * (2 * k - 1);
        const XF c = xf_div(xf_from_i64(num[k - 1]), xf_from_i64(d));
        r = xf_add(r, xf_mul(c, zp));
        zp = xf_mul(zp, inv2);
    }
    return r;
}

// Where the Stirling series starts, per format. Near a zero of lgamma
// the result is as small as the format's spacing there (about 2^-p one
// ulp from 1 or 2), so its absolute error must be below about 2^(-2p):
// 2^-226 for binary128, where z >= 200's truncation at 2^-213 was 6551
// ulps at 1 - 2^-113 (1781 at -2.457…; #2300 T6 S3). At z >= 400
// (2^-244) what is left is the evaluator's own error, about 2^-240 by
// estimate once `stirling(x + n) - log prod` cancels two values near
// 2400. For p <= 64 the bound is about 2^-128 and z >= 200 meets it with
// some 85 bits to spare, so those formats keep it: their results are
// unchanged (an A/B of every x87 / binary64 / binary32 lgamma and tgamma
// in the softmath dump), and the doubled shift loop would cost them ~20%
// on small arguments (review of S3). The softmath
// oracle's hard arguments (a few ulps around every zero, every format)
// hold both to the 0.501-ulp bound against mpmath.
std::int64_t gamma_shift_limit(const SoftParams& P) { return P.p > 64 ? 400 : 200; }

// z >= lim by the recurrence: log Gamma(x) = stirling(x + n) - log prod,
// or Gamma(x) = exp(stirling(x + n)) / prod. x > 0.
void gamma_shift(const XF& x, std::int64_t lim_n, XF& z, XF& prod) {
    const XF lim = xf_from_i64(lim_n);
    z = x;
    prod = xf_one();
    while (xf_cmp(z, lim) < 0) {
        prod = xf_mul(prod, z);
        z = xf_add(z, xf_one());
    }
}

XF lgamma_pos(const XF& x, std::int64_t lim) {
    XF z, prod;
    gamma_shift(x, lim, z, prod);
    XF r = stirling(z);
    if (!(prod.exp == 1 && !prod.inexact && xf_cmp(prod, xf_one()) == 0))
        r = xf_sub(r, xf_log(prod));
    return r;
}

XF tgamma_pos(const XF& x, std::int64_t lim) {
    XF z, prod;
    gamma_shift(x, lim, z, prod);
    return xf_div(xf_exp(stirling(z)), prod);
}

const XF& two_over_sqrt_pi() {
    static const XF v = xf_div(xf_from_i64(2), xf_sqrt(xf_pi()));
    return v;
}

// erf(a) for 0 < a < 3 (or more): 2/sqrt(pi) e^(-a^2) sum 2^n a^(2n+1) / (2n+1)!!
XF erf_series(const XF& a) {
    const XF a2 = xf_mul(a, a);
    const XF two_a2 = xf_ldexp(a2, 1);
    XF sum = a, term = a;
    for (std::uint32_t n = 1; n < 100000; ++n) {
        term = xf_div_small(xf_mul(term, two_a2), 2 * n + 1);
        if (term.zero || term.exp < sum.exp - 272) break;
        sum = xf_add(sum, term);
    }
    return xf_mul(xf_mul(two_over_sqrt_pi(), xf_exp(xf_neg(a2))), sum);
}

// erfc(a) for a >= 3 by Laplace's continued fraction, evaluated backward:
// erfc a = e^(-a^2) / (sqrt(pi) (a + (1/2)/(a + 1/(a + (3/2)/(a + ...))))).
XF erfc_cf(const XF& a) {
    std::uint32_t n = 60;
    if (xf_cmp(a, xf_from_i64(15)) < 0) n = 120;
    if (xf_cmp(a, xf_from_i64(8)) < 0) n = 220;
    if (xf_cmp(a, xf_from_i64(5)) < 0) n = 420;
    XF f = a;
    for (std::uint32_t k = n; k >= 1; --k)
        f = xf_add(a, xf_div(xf_ldexp(xf_from_i64(k), -1), f));
    const XF a2 = xf_mul(a, a);
    return xf_div(xf_mul(xf_exp(xf_neg(a2)), xf_ldexp(two_over_sqrt_pi(), -1)), f);
}

XF xf_cbrt_pos(const XF& x) {
    // Newton from above: y <- (2y + x / y^2) / 3, y0 = 2^ceil(exp / 3).
    std::int64_t e = x.exp;
    std::int64_t c = e >= 0 ? (e + 2) / 3 : -((-e) / 3);
    XF y = xf_ldexp(xf_one(), c);
    for (int i = 0; i < 14; ++i)
        y = xf_div_small(xf_add(xf_ldexp(y, 1), xf_div(x, xf_mul(y, y))), 3);
    return y;
}

}  // namespace

int soft_gamma_sign(const SoftFloat& a) {
    const SoftUnpacked u = soft_unpack(a, soft_params(a.fmt));
    if (u.cls == SoftClass::Zero) return u.neg ? -1 : 1;
    if (u.cls != SoftClass::Finite || !u.neg) return 1;
    bool odd = false, integral = false;
    XF fraction;
    split_nearest(u, odd, fraction, integral);
    // At negative integer poles the sign convention is +1. Away from
    // poles Gamma(x) is negative precisely when floor(x) is odd.
    if (integral) return 1;
    return (fraction.neg ? !odd : odd) ? -1 : 1;
}

SoftFloat soft_transcendental(SoftMathOp op, const SoftFloat& a,
                              const SoftFloat& b, const SoftFloat& c,
                              const ::target::NanRules& nan) {
    const ::target::FloatFormat f = a.fmt;
    const SoftParams P = soft_params(f, nan);
    const SoftUnpacked u = soft_unpack(a, P);
    const SoftUnpacked v = soft_unpack(b, P);
    const bool fin = u.cls == SoftClass::Finite;
    const bool isz = u.cls == SoftClass::Zero;
    const bool isinf = u.cls == SoftClass::Inf;
    auto R = [&](const XF& x) { return xf_round(x, f); };
    auto X = [&](const SoftUnpacked& w) { return xf_from_unpacked(w); };
    // A NaN operand, quieted; an invalid encoding -> the real indefinite.
    auto qnan = [&](const SoftUnpacked& w) {
        return w.cls == SoftClass::Invalid ? soft_indefinite(f, P)
                                           : soft_pack_nan(f, P, w);
    };
    // A domain error's NaN. `generated`: the one an invalid operation
    // produces — the target's default NaN (negative on x86, positive on
    // aarch64); otherwise the constant glibc returns (`NAN`, positive on
    // every target).
    auto dnan = [&](bool generated) {
        return generated ? soft_default_nan(f, P) : soft_glibc_nan_constant(f, P);
    };
    auto inf = [&](bool neg) { return soft_inf(f, P, neg); };
    auto zero = [&](bool neg) { return soft_zero(f, neg); };
    auto one = [&](bool neg) { return R(xf_from_i64(neg ? -1 : 1)); };
    const bool nan_in = soft_nan_or_invalid(u);
    auto big = [&](const SoftUnpacked& w, int lg2) {   // |w| >= 2^lg2
        return w.cls == SoftClass::Inf || (w.cls == SoftClass::Finite && w.exp >= lg2);
    };
    const XF xa = X(u);
    const XF ax = xf_abs(xa);
    const XF pi = xf_pi();
    const XF half_pi = xf_ldexp(pi, -1);

    switch (op) {
    case SoftMathOp::Exp:
    case SoftMathOp::Exp2: {
        if (nan_in) return qnan(u);
        if (isinf) return u.neg ? zero(false) : inf(false);
        if (isz) return one(false);
        if (big(u, 15)) return u.neg ? R(xf_ldexp(xf_one(), -40000)) : inf(false);
        if (op == SoftMathOp::Exp2) {
            bool odd = false, integral = false;
            XF fr;
            split_nearest(u, odd, fr, integral);
            if (integral) return R(xf_ldexp(xf_one(), xf_round_i64(xa)));
            return R(xf_exp(xf_mul(xa, xf_ln2())));
        }
        return R(xf_exp(xa));
    }
    case SoftMathOp::Expm1:
        if (nan_in) return qnan(u);
        if (isinf) return u.neg ? one(true) : inf(false);
        if (isz) return a;
        if (big(u, 15)) return u.neg ? one(true) : inf(false);
        return R(xf_expm1(xa));
    case SoftMathOp::Log:
    case SoftMathOp::Log10:
    case SoftMathOp::Log2: {
        if (nan_in) return qnan(u);
        if (isz) return inf(true);
        // the domain error's NaN: generated (the default NaN) or glibc's
        // positive `NAN` constant — a fact of the target's library per
        // function (`NanRules::libm_log_nan_generated`; tools/nan-oracle.sh)
        if (u.neg)
            return dnan(op == SoftMathOp::Log10
                            ? ::target::nan_fact(soft_nan_rules(P).libm_log10_nan_generated,
                                                 "libm_log10_nan_generated")
                            : ::target::nan_fact(soft_nan_rules(P).libm_log_nan_generated,
                                                 "libm_log_nan_generated"));
        if (isinf) return a;
        XF l = xf_log(xa);
        if (op == SoftMathOp::Log10) l = xf_div(l, xf_ln10());
        if (op == SoftMathOp::Log2) {
            if (u.sig == soft_bit(127)) return R(xf_from_i64(u.exp));
            l = xf_div(l, xf_ln2());
        }
        return R(l);
    }
    case SoftMathOp::Log1p: {
        if (nan_in) {
            SoftFloat r = qnan(u);
            if (u.cls == SoftClass::NaN
                && ::target::nan_fact(soft_nan_rules(P).libm_log1p_nan_unsigned, "libm_log1p_nan_unsigned"))
                r.se = static_cast<std::uint16_t>(r.se & 0x7fff);
            return r;
        }
        if (isz) return a;
        const int cm1 = xf_cmp(xa, xf_from_i64(-1));
        if (isinf) return u.neg ? dnan(true) : a;
        if (cm1 == 0) return inf(true);
        if (cm1 < 0) return dnan(true);
        return R(xf_log1p(xa));
    }
    case SoftMathOp::Pow: {
        auto snan = [&](const SoftUnpacked& q) {
            return q.cls == SoftClass::Invalid || (q.cls == SoftClass::NaN && !soft_is_quiet(q));
        };
        // pow(x, ±0) = pow(1, y) = 1 even for a quiet NaN; a signalling
        // NaN operand propagates (glibc).
        if (snan(u) || snan(v)) return soft_lib_nan2(::target::LibmFn::Pow, f, P, u, v);
        if (v.cls == SoftClass::Zero) return one(false);
        if (fin && !u.neg && u.exp == 0 && u.sig == soft_bit(127))
            return one(false);
        if (nan_in || soft_nan_or_invalid(v)) return soft_lib_nan2(::target::LibmFn::Pow, f, P, u, v);
        bool yodd = false, yint = false;
        XF yfr;
        split_nearest(v, yodd, yfr, yint);
        if (!yint) yodd = false;
        const bool yneg = v.neg;
        if (isz) {
            if (yneg) return yodd ? inf(u.neg) : inf(false);
            return yodd ? zero(u.neg) : zero(false);
        }
        if (v.cls == SoftClass::Inf) {
            const int c1 = isinf ? 1 : xf_cmp(ax, xf_one());
            if (c1 == 0) return one(false);   // (-1)^±inf
            if ((c1 < 0) != yneg) return zero(false);
            return inf(false);
        }
        if (isinf) {
            if (u.neg) {
                if (yneg) return zero(yodd);
                return inf(yodd);
            }
            return yneg ? zero(false) : inf(false);
        }
        bool rneg = false;
        if (u.neg) {
            if (!yint)
                return dnan(::target::nan_fact(soft_nan_rules(P).libm_pow_nan_generated,
                                               "libm_pow_nan_generated"));
            rneg = yodd;
        }
        const XF y = X(v);
        XF r;
        if (yint && v.exp <= 6) {
            // |y| <= 127: binary powering, exact while the power fits 256 bits
            std::int64_t n = xf_round_i64(y);
            const bool inv = n < 0;
            if (inv) n = -n;
            XF base = ax;
            r = xf_one();
            while (n) {
                if (n & 1) r = xf_mul(r, base);
                n >>= 1;
                if (n) base = xf_mul(base, base);
            }
            if (inv) r = xf_div(xf_one(), r);
        } else if (yint && u.sig == soft_bit(127) && v.exp < 30) {
            r = xf_ldexp(xf_one(), u.exp * xf_round_i64(y));   // 2^(k y), exact
        } else {
            const XF t = xf_mul(y, xf_log(ax));
            if (!t.zero && t.exp > 15) r = t.neg ? xf_ldexp(xf_one(), -40000)
                                                 : xf_ldexp(xf_one(), 40000);
            else r = xf_exp(t);
        }
        r.neg = rneg;
        return R(r);
    }
    case SoftMathOp::Cbrt:
        if (nan_in) return qnan(u);
        if (isz || isinf) return a;
        {
            XF r = xf_cbrt_pos(ax);
            r.neg = u.neg;
            return R(r);
        }
    case SoftMathOp::Hypot:
    case SoftMathOp::Hypot3: {
        const SoftUnpacked w = soft_unpack(c, P);
        const bool three = op == SoftMathOp::Hypot3;
        auto snan = [&](const SoftUnpacked& q) {
            return q.cls == SoftClass::Invalid || (q.cls == SoftClass::NaN && !soft_is_quiet(q));
        };
        const bool any_snan = snan(u) || snan(v) || (three && snan(w));
        const bool any_inf = u.cls == SoftClass::Inf || v.cls == SoftClass::Inf
                             || (three && w.cls == SoftClass::Inf);
        const bool any_nan = nan_in || soft_nan_or_invalid(v)
                             || (three && soft_nan_or_invalid(w));
        if (any_inf && !any_snan) return inf(false);
        if (any_nan) {
            // hypot(x, y) is the C library's (its two-NaN choice). The
            // three-operand form is not what std::hypot(x, y, z) runs:
            // std/cmath spells libstdc++'s `__hypot3` (fabs first, so a
            // NaN loses its sign); this op stays the engine's
            // correctly-rounded one, the format's propagation over the
            // operands as given
            SoftFloat r = three ? soft_propagate_nan(f, P, u, v)
                                : soft_lib_nan2(::target::LibmFn::Hypot, f, P, u, v);
            if (three) {
                const SoftUnpacked ur = soft_unpack(r, P);
                if (soft_nan_or_invalid(ur) || soft_nan_or_invalid(w))
                    r = soft_propagate_nan(f, P, soft_nan_or_invalid(ur) ? ur : w,
                                           soft_nan_or_invalid(ur) ? w : ur);
            }
            return r;
        }
        XF s = xf_add(xf_mul(xa, xa), xf_mul(X(v), X(v)));
        if (three) s = xf_add(s, xf_mul(X(w), X(w)));
        return R(xf_sqrt(s));
    }
    case SoftMathOp::Sin:
    case SoftMathOp::Cos:
    case SoftMathOp::Tan: {
        if (nan_in) return qnan(u);
        if (isinf) return dnan(true);
        if (isz) return op == SoftMathOp::Cos ? one(false) : a;
        XF r;
        const int q = xf_reduce_pi2(u, r);
        const XF s = xf_sin_small(r), co = xf_cos_small(r);
        if (op == SoftMathOp::Sin) {
            const XF t = (q & 1) ? co : s;
            return R(q >= 2 ? xf_neg(t) : t);
        }
        if (op == SoftMathOp::Cos) {
            const XF t = (q & 1) ? s : co;
            return R((q == 1 || q == 2) ? xf_neg(t) : t);
        }
        return R((q & 1) ? xf_neg(xf_div(co, s)) : xf_div(s, co));
    }
    case SoftMathOp::Asin:
    case SoftMathOp::Acos: {
        if (nan_in) {
            // glibc's acosl returns a NaN operand without its sign
            SoftFloat r = qnan(u);
            // glibc's x87 acosl returns a NaN without its sign
            if (op == SoftMathOp::Acos && u.cls == SoftClass::NaN
                && ::target::nan_fact(soft_nan_rules(P).libm_x87, "libm_x87"))
                r.se = static_cast<std::uint16_t>(r.se & 0x7fff);
            return r;
        }
        const int c1 = xf_cmp(ax, xf_one());
        if (isinf || c1 > 0)
            return dnan(::target::nan_fact(soft_nan_rules(P).libm_asin_acos_nan_generated,
                                           "libm_asin_acos_nan_generated"));
        if (op == SoftMathOp::Asin) {
            if (isz) return a;
            if (c1 == 0) return R(u.neg ? xf_neg(half_pi) : half_pi);
            const XF d = xf_sqrt(xf_mul(xf_sub(xf_one(), xa), xf_add(xf_one(), xa)));
            return R(xf_atan(xf_div(xa, d)));
        }
        if (c1 == 0) return u.neg ? R(pi) : zero(false);
        if (isz) return R(half_pi);
        const XF t = xf_sqrt(xf_div(xf_sub(xf_one(), xa), xf_add(xf_one(), xa)));
        return R(xf_ldexp(xf_atan(t), 1));
    }
    case SoftMathOp::Atan:
        if (nan_in) return qnan(u);
        if (isinf) return R(u.neg ? xf_neg(half_pi) : half_pi);
        if (isz) return a;
        return R(xf_atan(xa));
    case SoftMathOp::Atan2: {
        // atan2(y = a, x = b)
        if (nan_in || soft_nan_or_invalid(v)) return soft_lib_nan2(::target::LibmFn::Atan2, f, P, u, v);
        const bool yn = u.neg, xn = v.neg;
        auto sgn = [&](const XF& t) { return R(yn ? xf_neg(t) : t); };
        if (isz) {
            if (xn) return sgn(pi);
            return zero(yn);
        }
        if (v.cls == SoftClass::Zero) return sgn(half_pi);
        if (isinf) {
            if (v.cls == SoftClass::Inf)
                return sgn(xn ? xf_mul(pi, xf_div_small(xf_from_i64(3), 4))
                              : xf_ldexp(pi, -2));
            return sgn(half_pi);
        }
        if (v.cls == SoftClass::Inf) return xn ? sgn(pi) : zero(yn);
        const XF th = xf_atan(xf_div(ax, xf_abs(X(v))));
        return sgn(xn ? xf_sub(pi, th) : th);
    }
    case SoftMathOp::Sinh:
    case SoftMathOp::Cosh:
    case SoftMathOp::Tanh: {
        if (nan_in) return qnan(u);
        if (op == SoftMathOp::Cosh) {
            if (isinf || big(u, 15)) return inf(false);
            if (isz) return one(false);
            const XF ex = xf_exp(ax);
            return R(xf_ldexp(xf_add(ex, xf_div(xf_one(), ex)), -1));
        }
        if (isz) return a;
        if (op == SoftMathOp::Sinh) {
            if (isinf || big(u, 15)) return inf(u.neg);
            const XF E = xf_expm1(ax);
            XF r = xf_ldexp(xf_add(E, xf_div(E, xf_add(E, xf_one()))), -1);
            r.neg = u.neg;
            return R(r);
        }
        if (isinf || big(u, 8)) return one(u.neg);
        const XF E2 = xf_expm1(xf_ldexp(ax, 1));
        XF r = xf_div(E2, xf_add(E2, xf_from_i64(2)));
        r.neg = u.neg;
        return R(r);
    }
    case SoftMathOp::Asinh: {
        if (nan_in) return qnan(u);
        if (isz || isinf) return a;
        const XF a2 = xf_mul(ax, ax);
        const XF t = xf_add(ax, xf_div(a2, xf_add(xf_one(), xf_sqrt(xf_add(xf_one(), a2)))));
        XF r = xf_log1p(t);
        r.neg = u.neg;
        return R(r);
    }
    case SoftMathOp::Acosh: {
        if (nan_in) return qnan(u);
        if (isinf && !u.neg) return a;
        const int c1 = xf_cmp(xa, xf_one());
        if (u.neg || c1 < 0)
            return dnan(::target::nan_fact(soft_nan_rules(P).libm_acosh_atanh_nan_generated,
                                           "libm_acosh_atanh_nan_generated"));
        if (c1 == 0) return zero(false);
        const XF t = xf_sub(xa, xf_one());
        return R(xf_log1p(xf_add(t, xf_sqrt(xf_add(xf_ldexp(t, 1), xf_mul(t, t))))));
    }
    case SoftMathOp::Atanh: {
        if (nan_in) return qnan(u);
        if (isz) return a;
        const int c1 = xf_cmp(ax, xf_one());
        if (isinf || c1 > 0)
            return dnan(::target::nan_fact(soft_nan_rules(P).libm_acosh_atanh_nan_generated,
                                           "libm_acosh_atanh_nan_generated"));
        if (c1 == 0) return inf(u.neg);
        XF r = xf_ldexp(xf_log1p(xf_div(xf_ldexp(ax, 1), xf_sub(xf_one(), ax))), -1);
        r.neg = u.neg;
        return R(r);
    }
    case SoftMathOp::Erf: {
        if (nan_in) return qnan(u);
        if (isz) return a;
        if (isinf || big(u, 7)) return one(u.neg);
        XF r;
        if (xf_cmp(ax, xf_from_i64(3)) < 0) r = erf_series(ax);
        else r = xf_sub(xf_one(), erfc_cf(ax));
        r.neg = u.neg;
        return R(r);
    }
    case SoftMathOp::Erfc: {
        if (nan_in) return qnan(u);
        if (isz) return one(false);
        if (isinf) return u.neg ? R(xf_from_i64(2)) : zero(false);
        if (u.neg) {
            if (big(u, 7)) return R(xf_from_i64(2));
            const XF e = xf_cmp(ax, xf_from_i64(3)) < 0
                             ? erf_series(ax) : xf_sub(xf_one(), erfc_cf(ax));
            return R(xf_add(xf_one(), e));
        }
        if (big(u, 7)) return R(xf_ldexp(xf_one(), -40000));
        if (xf_cmp(ax, xf_from_i64(3)) < 0) return R(xf_sub(xf_one(), erf_series(ax)));
        return R(erfc_cf(ax));
    }
    case SoftMathOp::Tgamma: {
        if (nan_in) return qnan(u);
        if (isz) return inf(u.neg);
        const bool tg_gen = ::target::nan_fact(soft_nan_rules(P).libm_tgamma_nan_generated,
                                               "libm_tgamma_nan_generated");
        if (isinf) return u.neg ? dnan(tg_gen) : a;
        bool odd = false, integral = false;
        XF fr;
        split_nearest(u, odd, fr, integral);
        if (!u.neg) {
            if (big(u, 11)) return inf(false);   // > 2048 overflows every format
            return R(tgamma_pos(xa, gamma_shift_limit(P)));
        }
        if (integral) return dnan(tg_gen);
        // x < 0: floor(x) odd <=> Gamma(x) < 0. floor(x) = n - 1 when
        // x - n < 0 (n the nearest integer), n otherwise.
        const bool floor_odd = fr.neg ? !odd : odd;
        if (big(u, 11)) {   // |Gamma(x)| < 2^-17000: underflows to a signed zero
            XF t = xf_ldexp(xf_one(), -40000);
            t.neg = floor_odd;
            return R(t);
        }
        // Gamma(x) = pi / (sin(pi x) Gamma(1 - x)), sin(pi x) = (-1)^n sin(pi f).
        XF sn = xf_sin_small(xf_mul(pi, fr));
        if (odd) sn = xf_neg(sn);
        const XF g1 = tgamma_pos(xf_sub(xf_one(), xa), gamma_shift_limit(P));
        return R(xf_div(pi, xf_mul(sn, g1)));
    }
    case SoftMathOp::Lgamma: {
        if (nan_in) return qnan(u);
        if (isinf) return inf(false);
        if (isz) return inf(false);
        bool odd = false, integral = false;
        XF fr;
        split_nearest(u, odd, fr, integral);
        if (!u.neg) {
            if (integral && (u.exp == 0 || (u.exp == 1 && u.sig == soft_bit(127))))
                return zero(false);   // lgamma(1) = lgamma(2) = +0
            return R(lgamma_pos(xa, gamma_shift_limit(P)));
        }
        if (integral) return inf(false);
        // log|Gamma(x)| = log(pi / |sin(pi f)|) - log Gamma(1 - x)
        const XF sn = xf_abs(xf_sin_small(xf_mul(pi, fr)));
        return R(xf_sub(xf_log(xf_div(pi, sn)), lgamma_pos(xf_sub(xf_one(), xa), gamma_shift_limit(P))));
    }
    default:
        break;
    }
    return dnan(true);
}

}  // namespace ir
