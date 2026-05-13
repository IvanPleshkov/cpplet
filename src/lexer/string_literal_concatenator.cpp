#include "lexer/string_literal_concatenator.h"

#include <cstdint>

namespace {

struct LiteralParts {
    std::string_view prefix;     // "", "L", "u", "U", "u8"
    std::string_view content;    // bytes between the quotes (post-phase-5)
    std::string_view ud_suffix;  // user-defined-literal suffix (or empty)
};

LiteralParts split_literal(std::string_view lexeme) {
    std::size_t open = 0;
    while (open < lexeme.size() && lexeme[open] != '"') ++open;
    if (open == lexeme.size()) return {lexeme, {}, {}};
    // Phase-5 output has no escape sequences left; the bytes between the
    // quotes are raw content (possibly including a `"` byte from `\"`).
    // The closing quote is therefore the *last* `"` in the lexeme — any
    // following bytes form the optional ud-suffix (which by grammar is an
    // identifier and cannot contain `"`).
    const std::size_t close = lexeme.rfind('"');
    if (close == open) {
        return {lexeme.substr(0, open), lexeme.substr(open + 1), {}};
    }
    return {lexeme.substr(0, open),
            lexeme.substr(open + 1, close - (open + 1)),
            lexeme.substr(close + 1)};
}

int element_width(std::string_view prefix) {
    if (prefix == "u")  return 2;
    if (prefix == "U")  return 4;
    if (prefix == "L")  return 4;
    return 1;
}

// Read one element from `content` starting at `i` at the given width and
// decode it back to a code point. For width 2 this reconstructs UTF-16
// (including surrogate pairs); for width 1 it consumes one UTF-8 sequence.
// Returns the number of bytes consumed; writes the code point to `out_cp`.
std::size_t decode_one(std::string_view content, std::size_t i, int width,
                       std::uint32_t& out_cp) {
    if (width == 1) {
        // UTF-8.
        const std::uint8_t b0 = static_cast<std::uint8_t>(content[i]);
        if (b0 < 0x80) { out_cp = b0; return 1; }
        auto cont = [&](std::size_t off, std::uint8_t& b) {
            if (i + off >= content.size()) return false;
            b = static_cast<std::uint8_t>(content[i + off]);
            return (b & 0xC0) == 0x80;
        };
        std::uint8_t b1, b2, b3;
        if ((b0 & 0xE0) == 0xC0 && cont(1, b1)) {
            out_cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            return 2;
        }
        if ((b0 & 0xF0) == 0xE0 && cont(1, b1) && cont(2, b2)) {
            out_cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            return 3;
        }
        if ((b0 & 0xF8) == 0xF0 && cont(1, b1) && cont(2, b2) && cont(3, b3)) {
            out_cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12)
                   | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            return 4;
        }
        out_cp = 0xFFFD;
        return 1;
    }
    if (width == 2) {
        if (i + 1 >= content.size()) { out_cp = 0xFFFD; return content.size() - i; }
        std::uint32_t unit = static_cast<std::uint8_t>(content[i])
                           | (static_cast<std::uint8_t>(content[i + 1]) << 8);
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            // High surrogate: expect a low surrogate next.
            if (i + 3 < content.size()) {
                std::uint32_t low = static_cast<std::uint8_t>(content[i + 2])
                                  | (static_cast<std::uint8_t>(content[i + 3]) << 8);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    out_cp = 0x10000
                           + (((unit - 0xD800) << 10) | (low - 0xDC00));
                    return 4;
                }
            }
            out_cp = 0xFFFD;
            return 2;
        }
        out_cp = unit;
        return 2;
    }
    // width == 4
    if (i + 3 >= content.size()) { out_cp = 0xFFFD; return content.size() - i; }
    out_cp = static_cast<std::uint8_t>(content[i])
          | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(content[i + 1])) << 8)
          | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(content[i + 2])) << 16)
          | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(content[i + 3])) << 24);
    return 4;
}

void encode_one(std::string& out, std::uint32_t cp, int width) {
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (width == 1) {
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
        if (cp < 0x10000) {
            out.push_back(static_cast<char>(cp & 0xFF));
            out.push_back(static_cast<char>((cp >> 8) & 0xFF));
        } else {
            const std::uint32_t adj = cp - 0x10000;
            const std::uint32_t hi = 0xD800 + (adj >> 10);
            const std::uint32_t lo = 0xDC00 + (adj & 0x3FF);
            out.push_back(static_cast<char>(hi & 0xFF));
            out.push_back(static_cast<char>((hi >> 8) & 0xFF));
            out.push_back(static_cast<char>(lo & 0xFF));
            out.push_back(static_cast<char>((lo >> 8) & 0xFF));
        }
    } else {
        for (int b = 0; b < 4; ++b) {
            out.push_back(static_cast<char>((cp >> (8 * b)) & 0xFF));
        }
    }
}

// Common encoding-prefix rule from [lex.string]/13. The pair is symmetric;
// equal prefixes yield themselves, and any prefix combined with "" yields
// the non-empty one. Mismatched non-empty prefixes are ill-formed — we
// keep the first one and proceed (best-effort, until a diagnostic system
// is in place).
std::string_view common_prefix(std::string_view a, std::string_view b) {
    if (a == b)        return a;
    if (a.empty())     return b;
    if (b.empty())     return a;
    return a;  // ill-formed: pick the first.
}

}  // namespace

StringLiteralConcatenator::StringLiteralConcatenator(
    Diagnostics& diagnostics, std::string_view file_path)
    : diagnostics_(diagnostics), file_path_(file_path) {}

std::vector<PreprocessedToken> StringLiteralConcatenator::run(
    const std::vector<PreprocessedToken>& input) {
    std::vector<PreprocessedToken> out;
    out.reserve(input.size());
    for (const PreprocessedToken& token : input) {
        if (token.kind == PreprocessedTokenKind::StringLiteral
            && !out.empty()
            && out.back().kind == PreprocessedTokenKind::StringLiteral) {
            merged_storage_.emplace_back(
                merge_lexemes(out.back(), token));
            out.back().lexeme = merged_storage_.back();
            continue;
        }
        out.push_back(token);
    }
    return out;
}

std::string StringLiteralConcatenator::merge_lexemes(
    const PreprocessedToken& left, const PreprocessedToken& right) {
    const LiteralParts l = split_literal(left.lexeme);
    const LiteralParts r = split_literal(right.lexeme);
    const std::string_view target_prefix = common_prefix(l.prefix, r.prefix);
    const int target_width = element_width(target_prefix);
    // Same merging rule for ud-suffixes: equal suffix or only one present.
    // Mismatched non-empty suffixes are ill-formed per [lex.string]; we
    // keep the first as a best-effort placeholder.
    const std::string_view target_ud_suffix = common_prefix(l.ud_suffix,
                                                            r.ud_suffix);

    auto emit_mismatch = [&](std::string what,
                             std::string_view la, std::string_view ra) {
        DiagnosticLocation dloc;
        dloc.file = std::string(file_path_);
        dloc.line = right.location.line;
        dloc.column = right.location.column;
        std::string msg = "incompatible " + what + " in adjacent string literals";
        if (!la.empty()) { msg += " ("; msg += la; msg += " vs "; }
        else             { msg += " (no prefix vs "; }
        if (!ra.empty()) { msg += ra; msg += ")"; }
        else             { msg += "no prefix)"; }
        diagnostics_.error(std::move(dloc), std::move(msg));
    };

    // Per [lex.string], mismatched non-empty encoding prefixes or
    // ud-suffixes in concatenation is ill-formed. Diagnose.
    if (!l.prefix.empty() && !r.prefix.empty() && l.prefix != r.prefix) {
        emit_mismatch("encoding prefixes", l.prefix, r.prefix);
    }
    if (!l.ud_suffix.empty() && !r.ud_suffix.empty()
        && l.ud_suffix != r.ud_suffix) {
        emit_mismatch("user-defined-literal suffixes",
                      l.ud_suffix, r.ud_suffix);
    }

    std::string result;
    result.reserve(left.lexeme.size() + right.lexeme.size());
    result.append(target_prefix);
    result.push_back('"');

    auto append_re_encoded = [&](std::string_view content, int from_width) {
        if (from_width == target_width) {
            result.append(content);
            return;
        }
        std::size_t i = 0;
        while (i < content.size()) {
            std::uint32_t cp;
            const std::size_t n = decode_one(content, i, from_width, cp);
            encode_one(result, cp, target_width);
            i += n;
        }
    };

    append_re_encoded(l.content, element_width(l.prefix));
    append_re_encoded(r.content, element_width(r.prefix));

    result.push_back('"');
    result.append(target_ud_suffix);
    return result;
}
