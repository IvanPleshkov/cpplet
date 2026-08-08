#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// The single Unicode codec shared by the translation phases that have to
// move literal content between encodings: phase 5 (literal escape
// resolution, `literal_escape_resolver.cpp`) and phase 6 (string literal
// concatenation, `string_literal_concatenator.cpp`).
//
// These two used to carry hand-maintained copies of the same UTF-8 decoder
// with *divergent* validation: the phase-5 copy rejected overlong forms and
// surrogate code points, the phase-6 copy did not — so `"<C0><AF>" u"z"`
// decoded the overlong sequence back to U+002F while `u"<C0><AF>"` alone
// produced U+FFFD (#312). One codec, one validation policy.
//
// Policy: a malformed sequence yields U+FFFD and consumes exactly one byte,
// so the caller always makes forward progress and one replacement character
// is emitted per bad byte. Rejected are: unexpected continuation / invalid
// lead bytes, truncated sequences, overlong forms, UTF-16 surrogate code
// points and anything above U+10FFFF.
namespace unicode {

// Decode one UTF-8 sequence from `s[i..end)`. Returns the number of bytes
// consumed (1..4) and writes the decoded code point to `out_cp`.
inline std::size_t decode_utf8(std::string_view s, std::size_t i,
                               std::size_t end, std::uint32_t& out_cp) {
    const std::uint8_t b0 = static_cast<std::uint8_t>(s[i]);
    if (b0 < 0x80) {
        out_cp = b0;
        return 1;
    }
    auto cont = [&](std::size_t off, std::uint8_t& b) -> bool {
        if (i + off >= end) return false;
        b = static_cast<std::uint8_t>(s[i + off]);
        return (b & 0xC0) == 0x80;
    };
    std::uint8_t b1, b2, b3;
    if ((b0 & 0xE0) == 0xC0) {
        if (!cont(1, b1)) { out_cp = 0xFFFD; return 1; }
        std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        if (cp < 0x80) { out_cp = 0xFFFD; return 1; }  // overlong
        out_cp = cp;
        return 2;
    }
    if ((b0 & 0xF0) == 0xE0) {
        if (!cont(1, b1) || !cont(2, b2)) { out_cp = 0xFFFD; return 1; }
        std::uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6)
                         | (b2 & 0x3Fu);
        if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out_cp = 0xFFFD; return 1;
        }
        out_cp = cp;
        return 3;
    }
    if ((b0 & 0xF8) == 0xF0) {
        if (!cont(1, b1) || !cont(2, b2) || !cont(3, b3)) {
            out_cp = 0xFFFD; return 1;
        }
        std::uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12)
                         | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        if (cp < 0x10000 || cp > 0x10FFFF) {
            out_cp = 0xFFFD; return 1;
        }
        out_cp = cp;
        return 4;
    }
    out_cp = 0xFFFD;
    return 1;
}

// Decode one UTF-16 LE code unit pair from `s[i..end)`. Returns the number
// of bytes consumed; an unpaired high surrogate or a trailing odd byte
// yields U+FFFD.
inline std::size_t decode_utf16le(std::string_view s, std::size_t i,
                                  std::size_t end, std::uint32_t& out_cp) {
    if (i + 1 >= end) { out_cp = 0xFFFD; return end - i; }
    const std::uint32_t unit = static_cast<std::uint8_t>(s[i])
                             | (static_cast<std::uint32_t>(
                                    static_cast<std::uint8_t>(s[i + 1])) << 8);
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        // High surrogate: expect a low surrogate next.
        if (i + 3 < end) {
            const std::uint32_t low =
                static_cast<std::uint8_t>(s[i + 2])
                | (static_cast<std::uint32_t>(
                       static_cast<std::uint8_t>(s[i + 3])) << 8);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                out_cp = 0x10000 + (((unit - 0xD800) << 10) | (low - 0xDC00));
                return 4;
            }
        }
        out_cp = 0xFFFD;
        return 2;
    }
    out_cp = unit;
    return 2;
}

// Decode one UTF-32 LE code unit from `s[i..end)`; a trailing partial unit
// yields U+FFFD.
inline std::size_t decode_utf32le(std::string_view s, std::size_t i,
                                  std::size_t end, std::uint32_t& out_cp) {
    if (i + 3 >= end) { out_cp = 0xFFFD; return end - i; }
    out_cp = static_cast<std::uint8_t>(s[i])
           | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i + 1])) << 8)
           | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i + 2])) << 16)
           | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i + 3])) << 24);
    return 4;
}

// Encode `cp` as code units of the given element width (1 = UTF-8,
// 2 = UTF-16 LE, 4 = UTF-32 LE) and append them to `out`. Surrogates and
// out-of-range code points are replaced by U+FFFD.
inline void encode_code_point(std::string& out, std::uint32_t cp, int width) {
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (width == 1) {
        // UTF-8.
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        return;
    }
    auto append_le = [&out](std::uint32_t value, int bytes) {
        for (int b = 0; b < bytes; ++b) {
            out.push_back(static_cast<char>((value >> (8 * b)) & 0xFF));
        }
    };
    if (width == 2) {
        // UTF-16 LE.
        if (cp < 0x10000) {
            append_le(cp, 2);
        } else {
            const std::uint32_t adj = cp - 0x10000;
            append_le(0xD800 + (adj >> 10), 2);
            append_le(0xDC00 + (adj & 0x3FF), 2);
        }
        return;
    }
    // UTF-32 LE (width == 4).
    append_le(cp, 4);
}

}  // namespace unicode
