#include "preprocessor/expression_evaluator.h"

#include <utility>

ExpressionEvaluator::ExpressionEvaluator(Callbacks callbacks)
    : callbacks_(std::move(callbacks)) {}

void ExpressionEvaluator::report_error(std::string_view message) const {
    if (unevaluated_depth_ > 0) return;
    if (callbacks_.report_error) callbacks_.report_error(message);
}

// Parse one arm of a conditional expression. `unevaluated` marks the
// arm the condition did NOT select: it is parsed (its tokens belong to
// the expression) but every operation inside it is unevaluated, so no
// diagnostic escapes. Nested conditionals stack, hence the depth
// counter rather than a flag.
PpValue ExpressionEvaluator::parse_arm(bool unevaluated) {
    if (unevaluated) ++unevaluated_depth_;
    const PpValue v = parse_ternary();
    if (unevaluated) --unevaluated_depth_;
    return v;
}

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
    return parse_ternary().value;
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

PpValue ExpressionEvaluator::parse_ternary() {
    const PpValue cond = parse_logical_or();
    if (match_punctuator("?")) {
        // Only the selected arm is evaluated ([expr.cond]/1), so the
        // other one must not diagnose: `#if 1 ? 1 : 1/0` is well-formed.
        // Both arms are still parsed — the tokens have to be consumed,
        // and the result's signedness is the common type of the two —
        // but the untaken one runs with diagnostics suppressed.
        const bool then_taken = cond.value != 0;
        const PpValue then_value = parse_arm(!then_taken);
        match_punctuator(":");
        const PpValue else_value = parse_arm(then_taken);
        PpValue r = cond.value ? then_value : else_value;
        // The result type is the common type of the two arms.
        r.is_unsigned = then_value.is_unsigned || else_value.is_unsigned;
        return r;
    }
    return cond;
}

PpValue ExpressionEvaluator::parse_logical_or() {
    PpValue left = parse_logical_and();
    while (match_punctuator("||")) {
        const PpValue right = parse_logical_and();
        left = PpValue{(left.value || right.value) ? 1 : 0, false};
    }
    return left;
}

PpValue ExpressionEvaluator::parse_logical_and() {
    PpValue left = parse_bit_or();
    while (match_punctuator("&&")) {
        const PpValue right = parse_bit_or();
        left = PpValue{(left.value && right.value) ? 1 : 0, false};
    }
    return left;
}

PpValue ExpressionEvaluator::parse_bit_or() {
    PpValue left = parse_bit_xor();
    while (match_punctuator("|")) {
        const PpValue right = parse_bit_xor();
        left = PpValue{left.value | right.value,
                       left.is_unsigned || right.is_unsigned};
    }
    return left;
}

PpValue ExpressionEvaluator::parse_bit_xor() {
    PpValue left = parse_bit_and();
    while (match_punctuator("^")) {
        const PpValue right = parse_bit_and();
        left = PpValue{left.value ^ right.value,
                       left.is_unsigned || right.is_unsigned};
    }
    return left;
}

PpValue ExpressionEvaluator::parse_bit_and() {
    PpValue left = parse_equality();
    while (match_punctuator("&")) {
        const PpValue right = parse_equality();
        left = PpValue{left.value & right.value,
                       left.is_unsigned || right.is_unsigned};
    }
    return left;
}

PpValue ExpressionEvaluator::parse_equality() {
    PpValue left = parse_relational();
    while (true) {
        // `==` / `!=` compare bit patterns — identical for signed and
        // unsigned, so no sign-awareness needed here.
        if (match_punctuator("==")) {
            const PpValue right = parse_relational();
            left = PpValue{(left.value == right.value) ? 1 : 0, false};
        } else if (match_punctuator("!=")) {
            const PpValue right = parse_relational();
            left = PpValue{(left.value != right.value) ? 1 : 0, false};
        } else {
            break;
        }
    }
    return left;
}

PpValue ExpressionEvaluator::parse_relational() {
    PpValue left = parse_shift();
    while (true) {
        bool le = false, ge = false, lt = false, gt = false;
        if (match_punctuator("<="))      le = true;
        else if (match_punctuator(">=")) ge = true;
        else if (match_punctuator("<"))  lt = true;
        else if (match_punctuator(">"))  gt = true;
        else break;
        const PpValue right = parse_shift();
        // [cpp.cond]/4 + usual arithmetic conversions: if either operand
        // is unsigned the comparison is done unsigned.
        bool res;
        if (left.is_unsigned || right.is_unsigned) {
            const std::uint64_t a = static_cast<std::uint64_t>(left.value);
            const std::uint64_t b = static_cast<std::uint64_t>(right.value);
            res = le ? (a <= b) : ge ? (a >= b) : lt ? (a < b) : (a > b);
        } else {
            const std::int64_t a = left.value, b = right.value;
            res = le ? (a <= b) : ge ? (a >= b) : lt ? (a < b) : (a > b);
        }
        left = PpValue{res ? 1 : 0, false};
    }
    return left;
}

PpValue ExpressionEvaluator::parse_shift() {
    PpValue left = parse_additive();
    while (true) {
        // [expr.shift]: the result type is that of the promoted LEFT
        // operand, so the left operand's signedness alone decides
        // arithmetic (signed) vs logical (unsigned) right-shift. Compute
        // on uint64 to avoid signed-shift UB.
        if (match_punctuator("<<")) {
            const PpValue right = parse_additive();
            const unsigned sh =
                static_cast<unsigned>(right.value & 63);
            left = PpValue{
                static_cast<std::int64_t>(
                    static_cast<std::uint64_t>(left.value) << sh),
                left.is_unsigned};
        } else if (match_punctuator(">>")) {
            const PpValue right = parse_additive();
            const unsigned sh =
                static_cast<unsigned>(right.value & 63);
            std::int64_t v;
            if (left.is_unsigned) {
                v = static_cast<std::int64_t>(
                    static_cast<std::uint64_t>(left.value) >> sh);  // logical
            } else {
                v = left.value >> sh;                               // arithmetic
            }
            left = PpValue{v, left.is_unsigned};
        } else {
            break;
        }
    }
    return left;
}

PpValue ExpressionEvaluator::parse_additive() {
    PpValue left = parse_multiplicative();
    while (true) {
        // +/- give the same bit pattern signed or unsigned; compute on
        // uint64 for well-defined wraparound and propagate unsigned-ness.
        if (match_punctuator("+")) {
            const PpValue right = parse_multiplicative();
            left = PpValue{static_cast<std::int64_t>(
                               static_cast<std::uint64_t>(left.value)
                               + static_cast<std::uint64_t>(right.value)),
                           left.is_unsigned || right.is_unsigned};
        } else if (match_punctuator("-")) {
            const PpValue right = parse_multiplicative();
            left = PpValue{static_cast<std::int64_t>(
                               static_cast<std::uint64_t>(left.value)
                               - static_cast<std::uint64_t>(right.value)),
                           left.is_unsigned || right.is_unsigned};
        } else {
            break;
        }
    }
    return left;
}

PpValue ExpressionEvaluator::parse_multiplicative() {
    PpValue left = parse_unary();
    while (true) {
        if (match_punctuator("*")) {
            const PpValue right = parse_unary();
            left = PpValue{static_cast<std::int64_t>(
                               static_cast<std::uint64_t>(left.value)
                               * static_cast<std::uint64_t>(right.value)),
                           left.is_unsigned || right.is_unsigned};
        } else if (match_punctuator("/")) {
            const PpValue right = parse_unary();
            const bool uns = left.is_unsigned || right.is_unsigned;
            std::int64_t v;
            if (right.value == 0) {
                report_error("division by zero in preprocessor expression");
                v = 0;
            } else if (uns) {
                v = static_cast<std::int64_t>(
                    static_cast<std::uint64_t>(left.value)
                    / static_cast<std::uint64_t>(right.value));
            } else {
                v = left.value / right.value;
            }
            left = PpValue{v, uns};
        } else if (match_punctuator("%")) {
            const PpValue right = parse_unary();
            const bool uns = left.is_unsigned || right.is_unsigned;
            std::int64_t v;
            if (right.value == 0) {
                report_error("modulo by zero in preprocessor expression");
                v = 0;
            } else if (uns) {
                v = static_cast<std::int64_t>(
                    static_cast<std::uint64_t>(left.value)
                    % static_cast<std::uint64_t>(right.value));
            } else {
                v = left.value % right.value;
            }
            left = PpValue{v, uns};
        } else {
            break;
        }
    }
    return left;
}

PpValue ExpressionEvaluator::parse_unary() {
    if (match_punctuator("!")) {
        return PpValue{parse_unary().value ? 0 : 1, false};
    }
    if (match_punctuator("~")) {
        const PpValue v = parse_unary();
        return PpValue{~v.value, v.is_unsigned};
    }
    if (match_punctuator("-")) {
        const PpValue v = parse_unary();
        return PpValue{static_cast<std::int64_t>(
                           0 - static_cast<std::uint64_t>(v.value)),
                       v.is_unsigned};
    }
    if (match_punctuator("+")) {
        return parse_unary();
    }
    return parse_primary();
}

PpValue ExpressionEvaluator::parse_primary() {
    const PreprocessingToken* tok = peek();
    if (!tok) return PpValue{0, false};

    if (tok->kind == PreprocessingTokenKind::Punctuator && tok->lexeme == "(") {
        ++cursor_;
        const PpValue value = parse_ternary();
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
    return PpValue{0, false};
}

// True when `s` is a well-formed integer-suffix ([lex.icon]): at most
// one `u`/`U`, at most one length suffix (`l`, `L`, `ll`, `LL` — both
// letters must match case — or the C++23 `z`/`Z`), in either order.
// Anything else after the digit run makes the literal malformed.
static bool is_integer_suffix(std::string_view s) {
    bool seen_unsigned = false;
    bool seen_length = false;
    for (std::size_t k = 0; k < s.size();) {
        const char c = s[k];
        if ((c == 'u' || c == 'U') && !seen_unsigned) {
            seen_unsigned = true;
            ++k;
        } else if ((c == 'l' || c == 'L') && !seen_length) {
            seen_length = true;
            k += (k + 1 < s.size() && s[k + 1] == c) ? 2 : 1;
        } else if ((c == 'z' || c == 'Z') && !seen_length) {
            seen_length = true;
            ++k;
        } else {
            return false;
        }
    }
    return true;
}

static const char* base_name(int base) {
    switch (base) {
        case 2:  return "binary";
        case 8:  return "octal";
        case 16: return "hexadecimal";
        default: return "decimal";
    }
}

PpValue ExpressionEvaluator::parse_pp_number(std::string_view lexeme) const {
    std::uint64_t value = 0;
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
               && lexeme[1] >= '0' && lexeme[1] <= '9') {
        // A leading `0` followed by ANY digit is an octal literal —
        // including `08` / `09`, whose digits are invalid for base 8
        // and get diagnosed below rather than silently re-read as
        // decimal.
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
        value = value * static_cast<std::uint64_t>(base)
                + static_cast<std::uint64_t>(digit);
    }
    // Whatever follows the digit run has to be an integer-suffix. A
    // digit that exceeds the base (`018`, `0b12`) is not a suffix, and
    // neither is a fractional part (`1.5` — [cpp.cond]/1 admits only
    // integer literals): both are malformed and must be diagnosed
    // instead of dropped. The value already accumulated is kept so the
    // conditional still gets a verdict, matching the div-by-zero path.
    if (const std::string_view tail = lexeme.substr(i);
        !is_integer_suffix(tail)) {
        std::string message;
        if (tail[0] >= '0' && tail[0] <= '9') {
            message = std::string("invalid digit '") + tail[0]
                    + "' in " + base_name(base) + " constant";
        } else {
            message = "invalid suffix '" + std::string(tail)
                    + "' on integer constant";
        }
        report_error(message);
    }
    // [cpp.cond]/4: a `u`/`U` suffix, OR a magnitude that doesn't fit in
    // intmax_t (int64), makes the literal unsigned.
    bool has_u = false;
    for (std::size_t k = i; k < lexeme.size(); ++k) {
        if (lexeme[k] == 'u' || lexeme[k] == 'U') has_u = true;
    }
    const bool is_unsigned =
        has_u || value > static_cast<std::uint64_t>(INT64_MAX);
    return PpValue{static_cast<std::int64_t>(value), is_unsigned};
}

PpValue ExpressionEvaluator::parse_character_literal(std::string_view lexeme) const {
    std::size_t i = 0;
    while (i < lexeme.size() && lexeme[i] != '\'') ++i;
    if (i < lexeme.size()) ++i;
    if (i >= lexeme.size()) return PpValue{0, false};

    // [lex.ccon]/3 — an ORDINARY literal of more than one byte (`'ab'`)
    // is a multicharacter literal, an `int` whose value cpplet packs as
    // g++ and clang do, and as the parser's `ast_literals::
    // character_value` does: the bytes big-endian, the last four kept,
    // read as a signed 32-bit `int` (`int` is 32 bits on every target).
    // A prefixed literal, a single byte and a `\u` / `\U` / `\N` / `\o`
    // escape keep the reading below.
    if (i == 1) {
        std::uint32_t packed = 0;
        std::size_t count = 0;
        auto push = [&packed, &count](unsigned v) {
            packed = (packed << 8) | (v & 0xffu);
            ++count;
        };
        bool plain = true;
        std::size_t j = i;
        auto is_oct = [](char ch) { return ch >= '0' && ch <= '7'; };
        auto hex_val = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        };
        while (j < lexeme.size() && lexeme[j] != '\'') {
            if (lexeme[j] != '\\') {
                push(static_cast<unsigned char>(lexeme[j++]));
                continue;
            }
            if (j + 1 >= lexeme.size()) { plain = false; break; }
            const char e = lexeme[j + 1];
            j += 2;
            if (is_oct(e)) {
                unsigned v = static_cast<unsigned>(e - '0');
                for (int k = 0; k < 2 && j < lexeme.size() && is_oct(lexeme[j]); ++k)
                    v = v * 8 + static_cast<unsigned>(lexeme[j++] - '0');
                push(v);
            } else if (e == 'x') {
                unsigned v = 0;
                bool any = false;
                while (j < lexeme.size() && hex_val(lexeme[j]) >= 0) {
                    v = v * 16 + static_cast<unsigned>(hex_val(lexeme[j]));
                    any = true;
                    ++j;
                }
                if (!any) { plain = false; break; }
                push(v);
            } else {
                int v;
                switch (e) {
                    case 'n': v = 10; break;
                    case 't': v = 9; break;
                    case 'r': v = 13; break;
                    case '\\': v = 92; break;
                    case '\'': v = 39; break;
                    case '"': v = 34; break;
                    case 'a': v = 7; break;
                    case 'b': v = 8; break;
                    case 'f': v = 12; break;
                    case 'v': v = 11; break;
                    case '?': v = 63; break;
                    default:  v = -1; break;
                }
                if (v < 0) { plain = false; break; }
                push(static_cast<unsigned>(v));
            }
        }
        if (plain && count > 1) {
            return PpValue{static_cast<std::int64_t>(
                               static_cast<std::int32_t>(packed)), false};
        }
        // One c-char: the value of that `char` ([lex.ccon]/3), widened
        // with the target's signedness — `'\x41'` and `'\101'` are 65,
        // `'\xff'` is -1 where a plain `char` is signed and 255 where it
        // is not (aarch64). The reading below took the letter after the
        // backslash for a numeric escape (`'\x41'` was 'x', 120).
        if (plain && count == 1) {
            const std::uint8_t byte = static_cast<std::uint8_t>(packed);
            return PpValue{callbacks_.plain_char_is_signed
                               ? static_cast<std::int64_t>(
                                     static_cast<std::int8_t>(byte))
                               : static_cast<std::int64_t>(byte),
                           false};
        }
    }

    std::int64_t r;
    const char c = lexeme[i];
    if (c == '\\' && i + 1 < lexeme.size()
        && ((lexeme[i + 1] >= '0' && lexeme[i + 1] <= '7')
            || lexeme[i + 1] == 'x')) {
        // A numeric escape of a PREFIXED literal (`u8'\x41'`, `L'\101'`):
        // its value, read in the escape's base. These character types are
        // unsigned or wide enough, so no sign extension applies here.
        std::uint64_t v = 0;
        std::size_t j = i + 1;
        if (lexeme[j] == 'x') {
            ++j;
            for (; j < lexeme.size(); ++j) {
                const char h = lexeme[j];
                int d = -1;
                if (h >= '0' && h <= '9') d = h - '0';
                else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                if (d < 0) break;
                v = v * 16 + static_cast<std::uint64_t>(d);
            }
        } else {
            for (int k = 0; k < 3 && j < lexeme.size()
                            && lexeme[j] >= '0' && lexeme[j] <= '7'; ++k, ++j)
                v = v * 8 + static_cast<std::uint64_t>(lexeme[j] - '0');
        }
        return PpValue{static_cast<std::int64_t>(v), false};
    }
    if (c == '\\' && i + 1 < lexeme.size()) {
        const char next = lexeme[i + 1];
        switch (next) {
            case 'n': r = 10; break;
            case 't': r = 9; break;
            case 'r': r = 13; break;
            case '\\': r = 92; break;
            case '\'': r = 39; break;
            case '"': r = 34; break;
            case '0': r = 0; break;
            case 'a': r = 7; break;
            case 'b': r = 8; break;
            case 'f': r = 12; break;
            case 'v': r = 11; break;
            case '?': r = 63; break;
            default:  r = static_cast<unsigned char>(next); break;
        }
    } else {
        r = static_cast<unsigned char>(c);
    }
    return PpValue{r, false};   // character literals have type int
}
