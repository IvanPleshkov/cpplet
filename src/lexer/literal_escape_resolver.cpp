#include "lexer/literal_escape_resolver.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace {

// Curated subset of Unicode names usable in C++23 `\N{NAME}` escapes. The
// full Unicode database is megabytes; we ship the most commonly hand-written
// characters (Greek letters used in math, common math/punctuation symbols,
// currency, arrows, basic Latin diacritics, and a handful of widely used
// emoji). Names match the canonical Unicode Character Database spelling
// (case-sensitive, exact).
struct NamedCharacter {
    const char* name;
    std::uint32_t code_point;
};

constexpr NamedCharacter kNamedCharacters[] = {
    // Greek small letters (U+03B1 .. U+03C9). Note: the canonical Unicode
    // name uses LAMDA (no B); LAMBDA is a common alias and is included too.
    {"GREEK SMALL LETTER ALPHA",      0x03B1},
    {"GREEK SMALL LETTER BETA",       0x03B2},
    {"GREEK SMALL LETTER GAMMA",      0x03B3},
    {"GREEK SMALL LETTER DELTA",      0x03B4},
    {"GREEK SMALL LETTER EPSILON",    0x03B5},
    {"GREEK SMALL LETTER ZETA",       0x03B6},
    {"GREEK SMALL LETTER ETA",        0x03B7},
    {"GREEK SMALL LETTER THETA",      0x03B8},
    {"GREEK SMALL LETTER IOTA",       0x03B9},
    {"GREEK SMALL LETTER KAPPA",      0x03BA},
    {"GREEK SMALL LETTER LAMDA",      0x03BB},
    {"GREEK SMALL LETTER LAMBDA",     0x03BB},
    {"GREEK SMALL LETTER MU",         0x03BC},
    {"GREEK SMALL LETTER NU",         0x03BD},
    {"GREEK SMALL LETTER XI",         0x03BE},
    {"GREEK SMALL LETTER OMICRON",    0x03BF},
    {"GREEK SMALL LETTER PI",         0x03C0},
    {"GREEK SMALL LETTER RHO",        0x03C1},
    {"GREEK SMALL LETTER FINAL SIGMA",0x03C2},
    {"GREEK SMALL LETTER SIGMA",      0x03C3},
    {"GREEK SMALL LETTER TAU",        0x03C4},
    {"GREEK SMALL LETTER UPSILON",    0x03C5},
    {"GREEK SMALL LETTER PHI",        0x03C6},
    {"GREEK SMALL LETTER CHI",        0x03C7},
    {"GREEK SMALL LETTER PSI",        0x03C8},
    {"GREEK SMALL LETTER OMEGA",      0x03C9},

    // Greek capital letters (math subset).
    {"GREEK CAPITAL LETTER DELTA",   0x0394},
    {"GREEK CAPITAL LETTER THETA",   0x0398},
    {"GREEK CAPITAL LETTER LAMDA",   0x039B},
    {"GREEK CAPITAL LETTER LAMBDA",  0x039B},
    {"GREEK CAPITAL LETTER PI",      0x03A0},
    {"GREEK CAPITAL LETTER SIGMA",   0x03A3},
    {"GREEK CAPITAL LETTER PHI",     0x03A6},
    {"GREEK CAPITAL LETTER PSI",     0x03A8},
    {"GREEK CAPITAL LETTER OMEGA",   0x03A9},

    // Math.
    {"INFINITY",                     0x221E},
    {"LESS-THAN OR EQUAL TO",        0x2264},
    {"GREATER-THAN OR EQUAL TO",     0x2265},
    {"NOT EQUAL TO",                 0x2260},
    {"IDENTICAL TO",                 0x2261},
    {"PLUS-MINUS SIGN",              0x00B1},
    {"MULTIPLICATION SIGN",          0x00D7},
    {"DIVISION SIGN",                0x00F7},
    {"DEGREE SIGN",                  0x00B0},
    {"MICRO SIGN",                   0x00B5},
    {"SQUARE ROOT",                  0x221A},
    {"N-ARY SUMMATION",              0x2211},
    {"N-ARY PRODUCT",                0x220F},
    {"INTEGRAL",                     0x222B},
    {"PARTIAL DIFFERENTIAL",         0x2202},
    {"NABLA",                        0x2207},
    {"EMPTY SET",                    0x2205},
    {"ELEMENT OF",                   0x2208},
    {"LOGICAL AND",                  0x2227},
    {"LOGICAL OR",                   0x2228},
    {"NOT SIGN",                     0x00AC},
    {"FOR ALL",                      0x2200},
    {"THERE EXISTS",                 0x2203},

    // Currency.
    {"EURO SIGN",                    0x20AC},
    {"POUND SIGN",                   0x00A3},
    {"YEN SIGN",                     0x00A5},
    {"CENT SIGN",                    0x00A2},

    // Punctuation.
    {"EM DASH",                          0x2014},
    {"EN DASH",                          0x2013},
    {"HORIZONTAL ELLIPSIS",              0x2026},
    {"LEFT DOUBLE QUOTATION MARK",       0x201C},
    {"RIGHT DOUBLE QUOTATION MARK",      0x201D},
    {"LEFT SINGLE QUOTATION MARK",       0x2018},
    {"RIGHT SINGLE QUOTATION MARK",      0x2019},
    {"COPYRIGHT SIGN",                   0x00A9},
    {"REGISTERED SIGN",                  0x00AE},
    {"TRADE MARK SIGN",                  0x2122},
    {"SECTION SIGN",                     0x00A7},
    {"PILCROW SIGN",                     0x00B6},
    {"DAGGER",                           0x2020},
    {"DOUBLE DAGGER",                    0x2021},
    {"BULLET",                           0x2022},
    {"NO-BREAK SPACE",                   0x00A0},

    // Arrows.
    {"LEFTWARDS ARROW",                  0x2190},
    {"UPWARDS ARROW",                    0x2191},
    {"RIGHTWARDS ARROW",                 0x2192},
    {"DOWNWARDS ARROW",                  0x2193},
    {"RIGHTWARDS DOUBLE ARROW",          0x21D2},

    // Latin small letters with common diacritics.
    {"LATIN SMALL LETTER A WITH ACUTE",       0x00E1},
    {"LATIN SMALL LETTER A WITH GRAVE",       0x00E0},
    {"LATIN SMALL LETTER A WITH CIRCUMFLEX",  0x00E2},
    {"LATIN SMALL LETTER A WITH TILDE",       0x00E3},
    {"LATIN SMALL LETTER A WITH DIAERESIS",   0x00E4},
    {"LATIN SMALL LETTER A WITH RING ABOVE",  0x00E5},
    {"LATIN SMALL LETTER E WITH ACUTE",       0x00E9},
    {"LATIN SMALL LETTER E WITH GRAVE",       0x00E8},
    {"LATIN SMALL LETTER E WITH CIRCUMFLEX",  0x00EA},
    {"LATIN SMALL LETTER E WITH DIAERESIS",   0x00EB},
    {"LATIN SMALL LETTER I WITH ACUTE",       0x00ED},
    {"LATIN SMALL LETTER I WITH CIRCUMFLEX",  0x00EE},
    {"LATIN SMALL LETTER I WITH DIAERESIS",   0x00EF},
    {"LATIN SMALL LETTER O WITH ACUTE",       0x00F3},
    {"LATIN SMALL LETTER O WITH CIRCUMFLEX",  0x00F4},
    {"LATIN SMALL LETTER O WITH TILDE",       0x00F5},
    {"LATIN SMALL LETTER O WITH DIAERESIS",   0x00F6},
    {"LATIN SMALL LETTER O WITH STROKE",      0x00F8},
    {"LATIN SMALL LETTER U WITH ACUTE",       0x00FA},
    {"LATIN SMALL LETTER U WITH CIRCUMFLEX",  0x00FB},
    {"LATIN SMALL LETTER U WITH DIAERESIS",   0x00FC},
    {"LATIN SMALL LETTER C WITH CEDILLA",     0x00E7},
    {"LATIN SMALL LETTER N WITH TILDE",       0x00F1},
    {"LATIN SMALL LETTER SHARP S",            0x00DF},
    {"LATIN SMALL LETTER AE",                 0x00E6},
    {"LATIN SMALL LIGATURE OE",               0x0153},

    // Latin capital letters (selected).
    {"LATIN CAPITAL LETTER C WITH CEDILLA",   0x00C7},
    {"LATIN CAPITAL LETTER N WITH TILDE",     0x00D1},
    {"LATIN CAPITAL LETTER A WITH RING ABOVE",0x00C5},
    {"LATIN CAPITAL LETTER AE",               0x00C6},
    {"LATIN CAPITAL LETTER O WITH STROKE",    0x00D8},

    // Emoji (a handful of widely used ones).
    {"GRINNING FACE",                         0x1F600},
    {"FACE WITH TEARS OF JOY",                0x1F602},
    {"ROCKET",                                0x1F680},
    {"PARTY POPPER",                          0x1F389},
    {"WHITE HEAVY CHECK MARK",                0x2705},
    {"CROSS MARK",                            0x274C},
    {"SPARKLES",                              0x2728},
};

std::optional<std::uint32_t> lookup_named_character(std::string_view name) {
    for (const auto& entry : kNamedCharacters) {
        if (entry.name == name) return entry.code_point;
    }
    return std::nullopt;
}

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
