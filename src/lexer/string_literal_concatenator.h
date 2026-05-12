#pragma once

#include "preprocessor/preprocessed_token.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

// Phase 6: Adjacent string literals are merged into a single string literal.
// Operates on lexemes shaped as `prefix + " + content + "` (i.e. the form
// preserved through phase 5). The first literal of a run keeps its prefix and
// location; the contents of the rest are appended inside its quotes.
class StringLiteralConcatenator {
public:
    StringLiteralConcatenator();

    std::vector<PreprocessedToken> run(const std::vector<PreprocessedToken>& input);

private:
    static std::string merge_lexemes(std::string_view left, std::string_view right);

    std::deque<std::string> merged_storage_;
};
