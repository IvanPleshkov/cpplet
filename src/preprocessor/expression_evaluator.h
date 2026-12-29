#pragma once

#include "lexer/preprocessing_token.h"
#include "target/target.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Evaluates a constant integer expression used by `#if` and `#elif`.
//
// Pipeline ([cpp.cond]/4):
//   1) Each `defined NAME` / `defined(NAME)`, `__has_include(...)`,
//      `__has_cpp_attribute(...)`, `__has_builtin(...)` and `__has_embed(...)`
//      is replaced by a pp-number BEFORE macro expansion (their arguments are
//      NOT macro-expanded).
//   2) Remaining identifiers go through the supplied macro-expand callback;
//      what it leaves of the queries, `#define HAS(x) __has_builtin(x)`, is
//      replaced then.
//   3) Any identifier still present after expansion is replaced by 0.
//   4) The resulting token sequence is parsed as a constant integer
//      expression and evaluated at int64_t precision.
// A preprocessor constant-expression value. [cpp.cond]/4 evaluates in
// intmax_t / uintmax_t, so each operand carries whether it is unsigned:
// an operand with a `u`/`U` suffix — or a hex/octal/binary/decimal
// magnitude that exceeds INT64_MAX — is unsigned, and that propagates
// through the arithmetic so `/`, `%`, `>>` and the relational /
// equality comparisons use unsigned semantics when either operand is
// unsigned. `value` holds the 64-bit two's-complement bit pattern.
struct PpValue {
    std::int64_t value = 0;
    bool is_unsigned = false;
};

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
        // Resolves `__has_include`. `is_quoted_form` distinguishes
        // `"..."` from `<...>`. Returns 1 when findable, 0 otherwise.
        std::function<std::int64_t(std::string_view name, bool is_quoted_form)>
            has_include;
        // Resolves `__has_cpp_attribute`. The lookup key is either a bare
        // identifier (`nodiscard`) or a scoped one (`gnu::pure`). Returns
        // the standard version value, or 0 if unknown.
        std::function<std::int64_t(std::string_view attribute_name)>
            has_cpp_attribute;
        // Resolves `__has_builtin(name)`, 1 or 0.
        std::function<std::int64_t(std::string_view name)> has_builtin;
        // Resolves `__has_embed`. Same header-name resolution as
        // `__has_include`; returns `__STDC_EMBED_NOT_FOUND__` (0),
        // `__STDC_EMBED_FOUND__` (1), or `__STDC_EMBED_EMPTY__` (2).
        std::function<std::int64_t(std::string_view name, bool is_quoted_form)>
            has_embed;
        // Reports an ill-formed constant expression (currently: division
        // or modulo by zero, which [expr.const] forbids). The evaluator
        // keeps going and substitutes 0 for the offending operation, so
        // the caller still gets a verdict. Optional — an unset callback
        // means the error is dropped.
        std::function<void(std::string_view message)> report_error;
        // The compilation's target: a character literal in `#if` has the value it has in an
        // expression ([cpp.cond]/12), which the signedness of its type decides.
        const target::TargetInfo* target = nullptr;
    };

    explicit ExpressionEvaluator(Callbacks callbacks);

    // Returns true iff the expression evaluates to a non-zero value.
    bool evaluate(const std::vector<PreprocessingToken>& expr_tokens);
    // C7 / P1967 — `#embed`'s `limit(N)` parameter is an
    // integer-constant-expression; callers need the actual value, not
    // just a truthiness verdict. Same pipeline as `evaluate`; empty
    // input returns 0.
    std::int64_t evaluate_int(const std::vector<PreprocessingToken>& expr_tokens);

private:
    std::vector<PreprocessingToken> substitute_defined(
        const std::vector<PreprocessingToken>& input) const;
    std::vector<PreprocessingToken> substitute_has_include(
        const std::vector<PreprocessingToken>& input) const;
    // `query(name)`, for `__has_cpp_attribute` and `__has_builtin`.
    std::vector<PreprocessingToken> substitute_has_name(
        const std::vector<PreprocessingToken>& input, std::string_view query,
        const std::function<std::int64_t(std::string_view)>& answer) const;
    std::vector<PreprocessingToken> substitute_has_embed(
        const std::vector<PreprocessingToken>& input) const;
    std::vector<PreprocessingToken> expand_macros(
        const std::vector<PreprocessingToken>& input) const;
    std::vector<PreprocessingToken> replace_unknown_identifiers(
        const std::vector<PreprocessingToken>& input) const;

    // Storage for synthesised lexemes (pp-number replacements for the
    // `__has_*` operators must outlive the produced PreprocessingTokens'
    // string_views). Mutable because the substitution passes are `const`.
    mutable std::deque<std::string> synthetic_storage_;

    // Recursive-descent parser; reads from prepared_tokens_ via cursor_.
    PpValue parse_ternary();
    PpValue parse_arm(bool unevaluated);
    PpValue unless(bool unevaluated, PpValue (ExpressionEvaluator::*parse)());
    PpValue parse_logical_or();
    PpValue parse_logical_and();
    PpValue parse_bit_or();
    PpValue parse_bit_xor();
    PpValue parse_bit_and();
    PpValue parse_equality();
    PpValue parse_relational();
    PpValue parse_shift();
    PpValue parse_additive();
    PpValue parse_multiplicative();
    PpValue parse_unary();
    PpValue parse_primary();

    const PreprocessingToken* peek() const;
    bool match_punctuator(std::string_view lexeme);

    // Forwards to `callbacks_.report_error` when the caller supplied one
    // and the current operation is actually evaluated (see `parse_arm`).
    void report_error(std::string_view message) const;

    // Non-static: a malformed literal (`018`, `1.5`) reports through
    // `report_error`.
    PpValue parse_pp_number(std::string_view lexeme) const;
    PpValue parse_character_literal(std::string_view lexeme) const;

    Callbacks callbacks_;
    std::vector<PreprocessingToken> prepared_tokens_;
    std::size_t cursor_ = 0;
    // Non-zero while parsing the untaken arm of a conditional
    // expression — those operands are unevaluated, so they diagnose
    // nothing.
    int unevaluated_depth_ = 0;
};
