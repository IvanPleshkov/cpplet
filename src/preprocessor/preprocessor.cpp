#include "preprocessor/preprocessor.h"

#include "gnu_builtins.h"
#include "lexer/lexer.h"
#include "lexer/preprocessing_token_lexer.h"
#include "preprocessor/expression_evaluator.h"
#include "target/target.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <filesystem>
#include <ostream>
#include <system_error>
#include <utility>

namespace {

// Normalise a path so different spellings of the same file collide in
// `pragma_once_paths_`. We use `weakly_canonical` so paths that don't (yet)
// exist on disk still get `.`/`..` resolved.
std::string canonicalise_for_pragma_once(std::string_view path) {
    std::error_code ec;
    std::filesystem::path canonical =
        std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
    if (ec || canonical.empty()) return std::string(path);
    return canonical.string();
}

}  // namespace

Preprocessor::Preprocessor(VirtualFileSystem& file_system,
                           Diagnostics& diagnostics,
                           const target::Target& target,
                           std::string root_path,
                           std::string root_raw_source,
                           CppStandard cpp_standard,
                           HeaderTokenCache* header_cache)
    : file_system_(file_system),
      diagnostics_(diagnostics),
      cpp_standard_(cpp_standard),
      target_info_(target.info) {
    if (header_cache != nullptr) {
        header_cache_ = header_cache;
    } else if (const char* env = std::getenv("CPPLET_HEADER_CACHE");
               env != nullptr && *env == '1') {
        // No shared cache supplied but the feature is switched on: fall
        // back to a private per-instance cache, so single-TU pipelines and
        // the token dump modes still reuse repeated inclusions within one
        // translation unit.
        owned_header_cache_ = std::make_unique<HeaderTokenCache>();
        header_cache_ = owned_header_cache_.get();
    }
    init_predefined_macros(target);
    push_source(std::move(root_path), root_raw_source);
}

namespace {

// The preprocessor's side of `target::MacroSink`: collects the target's
// macros as `#define`-line text for `define_builtin_macros`.
class BuiltinMacroText : public target::MacroSink {
public:
    void define(const std::string& name, const std::string& body) override {
        text += name;
        text += ' ';
        text += body;
        text += '\n';
    }
    std::string text;
};

}  // namespace

void Preprocessor::define_builtin_macros(std::string text) {
    push_source("<built-in>", text);
    Source& s = top();
    while (s.position < s.tokens.size()
           && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
        if (s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
            ++s.position;
            continue;
        }
        process_define();
    }
    release_tokens(s);
    active_stack_.pop_back();
}

void Preprocessor::print_macro_definitions(std::ostream& out) const {
    std::vector<std::string> lines;
    for (const auto& entry : macros_) {
        const std::string_view name = entry.first;
        if (name == "__FILE__" || name == "__LINE__" || name == "__DATE__"
            || name == "__TIME__" || name == "__COUNTER__"
            || name == "__FILE_NAME__" || name == "__BASE_FILE__"
            || name == "__INCLUDE_LEVEL__")
            continue;
        const MacroDefinition& def = entry.second;
        std::string line = "#define ";
        line += name;
        if (def.is_function_like) {
            line += '(';
            for (std::size_t i = 0; i < def.parameters.size(); ++i) {
                if (i != 0) line += ", ";
                line += def.parameters[i];
            }
            if (def.is_variadic) line += def.parameters.empty() ? "..." : ", ...";
            line += ')';
        }
        line += ' ';
        for (std::size_t i = 0; i < def.replacement.size(); ++i) {
            if (i != 0 && def.replacement[i].has_leading_space) line += ' ';
            line += def.replacement[i].lexeme;
        }
        lines.push_back(std::move(line));
    }
    std::sort(lines.begin(), lines.end());
    for (const std::string& line : lines) out << line << '\n';
}

namespace {

// The feature-test macros of the language ([cpp.predefined], table "Feature-test macros"): `<version>` has those of the
// library alone. A macro is here if programs that use the feature run, so there is no `__cpp_modules`.
struct LanguageFeature {
    const char* name;
    const char* value;                // null: no such feature before C++26
    const char* in_cpp26 = nullptr;   // null: as before
};
constexpr LanguageFeature kLanguageFeatures[] = {
    {"__cpp_aggregate_bases", "201603L"},
    {"__cpp_aggregate_nsdmi", "201304L"},
    {"__cpp_aggregate_paren_init", "201902L"},
    {"__cpp_alias_templates", "200704L"},
    {"__cpp_aligned_new", "201606L"},
    {"__cpp_attributes", "200809L"},
    {"__cpp_auto_cast", "202110L"},
    {"__cpp_binary_literals", "201304L"},
    {"__cpp_capture_star_this", "201603L"},
    {"__cpp_char8_t", "202207L"},
    {"__cpp_concepts", "202002L"},
    {"__cpp_conditional_explicit", "201806L"},
    {"__cpp_consteval", "202211L"},
    {"__cpp_constexpr", "202211L", "202406L"},
    {"__cpp_constexpr_dynamic_alloc", "201907L"},
    {"__cpp_constexpr_exceptions", nullptr, "202411L"},
    {"__cpp_constexpr_in_decltype", "201711L"},
    {"__cpp_constexpr_virtual_inheritance", nullptr, "202506L"},
    {"__cpp_constinit", "201907L"},
    {"__cpp_contracts", nullptr, "202502L"},
    {"__cpp_decltype", "200707L"},
    {"__cpp_decltype_auto", "201304L"},
    {"__cpp_deduction_guides", "201907L"},
    {"__cpp_delegating_constructors", "200604L"},
    {"__cpp_deleted_function", nullptr, "202403L"},
    {"__cpp_designated_initializers", "201707L"},
    {"__cpp_digit_separators", "201309L"},
    {"__cpp_enumerator_attributes", "201411L"},
    {"__cpp_exceptions", "199711L"},
    {"__cpp_expansion_statements", nullptr, "202506L"},
    {"__cpp_explicit_this_parameter", "202110L"},
    {"__cpp_fold_expressions", "201603L"},
    {"__cpp_generic_lambdas", "201707L"},
    {"__cpp_guaranteed_copy_elision", "201606L"},
    {"__cpp_hex_float", "201603L"},
    {"__cpp_if_consteval", "202106L"},
    {"__cpp_if_constexpr", "201606L"},
    {"__cpp_impl_coroutine", "201902L"},
    {"__cpp_impl_destroying_delete", "201806L"},
    {"__cpp_impl_three_way_comparison", "201907L"},
    {"__cpp_implicit_move", "202207L"},
    {"__cpp_inheriting_constructors", "201511L"},
    {"__cpp_init_captures", "201803L"},
    {"__cpp_initializer_lists", "200806L"},
    {"__cpp_inline_variables", "201606L"},
    {"__cpp_lambdas", "200907L"},
    {"__cpp_multidimensional_subscript", "202211L"},
    {"__cpp_named_character_escapes", "202207L"},
    {"__cpp_namespace_attributes", "201411L"},
    {"__cpp_nested_namespace_definitions", "201411L"},
    {"__cpp_noexcept_function_type", "201510L"},
    {"__cpp_nontype_template_args", "201911L"},
    {"__cpp_nontype_template_parameter_auto", "201606L"},
    {"__cpp_nsdmi", "200809L"},
    {"__cpp_pack_indexing", nullptr, "202311L"},
    {"__cpp_placeholder_variables", nullptr, "202306L"},
    {"__cpp_pp_embed", nullptr, "202502L"},
    {"__cpp_range_based_for", "202211L"},
    {"__cpp_raw_strings", "200710L"},
    {"__cpp_ref_qualifiers", "200710L"},
    {"__cpp_return_type_deduction", "201304L"},
    {"__cpp_rtti", "199711L"},
    {"__cpp_rvalue_references", "200610L"},
    {"__cpp_size_t_suffix", "202011L"},
    {"__cpp_sized_deallocation", "201309L"},
    {"__cpp_static_assert", "202306L"},
    {"__cpp_static_call_operator", "202207L"},
    {"__cpp_structured_bindings", "201606L", "202403L"},
    {"__cpp_template_template_args", "201611L"},
    {"__cpp_threadsafe_static_init", "200806L"},
    {"__cpp_unicode_characters", "200704L"},
    {"__cpp_unicode_literals", "200710L"},
    {"__cpp_user_defined_literals", "200809L"},
    {"__cpp_using_enum", "201907L"},
    {"__cpp_variable_templates", "201304L"},
    {"__cpp_variadic_friend", nullptr, "202403L"},
    {"__cpp_variadic_templates", "200704L"},
    {"__cpp_variadic_using", "201611L"},
};

}  // namespace

void Preprocessor::init_predefined_macros(const target::Target& target) {
    // Names and replacement bodies live in `synthetic_lexeme_storage_`
    // (deque<string>) so that string_views into them stay valid as the
    // storage grows during normal preprocessing.
    auto stable = [this](std::string value) -> std::string_view {
        synthetic_lexeme_storage_.emplace_back(std::move(value));
        return synthetic_lexeme_storage_.back();
    };
    auto add = [&](std::string_view name,
                   std::string body,
                   PreprocessingTokenKind kind) {
        const std::string_view stable_name = stable(std::string(name));
        const std::string_view stable_body = stable(std::move(body));
        PreprocessingToken body_tok;
        body_tok.kind = kind;
        body_tok.lexeme = stable_body;
        MacroDefinition def;
        def.is_function_like = false;
        def.replacement.push_back(body_tok);
        macros_[stable_name] = std::move(def);
    };

    // C++ language version per [cpp.predefined]. cpplet models two
    // standards: c++23 (202302L) and c++26 (202602L); see
    // `compile_options.h`.
    const char* cplusplus_value =
        (cpp_standard_ == CppStandard::Cpp26) ? "202602L" : "202302L";
    add("__cplusplus",      cplusplus_value, PreprocessingTokenKind::PreprocessingNumber);
    // cpplet-internal marker for c++26 features. Std-library headers
    // gate c++26-only declarations on this (e.g. `<meta>`'s
    // reflection API surface).
    if (cpp_standard_ == CppStandard::Cpp26) {
        add("CPPLET26", "1", PreprocessingTokenKind::PreprocessingNumber);
    }
    // Self-identification, like clang's `__clang__` (2026-09-26): cpplet's
    // own src/ is compiled BY cpplet (the self-interpretation ladder), and
    // a native-only measurement (`getrusage`, `/proc/self/statm`) that has
    // no std/ counterpart guards itself with `#if defined(__cpplet__)`
    // instead of pulling a system header the guest cannot see.
    add("__cpplet__",       "1",       PreprocessingTokenKind::PreprocessingNumber);
    add("__STDC_HOSTED__",  "1",       PreprocessingTokenKind::PreprocessingNumber);
    // Some standard-library headers gate on these; conservative defaults.
    add("__STDC__",         "1",       PreprocessingTokenKind::PreprocessingNumber);
    // Everything the target decides — sizes, the data model, typedefs,
    // limits, floating formats, `__STDCPP_DEFAULT_NEW_ALIGNMENT__` — comes
    // from its description (#2300, design §3.2), never from here.
    {
        BuiltinMacroText sink;
        target.info.predefine_macros(sink);
        define_builtin_macros(std::move(sink.text));
    }
    // The orders of `__atomic_load_n` and the others: numbers of a `std::memory_order`.
    define_builtin_macros("__ATOMIC_RELAXED 0\n__ATOMIC_CONSUME 1\n__ATOMIC_ACQUIRE 2\n"
                          "__ATOMIC_RELEASE 3\n__ATOMIC_ACQ_REL 4\n__ATOMIC_SEQ_CST 5\n");
    {
        std::string text;
        for (const LanguageFeature& f : kLanguageFeatures) {
            const char* value = cpp_standard_ == CppStandard::Cpp26 && f.in_cpp26 ? f.in_cpp26 : f.value;
            if (value) text += std::string(f.name) + ' ' + value + '\n';
        }
        define_builtin_macros(std::move(text));
    }
    // `__has_embed` result constants per [cpp.embed].
    add("__STDC_EMBED_NOT_FOUND__", "0", PreprocessingTokenKind::PreprocessingNumber);
    add("__STDC_EMBED_FOUND__",     "1", PreprocessingTokenKind::PreprocessingNumber);
    add("__STDC_EMBED_EMPTY__",     "2", PreprocessingTokenKind::PreprocessingNumber);

    // __DATE__ / __TIME__ — current build time formatted per [cpp.predefined].
    // Non-reproducible builds; we can later add a SOURCE_DATE_EPOCH-style
    // override if needed.
    {
        const std::time_t now = std::time(nullptr);
        std::tm tm_buf{};
#if defined(_WIN32)
        localtime_s(&tm_buf, &now);
#else
        localtime_r(&now, &tm_buf);
#endif
        char date_buf[16];
        char time_buf[16];
        std::strftime(date_buf, sizeof(date_buf), "%b %e %Y", &tm_buf);
        std::strftime(time_buf, sizeof(time_buf), "%H:%M:%S", &tm_buf);
        add("__DATE__",
            std::string("\"") + date_buf + "\"",
            PreprocessingTokenKind::StringLiteral);
        add("__TIME__",
            std::string("\"") + time_buf + "\"",
            PreprocessingTokenKind::StringLiteral);
    }

    // __LINE__, __FILE__, __COUNTER__ and the #3064 extensions are
    // emitted directly by `expand_at_to_pp` so they pick up the *use-site*
    // location (or, for __COUNTER__, the use-site ORDER). Insert empty
    // MacroDefinitions here just so `defined(__LINE__)` / `#ifdef
    // __COUNTER__` report true.
    macros_[stable("__LINE__")] = MacroDefinition{};
    macros_[stable("__FILE__")] = MacroDefinition{};
    macros_[stable("__COUNTER__")] = MacroDefinition{};
    macros_[stable("__FILE_NAME__")] = MacroDefinition{};
    macros_[stable("__BASE_FILE__")] = MacroDefinition{};
    macros_[stable("__INCLUDE_LEVEL__")] = MacroDefinition{};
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
    PreprocessingTokenLexer lexer(*source.spliced_source,
                                  diagnostics_,
                                  source.path,
                                  cpp_standard_,
                                  splicer.joints());
    source.tokens = lexer.run();

    all_sources_.push_back(std::move(source));
    active_stack_.push_back(all_sources_.size() - 1);
}

bool Preprocessor::macro_definitions_equal(const MacroDefinition& a,
                                           const MacroDefinition& b) {
    // The `body_has_paste` flag is derived from `replacement` at
    // definition time, so comparing the inputs covers it.
    if (a.is_function_like != b.is_function_like) return false;
    if (a.is_variadic != b.is_variadic) return false;
    if (a.parameters != b.parameters) return false;
    if (a.replacement.size() != b.replacement.size()) return false;
    for (std::size_t i = 0; i < a.replacement.size(); ++i) {
        const auto& at = a.replacement[i];
        const auto& bt = b.replacement[i];
        // [cpp.replace]: whitespace separation matters between tokens,
        // but whitespace before the first replacement token does not.
        if (at.kind != bt.kind || at.lexeme != bt.lexeme
            || (i != 0 && at.has_leading_space != bt.has_leading_space)) {
            return false;
        }
    }
    return true;
}

void Preprocessor::record_macro_query(std::string_view name) {
    if (record_frames_.empty()) return;
    const auto it = macros_.find(name);
    for (RecordingFrame& frame : record_frames_) {
        if (frame.poisoned) continue;
        if (!frame.macro_seen.insert(std::string(name)).second) continue;
        frame.macro_queries.emplace_back(
            std::string(name),
            it == macros_.end() ? std::optional<MacroDefinition>()
                                : std::optional<MacroDefinition>(it->second));
    }
}

void Preprocessor::record_macro_touch(std::string_view name) {
    for (RecordingFrame& frame : record_frames_) {
        if (frame.poisoned) continue;
        frame.macro_seen.insert(std::string(name));
        if (frame.macro_touched.insert(std::string(name)).second) {
            frame.macro_touched_order.emplace_back(name);
        }
    }
}

void Preprocessor::record_pragma_query(const std::string& canonical_path,
                                       bool answer) {
    for (RecordingFrame& frame : record_frames_) {
        if (frame.poisoned) continue;
        if (frame.pragma_touched.count(canonical_path) != 0) continue;
        if (!frame.pragma_seen.insert(canonical_path).second) continue;
        frame.pragma_queries.emplace_back(canonical_path, answer);
    }
}

void Preprocessor::record_pragma_touch(const std::string& canonical_path) {
    for (RecordingFrame& frame : record_frames_) {
        if (frame.poisoned) continue;
        frame.pragma_seen.insert(canonical_path);
        if (frame.pragma_touched.insert(canonical_path).second) {
            frame.pragma_inserts.push_back(canonical_path);
        }
    }
}

void Preprocessor::poison_record_frames() {
    for (RecordingFrame& frame : record_frames_) frame.poisoned = true;
}

void Preprocessor::note_conditional_pop() {
    for (RecordingFrame& frame : record_frames_) {
        if (conditional_stack_.size() < frame.entry_cond_depth) {
            frame.poisoned = true;
        }
    }
}

bool Preprocessor::try_header_cache_splice(
    const std::string& resolved_path,
    std::vector<PreprocessedToken>& out) {
    if (header_cache_ == nullptr) return false;
    const auto map_it = header_cache_->entries.find(resolved_path);
    if (map_it == header_cache_->entries.end()) return false;

    for (const HeaderTokenCache::Entry& entry : map_it->second) {
        // A replay needs the same depth headroom the recording had, or the
        // non-cached path would have truncated at kMaxIncludeDepth.
        if (active_stack_.size() + entry.max_rel_depth > kMaxIncludeDepth) {
            continue;
        }
        // Does the current environment give the same answers?
        static const bool debug_mismatch =
            std::getenv("CPPLET_HEADER_CACHE_DEBUG") != nullptr;
        bool match = true;
        for (const auto& [name, answer] : entry.macro_queries) {
            const auto it = macros_.find(name);
            if ((it != macros_.end()) != answer.has_value()) {
                if (debug_mismatch)
                    std::cerr << "[hc-miss] " << resolved_path << ": macro '"
                              << name << "' definedness "
                              << (int)answer.has_value() << " -> "
                              << (int)(it != macros_.end()) << "\n";
                match = false;
                break;
            }
            if (answer.has_value()
                && !macro_definitions_equal(*answer, it->second)) {
                if (debug_mismatch)
                    std::cerr << "[hc-miss] " << resolved_path << ": macro '"
                              << name << "' definition differs\n";
                match = false;
                break;
            }
        }
        if (match) {
            for (const auto& [path, answer] : entry.pragma_queries) {
                if ((pragma_once_paths_.count(path) != 0) != answer) {
                    if (debug_mismatch)
                        std::cerr << "[hc-miss] " << resolved_path
                                  << ": pragma '" << path << "' "
                                  << (int)answer << " -> "
                                  << (int)(pragma_once_paths_.count(path) != 0)
                                  << "\n";
                    match = false;
                    break;
                }
            }
        }
        if (!match) continue;

        // HIT. Propagate the entry's fingerprint into the active recording
        // frames FIRST (an enclosing file's fingerprint depends on what
        // this include consumed), pre-touch answers before touches, with
        // each frame's own touched-filter applied by the record hooks.
        for (const auto& query : entry.macro_queries) {
            for (RecordingFrame& frame : record_frames_) {
                if (frame.poisoned) continue;
                if (frame.macro_seen.insert(query.first).second) {
                    frame.macro_queries.push_back(query);
                }
            }
        }
        for (const auto& [path, answer] : entry.pragma_queries) {
            record_pragma_query(path, answer);
        }

        // Splice the recorded token contribution.
        out.insert(out.end(), entry.tokens.begin(), entry.tokens.end());

        // Apply the macro delta. The map key must outlive the entry (a
        // cache shared across Preprocessors dies in an unspecified order
        // relative to this instance), so route it through the stable
        // synthetic-lexeme storage.
        for (const auto& [name, definition] : entry.macro_delta) {
            record_macro_touch(name);
            if (definition.has_value()) {
                synthetic_lexeme_storage_.emplace_back(name);
                macros_[synthetic_lexeme_storage_.back()] = *definition;
            } else {
                macros_.erase(std::string_view(name));
            }
        }
        for (const std::string& path : entry.pragma_inserts) {
            record_pragma_touch(path);
            pragma_once_paths_.insert(path);
        }

        // Depth bookkeeping for enclosing recordings.
        for (RecordingFrame& frame : record_frames_) {
            const std::size_t rel =
                active_stack_.size() - frame.base_depth + entry.max_rel_depth;
            if (rel > frame.max_rel_depth) frame.max_rel_depth = rel;
        }

        ++header_cache_->hits;
        header_cache_->spliced_tokens += entry.tokens.size();
        return true;
    }
    return false;
}

void Preprocessor::begin_record_frame(const std::string& resolved_path,
                                      std::size_t out_size) {
    // The file about to be pushed will sit at depth base_depth + 1;
    // enclosing recordings must count it.
    const std::size_t base_depth = active_stack_.size();
    for (RecordingFrame& frame : record_frames_) {
        const std::size_t rel = base_depth + 1 - frame.base_depth;
        if (rel > frame.max_rel_depth) frame.max_rel_depth = rel;
    }
    RecordingFrame frame;
    frame.path = resolved_path;
    frame.out_base = out_size;
    frame.base_depth = base_depth;
    frame.entry_cond_depth = conditional_stack_.size();
    frame.entry_diag_count = diagnostics_.count();
    record_frames_.push_back(std::move(frame));
}

void Preprocessor::end_record_frame(const std::vector<PreprocessedToken>& out) {
    RecordingFrame frame = std::move(record_frames_.back());
    record_frames_.pop_back();
    // CPPLET_HEADER_CACHE_DEBUG=1: say why a span was NOT cached — the
    // silent-bypass design is correct-by-default but opaque to diagnose.
    static const bool dbg = std::getenv("CPPLET_HEADER_CACHE_DEBUG") != nullptr;
    if (dbg
        && (frame.poisoned
            || diagnostics_.count() != frame.entry_diag_count
            || conditional_stack_.size() != frame.entry_cond_depth)) {
        std::cerr << "[hc-drop] " << frame.path
                  << " poisoned=" << (int)frame.poisoned << " diag="
                  << (int)(diagnostics_.count() != frame.entry_diag_count)
                  << " cond="
                  << (int)(conditional_stack_.size() != frame.entry_cond_depth)
                  << "\n";
    }
    if (frame.poisoned) return;
    // Any diagnostic emitted inside the span (lexer errors, #warning,
    // expression-evaluator reports, ...) would not re-fire on a splice,
    // while non-cached reprocessing re-fires it — bypass, correctness
    // first. Same for a span that leaves the conditional stack unbalanced:
    // its effect is not representable as tokens + macro delta.
    if (diagnostics_.count() != frame.entry_diag_count) return;
    if (conditional_stack_.size() != frame.entry_cond_depth) return;

    std::vector<HeaderTokenCache::Entry>& slot =
        header_cache_->entries[frame.path];
    if (slot.size() >= HeaderTokenCache::kMaxEntriesPerPath) return;

    HeaderTokenCache::Entry entry;
    entry.macro_queries = std::move(frame.macro_queries);
    entry.pragma_queries = std::move(frame.pragma_queries);
    entry.tokens.assign(out.begin() + frame.out_base, out.end());
    for (const std::string& name : frame.macro_touched_order) {
        const auto it = macros_.find(name);
        entry.macro_delta.emplace_back(
            name,
            it == macros_.end() ? std::optional<MacroDefinition>()
                                : std::optional<MacroDefinition>(it->second));
    }
    entry.pragma_inserts = std::move(frame.pragma_inserts);
    entry.max_rel_depth = frame.max_rel_depth;
    slot.push_back(std::move(entry));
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
            // Already diagnosed where it was minted (unterminated literal,
            // stray `@`/`$`/`` ` ``, unpasteable `##` result); narrowing it
            // again would just double-report.
            out.kind = PreprocessedTokenKind::Invalid;
            break;
        case PreprocessingTokenKind::HeaderName:
        case PreprocessingTokenKind::Newline:
            // These two kinds are not representable in the phase-4
            // vocabulary (preprocessed_token.h): directives consume every
            // header-name, and newlines are whitespace by the time output
            // is produced. Reaching here means an upstream path leaked one
            // — say it out loud instead of silently minting an Invalid
            // token that only shows up as a mystery syntax error later
            // (#313).
            diagnostics_.error(
                diag_location_of(pp),
                std::string("internal: a '")
                    + (pp.kind == PreprocessingTokenKind::HeaderName
                           ? "header-name" : "newline")
                    + "' preprocessing token reached the phase-4 output; "
                      "this is a preprocessor invariant violation");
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

// [cpp.cond]/2, /5: the queries that a condition may contain are defined, and
// so is GCC's and Clang's `__has_builtin`.
bool Preprocessor::is_defined(std::string_view name) {
    record_macro_query(name);
    return macros_.find(name) != macros_.end() || name == "__has_include" || name == "__has_cpp_attribute"
        || name == "__has_embed" || name == "__has_builtin";
}

void Preprocessor::process_ifdef(bool invert) {
    Source& s = top();
    bool local_taken = false;
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier) {
        const bool defined = is_defined(s.tokens[s.position].lexeme);
        local_taken = invert ? !defined : defined;
    }
    conditional_stack_.push_back({local_taken, local_taken, /*seen_else=*/false});
    skip_to_end_of_directive();
}

void Preprocessor::process_if() {
    bool local_taken = false;
    // `currently_emitting()`, not `outer_emitting()`: no frame for THIS
    // `#if` has been pushed yet, so every frame on the stack is an
    // enclosing one. A `#if` nested in a skipped group must not have its
    // expression evaluated at all ([cpp.cond]/6 — a skipped group's
    // directives are processed only to keep track of nesting), otherwise
    // an ill-formed expression in dead code (`#if 0` … `#if 1/0`) would
    // report a diagnostic.
    if (currently_emitting()) {
        local_taken = evaluate_directive_expression();
    } else {
        skip_to_end_of_directive();
    }
    conditional_stack_.push_back({local_taken, local_taken, /*seen_else=*/false});
}

void Preprocessor::process_elif() {
    if (conditional_stack_.empty()) {
        diagnostics_.error(current_diag_location(),
                           "'#elif' without matching '#if'");
        skip_to_end_of_directive();
        return;
    }
    ConditionalFrame& frame = conditional_stack_.back();
    if (frame.seen_else) {
        diagnostics_.error(current_diag_location(),
                           "'#elif' after '#else'");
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
    const char* dir = invert ? "'#elifndef'" : "'#elifdef'";
    if (conditional_stack_.empty()) {
        diagnostics_.error(current_diag_location(),
                           std::string(dir) + " without matching '#if'");
        skip_to_end_of_directive();
        return;
    }
    ConditionalFrame& frame = conditional_stack_.back();
    if (frame.seen_else) {
        diagnostics_.error(current_diag_location(),
                           std::string(dir) + " after '#else'");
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
        const bool defined = is_defined(s.tokens[s.position].lexeme);
        local_taken = invert ? !defined : defined;
    }
    frame.branch_taken = local_taken;
    if (local_taken) frame.any_taken = true;
    skip_to_end_of_directive();
}

void Preprocessor::process_else() {
    if (conditional_stack_.empty()) {
        diagnostics_.error(current_diag_location(),
                           "'#else' without matching '#if'");
        skip_to_end_of_directive();
        return;
    }
    ConditionalFrame& frame = conditional_stack_.back();
    if (frame.seen_else) {
        diagnostics_.error(current_diag_location(),
                           "duplicate '#else'");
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
        note_conditional_pop();
    } else {
        diagnostics_.error(current_diag_location(),
                           "'#endif' without matching '#if'");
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
    // Pinned before the expression tokens are consumed: by the time the
    // evaluator runs, `s.position` sits on the line AFTER the directive,
    // so `current_diag_location()` would name the wrong line.
    const DiagnosticLocation expr_location = current_diag_location();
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
    callbacks.is_macro_defined = [this](std::string_view name) { return is_defined(name); };
    callbacks.expand_at =
        [this](const std::vector<PreprocessingToken>& tokens,
               std::size_t& position,
               std::vector<PreprocessingToken>& out) {
            std::unordered_set<std::string_view> disabled;
            expand_at_to_pp(tokens, position, disabled, out);
        };
    callbacks.has_include =
        [this](std::string_view name, bool is_quoted_form) -> std::int64_t {
            const std::string_view including_path = top().path;
            return file_system_.resolve_include(
                       name, is_quoted_form, including_path).has_value()
                       ? 1 : 0;
        };
    callbacks.has_cpp_attribute = &Preprocessor::has_cpp_attribute_value;
    callbacks.has_builtin = [this](std::string_view name) -> std::int64_t {
        return ::has_builtin(name, target_info_) ? 1 : 0;
    };
    callbacks.has_embed =
        [this](std::string_view name, bool is_quoted_form) -> std::int64_t {
            const std::string_view including_path = top().path;
            auto resolved = file_system_.resolve_include(
                name, is_quoted_form, including_path);
            if (!resolved) return 0;             // __STDC_EMBED_NOT_FOUND__
            if (resolved->contents.empty()) return 2;  // __STDC_EMBED_EMPTY__
            return 1;                            // __STDC_EMBED_FOUND__
        };
    callbacks.report_error =
        [this, expr_location](std::string_view message) {
            diagnostics_.error(expr_location, std::string(message));
        };

    callbacks.target = &target_info_;
    ExpressionEvaluator evaluator(std::move(callbacks));
    return evaluator.evaluate(expression_tokens);
}

std::int64_t Preprocessor::has_cpp_attribute_value(std::string_view name) {
    // Values from the C++ standard [tab:cpp.attr] (year + month of the
    // paper that introduced the attribute). Vendor-scoped attributes
    // (`gnu::...`, `clang::...`) are reported as 0 — the standard reserves
    // those for implementations to populate as they see fit, and our lexer
    // doesn't yet implement any attribute semantics.
    if (name == "carries_dependency") return 200809L;
    if (name == "noreturn")           return 200809L;
    if (name == "deprecated")         return 201309L;
    if (name == "fallthrough")        return 201603L;
    if (name == "maybe_unused")       return 201603L;
    if (name == "nodiscard")          return 201907L;  // with reason (C++20)
    if (name == "likely")             return 201803L;
    if (name == "unlikely")           return 201803L;
    if (name == "no_unique_address")  return 201803L;
    if (name == "assume")             return 202207L;
    return 0;
}

void Preprocessor::process_undef() {
    Source& s = top();
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier) {
        record_macro_touch(s.tokens[s.position].lexeme);
        macros_.erase(s.tokens[s.position].lexeme);
    } else {
        diagnostics_.error(current_diag_location(),
                           "macro name missing in '#undef'");
    }
    skip_to_end_of_directive();
}

void Preprocessor::process_define() {
    Source& s = top();
    if (s.position >= s.tokens.size()
        || s.tokens[s.position].kind != PreprocessingTokenKind::Identifier) {
        diagnostics_.error(current_diag_location(),
                           "macro name missing in '#define'");
        skip_to_end_of_directive();
        return;
    }

    const std::string_view name = s.tokens[s.position].lexeme;
    const DiagnosticLocation definition_location = current_diag_location();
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

        // Parse parameter list: <empty> | NAME ("," NAME)* (",")? "..."?
        bool expect_name = true;
        while (s.position < s.tokens.size()) {
            const PreprocessingToken& tok = s.tokens[s.position];
            if (tok.kind == PreprocessingTokenKind::Punctuator && tok.lexeme == ")") {
                ++s.position;
                break;
            }
            if (tok.kind == PreprocessingTokenKind::Newline
                || tok.kind == PreprocessingTokenKind::EndOfFile) {
                diagnostics_.error(current_diag_location(),
                    "missing ')' in macro parameter list");
                skip_to_end_of_directive();
                return;
            }
            // C99/C++20 variadic marker `...`. Allowed at the start of the
            // list (`M(...)`) or right after a comma (`M(a, ...)`); must be
            // immediately followed by `)`.
            if (expect_name && tok.kind == PreprocessingTokenKind::Punctuator
                && tok.lexeme == "...") {
                definition.is_variadic = true;
                ++s.position;
                if (s.position < s.tokens.size()
                    && s.tokens[s.position].kind == PreprocessingTokenKind::Punctuator
                    && s.tokens[s.position].lexeme == ")") {
                    ++s.position;
                    break;
                }
                diagnostics_.error(current_diag_location(),
                    "expected ')' after '...' in macro parameter list");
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
            diagnostics_.error(current_diag_location(),
                "unexpected token in macro parameter list");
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

    for (const PreprocessingToken& bt : definition.replacement) {
        if (bt.kind == PreprocessingTokenKind::Punctuator && bt.lexeme == "##") {
            definition.body_has_paste = true;
            break;
        }
    }

    // A cached header must depend on the previous definition too: replay
    // is only valid when it would make the same redefinition decision.
    record_macro_query(name);
    const auto previous = macros_.find(name);
    if (previous != macros_.end()
        && !macro_definitions_equal(previous->second, definition)) {
        diagnostics_.error(definition_location,
                           "incompatible redefinition of macro '"
                               + std::string(name) + "'");
    }
    record_macro_touch(name);
    macros_[name] = std::move(definition);
}

void Preprocessor::process_include(std::vector<PreprocessedToken>& out) {
    Source& s = top();

    // Two paths to a header name:
    //  (a) The pp-lexer already produced a HeaderName token because the
    //      directive read like `#include "foo.h"` or `#include <foo.h>`.
    //  (b) "Computed include" per [cpp.include]: the tokens after `#include`
    //      go through macro expansion, and the result must look like one of
    //      the header-name forms after expansion.
    std::string_view name;
    bool is_quoted_form = false;
    bool got_header_name = false;

    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::HeaderName) {
        const PreprocessingToken header_name_token = s.tokens[s.position];
        ++s.position;
        skip_to_end_of_directive();
        if (header_name_token.lexeme.size() < 2) return;
        is_quoted_form = (header_name_token.lexeme.front() == '"');
        name = header_name_token.lexeme.substr(
            1, header_name_token.lexeme.size() - 2);
        got_header_name = true;
    } else {
        // Collect the rest of the directive line.
        std::vector<PreprocessingToken> directive_tokens;
        while (s.position < s.tokens.size()
               && s.tokens[s.position].kind != PreprocessingTokenKind::Newline
               && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
            directive_tokens.push_back(s.tokens[s.position]);
            ++s.position;
        }
        if (s.position < s.tokens.size()
            && s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
            ++s.position;
        }

        // Macro-expand the collected tokens.
        std::vector<PreprocessingToken> expanded;
        std::size_t p = 0;
        while (p < directive_tokens.size()) {
            std::unordered_set<std::string_view> disabled;
            expand_at_to_pp(directive_tokens, p, disabled, expanded);
        }

        // Quoted form: a single StringLiteral whose lexeme is `"...".`
        if (expanded.size() == 1
            && expanded[0].kind == PreprocessingTokenKind::StringLiteral
            && expanded[0].lexeme.size() >= 2
            && expanded[0].lexeme.front() == '"'
            && expanded[0].lexeme.back() == '"') {
            const std::string_view lex = expanded[0].lexeme;
            name = lex.substr(1, lex.size() - 2);
            is_quoted_form = true;
            got_header_name = true;
        }
        // Angled form: first token `<`, last token `>`. Concatenate the
        // lexemes of everything between them without spaces — typical header
        // paths (e.g. `<boost/algorithm/string.hpp>`) tokenize to a sequence
        // of identifiers and punctuators whose lexemes glue back to the
        // original spelling.
        else if (expanded.size() >= 2
                 && expanded.front().kind == PreprocessingTokenKind::Punctuator
                 && expanded.front().lexeme == "<"
                 && expanded.back().kind == PreprocessingTokenKind::Punctuator
                 && expanded.back().lexeme == ">") {
            std::string angled;
            for (std::size_t i = 1; i + 1 < expanded.size(); ++i) {
                angled += expanded[i].lexeme;
            }
            synthetic_lexeme_storage_.emplace_back(std::move(angled));
            name = synthetic_lexeme_storage_.back();
            is_quoted_form = false;
            got_header_name = true;
        }
    }

    if (!got_header_name) return;

    const std::string_view including_path = top().path;
    auto resolved = file_system_.resolve_include(name, is_quoted_form, including_path);
    if (!resolved) {
        DiagnosticLocation loc;
        loc.file = std::string(including_path);
        std::string spelling;
        spelling.reserve(name.size() + 2);
        spelling += is_quoted_form ? '"' : '<';
        spelling.append(name);
        spelling += is_quoted_form ? '"' : '>';
        diagnostics_.error(std::move(loc),
                           "'#include " + spelling + "' file not found");
        return;
    }

    // `#pragma once`: skip this include if the resolved file has already
    // marked itself as include-once. We canonicalise before lookup so the
    // same file referenced via two different spellings still collides.
    // The probe is part of any recording span's fingerprint — whether a
    // nested include was skipped here is exactly the kind of environment
    // dependence a replay must re-check.
    const std::string canonical_path =
        canonicalise_for_pragma_once(resolved->path);
    const bool once_marked = pragma_once_paths_.count(canonical_path) != 0;
    record_pragma_query(canonical_path, once_marked);
    if (once_marked) return;

    if (header_cache_ != nullptr) {
        if (try_header_cache_splice(resolved->path, out)) return;
        ++header_cache_->misses;
        if (active_stack_.size() >= kMaxIncludeDepth) {
            // push_source would silently refuse; a span truncated by the
            // depth limit is only honest at this exact depth — poison.
            poison_record_frames();
            return;
        }
        begin_record_frame(resolved->path, out.size());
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
        process_include(out);
    } else if (name == "embed") {
        process_embed(out);
    } else if (name == "pragma") {
        process_pragma();
    } else if (name == "line") {
        process_line();
    } else if (name == "error") {
        process_error();
    } else if (name == "warning") {
        process_warning();
    } else {
        diagnostics_.error(current_diag_location(),
                           "unknown preprocessing directive '#" +
                               std::string(name) + "'");
        skip_to_end_of_directive();
    }
}

namespace {

// Pulls everything from the current position to the end of the directive
// line as a flat string, separating tokens with a single space whenever the
// pp-lexer saw whitespace between them. Used by `#error` and `#warning`.
std::string collect_directive_text(
    const std::vector<PreprocessingToken>& tokens,
    std::size_t& position) {
    std::string out;
    bool first = true;
    while (position < tokens.size()
           && tokens[position].kind != PreprocessingTokenKind::Newline
           && tokens[position].kind != PreprocessingTokenKind::EndOfFile) {
        const auto& tok = tokens[position];
        if (!first && tok.has_leading_space) out += ' ';
        first = false;
        out.append(tok.lexeme);
        ++position;
    }
    if (position < tokens.size()
        && tokens[position].kind == PreprocessingTokenKind::Newline) {
        ++position;
    }
    return out;
}

}  // namespace

DiagnosticLocation Preprocessor::current_diag_location() const {
    const Source& s = top();
    DiagnosticLocation loc;
    loc.file = s.file_override.empty()
        ? std::string(s.path)
        : std::string(s.file_override);
    if (s.position < s.tokens.size()) {
        const auto& tok = s.tokens[s.position];
        loc.line = static_cast<std::uint32_t>(
            static_cast<std::int64_t>(tok.location.line) + s.line_offset);
        loc.column = tok.location.column;
    }
    return loc;
}

DiagnosticLocation Preprocessor::diag_location_of(
    const PreprocessingToken& tok) const {
    const Source& s = top();
    DiagnosticLocation loc;
    loc.file = s.file_override.empty()
        ? std::string(s.path)
        : std::string(s.file_override);
    loc.line = static_cast<std::uint32_t>(
        static_cast<std::int64_t>(tok.location.line) + s.line_offset);
    loc.column = tok.location.column;
    return loc;
}

void Preprocessor::process_error() {
    Source& s = top();
    DiagnosticLocation loc = current_diag_location();
    std::string message = collect_directive_text(s.tokens, s.position);
    if (message.empty()) message = "#error";
    diagnostics_.error(std::move(loc), std::move(message));
}

void Preprocessor::process_warning() {
    Source& s = top();
    DiagnosticLocation loc = current_diag_location();
    std::string message = collect_directive_text(s.tokens, s.position);
    if (message.empty()) message = "#warning";
    diagnostics_.warning(std::move(loc), std::move(message));
}

void Preprocessor::process_line() {
    Source& s = top();
    // The `#` and `line` identifier already consumed by process_directive.
    // The first arg shares the directive's line, so its location pins L.
    if (s.position >= s.tokens.size()
        || s.tokens[s.position].kind == PreprocessingTokenKind::Newline
        || s.tokens[s.position].kind == PreprocessingTokenKind::EndOfFile) {
        diagnostics_.error(current_diag_location(),
                           "expected line number after '#line'");
        skip_to_end_of_directive();
        return;
    }
    const std::int64_t directive_line =
        static_cast<std::int64_t>(s.tokens[s.position].location.line);

    if (s.tokens[s.position].kind
            != PreprocessingTokenKind::PreprocessingNumber) {
        diagnostics_.error(current_diag_location(),
                           "expected line number after '#line'");
        skip_to_end_of_directive();
        return;
    }
    // Parse a decimal integer from the pp-number lexeme. Any trailing
    // letters/suffixes are ignored; bare `#line N` is the practical form.
    std::int64_t new_line = 0;
    for (char c : s.tokens[s.position].lexeme) {
        if (c < '0' || c > '9') break;
        new_line = new_line * 10 + (c - '0');
    }
    ++s.position;

    // Optional `"file"` string literal.
    std::string_view new_file;
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::StringLiteral) {
        const PreprocessingToken file_tok = s.tokens[s.position];
        ++s.position;
        if (file_tok.lexeme.size() >= 2
            && file_tok.lexeme.front() == '"'
            && file_tok.lexeme.back() == '"') {
            synthetic_lexeme_storage_.emplace_back(std::string(
                file_tok.lexeme.substr(1, file_tok.lexeme.size() - 2)));
            new_file = synthetic_lexeme_storage_.back();
        }
    }
    skip_to_end_of_directive();

    // Compute the offset so the *next* original line (directive_line + 1)
    // is reported as `new_line`.
    s.line_offset = new_line - directive_line - 1;
    if (!new_file.empty()) {
        s.file_override = new_file;
    }
}

void Preprocessor::process_embed(std::vector<PreprocessedToken>& out) {
    Source& s = top();

    // Two paths to the header-name (matching `process_include`):
    //  (a) The pp-lexer produced a HeaderName token (literal `"..."` or
    //      `<...>` form). Any tail after the header may carry an
    //      `embed-parameter-seq`; we collect it and macro-expand
    //      separately below.
    //  (b) Computed form `#embed MACRO ...` — collect the rest of the
    //      line, macro-expand the whole thing in one shot, then parse
    //      the header form at the start of the expansion. Tokens past
    //      the header in the expansion are the parameter-seq.
    std::string_view name;
    bool is_quoted_form = false;
    bool got_header_name = false;
    SourceLocation directive_loc{};
    if (s.position < s.tokens.size()) {
        directive_loc = s.tokens[s.position].location;
    }
    std::vector<PreprocessingToken> param_tokens;   // already macro-expanded

    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::HeaderName
        && s.tokens[s.position].lexeme.size() >= 2) {
        const PreprocessingToken header_token = s.tokens[s.position];
        ++s.position;
        is_quoted_form = (header_token.lexeme.front() == '"');
        name = header_token.lexeme.substr(
            1, header_token.lexeme.size() - 2);
        got_header_name = true;
        // Collect remaining directive-line tokens as the parameter
        // sequence, macro-expand them once, and stash for parsing.
        std::vector<PreprocessingToken> tail;
        while (s.position < s.tokens.size()
               && s.tokens[s.position].kind != PreprocessingTokenKind::Newline
               && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
            tail.push_back(s.tokens[s.position]);
            ++s.position;
        }
        if (s.position < s.tokens.size()
            && s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
            ++s.position;
        }
        std::size_t tp = 0;
        while (tp < tail.size()) {
            std::unordered_set<std::string_view> disabled;
            expand_at_to_pp(tail, tp, disabled, param_tokens);
        }
    } else {
        // Collect the rest of the directive line.
        std::vector<PreprocessingToken> directive_tokens;
        while (s.position < s.tokens.size()
               && s.tokens[s.position].kind != PreprocessingTokenKind::Newline
               && s.tokens[s.position].kind != PreprocessingTokenKind::EndOfFile) {
            directive_tokens.push_back(s.tokens[s.position]);
            ++s.position;
        }
        if (s.position < s.tokens.size()
            && s.tokens[s.position].kind == PreprocessingTokenKind::Newline) {
            ++s.position;
        }

        // Macro-expand.
        std::vector<PreprocessingToken> expanded;
        std::size_t p = 0;
        while (p < directive_tokens.size()) {
            std::unordered_set<std::string_view> disabled;
            expand_at_to_pp(directive_tokens, p, disabled, expanded);
        }

        std::size_t header_end = 0;
        // Quoted form at start: a single StringLiteral `"..."`.
        if (!expanded.empty()
            && expanded[0].kind == PreprocessingTokenKind::StringLiteral
            && expanded[0].lexeme.size() >= 2
            && expanded[0].lexeme.front() == '"'
            && expanded[0].lexeme.back() == '"') {
            const std::string_view lex = expanded[0].lexeme;
            name = lex.substr(1, lex.size() - 2);
            is_quoted_form = true;
            got_header_name = true;
            header_end = 1;
        }
        // Angled form at start: `<` ... `>`. Find the first `>` after the
        // opening `<` and concatenate the lexemes between them.
        else if (!expanded.empty()
                 && expanded[0].kind == PreprocessingTokenKind::Punctuator
                 && expanded[0].lexeme == "<") {
            std::size_t close = 1;
            while (close < expanded.size()) {
                if (expanded[close].kind == PreprocessingTokenKind::Punctuator
                    && expanded[close].lexeme == ">") {
                    break;
                }
                ++close;
            }
            if (close < expanded.size()) {
                std::string angled;
                for (std::size_t k = 1; k < close; ++k) {
                    angled += expanded[k].lexeme;
                }
                synthetic_lexeme_storage_.emplace_back(std::move(angled));
                name = synthetic_lexeme_storage_.back();
                is_quoted_form = false;
                got_header_name = true;
                header_end = close + 1;
            }
        }
        // The macro-expanded tail after the header is the parameter-seq;
        // expand_macros has already run, so we just hand-off the slice.
        for (std::size_t k = header_end; k < expanded.size(); ++k) {
            param_tokens.push_back(expanded[k]);
        }
    }

    if (!got_header_name) return;

    // C7 / P1967 — parse `embed-parameter-seq` from `param_tokens`.
    //
    //   embed-parameter-seq := embed-parameter*
    //   embed-parameter     := identifier '(' balanced-token-seq? ')'
    //
    // Standard names: `limit`, `prefix`, `suffix`, `if_empty`. Unknown
    // parameter names are silently dropped (matches the proposal's
    // "user-defined parameters may exist" wording).
    std::optional<std::int64_t> limit_val;
    std::vector<PreprocessedToken> prefix_tokens;
    std::vector<PreprocessedToken> suffix_tokens;
    std::vector<PreprocessedToken> if_empty_tokens;
    bool params_ok = true;
    for (std::size_t i = 0; i < param_tokens.size(); ) {
        const PreprocessingToken& tk = param_tokens[i];
        if (tk.kind != PreprocessingTokenKind::Identifier) {
            params_ok = false;
            break;
        }
        const std::string_view pname = tk.lexeme;
        std::size_t j = i + 1;
        if (j >= param_tokens.size()
            || param_tokens[j].kind != PreprocessingTokenKind::Punctuator
            || param_tokens[j].lexeme != "(") {
            params_ok = false;
            break;
        }
        ++j;
        // Find matching ')'. Balanced over (), [], {} per
        // balanced-token-seq.
        std::size_t depth_paren = 1;
        std::size_t depth_brack = 0;
        std::size_t depth_brace = 0;
        std::size_t inner_begin = j;
        while (j < param_tokens.size() && depth_paren > 0) {
            const PreprocessingToken& q = param_tokens[j];
            if (q.kind == PreprocessingTokenKind::Punctuator) {
                if (q.lexeme == "(") ++depth_paren;
                else if (q.lexeme == ")") {
                    if (depth_paren == 1
                        && depth_brack == 0
                        && depth_brace == 0) {
                        break;
                    }
                    --depth_paren;
                }
                else if (q.lexeme == "[") ++depth_brack;
                else if (q.lexeme == "]") --depth_brack;
                else if (q.lexeme == "{") ++depth_brace;
                else if (q.lexeme == "}") --depth_brace;
            }
            ++j;
        }
        if (j >= param_tokens.size()) {
            params_ok = false;
            break;
        }
        const std::size_t inner_end = j;  // index of the closing ')'
        ++j;
        std::vector<PreprocessingToken> inner(
            param_tokens.begin() + inner_begin,
            param_tokens.begin() + inner_end);
        if (pname == "limit") {
            ExpressionEvaluator::Callbacks cb;
            cb.is_macro_defined = [this](std::string_view nm) { return is_defined(nm); };
            cb.expand_at =
                [this](const std::vector<PreprocessingToken>& tokens,
                       std::size_t& position,
                       std::vector<PreprocessingToken>& dst) {
                    std::unordered_set<std::string_view> disabled;
                    expand_at_to_pp(tokens, position, disabled, dst);
                };
            cb.has_include =
                [this](std::string_view nm, bool quoted) -> std::int64_t {
                    return file_system_.resolve_include(
                               nm, quoted, top().path).has_value()
                               ? 1 : 0;
                };
            cb.has_cpp_attribute = &Preprocessor::has_cpp_attribute_value;
            cb.has_embed =
                [this](std::string_view nm, bool quoted) -> std::int64_t {
                    auto rv = file_system_.resolve_include(
                        nm, quoted, top().path);
                    if (!rv) return 0;
                    if (rv->contents.empty()) return 2;
                    return 1;
                };
            cb.report_error =
                [this, loc = current_diag_location()](
                    std::string_view message) {
                    diagnostics_.error(loc, std::string(message));
                };
            cb.target = &target_info_;
            ExpressionEvaluator ev(std::move(cb));
            const std::int64_t v = ev.evaluate_int(inner);
            limit_val = v < 0 ? std::int64_t{0} : v;
        } else if (pname == "prefix"
                   || pname == "suffix"
                   || pname == "if_empty") {
            auto& dst = (pname == "prefix") ? prefix_tokens
                       : (pname == "suffix") ? suffix_tokens
                                              : if_empty_tokens;
            for (const auto& q : inner) dst.push_back(to_preprocessed(q));
        }
        // else: unrecognised parameter — silently drop.
        i = j;
    }
    if (!params_ok) {
        DiagnosticLocation loc;
        loc.file = std::string(top().path);
        loc.line = directive_loc.line;
        loc.column = directive_loc.column;
        diagnostics_.error(std::move(loc),
                           "'#embed' parameter sequence is malformed");
        return;
    }

    auto resolved = file_system_.resolve_include(
        name, is_quoted_form, top().path);
    if (!resolved) {
        DiagnosticLocation loc;
        loc.file = std::string(top().path);
        loc.line = directive_loc.line;
        loc.column = directive_loc.column;
        std::string spelling;
        spelling.reserve(name.size() + 2);
        spelling += is_quoted_form ? '"' : '<';
        spelling.append(name);
        spelling += is_quoted_form ? '"' : '>';
        diagnostics_.error(std::move(loc),
                           "'#embed " + spelling + "' file not found");
        return;
    }

    // Truncate per `limit(N)`. Negative N was clamped to 0 above.
    std::string_view bytes_view = resolved->contents;
    if (limit_val.has_value()) {
        const std::size_t lim = static_cast<std::size_t>(*limit_val);
        if (lim < bytes_view.size()) bytes_view = bytes_view.substr(0, lim);
    }

    // Empty result → emit `if_empty(...)` if provided, otherwise
    // nothing. Per [cpp.embed], `prefix` / `suffix` are NOT emitted
    // when the resource collapses to empty.
    if (bytes_view.empty()) {
        for (auto& t : if_empty_tokens) out.push_back(t);
        return;
    }

    // Non-empty: `prefix` then bytes then `suffix`.
    for (auto& t : prefix_tokens) out.push_back(t);
    bool first = true;
    for (unsigned char b : bytes_view) {
        if (!first) {
            PreprocessedToken comma;
            comma.kind = PreprocessedTokenKind::Punctuator;
            comma.lexeme = ",";
            comma.location = directive_loc;
            out.push_back(comma);
        }
        first = false;
        synthetic_lexeme_storage_.emplace_back(std::to_string(b));
        PreprocessedToken num;
        num.kind = PreprocessedTokenKind::PreprocessingNumber;
        num.lexeme = synthetic_lexeme_storage_.back();
        num.location = directive_loc;
        out.push_back(num);
    }
    for (auto& t : suffix_tokens) out.push_back(t);
}

namespace {
// #2300 T4 (review N1) — a pragma that changes record LAYOUT (`#pragma
// pack`, `#pragma ms_struct`). The layout engine does not model it, and
// dropping it would answer every `sizeof` / `offsetof` of the records it
// governs as if it were absent, so it is an error instead.
bool pragma_changes_layout(std::string_view name) {
    return name == "pack" || name == "ms_struct";
}
const char* const kLayoutPragmaRefused =
    " is not supported: it changes record layout, which cpplet's layout "
    "engine does not model (#2300); refusing rather than laying records out "
    "as if it were absent";
}  // namespace

void Preprocessor::process_pragma() {
    Source& s = top();
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier
        && pragma_changes_layout(s.tokens[s.position].lexeme)) {
        diagnostics_.error(current_diag_location(),
                           "#pragma " + std::string(s.tokens[s.position].lexeme)
                               + kLayoutPragmaRefused);
    }
    // Only `#pragma once` is honoured; everything else is silently dropped.
    if (s.position < s.tokens.size()
        && s.tokens[s.position].kind == PreprocessingTokenKind::Identifier
        && s.tokens[s.position].lexeme == "once") {
        std::string canonical = canonicalise_for_pragma_once(s.path);
        record_pragma_touch(canonical);
        pragma_once_paths_.insert(std::move(canonical));
    }
    skip_to_end_of_directive();
}

void Preprocessor::apply_pragma_op(std::string_view literal_lexeme) {
    // Find the opening quote (skip any encoding prefix like `L`, `u`, `U`,
    // `u8`). Bail on a malformed literal.
    std::size_t i = 0;
    while (i < literal_lexeme.size() && literal_lexeme[i] != '"') ++i;
    if (i >= literal_lexeme.size()) return;
    ++i;  // past opening `"`
    if (literal_lexeme.size() < 2 || literal_lexeme.back() != '"') return;
    const std::string_view inside =
        literal_lexeme.substr(i, literal_lexeme.size() - 1 - i);

    // Destringification per [cpp.pragma.op]/3: only `\\` -> `\` and
    // `\"` -> `"`; other characters are copied verbatim.
    std::string body;
    body.reserve(inside.size());
    for (std::size_t k = 0; k < inside.size(); ++k) {
        if (inside[k] == '\\' && k + 1 < inside.size()
            && (inside[k + 1] == '\\' || inside[k + 1] == '"')) {
            body += inside[k + 1];
            ++k;
            continue;
        }
        body += inside[k];
    }

    // Trim leading whitespace then dispatch the same way `#pragma` would.
    // We only honour `once` today; everything else is silently dropped.
    std::size_t b = 0;
    while (b < body.size() && (body[b] == ' ' || body[b] == '\t')) ++b;
    {
        std::size_t e = b;
        while (e < body.size()
               && (std::isalnum(static_cast<unsigned char>(body[e])) || body[e] == '_'))
            ++e;
        const std::string name = body.substr(b, e - b);
        if (pragma_changes_layout(name)) {
            diagnostics_.error(current_diag_location(),
                               "_Pragma(\"" + name + "...\")" + kLayoutPragmaRefused);
        }
    }
    if (body.compare(b, 4, "once") == 0) {
        const std::size_t after = b + 4;
        if (after == body.size() || body[after] == ' '
            || body[after] == '\t') {
            std::string canonical = canonicalise_for_pragma_once(top().path);
            record_pragma_touch(canonical);
            pragma_once_paths_.insert(std::move(canonical));
        }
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

namespace {

// [cpp.subst]/2, [cpp.concat]/2: an argument with no pp-tokens that is an
// operand of `##` (and an inactive `__VA_OPT__`) is a PLACEMARKER. It
// carries no spelling, so `paste` below yields the other operand, and the
// placemarkers left after the paste pass are removed before the rescan.
PreprocessingToken make_placemarker(SourceLocation location) {
    PreprocessingToken token;
    token.kind = PreprocessingTokenKind::Invalid;
    token.location = location;
    return token;
}

bool is_placemarker(const PreprocessingToken& token) {
    return token.kind == PreprocessingTokenKind::Invalid
        && token.lexeme.empty();
}

void erase_placemarkers(std::vector<PreprocessingToken>& tokens) {
    tokens.erase(std::remove_if(tokens.begin(), tokens.end(), is_placemarker),
                 tokens.end());
}

bool is_punct_token(const PreprocessingToken& token, std::string_view spelling) {
    return token.kind == PreprocessingTokenKind::Punctuator
        && token.lexeme == spelling;
}

}  // namespace

PreprocessingToken Preprocessor::paste(const PreprocessingToken& left,
                                       const PreprocessingToken& right) {
    // An empty operand is a placemarker: pasting with it yields the other
    // operand unchanged ([cpp.concat]/2).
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
    // The pasted token stands where its left operand stood, spacing
    // included: `#` spells `[x a ## b]` as `"[x pq]"`, not `"[xpq]"`.
    token.has_leading_space = left.has_leading_space;
    const char first = stored[0];
    if ((first >= 'a' && first <= 'z')
        || (first >= 'A' && first <= 'Z')
        || first == '_') {
        token.kind = PreprocessingTokenKind::Identifier;
    } else if (first >= '0' && first <= '9') {
        token.kind = PreprocessingTokenKind::PreprocessingNumber;
    } else if (spells_punctuator(stored)) {
        // `+` ## `=` → `+=`, `>` ## `>` → `>>`, … — a paste whose
        // combined spelling is a valid operator forms that single
        // punctuator token ([cpp.concat]), not Invalid.
        token.kind = PreprocessingTokenKind::Punctuator;
    } else {
        // Pasted result doesn't form a recognised primary token kind.
        token.kind = PreprocessingTokenKind::Invalid;
    }
    return token;
}

std::vector<PreprocessingToken> Preprocessor::apply_pastes(
    const std::vector<PreprocessingToken>& substituted) {
    std::vector<PreprocessingToken> pasted_result;
    pasted_result.reserve(substituted.size());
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
    return pasted_result;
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
    // A newline is whitespace to every consumer of an expansion, and it is
    // not representable in the phase-4 vocabulary. `run()` filters the ones
    // it walks past itself, but this scan also runs over token ranges it
    // never sees: `splice_trailing_invocation` copies a *raw* balanced
    // argument list, which spans lines whenever the invocation does, and
    // any bail-out inside the spliced expansion (arity mismatch, blue
    // paint) leaves the rest of that range to be emitted verbatim. Drop
    // them here, at the one place every rescan goes through (#313).
    if (trigger.kind == PreprocessingTokenKind::Newline) {
        ++position;
        return;
    }
    if (trigger.kind != PreprocessingTokenKind::Identifier) {
        out.push_back(trigger);
        ++position;
        return;
    }

    // Blue paint: an identifier currently being expanded is emitted as-is,
    // and PAINTED, so it stays unreplaced wherever it is examined again
    // ([cpp.rescan]/2) — #3080: with `#define z z[0]`, the argument of
    // `f(z)` is replaced to `z[0]` once, and the `z` in it must not be
    // replaced again by the rescan of `f`'s replacement list.
    if (trigger.painted || disabled.find(trigger.lexeme) != disabled.end()) {
        out.push_back(trigger);
        out.back().painted = true;
        ++position;
        return;
    }

    // Location-sensitive predefined macros expand to literals derived from
    // the use site, not from a fixed replacement list, so they're handled
    // here directly instead of going through the macro table body.
    if (trigger.lexeme == "__LINE__") {
        const std::int64_t reported =
            static_cast<std::int64_t>(trigger.location.line)
            + top().line_offset;
        synthetic_lexeme_storage_.emplace_back(std::to_string(reported));
        PreprocessingToken replacement = trigger;
        replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
        replacement.lexeme = synthetic_lexeme_storage_.back();
        out.push_back(replacement);
        ++position;
        return;
    }
    // #3064 — beside `__FILE__`, the GCC / Clang extensions
    // `__FILE_NAME__` (its last path component), `__BASE_FILE__` (the
    // primary source file, whatever `#line` says) and `__INCLUDE_LEVEL__`
    // (the `#include` depth, 0 in the primary file). The last two depend
    // on where the header that names them is included from, so, like
    // `__COUNTER__`, they make a header span unreplayable from the L0
    // header cache.
    const bool file_macro = trigger.lexeme == "__FILE__"
        || trigger.lexeme == "__FILE_NAME__";
    if (file_macro || trigger.lexeme == "__BASE_FILE__") {
        std::string_view name = top().file_override.empty()
            ? std::string_view(top().path)
            : top().file_override;
        if (trigger.lexeme == "__FILE_NAME__") {
            const std::size_t slash = name.rfind('/');
            if (slash != std::string_view::npos) name.remove_prefix(slash + 1);
        } else if (!file_macro) {
            name = all_sources_[active_stack_.front()].path;
            poison_record_frames();
        }
        std::string lit = "\"";
        for (char c : name) {
            if (c == '\\' || c == '"') lit += '\\';
            lit += c;
        }
        lit += "\"";
        synthetic_lexeme_storage_.emplace_back(std::move(lit));
        PreprocessingToken replacement = trigger;
        replacement.kind = PreprocessingTokenKind::StringLiteral;
        replacement.lexeme = synthetic_lexeme_storage_.back();
        out.push_back(replacement);
        ++position;
        return;
    }
    if (trigger.lexeme == "__INCLUDE_LEVEL__") {
        synthetic_lexeme_storage_.emplace_back(
            std::to_string(active_stack_.size() - 1));
        PreprocessingToken replacement = trigger;
        replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
        replacement.lexeme = synthetic_lexeme_storage_.back();
        out.push_back(replacement);
        poison_record_frames();
        ++position;
        return;
    }

    // #1836 — `__COUNTER__`: a decimal integer that is 0 at its first
    // expansion in the translation unit and one more at each later one,
    // wherever the expansion happens (a macro body, a macro argument, an
    // `#if` expression). A header span that expands it is not replayable
    // from the L0 header cache: a splice would hand back the values of
    // the recording and leave the counter where it was.
    if (trigger.lexeme == "__COUNTER__") {
        synthetic_lexeme_storage_.emplace_back(std::to_string(counter_++));
        PreprocessingToken replacement = trigger;
        replacement.kind = PreprocessingTokenKind::PreprocessingNumber;
        replacement.lexeme = synthetic_lexeme_storage_.back();
        out.push_back(replacement);
        poison_record_frames();
        ++position;
        return;
    }

    // C99/C++11 `_Pragma("...")` operator. Acts like an inline `#pragma`
    // whose body comes from the destringified literal. The whole call site
    // produces no output tokens.
    if (trigger.lexeme == "_Pragma") {
        std::size_t lookahead = position + 1;
        while (lookahead < tokens.size()
               && tokens[lookahead].kind == PreprocessingTokenKind::Newline) {
            ++lookahead;
        }
        if (lookahead < tokens.size()
            && tokens[lookahead].kind == PreprocessingTokenKind::Punctuator
            && tokens[lookahead].lexeme == "(") {
            std::size_t arg = lookahead + 1;
            while (arg < tokens.size()
                   && tokens[arg].kind == PreprocessingTokenKind::Newline) {
                ++arg;
            }
            if (arg < tokens.size()
                && tokens[arg].kind == PreprocessingTokenKind::StringLiteral) {
                std::size_t close = arg + 1;
                while (close < tokens.size()
                       && tokens[close].kind
                              == PreprocessingTokenKind::Newline) {
                    ++close;
                }
                if (close < tokens.size()
                    && tokens[close].kind == PreprocessingTokenKind::Punctuator
                    && tokens[close].lexeme == ")") {
                    apply_pragma_op(tokens[arg].lexeme);
                    position = close + 1;
                    return;
                }
            }
        }
        // Malformed `_Pragma(...)`: emit the identifier verbatim and let the
        // caller deal with the rest.
        out.push_back(trigger);
        ++position;
        return;
    }

    record_macro_query(trigger.lexeme);
    const auto it = macros_.find(trigger.lexeme);
    if (it == macros_.end()) {
        out.push_back(trigger);
        ++position;
        return;
    }
    const MacroDefinition& definition = it->second;

    if (!definition.is_function_like) {
        // Object-like macro: substitute body and rescan with the macro name
        // added to the blue-paint hide set. There are no parameters to
        // substitute, but `##` still pastes ([cpp.concat] covers both macro
        // kinds), so a body carrying one goes through the paste pass first
        // — otherwise `#define GLUE a ## b` rescans three tokens `a`, `##`,
        // `b` and the stray `##` reaches the lexer (#306).
        ++position;
        const std::size_t out_base = out.size();
        disabled.insert(trigger.lexeme);
        // Replacement tokens are emitted at the expansion site, not
        // under the main file's name with a header's definition offsets.
        // Stamp before rescan so nested __LINE__ also sees the invocation.
        std::vector<PreprocessingToken> body = definition.replacement;
        for (auto& token : body) token.location = trigger.location;
        if (definition.body_has_paste) body = apply_pastes(body);
        // The replacement stands where the macro name stood: its first
        // token takes the name's spacing, not the definition's, which a
        // `#` over the expansion spells — `XSTR(V_MAJ.V_MIN)` is `"1.2"`,
        // not `"1. 2"` (GCC and Clang alike).
        if (!body.empty()) body[0].has_leading_space = trigger.has_leading_space;
        std::size_t bp = 0;
        while (bp < body.size()) {
            expand_at_to_pp(body, bp, disabled, out);
        }
        disabled.erase(trigger.lexeme);
        // The body was rescanned in isolation; if it ends in a function-like
        // macro name the `(` that follows the *invocation* still belongs to
        // it ([cpp.rescan]).
        splice_trailing_invocation(tokens, position, disabled, out, out_base,
                                   trigger.lexeme);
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

    // Arity check: variadic macros require at least `parameters.size()` args
    // (the named parameters); zero or more extra args become __VA_ARGS__.
    // Non-variadic macros need exactly `parameters.size()`.
    const std::size_t named_count = definition.parameters.size();
    // [cpp.replace.general]/12: the arguments are the comma-separated
    // pp-token sequences between the parentheses, and one may have no
    // pp-tokens, so `()` is ONE empty argument to a macro with a named
    // parameter (#3079: `str()` with `#define str(s) # s` is `""`, and
    // `q()` with `#define q(x) x` is nothing). Only a macro without one
    // (`M()`, `V(...)`) reads `()` as no argument at all.
    if (raw_args.empty() && named_count > 0) raw_args.emplace_back();
    if (definition.is_variadic
            ? raw_args.size() < named_count
            : raw_args.size() != named_count) {
        out.push_back(trigger);
        ++position;
        return;
    }

    // [cpp.subst]/1: an argument is fully macro-replaced only to replace
    // a parameter occurrence that is neither the operand of `#` nor
    // adjacent to `##`; every other occurrence takes the RAW argument.
    // The choice is per OCCURRENCE (pass 1 below), and the expansion is
    // LAZY — done at the first such occurrence, in replacement-list
    // order as GCC and Clang do, then reused for every later one. So an
    // argument no plain occurrence names is never expanded (#1836: a
    // `__COUNTER__` in it does not advance the counter), and the plain
    // copies of `#define F(a) #a, a, a` are one expansion, not a raw copy
    // each rescanned on its own (`F(F(1))`, `F(__COUNTER__)`). The variadic
    // tail is joined with the literal comma token, raw and expanded alike.
    //
    // An argument is replaced in the context of the INVOCATION: under the
    // hide set of the replacement lists being rescanned around it (not
    // yet this macro's own name), because its tokens come from those
    // lists ([cpp.rescan]/2: a nested replacement that meets the name of
    // a macro being replaced leaves it alone). A fresh set forgot them,
    // and `#define g f(g)` recursed without end on `g` (#3080).
    // `expand_at_to_pp` restores `disabled` before it returns.
    std::vector<std::vector<PreprocessingToken>> expanded_args(named_count);
    std::vector<bool> expanded_ready(named_count, false);
    const auto expanded_arg =
        [&](std::size_t i) -> const std::vector<PreprocessingToken>& {
            if (!expanded_ready[i]) {
                expanded_ready[i] = true;
                std::size_t p = 0;
                while (p < raw_args[i].size()) {
                    expand_at_to_pp(raw_args[i], p, disabled,
                                    expanded_args[i]);
                }
            }
            return expanded_args[i];
        };

    PreprocessingToken comma;
    comma.kind = PreprocessingTokenKind::Punctuator;
    comma.lexeme = ",";
    comma.location = trigger.location;
    std::vector<PreprocessingToken> va_args_raw;
    if (definition.is_variadic) {
        for (std::size_t i = named_count; i < raw_args.size(); ++i) {
            if (i > named_count) va_args_raw.push_back(comma);
            va_args_raw.insert(va_args_raw.end(),
                               raw_args[i].begin(), raw_args[i].end());
        }
    }
    std::vector<PreprocessingToken> va_args_expanded;
    bool va_args_expanded_ready = false;
    const auto expanded_va_args =
        [&]() -> const std::vector<PreprocessingToken>& {
            if (!va_args_expanded_ready) {
                va_args_expanded_ready = true;
                for (std::size_t i = named_count; i < raw_args.size(); ++i) {
                    if (i > named_count) va_args_expanded.push_back(comma);
                    std::size_t p = 0;
                    while (p < raw_args[i].size()) {
                        expand_at_to_pp(raw_args[i], p, disabled,
                                        va_args_expanded);
                    }
                }
            }
            return va_args_expanded;
        };

    const auto find_parameter_index =
        [&](std::string_view name) -> std::size_t {
            const auto pit = std::find(definition.parameters.begin(),
                                       definition.parameters.end(),
                                       name);
            return pit == definition.parameters.end()
                       ? definition.parameters.size()
                       : static_cast<std::size_t>(pit - definition.parameters.begin());
        };

    // [cpp.subst]/3: `__VA_OPT__` is decided by whether the substitution
    // of `__VA_ARGS__` as a plain occurrence, its macro-EXPANDED form, has
    // any pp-token (`OPT(1, EMPTY)` drops the content, as in Clang). The
    // decision expands the variadic arguments, so to keep replacement-
    // list order (#1836: `__COUNTER__`) the plain parameter occurrences
    // BEFORE the first `__VA_OPT__` are expanded first; pass 1 reuses
    // every expansion made here.
    bool va_opt_decided = false;
    bool va_opt_nonempty = false;
    const auto va_opt_active =
        [&](const std::vector<PreprocessingToken>& b, std::size_t upto) {
            if (va_opt_decided) return va_opt_nonempty;
            va_opt_decided = true;
            const auto is_punct = [&](std::size_t k, std::string_view p) {
                return b[k].kind == PreprocessingTokenKind::Punctuator
                    && b[k].lexeme == p;
            };
            for (std::size_t k = 0; k < upto; ++k) {
                if (b[k].kind != PreprocessingTokenKind::Identifier) continue;
                const bool is_va = b[k].lexeme == "__VA_ARGS__";
                const std::size_t idx = is_va
                    ? definition.parameters.size()
                    : find_parameter_index(b[k].lexeme);
                if (!is_va && idx >= definition.parameters.size()) continue;
                if (k > 0 && (is_punct(k - 1, "#") || is_punct(k - 1, "##")))
                    continue;
                if (k + 1 < b.size() && is_punct(k + 1, "##")) continue;
                if (is_va) expanded_va_args();
                else expanded_arg(idx);
            }
            va_opt_nonempty = !expanded_va_args().empty();
            return va_opt_nonempty;
        };

    // Pass 1: substitute parameters into a replacement list, handling
    // `# param` for stringification along the way. A lambda, because a
    // `# __VA_OPT__(content)` runs it on the content alone (pre-pass
    // below). An argument with no pp-tokens that is an operand of `##`
    // becomes a placemarker ([cpp.subst]/2), which the paste pass turns
    // into its other operand: `x ## y ## z` with `y` empty is `x ## z`
    // (#3078 — dropping both `##` left `6 7` for `t(6,,7)`).
    // `done` (when given) marks tokens a `__VA_OPT__` already substituted
    // as a unit; they are copied as they are.
    const auto substitute = [&](const std::vector<PreprocessingToken>& body,
                                const std::vector<bool>* done) {
        std::vector<PreprocessingToken> substituted;
        for (std::size_t i = 0; i < body.size(); ++i) {
            const PreprocessingToken& bt = body[i];
            if (done && (*done)[i]) {
                substituted.push_back(bt);
                continue;
            }

            // `# <param>` or `# __VA_ARGS__` -> stringified literal.
            if (is_punct_token(bt, "#") && i + 1 < body.size()
                && body[i + 1].kind == PreprocessingTokenKind::Identifier) {
                const std::string_view target = body[i + 1].lexeme;
                if (definition.is_variadic && target == "__VA_ARGS__") {
                    substituted.push_back(
                        stringify(va_args_raw, bt.location));
                    ++i;
                    continue;
                }
                const std::size_t idx = find_parameter_index(target);
                if (idx < definition.parameters.size()) {
                    substituted.push_back(
                        stringify(raw_args[idx], bt.location));
                    ++i;
                    continue;
                }
            }

            if (bt.kind == PreprocessingTokenKind::Identifier) {
                // Common handling for parameters AND __VA_ARGS__.
                const bool is_va_args = definition.is_variadic
                                        && bt.lexeme == "__VA_ARGS__";
                const std::size_t idx = is_va_args
                    ? definition.parameters.size()
                    : find_parameter_index(bt.lexeme);
                const bool matched =
                    is_va_args || idx < definition.parameters.size();
                if (matched) {
                    const bool adj_paste_left =
                        i > 0 && is_punct_token(body[i - 1], "##");
                    const bool adj_paste_right = i + 1 < body.size()
                        && is_punct_token(body[i + 1], "##");
                    // [cpp.subst]/1, per occurrence: an operand of `##` is
                    // the raw argument, a plain occurrence the expanded one.
                    const bool raw_occurrence =
                        adj_paste_left || adj_paste_right;
                    const std::vector<PreprocessingToken>* source = nullptr;
                    if (is_va_args) {
                        source = raw_occurrence ? &va_args_raw
                                                : &expanded_va_args();
                    } else {
                        source = raw_occurrence ? &raw_args[idx]
                                                : &expanded_arg(idx);
                    }
                    // The GNU `, ## __VA_ARGS__` extension: the `##` between a
                    // comma and `__VA_ARGS__` never pastes. When the variable
                    // arguments are ABSENT (`DBG(fmt)`, or `()` for a macro
                    // with no named parameter) the comma goes too; an empty
                    // but present one (`DBG(fmt,)`) keeps it, as in GCC and
                    // Clang. Any other left operand pastes normally (#3078:
                    // `a ## __VA_ARGS__` is `v2` for `CAT(v, 2)` and `v` for
                    // `CAT(v)`).
                    const bool gnu_comma = is_va_args && adj_paste_left
                        && substituted.size() >= 2
                        && is_punct_token(substituted.back(), "##")
                        && is_punct_token(substituted[substituted.size() - 2],
                                          ",");
                    if (gnu_comma) {
                        substituted.pop_back();
                        if (raw_args.size() <= named_count) {
                            substituted.pop_back();
                            if (adj_paste_right) {
                                substituted.push_back(
                                    make_placemarker(bt.location));
                            }
                            continue;
                        }
                    }
                    if (source->empty()) {
                        if (raw_occurrence) {
                            substituted.push_back(
                                make_placemarker(bt.location));
                        }
                        continue;
                    }
                    // The substitution sits where the parameter was: its
                    // first token takes the parameter's spacing, which a
                    // `#` over it spells (`# __VA_OPT__(y __VA_ARGS__)`
                    // is `"y 1"`, not `"y1"`).
                    const std::size_t first = substituted.size();
                    substituted.insert(substituted.end(),
                                       source->begin(), source->end());
                    substituted[first].has_leading_space =
                        bt.has_leading_space;
                    continue;
                }
            }

            substituted.push_back(bt);
        }
        return substituted;
    };

    // Pre-pass: resolve `__VA_OPT__(content)`. The construct is replaced by
    // `content` when the expanded variadic arguments hold at least one
    // pp-token (`va_opt_active` above), and by a placemarker otherwise
    // ([cpp.subst]/3: `a ## __VA_OPT__(b)` with no variable arguments is
    // `a`). The content is substituted and pasted on its own, as if it
    // were the replacement list, before the `##` around it applies
    // ([cpp.subst]/3), so a parameter in it is the macro-replaced argument
    // even next to an outer `##` (`a ## __VA_OPT__(x)` with `x` = `E`,
    // `#define E 5`, is `a5`); `done` marks those tokens for pass 1.
    // `# __VA_OPT__(content)` stringizes the same substitution,
    // placemarkers removed ([cpp.stringize]/2; `""` when inactive).
    std::vector<PreprocessingToken> rewritten_body;
    std::vector<bool> done;
    {
        const auto& body_in = definition.replacement;
        rewritten_body.reserve(body_in.size());
        std::size_t i = 0;
        while (i < body_in.size()) {
            const bool is_va_opt = definition.is_variadic
                && body_in[i].kind == PreprocessingTokenKind::Identifier
                && body_in[i].lexeme == "__VA_OPT__"
                && i + 1 < body_in.size()
                && body_in[i + 1].kind == PreprocessingTokenKind::Punctuator
                && body_in[i + 1].lexeme == "(";
            if (!is_va_opt) {
                rewritten_body.push_back(body_in[i]);
                ++i;
                continue;
            }
            // Find the matching `)`.
            std::size_t j = i + 2;
            int depth = 1;
            while (j < body_in.size()) {
                if (body_in[j].kind == PreprocessingTokenKind::Punctuator) {
                    if (body_in[j].lexeme == "(") ++depth;
                    else if (body_in[j].lexeme == ")") {
                        if (--depth == 0) break;
                    }
                }
                ++j;
            }
            if (j >= body_in.size()) {
                // Unmatched — leave the rest verbatim; nothing else we can do.
                rewritten_body.insert(rewritten_body.end(),
                                       body_in.begin() + i, body_in.end());
                break;
            }
            const bool active = va_opt_active(body_in, i);
            std::vector<PreprocessingToken> unit;
            if (active) {
                std::vector<PreprocessingToken> content(
                    body_in.begin() + i + 2, body_in.begin() + j);
                for (auto& token : content) {
                    token.location = trigger.location;
                }
                unit = apply_pastes(substitute(content, nullptr));
            }
            if (!rewritten_body.empty()
                && is_punct_token(rewritten_body.back(), "#")) {
                rewritten_body.pop_back();
                erase_placemarkers(unit);
                rewritten_body.push_back(stringify(unit, trigger.location));
            } else if (!unit.empty()) {
                done.resize(rewritten_body.size(), false);
                rewritten_body.insert(rewritten_body.end(),
                                      unit.begin(), unit.end());
                done.resize(rewritten_body.size(), true);
            } else {
                rewritten_body.push_back(make_placemarker(trigger.location));
            }
            done.resize(std::min(done.size(), rewritten_body.size()));
            i = j + 1;
        }
    }
    done.resize(rewritten_body.size(), false);

    // Only replacement-list tokens get the invocation location. Parameter
    // substitution below retains the locations of the caller's arguments.
    for (std::size_t k = 0; k < rewritten_body.size(); ++k) {
        if (!done[k]) rewritten_body[k].location = trigger.location;
    }

    // Pass 2: process `##` pastes, chaining left-associatively, then drop
    // the placemarkers no paste consumed ([cpp.concat]/3).
    std::vector<PreprocessingToken> pasted_result =
        apply_pastes(substitute(rewritten_body, &done));
    erase_placemarkers(pasted_result);
    // As in the object-like path: the expansion takes the name's spacing.
    if (!pasted_result.empty()) {
        pasted_result[0].has_leading_space = trigger.has_leading_space;
    }

    // Rescan with the macro's name in the hide set.
    const std::size_t out_base = out.size();
    disabled.insert(trigger.lexeme);
    std::size_t sp = 0;
    while (sp < pasted_result.size()) {
        expand_at_to_pp(pasted_result, sp, disabled, out);
    }
    disabled.erase(trigger.lexeme);

    position = arg_cursor;  // past the closing `)`
    // Same isolated-rescan gap as the object-like path: `#define g(a) f`
    // with `#define f(x) x` used as `g(0)(1)`.
    splice_trailing_invocation(tokens, position, disabled, out, out_base,
                               trigger.lexeme);
}

void Preprocessor::splice_trailing_invocation(
    const std::vector<PreprocessingToken>& tokens,
    std::size_t& position,
    std::unordered_set<std::string_view>& disabled,
    std::vector<PreprocessingToken>& out,
    std::size_t out_base,
    std::string_view just_expanded) {
    while (out.size() > out_base) {
        const PreprocessingToken pending = out.back();
        if (pending.kind != PreprocessingTokenKind::Identifier) return;
        // Blue paint survives the splice: a name the inner rescan emitted
        // verbatim because it was hidden must stay hidden. `just_expanded`
        // was erased from `disabled` by the caller, so test it separately —
        // otherwise `#define f(x) f` would re-enter itself on `f(1)(2)`.
        if (pending.painted || pending.lexeme == just_expanded) return;
        if (disabled.find(pending.lexeme) != disabled.end()) return;
        record_macro_query(pending.lexeme);
        const auto it = macros_.find(pending.lexeme);
        if (it == macros_.end() || !it->second.is_function_like) return;

        std::size_t open = position;
        while (open < tokens.size()
               && tokens[open].kind == PreprocessingTokenKind::Newline) {
            ++open;
        }
        if (open >= tokens.size()
            || tokens[open].kind != PreprocessingTokenKind::Punctuator
            || tokens[open].lexeme != "(") {
            return;
        }
        // Copy only the balanced argument list, not the whole remaining
        // stream — this runs inside the main token loop and `tokens` can be
        // a whole translation unit.
        std::size_t depth = 0;
        std::size_t after = open;
        for (; after < tokens.size(); ++after) {
            if (tokens[after].kind != PreprocessingTokenKind::Punctuator) {
                continue;
            }
            if (tokens[after].lexeme == "(") {
                ++depth;
            } else if (tokens[after].lexeme == ")") {
                if (--depth == 0) { ++after; break; }
            }
        }
        if (depth != 0) return;  // unterminated invocation — leave as written

        std::vector<PreprocessingToken> splice;
        splice.reserve(1 + (after - open));
        splice.push_back(pending);
        splice.insert(splice.end(), tokens.begin() + open,
                      tokens.begin() + after);
        out.pop_back();
        std::size_t sp = 0;
        while (sp < splice.size()) {
            expand_at_to_pp(splice, sp, disabled, out);
        }
        position = after;
        // The spliced expansion may itself end in a pending name
        // (`#define g f`, `#define f(x) h`, `#define h(y) y`, `g(1)(2)`);
        // the name we must not re-enter is now the one just spliced.
        just_expanded = pending.lexeme;
    }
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

// mem5: a Source's token vector is read ONLY while the source is on
// `active_stack_` (every reader goes through `top()`); its lexemes are
// views into `spliced_source`, which stays — `all_sources_` is append-only
// for the buffers, not for the tokens. Every consumer that outlives the
// pop holds a COPY of the PreprocessingToken (`out` via `to_preprocessed`,
// a macro's `replacement`, `expression_tokens`) and views the same buffer.
// Kept until the pop, the 198-TU ladder held 2.55 GB of these (47 % of
// its peak, heaptrack 2026-09-26), ~48 bytes per token of every header of
// every TU, for nothing.
void Preprocessor::release_tokens(Source& s) {
    std::vector<PreprocessingToken>().swap(s.tokens);
    s.position = 0;
}

std::vector<PreprocessedToken> Preprocessor::run() {
    std::vector<PreprocessedToken> out;

    while (!active_stack_.empty()) {
        Source& s = top();
        if (s.position >= s.tokens.size()) {
            // Defensive: a frame without an EOF token. Just pop. Whatever
            // produced this is not a span the cache should trust.
            poison_record_frames();
            if (!record_frames_.empty()
                && record_frames_.back().base_depth + 1
                       == active_stack_.size()) {
                end_record_frame(out);
            }
            release_tokens(s);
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
                release_tokens(s);
                return out;
            }
            // An included file reached its EOF: finalize its recording
            // frame (if the cache is on and this pop matches the innermost
            // frame — a depth-limited push has no frame, so match on the
            // recorded stack depth rather than assuming 1:1).
            if (!record_frames_.empty()
                && record_frames_.back().base_depth + 1
                       == active_stack_.size()) {
                end_record_frame(out);
            }
            release_tokens(s);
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
