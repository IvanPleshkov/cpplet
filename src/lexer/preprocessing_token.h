#pragma once

#include "lexer/source_location.h"

#include <string_view>

enum class PreprocessingTokenKind {
    Identifier,
    PreprocessingNumber,   // pp-number per [lex.ppnumber]
    StringLiteral,
    CharacterLiteral,
    HeaderName,            // emitted only inside #include directive context
    Punctuator,            // any operator or punctuator, including # and ##
    Newline,               // significant: directives end at newline
    EndOfFile,
    Invalid,
};

struct PreprocessingToken {
    PreprocessingTokenKind kind = PreprocessingTokenKind::Invalid;
    std::string_view lexeme;   // view into the source buffer; buffer must outlive the token
    SourceLocation location;
    bool at_line_start = false;       // first non-whitespace token on its logical line
    bool has_leading_space = false;   // had whitespace immediately before it
    // [cpp.rescan]/2: a macro name its own (or a nested) rescan left
    // unreplaced. Such a token is never replaced again, even when it is
    // re-examined later — as part of an argument substituted into
    // another macro's replacement list (#3080).
    bool painted = false;
};
