#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "target/target.h"

// D12 (#2300 T4, docs/design/target-abi.md §3.1) — the encoding of a
// character / string literal's payload, which phases 5 (escape
// resolution) and 6 (concatenation) write and every later reader decodes
// (`ast_literals::character_value`, the IR's `char_lit_element_shape`,
// the executor's StringConst cells).
//
// A literal of encoding prefix P is a sequence of code units of P's
// character KIND ([lex.ccon], [lex.string]): none `char`, `u8` `char8_t`,
// `u` `char16_t`, `U` `char32_t`, `L` `wchar_t`. The size of a code unit
// is the TARGET's representation of that kind (`TargetInfo::int_rep(k)
// .size`), never a hand table — and the encoding form follows from it:
// 1 byte UTF-8, 2 bytes UTF-16, 4 bytes UTF-32 (a 2-byte `wchar_t` is
// UTF-16, as on every such ABI). Units are stored little-endian in the
// payload whatever the target's byte order: the payload is the lexer's
// channel to the IR, not target memory (that is the byte heap's, T7).
namespace literal_encoding {

inline target::IntKind prefix_kind(std::string_view prefix) {
    if (prefix == "u8") return target::IntKind::Char8;
    if (prefix == "u")  return target::IntKind::Char16;
    if (prefix == "U")  return target::IntKind::Char32;
    if (prefix == "L")  return target::IntKind::WChar;
    return target::IntKind::Char;
}

// The code-unit size (bytes) of prefix P on the target, or 0 when the
// target's kind has a size no encoding form exists for here (anything but
// 1, 2, 4) — the caller reports it, never substitutes.
inline int code_unit_bytes(std::string_view prefix, const target::TargetInfo& ti) {
    const int sz = ti.int_rep(prefix_kind(prefix)).size;
    return sz == 1 || sz == 2 || sz == 4 ? sz : 0;
}

// The VALUE of a character literal of kind `k` whose payload phase 5 wrote: its code unit
// read with the kind's size and signedness on the target (`char` and `wchar_t` are signed on
// both x86 descriptions, `char8_t` / `char16_t` / `char32_t` never). A prefixed payload that is
// not exactly one code unit is refused (the literal is ill-formed: [lex.ccon]/3).
inline std::optional<std::int64_t> character_value(target::IntKind k, std::string_view payload,
                                                   const target::TargetInfo& ti) {
    // An ordinary multicharacter literal: an `int` whose value is
    // implementation-defined ([lex.ccon]/3). g++ and clang pack the bytes
    // big-endian (`'ab'` is `'a' * 256 + 'b'`, `'abcd'` 0x61626364),
    // keep the last `sizeof(int)` of them (`'abcde'` is `'bcde'`, with a
    // warning) and read the result as a signed `int`
    // (`'\xff\xff\xff\xff'` is -1); so does cpplet.
    const bool several = k == target::IntKind::Char && payload.size() > 1;
    const target::IntKind read_as = several ? target::IntKind::Int : k;
    const target::ScalarRep rep = ti.int_rep(read_as);
    if (rep.size == 0 || rep.size > 8) return std::nullopt;
    if (k != target::IntKind::Char && !payload.empty() && payload.size() != rep.size) return std::nullopt;
    std::uint64_t unit = 0;
    if (several) {
        for (const char c : payload) unit = (unit << 8) | static_cast<unsigned char>(c);
    } else {
        for (std::size_t i = 0; i < payload.size(); ++i)
            unit |= static_cast<std::uint64_t>(static_cast<unsigned char>(payload[i])) << (8 * i);
    }
    const unsigned bits = static_cast<unsigned>(rep.size) * 8;
    if (bits < 64) unit &= (std::uint64_t{1} << bits) - 1;
    std::int64_t value = static_cast<std::int64_t>(unit);
    if (bits < 64 && ti.is_signed(read_as) && (unit & (std::uint64_t{1} << (bits - 1))))
        value -= std::int64_t{1} << bits;
    return value;
}

}  // namespace literal_encoding
