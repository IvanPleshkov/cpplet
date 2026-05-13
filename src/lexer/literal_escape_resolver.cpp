#include "lexer/literal_escape_resolver.h"

#include "lexer/named_character_table.h"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string_view>
#include <utility>

namespace {

// Element width (bytes per code unit) for each literal prefix. The value
// determines how content code points and numeric escape values are encoded
// into the result. We pick wchar_t width = 4 (32-bit) for portability;
// WASM has no native wchar_t so any choice is implementation-defined.
int element_width(std::string_view prefix) {
    if (prefix == "u")  return 2;  // char16_t,  UTF-16 LE
    if (prefix == "U")  return 4;  // char32_t,  UTF-32 LE
    if (prefix == "L")  return 4;  // wchar_t,   UTF-32 LE (our choice)
    return 1;                       // "" or "u8", UTF-8 bytes
}

void append_le(std::string& out, std::uint32_t value, int width) {
    for (int b = 0; b < width; ++b) {
        out.push_back(static_cast<char>((value >> (8 * b)) & 0xFF));
    }
}

// Encode a Unicode code point as element units of the given width and
// append to `out`. Surrogates and out-of-range code points are replaced
// by U+FFFD.
void append_code_point(std::string& out, std::uint32_t cp, int width) {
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
    } else if (width == 2) {
        // UTF-16 LE.
        if (cp < 0x10000) {
            append_le(out, cp, 2);
        } else {
            const std::uint32_t adj = cp - 0x10000;
            append_le(out, 0xD800 + (adj >> 10), 2);
            append_le(out, 0xDC00 + (adj & 0x3FF), 2);
        }
    } else {
        // UTF-32 LE (width == 4).
        append_le(out, cp, 4);
    }
}

// Decode one UTF-8 sequence from s[i..end). Returns bytes consumed (1..4)
// and writes the decoded code point. Malformed sequences yield U+FFFD and
// advance one byte so the caller makes forward progress.
std::size_t decode_utf8(std::string_view s, std::size_t i, std::size_t end,
                        std::uint32_t& out_cp) {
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

int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

}  // namespace

LiteralEscapeResolver::LiteralEscapeResolver(Diagnostics& diagnostics,
                                             std::string_view file_path)
    : diagnostics_(diagnostics), file_path_(file_path) {}

std::vector<PreprocessedToken> LiteralEscapeResolver::run(
    const std::vector<PreprocessedToken>& input) {
    std::vector<PreprocessedToken> out;
    out.reserve(input.size());
    for (const PreprocessedToken& token : input) {
        if (token.kind != PreprocessedTokenKind::StringLiteral
            && token.kind != PreprocessedTokenKind::CharacterLiteral) {
            out.push_back(token);
            continue;
        }
        const char quote = (token.kind == PreprocessedTokenKind::StringLiteral)
                               ? '"' : '\'';
        std::string resolved =
            resolve_literal(token.lexeme, quote, token.location);
        resolved_storage_.emplace_back(std::move(resolved));
        PreprocessedToken result = token;
        result.lexeme = resolved_storage_.back();
        out.push_back(result);
    }
    return out;
}

std::string LiteralEscapeResolver::resolve_literal(std::string_view lexeme,
                                                   char quote,
                                                   SourceLocation lexeme_loc) const {
    // Encoding prefix is everything before the opening quote.
    std::size_t prefix_end = 0;
    while (prefix_end < lexeme.size() && lexeme[prefix_end] != quote) {
        ++prefix_end;
    }
    if (prefix_end >= lexeme.size()) return std::string(lexeme);

    // Raw string literals carry an extra `R` after the encoding prefix
    // (`R"(...)"`, `LR"(...)"`, `u8R"(...)"`, etc.). Detect that here so we
    // can compute the element width on the *encoding* prefix only and route
    // content handling through the raw-copy branch below.
    const bool is_raw = quote == '"'
        && prefix_end > 0
        && lexeme[prefix_end - 1] == 'R';
    const std::string_view encoding_prefix =
        lexeme.substr(0, is_raw ? prefix_end - 1 : prefix_end);
    const int width = element_width(encoding_prefix);

    // Find the closing quote by an escape-aware forward scan so that any
    // user-defined-literal suffix (`"hello"_s`) past the closing quote is
    // preserved verbatim. The closing quote isn't necessarily the last byte
    // of the lexeme.
    // Raw strings: copy the bytes between `(` and `)<delim>"` verbatim,
    // re-encoding to the target element width if needed. Escape sequences
    // are NOT recognised inside a raw string per [lex.string].
    if (is_raw) {
        const std::size_t paren_open = lexeme.find('(', prefix_end + 1);
        const std::size_t close_quote = lexeme.rfind('"');
        if (paren_open == std::string_view::npos
            || close_quote <= prefix_end) {
            return std::string(lexeme);  // malformed; pass through
        }
        const std::size_t delim_len = paren_open - (prefix_end + 1);
        const std::size_t paren_close = close_quote - delim_len - 1;

        std::string result;
        result.reserve(lexeme.size());
        result.append(encoding_prefix);      // drops the `R`
        result.push_back(quote);
        const std::string_view content_view =
            lexeme.substr(paren_open + 1, paren_close - (paren_open + 1));
        if (width == 1) {
            result.append(content_view);
        } else {
            std::size_t i = 0;
            while (i < content_view.size()) {
                std::uint32_t cp;
                const std::size_t n =
                    decode_utf8(content_view, i, content_view.size(), cp);
                append_code_point(result, cp, width);
                i += n;
            }
        }
        result.push_back(quote);
        result.append(lexeme.substr(close_quote + 1));  // ud-suffix
        return result;
    }

    std::size_t content_end = lexeme.size();
    {
        std::size_t scan = prefix_end + 1;
        while (scan < lexeme.size()) {
            if (lexeme[scan] == '\\' && scan + 1 < lexeme.size()) {
                scan += 2;
                continue;
            }
            if (lexeme[scan] == quote) {
                content_end = scan;
                break;
            }
            ++scan;
        }
    }

    std::string result;
    result.reserve(lexeme.size());
    result.append(lexeme.substr(0, prefix_end + 1));  // prefix + opening quote

    auto warn = [&](std::string message) {
        DiagnosticLocation dloc;
        dloc.file = std::string(file_path_);
        dloc.line = lexeme_loc.line;
        dloc.column = lexeme_loc.column;
        diagnostics_.warning(std::move(dloc), std::move(message));
    };

    std::size_t i = prefix_end + 1;
    while (i < content_end) {
        const char c = lexeme[i];
        if (c != '\\') {
            if (width == 1) {
                // UTF-8 source bytes pass through unchanged.
                result.push_back(c);
                ++i;
            } else {
                std::uint32_t cp;
                const std::size_t n = decode_utf8(lexeme, i, content_end, cp);
                append_code_point(result, cp, width);
                i += n;
            }
            continue;
        }

        ++i;  // consume the backslash
        if (i >= content_end) break;
        const char esc = lexeme[i];
        switch (esc) {
            case 'n':  append_le(result, '\n', width); ++i; break;
            case 't':  append_le(result, '\t', width); ++i; break;
            case 'r':  append_le(result, '\r', width); ++i; break;
            case '\\': append_le(result, '\\', width); ++i; break;
            case '\'': append_le(result, '\'', width); ++i; break;
            case '"':  append_le(result, '"',  width); ++i; break;
            case 'a':  append_le(result, '\a', width); ++i; break;
            case 'b':  append_le(result, '\b', width); ++i; break;
            case 'f':  append_le(result, '\f', width); ++i; break;
            case 'v':  append_le(result, '\v', width); ++i; break;
            case '?':  append_le(result, '?',  width); ++i; break;
            case 'x': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    // C++23 delimited form `\x{H...}`.
                    ++i;
                    std::uint32_t value = 0;
                    int digits = 0;
                    while (i < content_end && lexeme[i] != '}') {
                        const int d = hex_digit_value(lexeme[i]);
                        if (d < 0) break;
                        value = value * 16 + static_cast<std::uint32_t>(d);
                        ++i;
                        ++digits;
                    }
                    if (digits > 0 && i < content_end && lexeme[i] == '}') {
                        ++i;
                        append_le(result, value, width);
                    } else {
                        warn("malformed '\\x{...}' escape sequence");
                        append_le(result, 'x', width);
                    }
                    break;
                }
                // Greedy hex: consume all hex digits, value -> width bytes LE.
                std::uint32_t value = 0;
                int digits = 0;
                while (i < content_end) {
                    const int d = hex_digit_value(lexeme[i]);
                    if (d < 0) break;
                    value = value * 16 + static_cast<std::uint32_t>(d);
                    ++i;
                    ++digits;
                }
                if (digits == 0) {
                    warn("'\\x' escape with no hex digits");
                    append_le(result, 'x', width);
                } else {
                    append_le(result, value, width);
                }
                break;
            }
            case 'o': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    ++i;
                    std::uint32_t value = 0;
                    int digits = 0;
                    while (i < content_end && lexeme[i] != '}') {
                        const char oc = lexeme[i];
                        if (oc < '0' || oc > '7') break;
                        value = value * 8 + static_cast<std::uint32_t>(oc - '0');
                        ++i;
                        ++digits;
                    }
                    if (digits > 0 && i < content_end && lexeme[i] == '}') {
                        ++i;
                        append_le(result, value, width);
                    } else {
                        warn("malformed '\\o{...}' escape sequence");
                        append_le(result, 'o', width);
                    }
                } else {
                    warn("unknown escape sequence '\\o' (did you mean '\\o{...}'?)");
                    append_le(result, 'o', width);
                }
                break;
            }
            case 'u': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    ++i;
                    std::uint32_t cp = 0;
                    int digits = 0;
                    while (i < content_end && lexeme[i] != '}') {
                        const int d = hex_digit_value(lexeme[i]);
                        if (d < 0) break;
                        cp = cp * 16 + static_cast<std::uint32_t>(d);
                        ++i;
                        ++digits;
                    }
                    if (digits > 0 && i < content_end && lexeme[i] == '}') {
                        ++i;
                        append_code_point(result, cp, width);
                    } else {
                        warn("malformed '\\u{...}' escape sequence");
                        append_le(result, 'u', width);
                    }
                    break;
                }
                std::uint32_t cp = 0;
                int collected = 0;
                while (collected < 4 && i < content_end) {
                    const int d = hex_digit_value(lexeme[i]);
                    if (d < 0) break;
                    cp = cp * 16 + static_cast<std::uint32_t>(d);
                    ++i;
                    ++collected;
                }
                if (collected == 4) {
                    append_code_point(result, cp, width);
                } else {
                    warn("'\\u' escape needs 4 hex digits");
                    append_le(result, 'u', width);
                }
                break;
            }
            case 'U': {
                ++i;
                std::uint32_t cp = 0;
                int collected = 0;
                while (collected < 8 && i < content_end) {
                    const int d = hex_digit_value(lexeme[i]);
                    if (d < 0) break;
                    cp = cp * 16 + static_cast<std::uint32_t>(d);
                    ++i;
                    ++collected;
                }
                if (collected == 8) {
                    append_code_point(result, cp, width);
                } else {
                    warn("'\\U' escape needs 8 hex digits");
                    append_le(result, 'U', width);
                }
                break;
            }
            case 'N': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    ++i;
                    const std::size_t name_start = i;
                    while (i < content_end && lexeme[i] != '}') ++i;
                    if (i < content_end && lexeme[i] == '}') {
                        const std::string_view name =
                            lexeme.substr(name_start, i - name_start);
                        ++i;
                        if (const auto cp = lookup_named_character(name)) {
                            append_code_point(result, *cp, width);
                        } else {
                            warn(std::string("unknown Unicode character name '")
                                 + std::string(name) + "'");
                            append_code_point(result, 0xFFFD, width);
                        }
                    } else {
                        warn("unterminated '\\N{...}' escape sequence");
                        append_le(result, 'N', width);
                    }
                } else {
                    warn("'\\N' must be followed by '{NAME}'");
                    append_le(result, 'N', width);
                }
                break;
            }
            default:
                if (esc >= '0' && esc <= '7') {
                    std::uint32_t value = 0;
                    int count = 0;
                    while (count < 3 && i < content_end
                           && lexeme[i] >= '0' && lexeme[i] <= '7') {
                        value = value * 8
                              + static_cast<std::uint32_t>(lexeme[i] - '0');
                        ++i;
                        ++count;
                    }
                    append_le(result, value, width);
                } else {
                    // Unrecognised escape: emit the character verbatim. The
                    // character is from the source character set (ASCII for
                    // legal cases), so encoding it via append_le matches the
                    // width-dependent element layout.
                    char msg[64];
                    std::snprintf(msg, sizeof(msg),
                                  "unknown escape sequence '\\%c'", esc);
                    warn(msg);
                    append_le(result, static_cast<std::uint8_t>(esc), width);
                    ++i;
                }
                break;
        }
    }

    if (content_end < lexeme.size() && lexeme[content_end] == quote) {
        result += quote;
        // Append any user-defined-literal suffix verbatim (the bytes past
        // the closing quote).
        result.append(lexeme.substr(content_end + 1));
    }
    return result;
}
