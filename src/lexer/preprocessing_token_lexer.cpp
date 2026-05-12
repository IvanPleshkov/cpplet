#include "lexer/preprocessing_token_lexer.h"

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
constexpr std::string_view kPunctuators[] = {
    "...", "->*", "<<=", ">>=",
    "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "++", "--", "+=", "-=", "*=", "/=", "%=",
    "&=", "|=", "^=", "->", "::", ".*",
    "##",
    "{", "}", "[", "]", "(", ")",
    ";", ",", ":", "?", ".",
    "+", "-", "*", "/", "%",
    "<", ">", "=",
    "^", "&", "|", "~", "!",
    "#",
};

}  // namespace

PreprocessingTokenLexer::PreprocessingTokenLexer(std::string_view source)
    : source_(source) {}

void PreprocessingTokenLexer::advance() {
    if (position_ >= source_.size()) return;
    if (source_[position_] == '\n') {
        ++line_;
        column_ = 1;
    } else {
        ++column_;
    }
    ++position_;
}

SourceLocation PreprocessingTokenLexer::current_location() const {
    return SourceLocation{position_, line_, column_};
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

PreprocessingToken PreprocessingTokenLexer::scan_identifier() {
    const SourceLocation start_location = current_location();
    const std::size_t start_position = position_;
    advance();
    while (position_ < source_.size()
           && is_identifier_continue(source_[position_])) {
        advance();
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
    return pos < source_.size()
        && (source_[pos] == '"' || source_[pos] == '\'');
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

    PreprocessingTokenKind kind;
    if (!terminated) {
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
    for (std::string_view punct : kPunctuators) {
        if (position_ + punct.size() <= source_.size()
            && source_.substr(position_, punct.size()) == punct) {
            const SourceLocation start_location = current_location();
            const std::size_t start_position = position_;
            for (std::size_t k = 0; k < punct.size(); ++k) advance();
            return make_token(PreprocessingTokenKind::Punctuator,
                              start_position, start_location);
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
        // This token resolves the directive name slot.
        if (token.kind == PreprocessingTokenKind::Identifier
            && token.lexeme == "include") {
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
        // Unterminated block comment. TODO: emit diagnostic.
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
        } else if (is_identifier_start(c)) {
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
            advance();
            token = make_token(PreprocessingTokenKind::Invalid,
                               start_position, start_location);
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
