#include "lexer/preprocessing_token_lexer.h"

#include "text_format.h"

#include <string>
#include <utility>

namespace {

constexpr bool is_ascii_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
constexpr bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}
constexpr bool is_identifier_start(char c) {
    return is_ascii_alpha(c) || c == '_';
}
constexpr bool is_identifier_continue(char c) {
    return is_identifier_start(c) || is_ascii_digit(c);
}

// Longest-match punctuator table. Multi-character entries precede the single
// characters they start with, so a linear scan returns the longest match.
// Digraphs (`<:`, `:>`, `<%`, `%>`, `%:`, `%:%:`) are listed alongside their
// primary spellings; the normalisation step in `try_scan_punctuator` rewrites
// the matched lexeme to the canonical form so later phases never see a
// digraph form.
constexpr std::string_view kPunctuators[] = {
    "%:%:",
    "...", "->*", "<<=", ">>=", "<=>",
    "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "++", "--", "+=", "-=", "*=", "/=", "%=",
    "&=", "|=", "^=", "->", "::", ".*",
    "##",
    // `^^` is the C++26 reflection operator (the "cat-ears"). Listed
    // among the 2-char punctuators so the longest-match scan returns
    // `^^` as a single token rather than two `^`s.
    // Gated on `CppStandard::Cpp26` at scan time — under c++23 we skip
    // this entry so existing XOR-style `a^^b` snippets keep their
    // two-`^`-token interpretation.
    "^^",
    // `[:` and `:]` are the C++26 reflection splicer brackets. Same
    // c++26 gate — under c++23 the lexer falls back to two-token
    // interpretations (`[` then `:`, `:` then `]`).
    "[:", ":]",
    "<:", ":>", "<%", "%>", "%:",
    "{", "}", "[", "]", "(", ")",
    ";", ",", ":", "?", ".",
    "+", "-", "*", "/", "%",
    "<", ">", "=",
    "^", "&", "|", "~", "!",
    "#",
};

// Map digraph spellings to their canonical primary form per [lex.digraph].
constexpr std::string_view canonicalise_punctuator(std::string_view raw) {
    if (raw == "<:")   return "[";
    if (raw == ":>")   return "]";
    if (raw == "<%")   return "{";
    if (raw == "%>")   return "}";
    if (raw == "%:")   return "#";
    if (raw == "%:%:") return "##";
    return raw;
}

}  // namespace

bool spells_punctuator(std::string_view lexeme) {
    if (lexeme.empty()) return false;
    for (std::string_view p : kPunctuators) {
        if (p == lexeme) return true;
    }
    return false;
}

PreprocessingTokenLexer::PreprocessingTokenLexer(std::string_view source,
                                                 Diagnostics& diagnostics,
                                                 std::string_view file_path,
                                                 CppStandard cpp_standard,
                                                 std::vector<std::size_t> joints)
    : source_(source),
      diagnostics_(diagnostics),
      file_path_(file_path),
      cpp_standard_(cpp_standard),
      joints_(std::move(joints)) {
    count_joints();
}

void PreprocessingTokenLexer::emit_diag(DiagnosticSeverity severity,
                                        SourceLocation loc,
                                        std::string message) {
    DiagnosticLocation dloc;
    dloc.file = std::string(file_path_);
    dloc.line = loc.line;
    dloc.column = loc.column;
    switch (severity) {
        case DiagnosticSeverity::Note:
            diagnostics_.note(std::move(dloc), std::move(message)); break;
        case DiagnosticSeverity::Warning:
            diagnostics_.warning(std::move(dloc), std::move(message)); break;
        case DiagnosticSeverity::Error:
            diagnostics_.error(std::move(dloc), std::move(message)); break;
        case DiagnosticSeverity::Fatal:
            diagnostics_.fatal(std::move(dloc), std::move(message)); break;
    }
}

void PreprocessingTokenLexer::advance() {
    if (position_ >= source_.size()) return;
    if (source_[position_] == '\n') {
        ++line_;
        column_ = 1;
    } else {
        ++column_;
    }
    ++position_;
    count_joints();
}

void PreprocessingTokenLexer::count_joints() {
    while (joints_counted_ < joints_.size() && joints_[joints_counted_] == position_) {
        ++joints_counted_;
        ++line_;
        column_ = 1;
    }
}

SourceLocation PreprocessingTokenLexer::current_location() const {
    return SourceLocation{static_cast<std::uint32_t>(position_),
                          static_cast<std::uint32_t>(line_),
                          static_cast<std::uint32_t>(column_)};
}

PreprocessingToken PreprocessingTokenLexer::make_token(
    PreprocessingTokenKind kind,
    std::size_t start_position,
    SourceLocation start_location) const {
    PreprocessingToken token;
    token.kind = kind;
    token.lexeme = source_.substr(start_position, position_ - start_position);
    token.location = start_location;
    return token;
}

bool PreprocessingTokenLexer::looks_like_ucn_at(std::size_t pos) const {
    if (pos + 1 >= source_.size() || source_[pos] != '\\') return false;
    int expected = 0;
    if (source_[pos + 1] == 'u') expected = 4;
    else if (source_[pos + 1] == 'U') expected = 8;
    else return false;
    if (pos + 2 + static_cast<std::size_t>(expected) > source_.size()) return false;
    for (int k = 0; k < expected; ++k) {
        const char h = source_[pos + 2 + static_cast<std::size_t>(k)];
        const bool hex = (h >= '0' && h <= '9')
                      || (h >= 'a' && h <= 'f')
                      || (h >= 'A' && h <= 'F');
        if (!hex) return false;
    }
    return true;
}

void PreprocessingTokenLexer::consume_ucn() {
    const int expected = (source_[position_ + 1] == 'u') ? 4 : 8;
    for (int k = 0; k < 2 + expected; ++k) advance();
}

std::size_t PreprocessingTokenLexer::utf8_sequence_length(std::size_t pos) const {
    if (pos >= source_.size()) return 0;
    const unsigned char lead = static_cast<unsigned char>(source_[pos]);
    if (lead < 0x80) return 1;
    int expected;
    if (lead < 0xC2)      return 0;  // continuation byte or overlong start
    else if (lead < 0xE0) expected = 2;
    else if (lead < 0xF0) expected = 3;
    else if (lead < 0xF5) expected = 4;
    else                  return 0;
    if (pos + static_cast<std::size_t>(expected) > source_.size()) return 0;
    for (int i = 1; i < expected; ++i) {
        const unsigned char c =
            static_cast<unsigned char>(source_[pos + static_cast<std::size_t>(i)]);
        if (c < 0x80 || c > 0xBF) return 0;
    }
    return static_cast<std::size_t>(expected);
}

PreprocessingToken PreprocessingTokenLexer::scan_identifier() {
    const SourceLocation start_location = current_location();
    const std::size_t start_position = position_;

    // Consume the leading "character" — ASCII identifier-start, UCN, or a
    // multi-byte UTF-8 sequence.
    if (looks_like_ucn_at(position_)) {
        consume_ucn();
    } else {
        const std::size_t utf8_len = utf8_sequence_length(position_);
        const std::size_t consume = (utf8_len >= 2) ? utf8_len : 1;
        for (std::size_t k = 0; k < consume; ++k) advance();
    }

    while (position_ < source_.size()) {
        if (is_identifier_continue(source_[position_])) {
            advance();
        } else if (looks_like_ucn_at(position_)) {
            consume_ucn();
        } else if (const std::size_t utf8_len =
                       utf8_sequence_length(position_);
                   utf8_len >= 2) {
            for (std::size_t k = 0; k < utf8_len; ++k) advance();
        } else {
            break;
        }
    }
    return make_token(PreprocessingTokenKind::Identifier,
                      start_position, start_location);
}

PreprocessingToken PreprocessingTokenLexer::scan_preprocessing_number() {
    const SourceLocation start_location = current_location();
    const std::size_t start_position = position_;
    advance();
    while (position_ < source_.size()) {
        const char c = source_[position_];
        if ((c == 'e' || c == 'E' || c == 'p' || c == 'P')
            && position_ + 1 < source_.size()
            && (source_[position_ + 1] == '+' || source_[position_ + 1] == '-')) {
            advance();
            advance();
        } else if (is_ascii_digit(c) || is_identifier_start(c) || c == '.') {
            advance();
        } else if (c == '\''
                   && position_ + 1 < source_.size()
                   && (is_ascii_digit(source_[position_ + 1])
                       || is_identifier_start(source_[position_ + 1]))) {
            advance();
            advance();
        } else {
            break;
        }
    }
    return make_token(PreprocessingTokenKind::PreprocessingNumber,
                      start_position, start_location);
}

bool PreprocessingTokenLexer::looks_like_string_or_character_start(
    std::size_t pos) const {
    // Skip optional encoding prefix: L | u | U | u8.
    if (pos < source_.size()) {
        const char c = source_[pos];
        if (c == 'L' || c == 'U') {
            pos += 1;
        } else if (c == 'u') {
            pos += 1;
            if (pos < source_.size() && source_[pos] == '8') pos += 1;
        }
    }
    if (pos >= source_.size()) return false;
    // Raw string: optional `R` between the encoding prefix and the quote.
    if (source_[pos] == 'R' && pos + 1 < source_.size()
        && source_[pos + 1] == '"') {
        return true;
    }
    return source_[pos] == '"' || source_[pos] == '\'';
}

PreprocessingToken PreprocessingTokenLexer::scan_string_or_character_literal() {
    const SourceLocation start_location = current_location();
    const std::size_t start_position = position_;

    // Consume optional encoding prefix.
    if (position_ < source_.size()) {
        const char c = source_[position_];
        if (c == 'L' || c == 'U') {
            advance();
        } else if (c == 'u') {
            advance();
            if (position_ < source_.size() && source_[position_] == '8') {
                advance();
            }
        }
    }

    // Raw string literal? `R` immediately before the quote with no
    // intervening whitespace per [lex.string].
    const bool is_raw = position_ + 1 < source_.size()
        && source_[position_] == 'R' && source_[position_ + 1] == '"';
    if (is_raw) {
        advance();  // consume `R`
        advance();  // consume opening `"`
        // d-char-sequence: any character except space, `(`, `)`, `\`, tab,
        // newline, or the quote itself. Per the standard at most 16 chars,
        // but we don't enforce the limit here — diagnostics belong upstream.
        const std::size_t delim_start = position_;
        while (position_ < source_.size()) {
            const char c = source_[position_];
            if (c == '(' || c == ')' || c == '\\' || c == ' '
                || c == '\t' || c == '\n' || c == '"') {
                break;
            }
            advance();
        }
        bool terminated = false;
        if (position_ < source_.size() && source_[position_] == '(') {
            const std::string_view delim =
                source_.substr(delim_start, position_ - delim_start);
            advance();  // consume `(`
            // r-char-sequence: read until we find `)delim"`. Multi-line is
            // fine (newlines are part of the raw content).
            while (position_ < source_.size()) {
                if (source_[position_] == ')'
                    && position_ + 1 + delim.size() < source_.size()
                    && source_.compare(position_ + 1, delim.size(), delim) == 0
                    && source_[position_ + 1 + delim.size()] == '"') {
                    advance();  // `)`
                    for (std::size_t k = 0; k < delim.size(); ++k) advance();
                    advance();  // closing `"`
                    terminated = true;
                    break;
                }
                advance();
            }
        }
        // ud-suffix handling shared with the non-raw branch (below).
        if (terminated) {
            auto consume_one_id_char = [&](bool require_start) -> bool {
                if (position_ >= source_.size()) return false;
                if (looks_like_ucn_at(position_)) {
                    consume_ucn();
                    return true;
                }
                const std::size_t utf8_len = utf8_sequence_length(position_);
                if (utf8_len >= 2) {
                    for (std::size_t k = 0; k < utf8_len; ++k) advance();
                    return true;
                }
                const char c = source_[position_];
                const bool ok = require_start ? is_identifier_start(c)
                                              : is_identifier_continue(c);
                if (!ok) return false;
                advance();
                return true;
            };
            if (consume_one_id_char(/*require_start=*/true)) {
                while (consume_one_id_char(/*require_start=*/false)) {}
            }
        }
        if (!terminated) {
            emit_diag(DiagnosticSeverity::Error, start_location,
                      "unterminated raw string literal");
        }
        const PreprocessingTokenKind raw_kind = terminated
            ? PreprocessingTokenKind::StringLiteral
            : PreprocessingTokenKind::Invalid;
        return make_token(raw_kind, start_position, start_location);
    }

    // Caller is expected to have verified via looks_like_*, so we should be
    // at a quote character now.
    const char quote = source_[position_];
    advance();

    bool terminated = false;
    while (position_ < source_.size()) {
        const char c = source_[position_];
        if (c == '\\' && position_ + 1 < source_.size()) {
            // Escape sequence: consume backslash and the following character
            // opaquely. The escape is decoded in a later phase.
            advance();
            advance();
            continue;
        }
        if (c == quote) {
            advance();
            terminated = true;
            break;
        }
        if (c == '\n') {
            // Newline inside a literal is illegal; treat as unterminated and
            // leave the newline for the outer loop.
            break;
        }
        advance();
    }

    // User-defined-literal suffix (C++11+): an identifier immediately
    // following the closing quote is part of the same pp-token. The first
    // character must be an identifier-start (letter, `_`, UCN, or non-ASCII
    // letter); subsequent characters may also be digits.
    if (terminated) {
        auto consume_one_id_char = [&](bool require_start) -> bool {
            if (position_ >= source_.size()) return false;
            if (looks_like_ucn_at(position_)) {
                consume_ucn();
                return true;
            }
            const std::size_t utf8_len = utf8_sequence_length(position_);
            if (utf8_len >= 2) {
                for (std::size_t k = 0; k < utf8_len; ++k) advance();
                return true;
            }
            const char c = source_[position_];
            const bool ok = require_start ? is_identifier_start(c)
                                          : is_identifier_continue(c);
            if (!ok) return false;
            advance();
            return true;
        };
        if (consume_one_id_char(/*require_start=*/true)) {
            while (consume_one_id_char(/*require_start=*/false)) {}
        }
    }

    PreprocessingTokenKind kind;
    if (!terminated) {
        emit_diag(DiagnosticSeverity::Error, start_location,
                  quote == '"' ? "unterminated string literal"
                               : "unterminated character literal");
        kind = PreprocessingTokenKind::Invalid;
    } else if (quote == '"') {
        kind = PreprocessingTokenKind::StringLiteral;
    } else {
        kind = PreprocessingTokenKind::CharacterLiteral;
    }
    return make_token(kind, start_position, start_location);
}

PreprocessingToken PreprocessingTokenLexer::scan_header_name() {
    const SourceLocation start_location = current_location();
    const std::size_t start_position = position_;
    const char open = source_[position_];
    const char close = (open == '<') ? '>' : '"';
    advance();
    bool terminated = false;
    while (position_ < source_.size()) {
        const char c = source_[position_];
        if (c == close) {
            advance();
            terminated = true;
            break;
        }
        if (c == '\n') break;  // header-name cannot span lines
        advance();
    }
    if (!terminated) {
        emit_diag(DiagnosticSeverity::Error, start_location,
                  "unterminated header name");
    }
    PreprocessingTokenKind kind = terminated
        ? PreprocessingTokenKind::HeaderName
        : PreprocessingTokenKind::Invalid;
    return make_token(kind, start_position, start_location);
}

PreprocessingToken PreprocessingTokenLexer::scan_newline() {
    const SourceLocation start_location = current_location();
    const std::size_t start_position = position_;
    advance();
    return make_token(PreprocessingTokenKind::Newline,
                      start_position, start_location);
}

std::optional<PreprocessingToken>
PreprocessingTokenLexer::try_scan_punctuator() {
    // [lex.pptoken]/3.2 disambiguation: when the next three characters are
    // `<::` and the subsequent character is neither `:` nor `>`, the `<` is
    // emitted as a standalone token so qualified-name forms like
    // `vector<::std::string>` keep working. Without this, `<:` would greedily
    // eat the first two characters as a digraph for `[`.
    if (position_ + 2 < source_.size()
        && source_[position_] == '<'
        && source_[position_ + 1] == ':'
        && source_[position_ + 2] == ':') {
        const bool followed_by_colon_or_gt = position_ + 3 < source_.size()
            && (source_[position_ + 3] == ':'
                || source_[position_ + 3] == '>');
        if (!followed_by_colon_or_gt) {
            const SourceLocation start_location = current_location();
            const std::size_t start_position = position_;
            advance();
            PreprocessingToken token = make_token(
                PreprocessingTokenKind::Punctuator,
                start_position, start_location);
            return token;
        }
    }

    if (position_ >= source_.size()) return std::nullopt;
    const char first = source_[position_];
    for (std::string_view punct : kPunctuators) {
        if (punct.front() != first) continue;
        // C++26-only punctuators. Under `-std=c++23` the lexer
        // falls through to the single-char variants so existing
        // C++23 snippets that happen to spell these character
        // sequences keep their pre-c++26 token interpretation.
        if ((punct == "^^" || punct == "[:" || punct == ":]")
            && cpp_standard_ != CppStandard::Cpp26) continue;
        if (position_ + punct.size() <= source_.size()
            && source_.substr(position_, punct.size()) == punct) {
            const SourceLocation start_location = current_location();
            const std::size_t start_position = position_;
            for (std::size_t k = 0; k < punct.size(); ++k) advance();
            PreprocessingToken token = make_token(
                PreprocessingTokenKind::Punctuator,
                start_position, start_location);
            // Rewrite digraph spellings to their canonical form so later
            // phases (and lexeme-comparison code in the preprocessor) don't
            // need to know about alternative spellings.
            token.lexeme = canonicalise_punctuator(token.lexeme);
            return token;
        }
    }
    return std::nullopt;
}

void PreprocessingTokenLexer::update_directive_state(
    const PreprocessingToken& token, bool is_newline) {
    if (is_newline) {
        expecting_directive_name_ = false;
        in_header_name_context_ = false;
        return;
    }
    if (token.kind == PreprocessingTokenKind::Punctuator
        && token.lexeme == "#"
        && token.at_line_start) {
        expecting_directive_name_ = true;
        in_header_name_context_ = false;
        return;
    }
    if (expecting_directive_name_) {
        // This token resolves the directive name slot. Both `#include` and
        // C++26 `#embed` accept a header-name as their next pp-token.
        if (token.kind == PreprocessingTokenKind::Identifier
            && (token.lexeme == "include" || token.lexeme == "embed")) {
            in_header_name_context_ = true;
        }
        expecting_directive_name_ = false;
        return;
    }
    if (in_header_name_context_) {
        // Header-name context is single-shot; whatever we just emitted
        // (HeaderName or anything else) consumes it.
        in_header_name_context_ = false;
    }
}

void PreprocessingTokenLexer::skip_line_comment() {
    advance();  // consume '/'
    advance();  // consume '/'
    while (position_ < source_.size() && source_[position_] != '\n') {
        advance();
    }
}

void PreprocessingTokenLexer::skip_block_comment() {
    const SourceLocation start_loc = current_location();
    advance();  // consume '/'
    advance();  // consume '*'
    while (position_ + 1 < source_.size()
           && !(source_[position_] == '*' && source_[position_ + 1] == '/')) {
        advance();
    }
    if (position_ + 1 < source_.size()) {
        advance();  // consume '*'
        advance();  // consume '/'
    } else {
        emit_diag(DiagnosticSeverity::Error, start_loc,
                  "unterminated /* comment");
        while (position_ < source_.size()) advance();
    }
}

std::vector<PreprocessingToken> PreprocessingTokenLexer::run() {
    std::vector<PreprocessingToken> tokens;
    while (position_ < source_.size()) {
        const char c = source_[position_];

        if (c == ' ' || c == '\t') {
            advance();
            has_leading_space_ = true;
            continue;
        }

        if (c == '/' && position_ + 1 < source_.size()) {
            const char next = source_[position_ + 1];
            if (next == '/') {
                skip_line_comment();
                has_leading_space_ = true;
                continue;
            }
            if (next == '*') {
                skip_block_comment();
                has_leading_space_ = true;
                continue;
            }
        }

        PreprocessingToken token;
        bool is_newline = false;

        if (c == '\n') {
            token = scan_newline();
            is_newline = true;
        } else if (in_header_name_context_ && (c == '<' || c == '"')) {
            token = scan_header_name();
        } else if (looks_like_string_or_character_start(position_)) {
            token = scan_string_or_character_literal();
        } else if (is_identifier_start(c)
                   || looks_like_ucn_at(position_)
                   || utf8_sequence_length(position_) >= 2) {
            token = scan_identifier();
        } else if (is_ascii_digit(c)
                   || (c == '.'
                       && position_ + 1 < source_.size()
                       && is_ascii_digit(source_[position_ + 1]))) {
            token = scan_preprocessing_number();
        } else if (auto punct = try_scan_punctuator(); punct) {
            token = *punct;
        } else {
            const SourceLocation start_location = current_location();
            const std::size_t start_position = position_;
            const unsigned char bad = static_cast<unsigned char>(c);
            advance();
            token = make_token(PreprocessingTokenKind::Invalid,
                               start_position, start_location);
            // `0x%02X` spelled printf-free (w83: the C printf family is a
            // stub under self-interpretation).
            const std::string code = "0x" + text_format::hex(bad, 2, true);
            std::string msg;
            // C13 / P2558 — `@`, `$`, and `` ` `` joined the basic source
            // character set in C++26 but did NOT become tokens. They are
            // valid only inside string literals, character literals,
            // comments, or raw-string delimiters. Encountering one at
            // token position is still ill-formed; surface the proposal
            // so the user knows where they *can* legally appear.
            if (bad == '@' || bad == '$' || bad == '`') {
                msg = "character " + code + " ('";
                msg += static_cast<char>(bad);
                msg += "') is allowed only in string / character literals, "
                       "comments, or raw-string delimiters ([P2558], C++26)";
            } else {
                msg = "stray character " + code + " in source";
            }
            emit_diag(DiagnosticSeverity::Error, start_location,
                      std::move(msg));
        }

        token.at_line_start = at_line_start_;
        token.has_leading_space = has_leading_space_;
        tokens.push_back(token);

        if (is_newline) {
            at_line_start_ = true;
            has_leading_space_ = true;
        } else {
            at_line_start_ = false;
            has_leading_space_ = false;
        }

        update_directive_state(token, is_newline);
    }

    PreprocessingToken eof = make_token(PreprocessingTokenKind::EndOfFile,
                                        position_, current_location());
    eof.at_line_start = at_line_start_;
    eof.has_leading_space = has_leading_space_;
    tokens.push_back(eof);
    return tokens;
}
