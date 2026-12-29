#pragma once

#include "compile_options.h"
#include "diagnostics/diagnostics.h"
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
    // `file_path` is used purely for diagnostic locations and is captured
    // by reference; it must outlive this lexer (typically pointing at the
    // compilation unit's input path).
    // `joints`: where line splicing joined two physical lines of `source` (`LineSplicer::joints`), so that a token
    // has the line it is written on.
    PreprocessingTokenLexer(std::string_view source,
                            Diagnostics& diagnostics,
                            std::string_view file_path,
                            CppStandard cpp_standard = CppStandard::Cpp26,
                            std::vector<std::size_t> joints = {});

    std::vector<PreprocessingToken> run();

private:
    void emit_diag(DiagnosticSeverity severity,
                   SourceLocation loc,
                   std::string message);
    void advance();
    void count_joints();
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

    // True if `source_[pos]` begins a valid universal-character-name escape:
    // either `\uHHHH` (4 hex digits) or `\UHHHHHHHH` (8 hex digits). The
    // lexeme stores the UCN verbatim — we don't decode it here, we only
    // recognise it so it can appear inside an identifier.
    bool looks_like_ucn_at(std::size_t pos) const;

    // Consumes a UCN at the current position (caller must have verified it
    // via looks_like_ucn_at).
    void consume_ucn();

    // Returns the length in bytes (1-4) of the UTF-8 sequence beginning at
    // `pos`, or 0 if `source_[pos]` is not a valid UTF-8 start or the
    // sequence is truncated / malformed. Pure ASCII (< 0x80) returns 1.
    std::size_t utf8_sequence_length(std::size_t pos) const;

    void update_directive_state(const PreprocessingToken& token, bool is_newline);

    std::string_view source_;
    Diagnostics& diagnostics_;
    std::string_view file_path_;
    CppStandard cpp_standard_;
    std::size_t position_ = 0;
    std::size_t line_ = 1;
    std::size_t column_ = 1;
    std::vector<std::size_t> joints_;
    std::size_t joints_counted_ = 0;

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

// True when `lexeme`, in its entirety, spells a valid C++ punctuator
// token. Used by the preprocessor's `##` paste so a pasted operator
// (`+` ## `=` → `+=`, `>` ## `>` → `>>`) is recognised as a Punctuator
// rather than marked Invalid.
bool spells_punctuator(std::string_view lexeme);
