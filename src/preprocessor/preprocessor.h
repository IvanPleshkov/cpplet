#pragma once

#include "compile_options.h"
#include "diagnostics/diagnostics.h"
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
//   - `_Pragma`
class Preprocessor {
public:
    Preprocessor(VirtualFileSystem& file_system,
                 Diagnostics& diagnostics,
                 std::string root_path,
                 std::string root_raw_source,
                 CppStandard cpp_standard = CppStandard::Cpp26);

    std::vector<PreprocessedToken> run();

private:
    struct MacroDefinition {
        bool is_function_like = false;
        // `is_variadic` => the parameter list ended with `...`. The variable
        // arguments are accessible inside the body as `__VA_ARGS__` (and
        // probed by `__VA_OPT__(content)`). They are not represented in the
        // `parameters` list.
        bool is_variadic = false;
        std::vector<std::string_view> parameters;   // empty for object-like
        std::vector<PreprocessingToken> replacement;
        // For each parameter index, true if it appears next to `#` or `##` in
        // the body. Such parameters MUST NOT have their argument pre-expanded
        // at the use site (per [cpp.subst]).
        std::vector<bool> param_uses_paste_or_stringify;
        // Same flag for `__VA_ARGS__` itself.
        bool va_args_uses_paste_or_stringify = false;
        // The replacement list contains a `##` token. Only the object-like
        // path reads it: that path rescans the body verbatim, so the flag
        // is what tells it to run the paste pass first ([cpp.concat]
        // applies to object-like macros too). The function-like path
        // always pastes after substitution and needs no flag.
        bool body_has_paste = false;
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
        // `#line` overrides. `line_offset` is added to a token's original
        // `location.line` before it's reported by `__LINE__`.
        // `file_override` (when non-empty) replaces `path` for `__FILE__`.
        // The view points into `synthetic_lexeme_storage_`.
        std::int64_t line_offset = 0;
        std::string_view file_override;
    };

    void push_source(std::string path, std::string_view raw_source);
    void init_predefined_macros();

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
    void process_pragma();
    void process_line();
    // `#error message` and `#warning message`: collect the rest of the
    // directive line and emit it as a diagnostic of the matching severity.
    // Text is taken verbatim (no macro expansion).
    void process_error();
    void process_warning();
    // Build a DiagnosticLocation pointing at the current (next-to-consume)
    // token, applying any active `#line` overrides. Falls back to the
    // source path with line/column 0 when the stream is past EOF.
    DiagnosticLocation current_diag_location() const;
    // Same file/`#line` mapping as above, but for a token the caller
    // already holds rather than the one at the cursor.
    DiagnosticLocation diag_location_of(const PreprocessingToken& tok) const;
    // C99/C++11 `_Pragma("text")` operator: destringifies the argument and
    // applies the same pragma logic as `#pragma`. Useful inside macros.
    void apply_pragma_op(std::string_view literal_lexeme);
    // C++26 `#embed` (C7 / P1967): reads the named resource via the VFS
    // and emits its bytes as comma-separated `PreprocessingNumber`
    // tokens. Supports both literal and computed header forms plus the
    // standard `embed-parameter-seq` — `limit(N)`, `prefix(...)`,
    // `suffix(...)`, `if_empty(...)`. Parameter token-sequences are
    // macro-expanded; `limit(N)` is evaluated as a constant integer
    // expression. Bytes are truncated to `N`; prefix/suffix bracket
    // the non-empty result; `if_empty` is emitted instead when the
    // resource (or `limit(0)`-truncated content) is empty.
    void process_embed(std::vector<PreprocessedToken>& out);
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

    // [cpp.rescan]: rescanning a replacement list may consume tokens that
    // follow the *invocation*. `expand_at_to_pp` rescans each replacement in
    // isolation, so a replacement that ends in a function-like macro name
    // (`#define g f` with `#define f(x) x`, used as `g(1)`) would leave that
    // name unexpanded. This splices the pending trailing name together with
    // the argument list taken from `tokens[position]` and re-expands, looping
    // while the result again ends in a pending function-like name.
    // `out_base` is the index in `out` where the replacement's own output
    // starts (tokens before it belong to the caller and are never touched);
    // `just_expanded` is the macro whose replacement produced `out`, which
    // must not be re-entered.
    void splice_trailing_invocation(
        const std::vector<PreprocessingToken>& tokens,
        std::size_t& position,
        std::unordered_set<std::string_view>& disabled,
        std::vector<PreprocessingToken>& out,
        std::size_t out_base,
        std::string_view just_expanded);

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

    // Run the `##` pass over an already-substituted replacement list:
    // every `a ## b` triple collapses to one pasted token, chaining
    // left-associatively (`a ## b ## c` == `(a ## b) ## c`). A `##`
    // without both neighbours is left alone.
    std::vector<PreprocessingToken> apply_pastes(
        const std::vector<PreprocessingToken>& substituted);

    bool currently_emitting() const;

    Source& top();
    const Source& top() const;

    // Sole pp-token -> preprocessed-token narrowing point. Not static: a
    // `HeaderName`/`Newline` arriving here is an upstream invariant
    // violation and is diagnosed rather than silently narrowed (#313).
    PreprocessedToken to_preprocessed(const PreprocessingToken& pp);

    // `__has_cpp_attribute(name)` lookup table — returns the standard's
    // version value for known attributes, 0 otherwise.
    static std::int64_t has_cpp_attribute_value(std::string_view name);

    static constexpr std::size_t kMaxIncludeDepth = 200;

    VirtualFileSystem& file_system_;
    Diagnostics& diagnostics_;
    CppStandard cpp_standard_;

    // `all_sources_` is append-only: every loaded file lives until the
    // Preprocessor is destroyed, so string_views into spliced-source buffers
    // (tokens' lexemes, macro names, macro bodies) stay valid throughout.
    // `active_stack_` is the reading stack: it pushes when a new #include is
    // entered and pops when its EOF is reached.
    std::vector<Source> all_sources_;
    std::vector<std::size_t> active_stack_;

    std::unordered_map<std::string_view, MacroDefinition> macros_;
    std::vector<ConditionalFrame> conditional_stack_;

    // Paths flagged with `#pragma once`. When `#include` resolves to a path
    // already in this set, the file is silently skipped.
    std::unordered_set<std::string> pragma_once_paths_;

    // Storage for lexemes synthesized by `#` (stringify) and `##` (paste).
    // A deque is used so that string_views into the stored strings stay valid
    // as the storage grows.
    std::deque<std::string> synthetic_lexeme_storage_;
};
