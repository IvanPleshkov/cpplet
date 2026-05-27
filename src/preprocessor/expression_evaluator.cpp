#include "preprocessor/expression_evaluator.h"

#include <utility>

ExpressionEvaluator::ExpressionEvaluator(Callbacks callbacks)
    : callbacks_(std::move(callbacks)) {}

bool ExpressionEvaluator::evaluate(const std::vector<PreprocessingToken>& expr_tokens) {
    return evaluate_int(expr_tokens) != 0;
}

std::int64_t ExpressionEvaluator::evaluate_int(
    const std::vector<PreprocessingToken>& expr_tokens) {
    const auto after_defined = substitute_defined(expr_tokens);
    const auto after_has_include = substitute_has_include(after_defined);
    const auto after_has_attr = substitute_has_cpp_attribute(after_has_include);
    const auto after_has_embed = substitute_has_embed(after_has_attr);
    const auto after_expand = expand_macros(after_has_embed);
    prepared_tokens_ = replace_unknown_identifiers(after_expand);
    cursor_ = 0;
    if (prepared_tokens_.empty()) return 0;
    return parse_ternary();
}

std::vector<PreprocessingToken> ExpressionEvaluator::substitute_defined(
    const std::vector<PreprocessingToken>& input) const {
    std::vector<PreprocessingToken> out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const PreprocessingToken& tok = input[i];
        if (tok.kind == PreprocessingTokenKind::Identifier && tok.lexeme == "defined") {
            std::size_t j = i + 1;
            const bool with_parens = (j < input.size()
                                      && input[j].kind == PreprocessingTokenKind::Punctuator
                                      && input[j].lexeme == "(");
            if (with_parens) ++j;
            if (j < input.size()
                && input[j].kind == PreprocessingTokenKind::Identifier) {
                const std::string_view name = input[j].lexeme;
                const bool is_def = callbacks_.is_macro_defined(name);
                ++j;
                if (with_parens) {
                    if (j < input.size()
                        && input[j].kind == PreprocessingTokenKind::Punctuator
                        && input[j].lexeme == ")") {
                        ++j;
                    } else {
                        // Missing close paren; emit `defined` unchanged and continue.
                        out.push_back(tok);
                        continue;
                    }
                }
                PreprocessingToken replacement = tok;
                replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
                replacement.lexeme = is_def ? std::string_view("1") : std::string_view("0");
                out.push_back(replacement);
                i = j - 1;  // the loop's ++i steps to j
                continue;
            }
        }
        out.push_back(tok);
    }
    return out;
}

namespace {

// Find the matching close-paren index, assuming `start` points at `(`.
// Returns `input.size()` if no match is found.
std::size_t find_matching_paren(
    const std::vector<PreprocessingToken>& input, std::size_t start) {
    int depth = 0;
    for (std::size_t i = start; i < input.size(); ++i) {
        if (input[i].kind != PreprocessingTokenKind::Punctuator) continue;
        if (input[i].lexeme == "(") ++depth;
        else if (input[i].lexeme == ")") {
            if (--depth == 0) return i;
        }
    }
    return input.size();
}

}  // namespace

std::vector<PreprocessingToken> ExpressionEvaluator::substitute_has_include(
    const std::vector<PreprocessingToken>& input) const {
    std::vector<PreprocessingToken> out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const PreprocessingToken& tok = input[i];
        const bool is_call = tok.kind == PreprocessingTokenKind::Identifier
            && tok.lexeme == "__has_include"
            && i + 1 < input.size()
            && input[i + 1].kind == PreprocessingTokenKind::Punctuator
            && input[i + 1].lexeme == "(";
        if (!is_call) {
            out.push_back(tok);
            continue;
        }
        const std::size_t close = find_matching_paren(input, i + 1);
        if (close >= input.size()) {
            out.push_back(tok);
            continue;
        }
        // Inner = [i+2, close). Determine header form.
        std::int64_t result = 0;
        if (callbacks_.has_include) {
            const std::size_t first = i + 2;
            const std::size_t last = close;  // exclusive
            if (first < last) {
                const PreprocessingToken& f = input[first];
                // Quoted: a single StringLiteral.
                if (last - first == 1
                    && f.kind == PreprocessingTokenKind::StringLiteral
                    && f.lexeme.size() >= 2
                    && f.lexeme.front() == '"'
                    && f.lexeme.back() == '"') {
                    result = callbacks_.has_include(
                        f.lexeme.substr(1, f.lexeme.size() - 2),
                        /*is_quoted_form=*/true);
                }
                // HeaderName (rare here — the pp-lexer normally only mints
                // HeaderName tokens in `#include` context — but tolerate it).
                else if (last - first == 1
                         && f.kind == PreprocessingTokenKind::HeaderName
                         && f.lexeme.size() >= 2) {
                    const bool quoted = f.lexeme.front() == '"';
                    result = callbacks_.has_include(
                        f.lexeme.substr(1, f.lexeme.size() - 2), quoted);
                }
                // Angled: starts with `<`, ends with `>`.
                else if (f.kind == PreprocessingTokenKind::Punctuator
                         && f.lexeme == "<"
                         && input[last - 1].kind
                                == PreprocessingTokenKind::Punctuator
                         && input[last - 1].lexeme == ">") {
                    std::string name;
                    for (std::size_t k = first + 1; k + 1 < last; ++k) {
                        name += input[k].lexeme;
                    }
                    synthetic_storage_.emplace_back(std::move(name));
                    result = callbacks_.has_include(
                        synthetic_storage_.back(), /*is_quoted_form=*/false);
                }
            }
        }
        synthetic_storage_.emplace_back(std::to_string(result));
        PreprocessingToken replacement = tok;
        replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
        replacement.lexeme = synthetic_storage_.back();
        out.push_back(replacement);
        i = close;  // loop ++i steps past `)`
    }
    return out;
}

std::vector<PreprocessingToken> ExpressionEvaluator::substitute_has_cpp_attribute(
    const std::vector<PreprocessingToken>& input) const {
    std::vector<PreprocessingToken> out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const PreprocessingToken& tok = input[i];
        const bool is_call = tok.kind == PreprocessingTokenKind::Identifier
            && tok.lexeme == "__has_cpp_attribute"
            && i + 1 < input.size()
            && input[i + 1].kind == PreprocessingTokenKind::Punctuator
            && input[i + 1].lexeme == "(";
        if (!is_call) {
            out.push_back(tok);
            continue;
        }
        const std::size_t close = find_matching_paren(input, i + 1);
        if (close >= input.size()) {
            out.push_back(tok);
            continue;
        }
        // Build "scope::name" or "name" from the tokens between `(` and `)`.
        std::string attr_name;
        for (std::size_t k = i + 2; k < close; ++k) {
            attr_name += input[k].lexeme;
        }
        std::int64_t result = 0;
        if (callbacks_.has_cpp_attribute && !attr_name.empty()) {
            result = callbacks_.has_cpp_attribute(attr_name);
        }
        synthetic_storage_.emplace_back(std::to_string(result));
        PreprocessingToken replacement = tok;
        replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
        replacement.lexeme = synthetic_storage_.back();
        out.push_back(replacement);
        i = close;
    }
    return out;
}

std::vector<PreprocessingToken> ExpressionEvaluator::substitute_has_embed(
    const std::vector<PreprocessingToken>& input) const {
    std::vector<PreprocessingToken> out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const PreprocessingToken& tok = input[i];
        const bool is_call = tok.kind == PreprocessingTokenKind::Identifier
            && tok.lexeme == "__has_embed"
            && i + 1 < input.size()
            && input[i + 1].kind == PreprocessingTokenKind::Punctuator
            && input[i + 1].lexeme == "(";
        if (!is_call) {
            out.push_back(tok);
            continue;
        }
        const std::size_t close = find_matching_paren(input, i + 1);
        if (close >= input.size()) {
            out.push_back(tok);
            continue;
        }
        // Extract the header-name from the head of the argument; ignore any
        // embed-parameter-seq that follows it. `__STDC_EMBED_NOT_FOUND__`
        // (0) is the default.
        std::int64_t result = 0;
        if (callbacks_.has_embed) {
            const std::size_t first = i + 2;
            const std::size_t last = close;  // exclusive
            if (first < last) {
                const PreprocessingToken& f = input[first];
                if (f.kind == PreprocessingTokenKind::StringLiteral
                    && f.lexeme.size() >= 2
                    && f.lexeme.front() == '"'
                    && f.lexeme.back() == '"') {
                    result = callbacks_.has_embed(
                        f.lexeme.substr(1, f.lexeme.size() - 2),
                        /*is_quoted_form=*/true);
                } else if (f.kind == PreprocessingTokenKind::HeaderName
                           && f.lexeme.size() >= 2) {
                    const bool quoted = f.lexeme.front() == '"';
                    result = callbacks_.has_embed(
                        f.lexeme.substr(1, f.lexeme.size() - 2), quoted);
                } else if (f.kind == PreprocessingTokenKind::Punctuator
                           && f.lexeme == "<") {
                    // Find the matching `>` within the arguments.
                    std::size_t close_angle = first + 1;
                    while (close_angle < last) {
                        if (input[close_angle].kind
                                == PreprocessingTokenKind::Punctuator
                            && input[close_angle].lexeme == ">") {
                            break;
                        }
                        ++close_angle;
                    }
                    if (close_angle < last) {
                        std::string name;
                        for (std::size_t k = first + 1; k < close_angle; ++k) {
                            name += input[k].lexeme;
                        }
                        synthetic_storage_.emplace_back(std::move(name));
                        result = callbacks_.has_embed(
                            synthetic_storage_.back(),
                            /*is_quoted_form=*/false);
                    }
                }
            }
        }
        synthetic_storage_.emplace_back(std::to_string(result));
        PreprocessingToken replacement = tok;
        replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
        replacement.lexeme = synthetic_storage_.back();
        out.push_back(replacement);
        i = close;
    }
    return out;
}

std::vector<PreprocessingToken> ExpressionEvaluator::expand_macros(
    const std::vector<PreprocessingToken>& input) const {
    std::vector<PreprocessingToken> out;
    out.reserve(input.size());
    std::size_t position = 0;
    while (position < input.size()) {
        if (input[position].kind == PreprocessingTokenKind::Identifier) {
            callbacks_.expand_at(input, position, out);
        } else {
            out.push_back(input[position]);
            ++position;
        }
    }
    return out;
}

std::vector<PreprocessingToken> ExpressionEvaluator::replace_unknown_identifiers(
    const std::vector<PreprocessingToken>& input) const {
    std::vector<PreprocessingToken> out;
    out.reserve(input.size());
    for (const PreprocessingToken& tok : input) {
        if (tok.kind == PreprocessingTokenKind::Identifier) {
            PreprocessingToken replacement = tok;
            replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
            replacement.lexeme = "0";
            out.push_back(replacement);
        } else {
            out.push_back(tok);
        }
    }
    return out;
}

const PreprocessingToken* ExpressionEvaluator::peek() const {
    return cursor_ < prepared_tokens_.size() ? &prepared_tokens_[cursor_] : nullptr;
}

bool ExpressionEvaluator::match_punctuator(std::string_view lexeme) {
    const PreprocessingToken* tok = peek();
    if (!tok || tok->kind != PreprocessingTokenKind::Punctuator || tok->lexeme != lexeme) {
        return false;
    }
    ++cursor_;
    return true;
}

std::int64_t ExpressionEvaluator::parse_ternary() {
    const std::int64_t cond = parse_logical_or();
    if (match_punctuator("?")) {
        const std::int64_t then_value = parse_ternary();
        match_punctuator(":");
        const std::int64_t else_value = parse_ternary();
        return cond ? then_value : else_value;
    }
    return cond;
}

std::int64_t ExpressionEvaluator::parse_logical_or() {
    std::int64_t left = parse_logical_and();
    while (match_punctuator("||")) {
        const std::int64_t right = parse_logical_and();
        left = (left || right) ? 1 : 0;
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_logical_and() {
    std::int64_t left = parse_bit_or();
    while (match_punctuator("&&")) {
        const std::int64_t right = parse_bit_or();
        left = (left && right) ? 1 : 0;
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_bit_or() {
    std::int64_t left = parse_bit_xor();
    while (match_punctuator("|")) {
        const std::int64_t right = parse_bit_xor();
        left = left | right;
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_bit_xor() {
    std::int64_t left = parse_bit_and();
    while (match_punctuator("^")) {
        const std::int64_t right = parse_bit_and();
        left = left ^ right;
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_bit_and() {
    std::int64_t left = parse_equality();
    while (match_punctuator("&")) {
        const std::int64_t right = parse_equality();
        left = left & right;
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_equality() {
    std::int64_t left = parse_relational();
    while (true) {
        if (match_punctuator("==")) {
            const std::int64_t right = parse_relational();
            left = (left == right) ? 1 : 0;
        } else if (match_punctuator("!=")) {
            const std::int64_t right = parse_relational();
            left = (left != right) ? 1 : 0;
        } else {
            break;
        }
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_relational() {
    std::int64_t left = parse_shift();
    while (true) {
        if (match_punctuator("<=")) {
            const std::int64_t right = parse_shift();
            left = (left <= right) ? 1 : 0;
        } else if (match_punctuator(">=")) {
            const std::int64_t right = parse_shift();
            left = (left >= right) ? 1 : 0;
        } else if (match_punctuator("<")) {
            const std::int64_t right = parse_shift();
            left = (left < right) ? 1 : 0;
        } else if (match_punctuator(">")) {
            const std::int64_t right = parse_shift();
            left = (left > right) ? 1 : 0;
        } else {
            break;
        }
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_shift() {
    std::int64_t left = parse_additive();
    while (true) {
        if (match_punctuator("<<")) {
            const std::int64_t right = parse_additive();
            left = left << right;
        } else if (match_punctuator(">>")) {
            const std::int64_t right = parse_additive();
            left = left >> right;
        } else {
            break;
        }
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_additive() {
    std::int64_t left = parse_multiplicative();
    while (true) {
        if (match_punctuator("+")) {
            const std::int64_t right = parse_multiplicative();
            left = left + right;
        } else if (match_punctuator("-")) {
            const std::int64_t right = parse_multiplicative();
            left = left - right;
        } else {
            break;
        }
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_multiplicative() {
    std::int64_t left = parse_unary();
    while (true) {
        if (match_punctuator("*")) {
            const std::int64_t right = parse_unary();
            left = left * right;
        } else if (match_punctuator("/")) {
            const std::int64_t right = parse_unary();
            left = (right == 0) ? 0 : (left / right);
        } else if (match_punctuator("%")) {
            const std::int64_t right = parse_unary();
            left = (right == 0) ? 0 : (left % right);
        } else {
            break;
        }
    }
    return left;
}

std::int64_t ExpressionEvaluator::parse_unary() {
    if (match_punctuator("!")) return parse_unary() ? 0 : 1;
    if (match_punctuator("~")) return ~parse_unary();
    if (match_punctuator("-")) return -parse_unary();
    if (match_punctuator("+")) return +parse_unary();
    return parse_primary();
}

std::int64_t ExpressionEvaluator::parse_primary() {
    const PreprocessingToken* tok = peek();
    if (!tok) return 0;

    if (tok->kind == PreprocessingTokenKind::Punctuator && tok->lexeme == "(") {
        ++cursor_;
        const std::int64_t value = parse_ternary();
        if (peek() && peek()->kind == PreprocessingTokenKind::Punctuator
            && peek()->lexeme == ")") {
            ++cursor_;
        }
        return value;
    }
    if (tok->kind == PreprocessingTokenKind::PreprocessingNumber) {
        ++cursor_;
        return parse_pp_number(tok->lexeme);
    }
    if (tok->kind == PreprocessingTokenKind::CharacterLiteral) {
        ++cursor_;
        return parse_character_literal(tok->lexeme);
    }
    ++cursor_;
    return 0;
}

std::int64_t ExpressionEvaluator::parse_pp_number(std::string_view lexeme) {
    std::int64_t value = 0;
    std::size_t i = 0;
    int base = 10;

    if (lexeme.size() >= 2 && lexeme[0] == '0'
        && (lexeme[1] == 'x' || lexeme[1] == 'X')) {
        base = 16;
        i = 2;
    } else if (lexeme.size() >= 2 && lexeme[0] == '0'
               && (lexeme[1] == 'b' || lexeme[1] == 'B')) {
        base = 2;
        i = 2;
    } else if (lexeme.size() >= 2 && lexeme[0] == '0'
               && lexeme[1] >= '0' && lexeme[1] <= '7') {
        base = 8;
        i = 1;
    }

    for (; i < lexeme.size(); ++i) {
        const char c = lexeme[i];
        if (c == '\'') continue;  // digit separator
        int digit = -1;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = 10 + (c - 'a');
        else if (c >= 'A' && c <= 'F') digit = 10 + (c - 'A');
        if (digit < 0 || digit >= base) break;  // suffix or end of digits
        value = value * base + digit;
    }
    return value;
}

std::int64_t ExpressionEvaluator::parse_character_literal(std::string_view lexeme) {
    std::size_t i = 0;
    while (i < lexeme.size() && lexeme[i] != '\'') ++i;
    if (i < lexeme.size()) ++i;
    if (i >= lexeme.size()) return 0;

    const char c = lexeme[i];
    if (c == '\\' && i + 1 < lexeme.size()) {
        const char next = lexeme[i + 1];
        switch (next) {
            case 'n': return 10;
            case 't': return 9;
            case 'r': return 13;
            case '\\': return 92;
            case '\'': return 39;
            case '"': return 34;
            case '0': return 0;
            case 'a': return 7;
            case 'b': return 8;
            case 'f': return 12;
            case 'v': return 11;
            case '?': return 63;
            default:  return static_cast<unsigned char>(next);
        }
    }
    return static_cast<unsigned char>(c);
}
