#pragma once

#include "parser/ast.h"

#include <cstdint>
#include <optional>

namespace ast_literals {

// Decode one character code unit from phase 5's little-endian payload.
// The prefix selects width and this target's signedness (signed char /
// wchar_t, unsigned char8_t / char16_t / char32_t). Refuse multi-unit
// prefixed payloads. A suffix is deliberately ignored: cooked literal operators
// consume this same payload. Expression evaluators must handle the suffix.
inline std::optional<std::int64_t> character_value(const Node& literal) {
    if (literal.kind != NodeKind::CharLit) {
        return std::nullopt;
    }
    unsigned width = 1;
    bool is_signed = true;
    switch (literal.keyword_id) {
        case KeywordId::Char8T:  is_signed = false; break;
        case KeywordId::Char16T: width = 2; is_signed = false; break;
        case KeywordId::Char32T: width = 4; is_signed = false; break;
        case KeywordId::WCharT:  width = 4; break;
        default: break;
    }
    if (literal.text.empty()) return std::int64_t{0};
    // Ordinary multicharacter literals have implementation-defined values.
    // Preserve cpplet's existing first-byte policy; prefixed literals must
    // contain exactly one code unit.
    if (width == 1 && literal.keyword_id != KeywordId::Char8T
        && literal.text.size() > 1) {
        return static_cast<std::int64_t>(
            static_cast<unsigned char>(literal.text[0]));
    }
    if (literal.text.size() != width) return std::nullopt;
    std::int64_t value = 0;
    for (unsigned i = 0; i < width; ++i) {
        value |= static_cast<std::int64_t>(
                     static_cast<unsigned char>(literal.text[i])) << (8 * i);
    }
    const unsigned bits = width * 8;
    if (is_signed && (value & (std::int64_t{1} << (bits - 1)))) {
        value -= std::int64_t{1} << bits;
    }
    return value;
}

}  // namespace ast_literals
