#pragma once

// #2300 T6 S2 — the NaN result of a floating operation the executor
// computes on the HOST (binary32 / binary64 `+ - * /`): the host gives
// the value, but which NaN comes out — its sign, which operand's payload
// — is a target fact, and an aarch64 host answers `inf - inf` with +NaN
// where x86 gives -NaN. So a NaN result is rebuilt from the operands by
// the target's rules (`target::NanRules`); any other result is the
// host's, which IEEE 754 makes exact.
//
// Header-only, plain C++17 over the IEEE interchange bits, so
// tools/nan-oracle.cpp tests the very function the executor runs.

#include <cstdint>
#include <cstring>
#include <stdexcept>

#include "target/target.h"

namespace ir {

// `U` the format's bits, FRAC its fraction width (23 for binary32, 52 for
// binary64). `a`, `b` the operands as the operation saw them (`a` first,
// before any sign change of a subtrahend: no unit flips a NaN's sign).
template <typename U, int FRAC>
U target_nan_bits(const ::target::NanRules& rules, U a, U b, U host) {
    const U sign = static_cast<U>(U{1} << (sizeof(U) * 8 - 1));
    const U frac_mask = static_cast<U>((U{1} << FRAC) - 1);
    const U exp_mask = static_cast<U>(~sign & ~frac_mask);
    const U quiet = static_cast<U>(U{1} << (FRAC - 1));
    // (The NaN test is spelled out, not a lambda: a closure in a function
    // template multiplies the self-interp lowering time, #2568.)
    if (!((host & exp_mask) == exp_mask && (host & frac_mask) != 0)) return host;
    if (!rules.set())
        throw std::logic_error("floating NaN result without the target's NaN rules");
    // the hardware-computed formats keep their operand order (a format
    // whose operators swap is computed by the soft engine)
    if (::target::nan_fact(rules.commutative_operands_swapped, "commutative_operands_swapped"))
        throw std::logic_error("hardware NaN result for a format whose operators swap operands");
    const bool an = (a & exp_mask) == exp_mask && (a & frac_mask) != 0;
    const bool bn = (b & exp_mask) == exp_mask && (b & frac_mask) != 0;
    if (!an && !bn) {   // an invalid operation: the default NaN
        U r = static_cast<U>(exp_mask | quiet);
        if (::target::nan_fact(rules.default_payload_all_ones, "default_payload_all_ones"))
            r = static_cast<U>(exp_mask | frac_mask);
        if (::target::nan_fact(rules.default_negative, "default_negative"))
            r = static_cast<U>(r | sign);
        return r;
    }
    const bool as = an && !(a & quiet), bs = bn && !(b & quiet);
    U r;
    switch (rules.propagation) {
    case ::target::NanPropagation::FirstNaN:
        r = an ? a : b;
        break;
    case ::target::NanPropagation::SignalingFirst:
        r = as ? a : bs ? b : an ? a : b;
        break;
    case ::target::NanPropagation::X87:
        // Intel SDM vol. 1 table 4-7 over the payloads: a QNaN beats an
        // SNaN; of two of a kind the larger significand, of equal ones the
        // positive.
        if (an && bn && as != bs) {
            r = as ? b : a;
        } else if (an && bn) {
            const U ma = static_cast<U>(a & frac_mask & ~quiet);
            const U mb = static_cast<U>(b & frac_mask & ~quiet);
            if (ma != mb) r = ma > mb ? a : b;
            else r = (a & sign) ? b : a;
        } else {
            r = an ? a : b;
        }
        break;
    default:
        throw std::logic_error("floating NaN result: unset NaN propagation rule");
    }
    return static_cast<U>(r | quiet);
}

template <typename F>
F target_nan(const ::target::NanRules& rules, F a, F b, F host) {
    static_assert(sizeof(F) == 4 || sizeof(F) == 8, "binary32 or binary64");
    if (sizeof(F) == 4) {
        std::uint32_t ab, bb, hb;
        std::memcpy(&ab, &a, 4); std::memcpy(&bb, &b, 4); std::memcpy(&hb, &host, 4);
        const std::uint32_t r = target_nan_bits<std::uint32_t, 23>(rules, ab, bb, hb);
        F out; std::memcpy(&out, &r, 4);
        return out;
    }
    std::uint64_t ab, bb, hb;
    std::memcpy(&ab, &a, 8); std::memcpy(&bb, &b, 8); std::memcpy(&hb, &host, 8);
    const std::uint64_t r = target_nan_bits<std::uint64_t, 52>(rules, ab, bb, hb);
    F out; std::memcpy(&out, &r, 8);
    return out;
}

}  // namespace ir
