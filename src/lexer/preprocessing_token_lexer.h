#pragma once

#include "lexer/preprocessing_token.h"

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

// Phase 3: spliced source characters -> preprocessing tokens.
// Context-sensitive: a header-name token <header> is recognised only inside a
// #include directive; a # at the start of a logical line is a directive
// starter. Newlines are significant and emitted as tokens. Comments are
// replaced by a single space per the standard, so they affect
// `has_leading_space` but never `at_line_start`.
class PreprocessingTokenLexer {
public:
    explicit PreprocessingTokenLexer(std::string_view source);

    std::vector<PreprocessingToken> run();

private:
    void advance();
    SourceLocation current_location() const;
    PreprocessingToken make_token(PreprocessingTokenKind kind,
                                  std::size_t start_position,
                                  SourceLocation start_location) const;

    PreprocessingToken scan_identifier();
    PreprocessingToken scan_preprocessing_number();
    PreprocessingToken scan_newline();
    PreprocessingToken scan_string_or_character_literal();
    PreprocessingToken scan_header_name();
    std::optional<PreprocessingToken> try_scan_punctuator();

    bool looks_like_string_or_character_start(std::size_t pos) const;

    void skip_line_comment();
    void skip_block_comment();

    void update_directive_state(const PreprocessingToken& token, bool is_newline);

    std::string_view source_;
    std::size_t position_ = 0;
    std::size_t line_ = 1;
    std::size_t column_ = 1;

    // Logical state for preprocessor-relevant flags.
    bool at_line_start_ = true;
    bool has_leading_space_ = false;

    // Directive-context state used to switch on HeaderName recognition.
    // expecting_directive_name_  : previous emitted token was `#` at line start
    // in_header_name_context_    : we are between `#include` and its operand;
    //                              next non-whitespace `<...>` or `"..."` is
    //                              recognised as a HeaderName token
    bool expecting_directive_name_ = false;
    bool in_header_name_context_ = false;
};
