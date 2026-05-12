#pragma once

#include "lexer/source_location.h"

#include <string_view>

// Token produced by phase 4 (the preprocessor). The vocabulary is a strict
// subset of PreprocessingTokenKind: directives have been consumed, macros
// expanded, and newlines / header-names / `#` / `##` are no longer
// representable. Whatever remains is what the rest of the compiler consumes.
enum class PreprocessedTokenKind {
    Identifier,
    PreprocessingNumber,
    StringLiteral,
    CharacterLiteral,
    Punctuator,
    EndOfFile,
    Invalid,
};

struct PreprocessedToken {
    PreprocessedTokenKind kind = PreprocessedTokenKind::Invalid;
    std::string_view lexeme;   // view into the original source buffer
    SourceLocation location;
};
