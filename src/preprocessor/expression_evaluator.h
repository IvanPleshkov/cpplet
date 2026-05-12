#pragma once

#include "lexer/preprocessing_token.h"

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

// Evaluates a constant integer expression used by `#if` and `#elif`.
//
// Pipeline ([cpp.cond]/4):
//   1) Each `defined NAME` / `defined(NAME)` is replaced by the pp-number 0
//      or 1 BEFORE macro expansion.
//   2) Remaining identifiers go through the supplied macro-expand callback.
//   3) Any identifier still present after expansion is replaced by 0.
//   4) The resulting token sequence is parsed as a constant integer
//      expression and evaluated at int64_t precision.
class ExpressionEvaluator {
public:
    struct Callbacks {
        // Is `name` currently defined as a macro?
        std::function<bool(std::string_view name)> is_macro_defined;
        // Stream-aware single-step expansion at `tokens[position]`. Advances
        // position past whatever was consumed and appends the result(s) to
        // `out`. For function-like macros, the callback may consume the
        // argument list following the identifier.
        std::function<void(const std::vector<PreprocessingToken>& tokens,
                           std::size_t& position,
                           std::vector<PreprocessingToken>& out)>
            expand_at;
    };

    explicit ExpressionEvaluator(Callbacks callbacks);

    // Returns true iff the expression evaluates to a non-zero value.
    bool evaluate(const std::vector<PreprocessingToken>& expr_tokens);

private:
    std::vector<PreprocessingToken> substitute_defined(
        const std::vector<PreprocessingToken>& input) const;
    std::vector<PreprocessingToken> expand_macros(
        const std::vector<PreprocessingToken>& input) const;
    std::vector<PreprocessingToken> replace_unknown_identifiers(
        const std::vector<PreprocessingToken>& input) const;

    // Recursive-descent parser; reads from prepared_tokens_ via cursor_.
    std::int64_t parse_ternary();
    std::int64_t parse_logical_or();
    std::int64_t parse_logical_and();
    std::int64_t parse_bit_or();
    std::int64_t parse_bit_xor();
    std::int64_t parse_bit_and();
    std::int64_t parse_equality();
    std::int64_t parse_relational();
    std::int64_t parse_shift();
    std::int64_t parse_additive();
    std::int64_t parse_multiplicative();
    std::int64_t parse_unary();
    std::int64_t parse_primary();

    const PreprocessingToken* peek() const;
    bool match_punctuator(std::string_view lexeme);

    static std::int64_t parse_pp_number(std::string_view lexeme);
    static std::int64_t parse_character_literal(std::string_view lexeme);

    Callbacks callbacks_;
    std::vector<PreprocessingToken> prepared_tokens_;
    std::size_t cursor_ = 0;
};
