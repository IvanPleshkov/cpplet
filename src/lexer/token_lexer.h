#pragma once

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "preprocessor/preprocessed_token.h"

#include <string_view>
#include <vector>

// Phase 7: PreprocessedToken stream -> Token stream.
//
//   - Identifiers are resolved against the keyword table (with the
//     alternative-token spellings mapped to their punctuator equivalents).
//   - pp-numbers are parsed into IntegerValue or FloatingValue.
//   - String and character literals are reduced to decoded content plus an
//     encoding prefix.
//   - Punctuator lexemes are mapped to PunctuatorId.
class TokenLexer {
public:
    TokenLexer(Diagnostics& diagnostics, std::string_view file_path);

    std::vector<Token> run(const std::vector<PreprocessedToken>& input);

private:
    Diagnostics& diagnostics_;
    std::string_view file_path_;
};
