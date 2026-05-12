#include "lexer/string_literal_concatenator.h"

StringLiteralConcatenator::StringLiteralConcatenator() = default;

std::vector<PreprocessedToken> StringLiteralConcatenator::run(
    const std::vector<PreprocessedToken>& input) {
    std::vector<PreprocessedToken> out;
    out.reserve(input.size());
    for (const PreprocessedToken& token : input) {
        if (token.kind == PreprocessedTokenKind::StringLiteral
            && !out.empty()
            && out.back().kind == PreprocessedTokenKind::StringLiteral) {
            merged_storage_.emplace_back(
                merge_lexemes(out.back().lexeme, token.lexeme));
            out.back().lexeme = merged_storage_.back();
            // Location of the first literal in the run is retained.
            continue;
        }
        out.push_back(token);
    }
    return out;
}

std::string StringLiteralConcatenator::merge_lexemes(std::string_view left,
                                                     std::string_view right) {
    // Locate the opening `"` of each side; everything before it is the
    // optional encoding prefix.
    std::size_t left_open = 0;
    while (left_open < left.size() && left[left_open] != '"') ++left_open;
    std::size_t left_close = left.size();
    if (left_close > left_open + 1 && left[left_close - 1] == '"') --left_close;

    std::size_t right_open = 0;
    while (right_open < right.size() && right[right_open] != '"') ++right_open;
    std::size_t right_close = right.size();
    if (right_close > right_open + 1 && right[right_close - 1] == '"') {
        --right_close;
    }

    std::string result;
    // Left's prefix + opening quote + left's content (everything up to but
    // not including its closing quote).
    if (left_open < left.size()) {
        result.append(left.substr(0, left_close));
    } else {
        result.append(left);
    }
    // Right's content only (skip its prefix and opening quote).
    if (right_open < right.size()) {
        std::size_t content_start = right_open + 1;
        if (content_start < right_close) {
            result.append(right.substr(content_start, right_close - content_start));
        }
    }
    result.push_back('"');
    return result;
}
