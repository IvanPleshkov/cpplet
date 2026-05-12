#pragma once

#include "preprocessor/preprocessed_token.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

// Phase 5: Each escape sequence and source-set character inside a string or
// character literal is converted to its execution-character-set byte.
//
// The lexeme structure is preserved: it still looks like `prefix + " + content
// + "` (or with single quotes). What changes is the bytes of the content:
// `\n` becomes 0x0A, `\x41` becomes 'A', etc. Subsequent phases can therefore
// still peel off the prefix and quotes the same way they did before.
class LiteralEscapeResolver {
public:
    LiteralEscapeResolver();

    std::vector<PreprocessedToken> run(const std::vector<PreprocessedToken>& input);

private:
    std::string resolve_literal(std::string_view lexeme, char quote) const;

    std::deque<std::string> resolved_storage_;
};
