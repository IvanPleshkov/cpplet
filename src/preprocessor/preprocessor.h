#pragma once

#include "file_system/virtual_file_system.h"
#include "lexer/preprocessing_token.h"
#include "preprocessor/preprocessed_token.h"

#include <cstddef>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Phase 4: PreprocessingToken stream -> PreprocessedToken stream.
//
// Current scope (phases 4.1 through 4.8):
//   - object-like and function-like `#define`
//   - `#undef NAME` removes an entry from the macro table
//   - `#ifdef` / `#ifndef` / `#if expr` / `#elif expr` / `#else` / `#endif`
//   - `#include "..."` / `<...>` via VirtualFileSystem, with the resolved file
//     re-entering phases 1-4 transparently (include stack)
//   - macro expansion with argument pre-expansion, parameter substitution,
//     the `#` (stringify) and `##` (paste) operators, and the "blue paint"
//     hide-set rule preventing self-recursion
//   - newlines and directive lines are dropped from the output
//   - tokens inside a skipped conditional branch are discarded
//
// Out of scope:
//   - `_Pragma`, variadic macros (`__VA_ARGS__`)
class Preprocessor {
public:
    Preprocessor(VirtualFileSystem& file_system,
                 std::string root_path,
                 std::string root_raw_source);

    std::vector<PreprocessedToken> run();

private:
    struct MacroDefinition {
        bool is_function_like = false;
        std::vector<std::string_view> parameters;   // empty for object-like
        std::vector<PreprocessingToken> replacement;
        // For each parameter index, true if it appears next to `#` or `##` in
        // the body. Such parameters MUST NOT have their argument pre-expanded
        // at the use site (per [cpp.subst]).
        std::vector<bool> param_uses_paste_or_stringify;
    };

    struct ConditionalFrame {
        bool branch_taken;  // local truth of the active branch
        bool any_taken;     // any branch in this if/elif*/else chain so far?
        bool seen_else;     // a #else has already been emitted in this frame
    };

    // One loaded source file. The spliced source is heap-allocated through a
    // unique_ptr so that growing `all_sources_` cannot move the buffer and
    // dangle the string_view lexemes inside `tokens` / `macros_`.
    struct Source {
        std::string path;
        std::unique_ptr<std::string> spliced_source;
        std::vector<PreprocessingToken> tokens;
        std::size_t position = 0;
    };

    void push_source(std::string path, std::string_view raw_source);

    void process_directive(std::vector<PreprocessedToken>& out);
    void process_define();
    void process_undef();
    void process_include();
    void process_ifdef(bool invert);
    void process_if();
    void process_elif();
    void process_elifdef(bool invert);
    void process_else();
    void process_endif();
    void skip_to_end_of_directive();

    bool outer_emitting() const;
    bool evaluate_directive_expression();

    // Stream-aware expansion of one identifier (or non-identifier) at
    // `tokens[position]`. Advances position past whatever was consumed
    // (which can be just the identifier, or for a function-like macro the
    // identifier plus its argument list). Output goes to `out`.
    void expand_at_to_pp(
        const std::vector<PreprocessingToken>& tokens,
        std::size_t& position,
        std::unordered_set<std::string_view>& disabled,
        std::vector<PreprocessingToken>& out);

    // Same as above but converts each emitted token into a PreprocessedToken
    // for the final output stream. Used by the main loop.
    void expand_at_to_preprocessed(
        const std::vector<PreprocessingToken>& tokens,
        std::size_t& position,
        std::vector<PreprocessedToken>& out);

    // Parses the argument list of a function-like macro invocation starting
    // at the opening `(` (which `position` must point to). On success advances
    // past the closing `)` and fills `args` with one entry per argument
    // (each entry is the raw, unexpanded token sequence of that argument).
    bool parse_invocation_arguments(
        const std::vector<PreprocessingToken>& tokens,
        std::size_t& position,
        std::vector<std::vector<PreprocessingToken>>& args);

    // Build a StringLiteral token whose lexeme is the stringified form of
    // `arg_tokens` (with `\` and `"` inside string/char literals escaped, and
    // adjacent whitespace collapsed to single spaces).
    PreprocessingToken stringify(
        const std::vector<PreprocessingToken>& arg_tokens,
        SourceLocation location);

    // Concatenate the lexemes of `left` and `right` into a single token,
    // classifying its kind from the first character of the result.
    // Handles the placemarker-ish edge cases by treating an empty operand as
    // identity (the other operand is returned).
    PreprocessingToken paste(const PreprocessingToken& left,
                             const PreprocessingToken& right);

    bool currently_emitting() const;

    Source& top();
    const Source& top() const;

    static PreprocessedToken to_preprocessed(const PreprocessingToken& pp);

    static constexpr std::size_t kMaxIncludeDepth = 200;

    VirtualFileSystem& file_system_;

    // `all_sources_` is append-only: every loaded file lives until the
    // Preprocessor is destroyed, so string_views into spliced-source buffers
    // (tokens' lexemes, macro names, macro bodies) stay valid throughout.
    // `active_stack_` is the reading stack: it pushes when a new #include is
    // entered and pops when its EOF is reached.
    std::vector<Source> all_sources_;
    std::vector<std::size_t> active_stack_;

    std::unordered_map<std::string_view, MacroDefinition> macros_;
    std::vector<ConditionalFrame> conditional_stack_;

    // Storage for lexemes synthesized by `#` (stringify) and `##` (paste).
    // A deque is used so that string_views into the stored strings stay valid
    // as the storage grows.
    std::deque<std::string> synthetic_lexeme_storage_;
};
