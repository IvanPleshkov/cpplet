#include "lexer/string_literal_concatenator.h"

#include "lexer/literal_encoding.h"

#include "lexer/utf8_codec.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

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

// Read one element from `content` starting at `i` at the given width and
// decode it back to a code point. For width 2 this reconstructs UTF-16
// (including surrogate pairs); for width 1 it consumes one UTF-8 sequence.
// Returns the number of bytes consumed; writes the code point to `out_cp`.
//
// #312: this used to be a second, laxer hand-written copy of the phase-5
// decoder — it accepted overlong UTF-8 forms, so a malformed byte sequence
// that survived phase 5 inside a narrow literal decoded to a real code
// point here while `u"…"` alone produced U+FFFD. Both phases now share
// lexer/utf8_codec.h.
std::size_t decode_one(std::string_view content, std::size_t i, int width,
                       std::uint32_t& out_cp) {
    if (width == 1) return unicode::decode_utf8(content, i, content.size(), out_cp);
    if (width == 2) return unicode::decode_utf16le(content, i, content.size(), out_cp);
    return unicode::decode_utf32le(content, i, content.size(), out_cp);
}

void encode_one(std::string& out, std::uint32_t cp, int width) {
    unicode::encode_code_point(out, cp, width);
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
    Diagnostics& diagnostics, std::string_view file_path,
    const target::TargetInfo& ti)
    : diagnostics_(diagnostics), file_path_(file_path), ti_(ti) {}

namespace {
// GNU: `__extension__` stands before a declaration or an operand and says nothing about it. Where none
// can stand (`int __extension__ x;`) or none follows it stays, and is an error.
bool is_extension_word(const PreprocessedToken& token, const PreprocessedToken* next,
                       const std::vector<PreprocessedToken>& before) {
    if (token.kind != PreprocessedTokenKind::Identifier || token.lexeme != "__extension__") return false;
    static constexpr std::string_view kEnds[] = {";", ",", ")", "]", "}", ":", "?", "=", "."};
    if (!next || next->kind == PreprocessedTokenKind::EndOfFile
        || (next->kind == PreprocessedTokenKind::Punctuator
            && std::find(std::begin(kEnds), std::end(kEnds), next->lexeme) != std::end(kEnds))) return false;
    if (before.empty() || before.back().kind == PreprocessedTokenKind::Punctuator) return true;
    if (before.back().kind == PreprocessedTokenKind::StringLiteral)
        return before.size() > 1 && before[before.size() - 2].lexeme == "extern";
    static constexpr std::string_view kBeforeAnOperand[] = {
        "return", "else", "do", "case", "throw", "delete", "sizeof", "co_return", "co_yield", "co_await",
        "and", "or", "not", "compl", "bitand", "bitor", "xor",
    };
    return std::find(std::begin(kBeforeAnOperand), std::end(kBeforeAnOperand), before.back().lexeme)
        != std::end(kBeforeAnOperand);
}
}  // namespace

std::vector<PreprocessedToken> StringLiteralConcatenator::run(
    const std::vector<PreprocessedToken>& input) {
    std::vector<PreprocessedToken> out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const PreprocessedToken& token = input[i];
        if (is_extension_word(token, i + 1 < input.size() ? &input[i + 1] : nullptr, out)) continue;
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
    const int target_width = literal_encoding::code_unit_bytes(target_prefix, ti_);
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

    // D12 (#2300 T4) — every width is the target's code unit for its prefix
    // (lexer/literal_encoding.h). A width with no encoding form (0) was
    // already reported by phase 5, which left that literal unencoded: copy
    // it, never re-encode through a guessed width.
    auto append_re_encoded = [&](std::string_view content, int from_width) {
        if (from_width == target_width || from_width == 0 || target_width == 0) {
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

    append_re_encoded(l.content, literal_encoding::code_unit_bytes(l.prefix, ti_));
    append_re_encoded(r.content, literal_encoding::code_unit_bytes(r.prefix, ti_));

    result.push_back('"');
    result.append(target_ud_suffix);
    return result;
}
