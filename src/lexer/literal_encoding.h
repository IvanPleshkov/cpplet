#pragma once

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

}  // namespace literal_encoding
