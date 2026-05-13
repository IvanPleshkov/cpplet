#include "preprocessor/preprocessor.h"

#include "lexer/lexer.h"
#include "preprocessor/expression_evaluator.h"

#include <algorithm>
#include <utility>

Preprocessor::Preprocessor(VirtualFileSystem& file_system,
                           std::string root_path,
                           std::string root_raw_source)
    : file_system_(file_system) {
    push_source(std::move(root_path), root_raw_source);
}

Preprocessor::Source& Preprocessor::top() {
    return all_sources_[active_stack_.back()];
}

const Preprocessor::Source& Preprocessor::top() const {
    return all_sources_[active_stack_.back()];
}

void Preprocessor::push_source(std::string path, std::string_view raw_source) {
    if (active_stack_.size() >= kMaxIncludeDepth) return;

    Source source;
    source.path = std::move(path);
    source.spliced_source = std::make_unique<std::string>();

    SourceCharacterMapper mapper(raw_source);
    const std::string mapped = mapper.run();
    LineSplicer splicer(mapped);
    *source.spliced_source = splicer.run();
    PreprocessingTokenLexer lexer(*source.spliced_source);
    source.tokens = lexer.run();

    all_sources_.push_back(std::move(source));
    active_stack_.push_back(all_sources_.size() - 1);
}

PreprocessedToken Preprocessor::to_preprocessed(const PreprocessingToken& pp) {
    PreprocessedToken out;
    out.lexeme = pp.lexeme;
    out.location = pp.location;
    switch (pp.kind) {
        case PreprocessingTokenKind::Identifier:
            out.kind = PreprocessedTokenKind::Identifier;
            break;
        case PreprocessingTokenKind::PreprocessingNumber:
            out.kind = PreprocessedTokenKind::PreprocessingNumber;
            break;
        case PreprocessingTokenKind::StringLiteral:
            out.kind = PreprocessedTokenKind::StringLiteral;
            break;
        case PreprocessingTokenKind::CharacterLiteral:
            out.kind = PreprocessedTokenKind::CharacterLiteral;
            break;
        case PreprocessingTokenKind::Punctuator:
            out.kind = PreprocessedTokenKind::Punctuator;
            break;
        case PreprocessingTokenKind::EndOfFile:
            out.kind = PreprocessedTokenKind::EndOfFile;
            break;
        case PreprocessingTokenKind::Invalid:
        case PreprocessingTokenKind::HeaderName:  // shouldn't reach this layer
        case PreprocessingTokenKind::Newline:     // shouldn't reach this layer
            out.kind = PreprocessedTokenKind::Invalid;
            break;
    }
    return out;
}

bool Preprocessor::currently_emitting() const {
    for (const ConditionalFrame& frame : conditional_stack_) {
        if (!frame.branch_taken) return false;
    }
    return true;
}

void Preprocessor::skip_to_end_of_directive() {
    Source& s = top();
    while (s.position < s.tokens.size()
           && s.tokens[s.position].kind != PreprocessingTokenKind::Newline
           && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
        ++s.position;
    }
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
        ++s.position;
    }
}

void Preprocessor::process_ifdef(bool invert) {
    Source& s = top();
    bool local_taken = false;
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier) {
        const bool defined = macros_.find(s.tokens[s.position].lexeme) != macros_.end();
        local_taken = invert ? !defined : defined;
    }
    conditional_stack_.push_back({local_taken, local_taken, /*seen_else=*/false});
    skip_to_end_of_directive();
}

void Preprocessor::process_if() {
    bool local_taken = false;
    if (outer_emitting()) {
        local_taken = evaluate_directive_expression();
    } else {
        skip_to_end_of_directive();
    }
    conditional_stack_.push_back({local_taken, local_taken, /*seen_else=*/false});
}

void Preprocessor::process_elif() {
    if (conditional_stack_.empty()) {
        skip_to_end_of_directive();
        return;
    }
    ConditionalFrame& frame = conditional_stack_.back();
    if (frame.seen_else) {
        skip_to_end_of_directive();
        return;
    }
    if (!outer_emitting() || frame.any_taken) {
        frame.branch_taken = false;
        skip_to_end_of_directive();
        return;
    }
    const bool taken = evaluate_directive_expression();
    frame.branch_taken = taken;
    if (taken) frame.any_taken = true;
}

void Preprocessor::process_elifdef(bool invert) {
    // C++23 `#elifdef NAME` is shorthand for `#elif defined(NAME)`;
    // `#elifndef NAME` is shorthand for `#elif !defined(NAME)`.
    if (conditional_stack_.empty()) {
        skip_to_end_of_directive();
        return;
    }
    ConditionalFrame& frame = conditional_stack_.back();
    if (frame.seen_else) {
        skip_to_end_of_directive();
        return;
    }
    if (!outer_emitting() || frame.any_taken) {
        frame.branch_taken = false;
        skip_to_end_of_directive();
        return;
    }
    Source& s = top();
    bool local_taken = false;
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier) {
        const bool defined =
            macros_.find(s.tokens[s.position].lexeme) != macros_.end();
        local_taken = invert ? !defined : defined;
    }
    frame.branch_taken = local_taken;
    if (local_taken) frame.any_taken = true;
    skip_to_end_of_directive();
}

void Preprocessor::process_else() {
    if (conditional_stack_.empty()) {
        skip_to_end_of_directive();
        return;
    }
    ConditionalFrame& frame = conditional_stack_.back();
    if (frame.seen_else) {
        skip_to_end_of_directive();
        return;
    }
    frame.seen_else = true;
    frame.branch_taken = !frame.any_taken;
    if (frame.branch_taken) frame.any_taken = true;
    skip_to_end_of_directive();
}

void Preprocessor::process_endif() {
    if (!conditional_stack_.empty()) {
        conditional_stack_.pop_back();
    }
    skip_to_end_of_directive();
}

bool Preprocessor::outer_emitting() const {
    // "Outer" = everything except the topmost frame. Used by #if/#elif to
    // decide whether the directive's expression matters at all.
    for (std::size_t k = 0; k + 1 < conditional_stack_.size(); ++k) {
        if (!conditional_stack_[k].branch_taken) return false;
    }
    return true;
}

bool Preprocessor::evaluate_directive_expression() {
    Source& s = top();
    std::vector<PreprocessingToken> expression_tokens;
    while (s.position < s.tokens.size()
           && s.tokens[s.position].kind != PreprocessingTokenKind::Newline
           && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
        expression_tokens.push_back(s.tokens[s.position]);
        ++s.position;
    }
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
        ++s.position;
    }

    ExpressionEvaluator::Callbacks callbacks;
    callbacks.is_macro_defined = [this](std::string_view name) {
        return macros_.find(name) != macros_.end();
    };
    callbacks.expand_at =
        [this](const std::vector<PreprocessingToken>& tokens,
               std::size_t& position,
               std::vector<PreprocessingToken>& out) {
            std::unordered_set<std::string_view> disabled;
            expand_at_to_pp(tokens, position, disabled, out);
        };

    ExpressionEvaluator evaluator(std::move(callbacks));
    return evaluator.evaluate(expression_tokens);
}

void Preprocessor::process_undef() {
    Source& s = top();
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier) {
        macros_.erase(s.tokens[s.position].lexeme);
    }
    skip_to_end_of_directive();
}

void Preprocessor::process_define() {
    Source& s = top();
    if (s.position >= s.tokens.size()
        || s.tokens[s.position].kind != PreprocessingTokenKind::Identifier) {
        skip_to_end_of_directive();
        return;
    }

    const std::string_view name = s.tokens[s.position].lexeme;
    ++s.position;

    MacroDefinition definition;

    // Function-like? Open-paren must immediately follow the name with no
    // whitespace between them.
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Punctuator
        && s.tokens[s.position].lexeme == "("
        && !s.tokens[s.position].has_leading_space) {
        definition.is_function_like = true;
        ++s.position;  // consume "("

        // Parse parameter list: <empty> | NAME ("," NAME)*
        bool expect_name = true;
        while (s.position < s.tokens.size()) {
            const PreprocessingToken& tok = s.tokens[s.position];
            if (tok.kind == PreprocessingTokenKind::Punctuator && tok.lexeme == ")") {
                ++s.position;
                break;
            }
            if (tok.kind == PreprocessingTokenKind::Newline
                || tok.kind == PreprocessingTokenKind::EndOfFile) {
                // Malformed; bail out.
                skip_to_end_of_directive();
                return;
            }
            if (expect_name && tok.kind == PreprocessingTokenKind::Identifier) {
                definition.parameters.push_back(tok.lexeme);
                ++s.position;
                expect_name = false;
                continue;
            }
            if (!expect_name && tok.kind == PreprocessingTokenKind::Punctuator
                && tok.lexeme == ",") {
                ++s.position;
                expect_name = true;
                continue;
            }
            // Unexpected token in parameter list.
            skip_to_end_of_directive();
            return;
        }
    }

    while (s.position < s.tokens.size()
           && s.tokens[s.position].kind != PreprocessingTokenKind::Newline
           && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
        definition.replacement.push_back(s.tokens[s.position]);
        ++s.position;
    }
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
        ++s.position;
    }

    // Determine which parameters are used adjacent to `#` or `##`; those args
    // must not be pre-expanded at the use site.
    if (definition.is_function_like) {
        definition.param_uses_paste_or_stringify.assign(
            definition.parameters.size(), false);
        const auto mark = [&](std::string_view name_to_mark) {
            const auto pit = std::find(definition.parameters.begin(),
                                       definition.parameters.end(),
                                       name_to_mark);
            if (pit != definition.parameters.end()) {
                definition.param_uses_paste_or_stringify[
                    pit - definition.parameters.begin()] = true;
            }
        };
        for (std::size_t i = 0; i < definition.replacement.size(); ++i) {
            const PreprocessingToken& bt = definition.replacement[i];
            if (bt.kind != PreprocessingTokenKind::Punctuator) continue;
            if (bt.lexeme == "#"
                && i + 1 < definition.replacement.size()
                && definition.replacement[i + 1].kind
                       == PreprocessingTokenKind::Identifier) {
                mark(definition.replacement[i + 1].lexeme);
            } else if (bt.lexeme == "##") {
                if (i > 0
                    && definition.replacement[i - 1].kind
                           == PreprocessingTokenKind::Identifier) {
                    mark(definition.replacement[i - 1].lexeme);
                }
                if (i + 1 < definition.replacement.size()
                    && definition.replacement[i + 1].kind
                           == PreprocessingTokenKind::Identifier) {
                    mark(definition.replacement[i + 1].lexeme);
                }
            }
        }
    }

    macros_[name] = std::move(definition);
}

void Preprocessor::process_include() {
    Source& s = top();
    if (s.position >= s.tokens.size()
        || s.tokens[s.position].kind != PreprocessingTokenKind::HeaderName) {
        // Malformed or macro-driven include; not supported in 4.4.
        skip_to_end_of_directive();
        return;
    }

    const PreprocessingToken header_name_token = s.tokens[s.position];
    ++s.position;
    skip_to_end_of_directive();

    if (header_name_token.lexeme.size() < 2) return;

    const bool is_quoted_form = (header_name_token.lexeme.front() == '"');
    const std::string_view name =
        header_name_token.lexeme.substr(1, header_name_token.lexeme.size() - 2);
    const std::string_view including_path = top().path;

    auto resolved = file_system_.resolve_include(name, is_quoted_form, including_path);
    if (!resolved) {
        // TODO: emit a diagnostic. For now silently skip the directive so
        // golden tests still have stable output.
        return;
    }

    push_source(std::move(resolved->path), resolved->contents);
}

void Preprocessor::process_directive(std::vector<PreprocessedToken>& out) {
    (void)out;
    Source& s = top();
    ++s.position;  // consume `#`

    if (s.position >= s.tokens.size()
        || s.tokens[s.position].kind == PreprocessingTokenKind::Newline
        || s.tokens[s.position].kind == PreprocessingTokenKind::EndOfFile) {
        skip_to_end_of_directive();
        return;
    }

    if (s.tokens[s.position].kind != PreprocessingTokenKind::Identifier) {
        skip_to_end_of_directive();
        return;
    }

    const std::string_view name = s.tokens[s.position].lexeme;
    ++s.position;

    // Conditional directives are processed even inside a skipped branch so
    // the nesting depth stays correct.
    if (name == "ifdef") {
        process_ifdef(/*invert=*/false);
        return;
    }
    if (name == "ifndef") {
        process_ifdef(/*invert=*/true);
        return;
    }
    if (name == "if") {
        process_if();
        return;
    }
    if (name == "elif") {
        process_elif();
        return;
    }
    if (name == "elifdef") {
        process_elifdef(/*invert=*/false);
        return;
    }
    if (name == "elifndef") {
        process_elifdef(/*invert=*/true);
        return;
    }
    if (name == "else") {
        process_else();
        return;
    }
    if (name == "endif") {
        process_endif();
        return;
    }

    if (!currently_emitting()) {
        skip_to_end_of_directive();
        return;
    }

    if (name == "define") {
        process_define();
    } else if (name == "undef") {
        process_undef();
    } else if (name == "include") {
        process_include();
    } else {
        skip_to_end_of_directive();
    }
}

PreprocessingToken Preprocessor::stringify(
    const std::vector<PreprocessingToken>& arg_tokens,
    SourceLocation location) {
    std::string result = "\"";
    bool first = true;
    for (const PreprocessingToken& tok : arg_tokens) {
        if (tok.kind == PreprocessingTokenKind::Newline) continue;
        if (!first && tok.has_leading_space) result += ' ';
        first = false;
        if (tok.kind == PreprocessingTokenKind::StringLiteral
            || tok.kind == PreprocessingTokenKind::CharacterLiteral) {
            for (char c : tok.lexeme) {
                if (c == '\\' || c == '"') result += '\\';
                result += c;
            }
        } else {
            result.append(tok.lexeme);
        }
    }
    result += '"';

    synthetic_lexeme_storage_.emplace_back(std::move(result));
    PreprocessingToken token;
    token.kind = PreprocessingTokenKind::StringLiteral;
    token.lexeme = synthetic_lexeme_storage_.back();
    token.location = location;
    return token;
}

PreprocessingToken Preprocessor::paste(const PreprocessingToken& left,
                                       const PreprocessingToken& right) {
    // Treat an empty operand as a placemarker: pasting with it yields the
    // other operand unchanged.
    if (left.lexeme.empty()) return right;
    if (right.lexeme.empty()) return left;

    std::string combined;
    combined.reserve(left.lexeme.size() + right.lexeme.size());
    combined.append(left.lexeme);
    combined.append(right.lexeme);
    synthetic_lexeme_storage_.emplace_back(std::move(combined));
    const std::string& stored = synthetic_lexeme_storage_.back();

    PreprocessingToken token;
    token.lexeme = stored;
    token.location = left.location;
    const char first = stored[0];
    if ((first >= 'a' && first <= 'z')
        || (first >= 'A' && first <= 'Z')
        || first == '_') {
        token.kind = PreprocessingTokenKind::Identifier;
    } else if (first >= '0' && first <= '9') {
        token.kind = PreprocessingTokenKind::PreprocessingNumber;
    } else {
        // Pasted result doesn't form a recognised primary token kind.
        token.kind = PreprocessingTokenKind::Invalid;
    }
    return token;
}

bool Preprocessor::parse_invocation_arguments(
    const std::vector<PreprocessingToken>& tokens,
    std::size_t& position,
    std::vector<std::vector<PreprocessingToken>>& args) {
    if (position >= tokens.size()
        || tokens[position].kind != PreprocessingTokenKind::Punctuator
        || tokens[position].lexeme != "(") {
        return false;
    }
    ++position;  // consume "("

    int paren_depth = 1;
    std::vector<PreprocessingToken> current_arg;
    bool any_token_in_arg_list = false;

    while (position < tokens.size()) {
        const PreprocessingToken& tok = tokens[position];
        if (tok.kind == PreprocessingTokenKind::EndOfFile) {
            return false;  // unterminated invocation
        }
        if (tok.kind == PreprocessingTokenKind::Newline) {
            // Newlines inside an argument list are treated as whitespace.
            ++position;
            continue;
        }
        if (tok.kind == PreprocessingTokenKind::Punctuator) {
            if (tok.lexeme == "(") {
                ++paren_depth;
                current_arg.push_back(tok);
                any_token_in_arg_list = true;
                ++position;
                continue;
            }
            if (tok.lexeme == ")") {
                --paren_depth;
                if (paren_depth == 0) {
                    if (!current_arg.empty() || any_token_in_arg_list) {
                        args.push_back(std::move(current_arg));
                    }
                    ++position;
                    return true;
                }
                current_arg.push_back(tok);
                ++position;
                continue;
            }
            if (tok.lexeme == "," && paren_depth == 1) {
                args.push_back(std::move(current_arg));
                current_arg.clear();
                any_token_in_arg_list = true;
                ++position;
                continue;
            }
        }
        current_arg.push_back(tok);
        any_token_in_arg_list = true;
        ++position;
    }
    return false;
}

void Preprocessor::expand_at_to_pp(
    const std::vector<PreprocessingToken>& tokens,
    std::size_t& position,
    std::unordered_set<std::string_view>& disabled,
    std::vector<PreprocessingToken>& out) {
    if (position >= tokens.size()) return;

    const PreprocessingToken trigger = tokens[position];
    if (trigger.kind != PreprocessingTokenKind::Identifier) {
        out.push_back(trigger);
        ++position;
        return;
    }

    // Blue paint: an identifier currently being expanded is emitted as-is.
    if (disabled.find(trigger.lexeme) != disabled.end()) {
        out.push_back(trigger);
        ++position;
        return;
    }

    const auto it = macros_.find(trigger.lexeme);
    if (it == macros_.end()) {
        out.push_back(trigger);
        ++position;
        return;
    }
    const MacroDefinition& definition = it->second;

    if (!definition.is_function_like) {
        // Object-like macro: substitute body and rescan with the macro name
        // added to the blue-paint hide set.
        ++position;
        disabled.insert(trigger.lexeme);
        std::size_t bp = 0;
        while (bp < definition.replacement.size()) {
            expand_at_to_pp(definition.replacement, bp, disabled, out);
        }
        disabled.erase(trigger.lexeme);
        return;
    }

    // Function-like macro. The invocation requires `(` immediately following
    // (whitespace and newlines are allowed in between per the standard).
    std::size_t lookahead = position + 1;
    while (lookahead < tokens.size()
           && tokens[lookahead].kind == PreprocessingTokenKind::Newline) {
        ++lookahead;
    }
    if (lookahead >= tokens.size()
        || tokens[lookahead].kind != PreprocessingTokenKind::Punctuator
        || tokens[lookahead].lexeme != "(") {
        // Function-like name not followed by `(` — treat as identifier.
        out.push_back(trigger);
        ++position;
        return;
    }

    std::vector<std::vector<PreprocessingToken>> raw_args;
    std::size_t arg_cursor = lookahead;
    if (!parse_invocation_arguments(tokens, arg_cursor, raw_args)) {
        // Unterminated or malformed — emit identifier without consuming.
        out.push_back(trigger);
        ++position;
        return;
    }

    if (raw_args.size() != definition.parameters.size()) {
        // Arity mismatch — emit identifier and don't consume the args.
        out.push_back(trigger);
        ++position;
        return;
    }

    // Pre-expand each argument with a fresh hide set, per [cpp.subst].
    // Arguments adjacent to `#` or `##` keep their RAW form (no pre-expansion).
    std::vector<std::vector<PreprocessingToken>> expanded_args(raw_args.size());
    for (std::size_t i = 0; i < raw_args.size(); ++i) {
        if (i < definition.param_uses_paste_or_stringify.size()
            && definition.param_uses_paste_or_stringify[i]) {
            continue;
        }
        std::unordered_set<std::string_view> fresh;
        std::size_t p = 0;
        while (p < raw_args[i].size()) {
            expand_at_to_pp(raw_args[i], p, fresh, expanded_args[i]);
        }
    }

    const auto find_parameter_index =
        [&](std::string_view name) -> std::size_t {
            const auto pit = std::find(definition.parameters.begin(),
                                       definition.parameters.end(),
                                       name);
            return pit == definition.parameters.end()
                       ? definition.parameters.size()
                       : static_cast<std::size_t>(pit - definition.parameters.begin());
        };

    // Pass 1: substitute parameters into the body, handling `# param` for
    // stringification along the way. An empty argument adjacent to `##`
    // collapses the `##` (placemarker-equivalent behaviour for our subset).
    std::vector<PreprocessingToken> substituted;
    const auto& body = definition.replacement;
    for (std::size_t i = 0; i < body.size(); ++i) {
        const PreprocessingToken& bt = body[i];

        // `# param` -> stringified literal.
        if (bt.kind == PreprocessingTokenKind::Punctuator && bt.lexeme == "#"
            && i + 1 < body.size()
            && body[i + 1].kind == PreprocessingTokenKind::Identifier) {
            const std::size_t idx = find_parameter_index(body[i + 1].lexeme);
            if (idx < definition.parameters.size()) {
                substituted.push_back(stringify(raw_args[idx], bt.location));
                ++i;  // skip the parameter token; loop ++i steps past it
                continue;
            }
        }

        if (bt.kind == PreprocessingTokenKind::Identifier) {
            const std::size_t idx = find_parameter_index(bt.lexeme);
            if (idx < definition.parameters.size()) {
                const bool adj_paste_left =
                    (i > 0
                     && body[i - 1].kind == PreprocessingTokenKind::Punctuator
                     && body[i - 1].lexeme == "##");
                const bool adj_paste_right =
                    (i + 1 < body.size()
                     && body[i + 1].kind == PreprocessingTokenKind::Punctuator
                     && body[i + 1].lexeme == "##");
                const std::vector<PreprocessingToken>& source =
                    (idx < definition.param_uses_paste_or_stringify.size()
                     && definition.param_uses_paste_or_stringify[idx])
                        ? raw_args[idx]
                        : expanded_args[idx];

                if (source.empty()) {
                    // Placemarker-ish: drop adjacent `##` if any.
                    if (adj_paste_left && !substituted.empty()
                        && substituted.back().kind
                               == PreprocessingTokenKind::Punctuator
                        && substituted.back().lexeme == "##") {
                        substituted.pop_back();
                    }
                    if (adj_paste_right) {
                        ++i;  // skip following `##` (loop ++i steps past it)
                    }
                    continue;
                }
                substituted.insert(substituted.end(),
                                   source.begin(), source.end());
                continue;
            }
        }

        substituted.push_back(bt);
    }

    // Pass 2: process `##` pastes, chaining left-associatively.
    std::vector<PreprocessingToken> pasted_result;
    for (std::size_t i = 0; i < substituted.size(); ) {
        const bool has_paste_after =
            (i + 1 < substituted.size()
             && substituted[i + 1].kind == PreprocessingTokenKind::Punctuator
             && substituted[i + 1].lexeme == "##"
             && i + 2 < substituted.size());
        if (!has_paste_after) {
            pasted_result.push_back(substituted[i]);
            ++i;
            continue;
        }
        PreprocessingToken result = paste(substituted[i], substituted[i + 2]);
        i += 3;
        while (i < substituted.size()
               && substituted[i].kind == PreprocessingTokenKind::Punctuator
               && substituted[i].lexeme == "##"
               && i + 1 < substituted.size()) {
            result = paste(result, substituted[i + 1]);
            i += 2;
        }
        pasted_result.push_back(result);
    }

    // Rescan with the macro's name in the hide set.
    disabled.insert(trigger.lexeme);
    std::size_t sp = 0;
    while (sp < pasted_result.size()) {
        expand_at_to_pp(pasted_result, sp, disabled, out);
    }
    disabled.erase(trigger.lexeme);

    position = arg_cursor;  // past the closing `)`
}

void Preprocessor::expand_at_to_preprocessed(
    const std::vector<PreprocessingToken>& tokens,
    std::size_t& position,
    std::vector<PreprocessedToken>& out) {
    std::vector<PreprocessingToken> expanded;
    std::unordered_set<std::string_view> disabled;
    expand_at_to_pp(tokens, position, disabled, expanded);
    for (const PreprocessingToken& token : expanded) {
        out.push_back(to_preprocessed(token));
    }
}

std::vector<PreprocessedToken> Preprocessor::run() {
    std::vector<PreprocessedToken> out;

    while (!active_stack_.empty()) {
        Source& s = top();
        if (s.position >= s.tokens.size()) {
            // Defensive: a frame without an EOF token. Just pop.
            active_stack_.pop_back();
            continue;
        }

        const PreprocessingToken& token = s.tokens[s.position];

        if (token.kind == PreprocessingTokenKind::Newline) {
            ++s.position;
            continue;
        }

        if (token.kind == PreprocessingTokenKind::Punctuator
            && token.lexeme == "#"
            && token.at_line_start) {
            process_directive(out);
            continue;
        }

        if (token.kind == PreprocessingTokenKind::EndOfFile) {
            if (active_stack_.size() == 1) {
                // Root EOF — preserve its location in the final output token.
                // Note: we deliberately do NOT pop the root frame here. The
                // returned PreprocessedToken lexemes are string_views into the
                // spliced_source buffers owned by active_stack_; popping
                // would dangle them.
                out.push_back(to_preprocessed(token));
                return out;
            }
            active_stack_.pop_back();
            continue;
        }

        if (!currently_emitting()) {
            ++s.position;
            continue;
        }

        if (token.kind == PreprocessingTokenKind::Identifier) {
            expand_at_to_preprocessed(s.tokens, s.position, out);
            continue;
        }

        out.push_back(to_preprocessed(token));
        ++s.position;
    }

    // Defensive fallback if the root frame lacked an EOF token.
    PreprocessedToken eof;
    eof.kind = PreprocessedTokenKind::EndOfFile;
    out.push_back(eof);
    return out;
}
