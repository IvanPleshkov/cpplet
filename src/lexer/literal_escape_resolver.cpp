#include "lexer/literal_escape_resolver.h"

#include "lexer/named_character_table.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace {

// Encodes a Unicode code point as 1-4 UTF-8 bytes appended to `out`.
// Surrogates and out-of-range code points are replaced by U+FFFD.
void append_utf8(std::string& out, std::uint32_t code_point) {
    if ((code_point >= 0xD800 && code_point <= 0xDFFF)
        || code_point > 0x10FFFF) {
        code_point = 0xFFFD;
    }
    if (code_point <= 0x7F) {
        out.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

}  // namespace

LiteralEscapeResolver::LiteralEscapeResolver() = default;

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
        std::string resolved = resolve_literal(token.lexeme, quote);
        resolved_storage_.emplace_back(std::move(resolved));
        PreprocessedToken result = token;
        result.lexeme = resolved_storage_.back();
        out.push_back(result);
    }
    return out;
}

std::string LiteralEscapeResolver::resolve_literal(std::string_view lexeme,
                                                   char quote) const {
    // Step over any encoding prefix (L, u, u8, U) by finding the first quote.
    std::size_t prefix_end = 0;
    while (prefix_end < lexeme.size() && lexeme[prefix_end] != quote) {
        ++prefix_end;
    }
    if (prefix_end >= lexeme.size()) return std::string(lexeme);

    // Determine where the content ends. The lexeme should normally end with
    // the closing quote; tolerate unterminated input by reading to EOF.
    std::size_t content_end = lexeme.size();
    if (content_end > prefix_end + 1 && lexeme[content_end - 1] == quote) {
        --content_end;
    }

    std::string result;
    result.reserve(lexeme.size());
    result.append(lexeme.substr(0, prefix_end + 1));  // prefix + opening quote

    std::size_t i = prefix_end + 1;
    while (i < content_end) {
        const char c = lexeme[i];
        if (c != '\\') {
            result += c;
            ++i;
            continue;
        }

        ++i;  // consume the backslash
        if (i >= content_end) break;
        const char esc = lexeme[i];
        switch (esc) {
            case 'n':  result += '\n'; ++i; break;
            case 't':  result += '\t'; ++i; break;
            case 'r':  result += '\r'; ++i; break;
            case '\\': result += '\\'; ++i; break;
            case '\'': result += '\''; ++i; break;
            case '"':  result += '"';  ++i; break;
            case 'a':  result += '\a'; ++i; break;
            case 'b':  result += '\b'; ++i; break;
            case 'f':  result += '\f'; ++i; break;
            case 'v':  result += '\v'; ++i; break;
            case '?':  result += '?';  ++i; break;
            case 'x': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    // C++23 delimited form `\x{H...}` with arbitrary digit count.
                    ++i;  // consume '{'
                    std::uint32_t value = 0;
                    int digits = 0;
                    while (i < content_end && lexeme[i] != '}') {
                        const int digit = hex_digit_value(lexeme[i]);
                        if (digit < 0) break;
                        value = value * 16 + static_cast<std::uint32_t>(digit);
                        ++i;
                        ++digits;
                    }
                    if (digits > 0 && i < content_end && lexeme[i] == '}') {
                        ++i;  // consume '}'
                        // Values larger than 0xFF are ill-formed in a byte
                        // literal per the standard; we truncate to the low
                        // byte (matches what most compilers do practically).
                        result += static_cast<char>(value & 0xFF);
                    } else {
                        result += 'x';  // malformed delimited form
                    }
                    break;
                }
                int value = 0;
                int count = 0;
                while (count < 2 && i < content_end) {
                    const int digit = hex_digit_value(lexeme[i]);
                    if (digit < 0) break;
                    value = value * 16 + digit;
                    ++i;
                    ++count;
                }
                result += static_cast<char>(value);
                break;
            }
            case 'o': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    // C++23 delimited octal `\o{O...}`.
                    ++i;  // consume '{'
                    std::uint32_t value = 0;
                    int digits = 0;
                    while (i < content_end && lexeme[i] != '}') {
                        const char c = lexeme[i];
                        if (c < '0' || c > '7') break;
                        value = value * 8 + static_cast<std::uint32_t>(c - '0');
                        ++i;
                        ++digits;
                    }
                    if (digits > 0 && i < content_end && lexeme[i] == '}') {
                        ++i;  // consume '}'
                        result += static_cast<char>(value & 0xFF);
                    } else {
                        result += 'o';  // malformed
                    }
                } else {
                    // Plain `\o` not followed by `{` is not a recognised
                    // escape; emit the letter as-is (consistent with other
                    // unknown escapes).
                    result += 'o';
                }
                break;
            }
            case 'u': {
                ++i;
                if (i < content_end && lexeme[i] == '{') {
                    // C++23 delimited `\u{H...}` — arbitrary hex digits.
                    ++i;  // consume '{'
                    std::uint32_t code_point = 0;
                    int digits = 0;
                    while (i < content_end && lexeme[i] != '}') {
                        const int digit = hex_digit_value(lexeme[i]);
                        if (digit < 0) break;
                        code_point =
                            code_point * 16 + static_cast<std::uint32_t>(digit);
                        ++i;
                        ++digits;
                    }
                    if (digits > 0 && i < content_end && lexeme[i] == '}') {
                        ++i;  // consume '}'
                        append_utf8(result, code_point);
                    } else {
                        result += 'u';  // malformed
                    }
                    break;
                }
                std::uint32_t code_point = 0;
                int collected = 0;
                while (collected < 4 && i < content_end) {
                    const int digit = hex_digit_value(lexeme[i]);
                    if (digit < 0) break;
                    code_point = code_point * 16 + static_cast<std::uint32_t>(digit);
                    ++i;
                    ++collected;
                }
                if (collected == 4) {
                    append_utf8(result, code_point);
                } else {
                    result += 'u';  // malformed UCN: keep the letter, drop nothing else
                }
                break;
            }
            case 'U': {
                ++i;
                std::uint32_t code_point = 0;
                int collected = 0;
                while (collected < 8 && i < content_end) {
                    const int digit = hex_digit_value(lexeme[i]);
                    if (digit < 0) break;
                    code_point = code_point * 16 + static_cast<std::uint32_t>(digit);
                    ++i;
                    ++collected;
                }
                if (collected == 8) {
                    append_utf8(result, code_point);
                } else {
                    result += 'U';
                }
                break;
            }
            case 'N': {
                ++i;  // consume 'N'
                if (i < content_end && lexeme[i] == '{') {
                    ++i;  // consume '{'
                    const std::size_t name_start = i;
                    while (i < content_end && lexeme[i] != '}') ++i;
                    if (i < content_end && lexeme[i] == '}') {
                        const std::string_view name =
                            lexeme.substr(name_start, i - name_start);
                        ++i;  // consume '}'
                        if (const auto cp = lookup_named_character(name)) {
                            append_utf8(result, *cp);
                        } else {
                            // Unknown name — emit U+FFFD so the failure is
                            // visible (a proper compiler would diagnose).
                            append_utf8(result, 0xFFFD);
                        }
                    } else {
                        result += 'N';  // unterminated `\N{...`
                    }
                } else {
                    result += 'N';
                }
                break;
            }
            default:
                if (esc >= '0' && esc <= '7') {
                    int value = 0;
                    int count = 0;
                    while (count < 3 && i < content_end
                           && lexeme[i] >= '0' && lexeme[i] <= '7') {
                        value = value * 8 + (lexeme[i] - '0');
                        ++i;
                        ++count;
                    }
                    result += static_cast<char>(value);
                } else {
                    // Unrecognised escape: keep the character verbatim.
                    result += esc;
                    ++i;
                }
                break;
        }
    }

    if (content_end < lexeme.size() && lexeme[content_end] == quote) {
        result += quote;
    }
    return result;
}
