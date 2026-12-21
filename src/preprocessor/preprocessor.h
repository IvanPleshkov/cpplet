#pragma once

#include "compile_options.h"
#include "diagnostics/diagnostics.h"
#include "file_system/virtual_file_system.h"
#include "lexer/preprocessing_token.h"
#include "preprocessor/preprocessed_token.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class HeaderTokenCache;
namespace target {
class Target;
}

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
    // `header_cache` (L0 header token cache, docs/build-system.md "Header
    // sharing"): when non-null, included files are fingerprinted and their
    // phase-4 token contribution reused across inclusions whose macro
    // environment gives the same answers. Passing a cache shared between
    // the per-TU Preprocessors of one `--program` pipeline is what makes a
    // header process once per BUILD; lifetime contract: the cache holds
    // `string_view`s into this Preprocessor's buffers, so it must not be
    // read after any contributing Preprocessor dies (the program-arena
    // rule keeps all of them alive together). When null, the constructor
    // creates a private per-instance cache iff CPPLET_HEADER_CACHE=1 —
    // off by default, zero cost when the env var is unset.
    //
    // `target` (#2300, docs/design/target-abi.md §3.2): the compilation's
    // target, whose description is predefined as macros (`__SIZEOF_LONG__`,
    // `__INT64_TYPE__`, `__FLT_MAX__`, …) before the first token is read.
    // Required — there is no "current" target to fall back to; an embedder
    // without one passes `target::default_target()`.
    Preprocessor(VirtualFileSystem& file_system,
                 Diagnostics& diagnostics,
                 const target::Target& target,
                 std::string root_path,
                 std::string root_raw_source,
                 CppStandard cpp_standard = CppStandard::Cpp26,
                 HeaderTokenCache* header_cache = nullptr);

    std::vector<PreprocessedToken> run();

    // `--dump-predefined-macros` (#2300): every object-like and
    // function-like macro currently defined, one `#define NAME BODY` line
    // each, sorted by name — `-dM -E` on an empty input, the oracle's
    // format. Call it before `run()` for the predefined set. The dynamic
    // built-ins (`__FILE__`, `__LINE__`, `__DATE__`, `__TIME__`,
    // `__COUNTER__`, `__FILE_NAME__`, `__BASE_FILE__`,
    // `__INCLUDE_LEVEL__`) are left out, as the oracles leave them out.
    void print_macro_definitions(std::ostream& out) const;

private:
    friend class HeaderTokenCache;
    struct MacroDefinition {
        bool is_function_like = false;
        // `is_variadic` => the parameter list ended with `...`. The variable
        // arguments are accessible inside the body as `__VA_ARGS__` (and
        // probed by `__VA_OPT__(content)`). They are not represented in the
        // `parameters` list.
        bool is_variadic = false;
        std::vector<std::string_view> parameters;   // empty for object-like
        std::vector<PreprocessingToken> replacement;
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

    // L0 header cache: one frame per included file currently being
    // recorded. Frames form a stack parallel to `active_stack_`'s non-root
    // entries (only when the cache is enabled); a macro/pragma-once event
    // is recorded into EVERY active frame, because an enclosing file's
    // fingerprint depends on everything its nested includes consumed.
    struct RecordingFrame {
        std::string path;              // cache key (resolved include path)
        std::size_t out_base = 0;      // out.size() when the file was entered
        std::size_t base_depth = 0;    // active_stack_.size() BEFORE the push
        std::size_t entry_cond_depth = 0;
        std::size_t entry_diag_count = 0;
        std::size_t max_rel_depth = 1;  // deepest nested include, relative
        bool poisoned = false;          // span not honestly cacheable
        // Fingerprint: first pre-touch answer per name. A name the span
        // itself already (un)defined is span-internal, not part of the
        // environment, and must NOT be recorded — `seen` holds both
        // recorded and touched names so each is decided exactly once.
        std::vector<std::pair<std::string, std::optional<MacroDefinition>>>
            macro_queries;
        std::unordered_set<std::string> macro_seen;
        std::unordered_set<std::string> macro_touched;
        std::vector<std::string> macro_touched_order;
        std::vector<std::pair<std::string, bool>> pragma_queries;
        std::unordered_set<std::string> pragma_seen;
        std::unordered_set<std::string> pragma_touched;
        std::vector<std::string> pragma_inserts;
    };

    // Record hooks, called at every `macros_` / `pragma_once_paths_` read
    // or write site. All are no-ops when no frame is active (cache off, or
    // processing the root file outside any include).
    void record_macro_query(std::string_view name);
    void record_macro_touch(std::string_view name);
    void record_pragma_query(const std::string& canonical_path, bool answer);
    void record_pragma_touch(const std::string& canonical_path);
    void poison_record_frames();
    // Called by process_endif after a pop: a file whose `#endif` closes a
    // conditional opened by its INCLUDER cannot be replayed as tokens+delta.
    void note_conditional_pop();
    // Try to satisfy an inclusion of `resolved_path` from the cache. On a
    // hit: splices the cached token contribution into `out`, applies the
    // recorded macro delta and pragma-once insertions, and propagates the
    // entry's fingerprint into the active recording frames. Returns false
    // on a miss (including "no cache").
    bool try_header_cache_splice(const std::string& resolved_path,
                                 std::vector<PreprocessedToken>& out);
    void begin_record_frame(const std::string& resolved_path,
                            std::size_t out_size);
    // Finalize the innermost frame at its file's EOF: verify the span was
    // honest (no diagnostics, balanced conditionals, not poisoned) and
    // store a cache entry with the contribution `out[out_base..]`.
    void end_record_frame(const std::vector<PreprocessedToken>& out);

    static bool macro_definitions_equal(const MacroDefinition& a,
                                        const MacroDefinition& b);

    void push_source(std::string path, std::string_view raw_source);
    void init_predefined_macros(const target::Target& target);
    // `text` is `NAME[(params)] body` lines, each processed exactly as the
    // rest of a `#define` directive (so a function-like built-in needs no
    // second parser); the buffer stays alive in `all_sources_`.
    void define_builtin_macros(std::string text);

    void process_directive(std::vector<PreprocessedToken>& out);
    void process_define();
    void process_undef();
    // `out` is where a header-cache hit splices its recorded contribution;
    // the non-cached path never writes to it (the included file's tokens
    // are produced by the main loop as usual).
    void process_include(std::vector<PreprocessedToken>& out);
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
    // The target's plain `char` signedness, for `#if`'s character
    // literals (`ExpressionEvaluator::Callbacks::plain_char_is_signed`).
    bool plain_char_is_signed_ = true;

    // `all_sources_` is append-only: every loaded file lives until the
    // Preprocessor is destroyed, so string_views into spliced-source buffers
    // (tokens' lexemes, macro names, macro bodies) stay valid throughout.
    // `active_stack_` is the reading stack: it pushes when a new #include is
    // entered and pops when its EOF is reached.
    std::vector<Source> all_sources_;
    std::vector<std::size_t> active_stack_;
    // Frees a popped source's token vector (its `spliced_source` stays).
    static void release_tokens(Source& s);

    std::unordered_map<std::string_view, MacroDefinition> macros_;
    std::vector<ConditionalFrame> conditional_stack_;

    // Paths flagged with `#pragma once`. When `#include` resolves to a path
    // already in this set, the file is silently skipped.
    std::unordered_set<std::string> pragma_once_paths_;

    // Storage for lexemes synthesized by `#` (stringify) and `##` (paste).
    // A deque is used so that string_views into the stored strings stay valid
    // as the storage grows.
    std::deque<std::string> synthetic_lexeme_storage_;

    // #1836 — the next value `__COUNTER__` expands to: 0 at the start of
    // the translation unit, one more after every expansion (GCC / Clang /
    // MSVC extension). Per Preprocessor, so per TU under `--program`.
    std::uint64_t counter_ = 0;

    // L0 header token cache (may be external and shared across the per-TU
    // Preprocessors of one pipeline, or privately owned — see the
    // constructor comment). Null when the cache is disabled.
    HeaderTokenCache* header_cache_ = nullptr;
    std::unique_ptr<HeaderTokenCache> owned_header_cache_;
    std::vector<RecordingFrame> record_frames_;
};

// L0 header token cache (docs/build-system.md "Header sharing"). The key
// for a header pass is a fingerprint of the CONSUMED state, ccache-direct-
// mode style: the recorded pre-touch answers to every macro query (and
// every `#pragma once` set probe) the pass made. One resolved path can
// hold several entries — an `#ifndef`-guarded header legitimately has two
// (guard undefined → full body + delta; guard defined → empty).
//
// Lifetime: entries hold `string_view`s into the recording Preprocessor's
// buffers (spliced sources, synthetic lexemes). The owner must keep every
// contributing Preprocessor alive for as long as the cache is read — in
// `run_pipeline` that is the program-arena rule.
class HeaderTokenCache {
public:
    using MacroDefinition = Preprocessor::MacroDefinition;

    struct Entry {
        // Fingerprint: pre-touch environment answers, in query order.
        std::vector<std::pair<std::string, std::optional<MacroDefinition>>>
            macro_queries;
        std::vector<std::pair<std::string, bool>> pragma_queries;
        // The file's post-phase-4 token contribution (nested includes'
        // tokens included).
        std::vector<PreprocessedToken> tokens;
        // Macro delta surviving to the file's end: name -> final state
        // (nullopt = undefined), in first-touch order.
        std::vector<std::pair<std::string, std::optional<MacroDefinition>>>
            macro_delta;
        // `#pragma once` paths marked during the span (canonicalised).
        std::vector<std::string> pragma_inserts;
        // Deepest include nesting the span reached, relative to the
        // includer's stack depth; a replay needs that much headroom below
        // kMaxIncludeDepth or it is skipped (the non-cached path would
        // have truncated at the limit).
        std::size_t max_rel_depth = 1;
    };

    // A path's entries are probed in insertion order; first match wins.
    std::unordered_map<std::string, std::vector<Entry>> entries;
    std::size_t hits = 0;
    std::size_t misses = 0;
    std::size_t spliced_tokens = 0;

    // Cap on entries per path: the guard/pragma-once patterns need 2; a
    // header whose fingerprint varies unboundedly with its inclusion
    // context would otherwise grow the cache without ever hitting.
    static constexpr std::size_t kMaxEntriesPerPath = 4;
};
