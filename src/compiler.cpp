#include "compiler.h"
#include "text_format.h"

#include <unordered_set>
#include <cstdint>
#include <unordered_map>

#include "runtime/default_runtime_host.h"
#include "target/target.h"
#include "file_system/virtual_file_system.h"
#include "lexer/lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "preprocessor/preprocessor.h"
#include "semantics/abbreviated_templates.h"
#include "semantics/bind_capture_types.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_layout.h"
#include "semantics/derive_comparison_ops.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/types_over_calls.h"
#include "semantics/canonical_name.h"
#include "semantics/deferred_members.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/merge_program.h"
#include "semantics/lower_lambdas.h"
#include "semantics/name_anonymous_unions.h"
#include "semantics/name_inherited_classes.h"
#include "semantics/overload.h"
#include "semantics/constraint.h"
#include "semantics/deduce.h"
#include "semantics/value_category.h"
#include "semantics/desugar_range_for.h"
#include "semantics/desugar_static_assert.h"
#include "semantics/desugar_tuple_like_bindings.h"
#include "semantics/expand_structured_binding_packs.h"
#include "semantics/expand_template_for.h"
#include "semantics/complete_aggregates.h"
#include "semantics/fold_reflection_operator.h"
#include "semantics/merge_out_of_line_template_members.h"
#include "semantics/parser_rescue.h"
#include "semantics/predefined_function_name.h"
#include "semantics/template_parameter_objects.h"
#include "semantics/lower_coroutines.h"
#include "semantics/resolve_auto.h"
#include "semantics/resolve_coroutines.h"
#include "semantics/resolver.h"
#include "semantics/scope_builder.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/type_listed_enumerators.h"
#include "semantics/validate_aggregate_init.h"
#include "semantics/validate_ambiguous_calls.h"
#include "semantics/validate_class_completeness.h"
#include "semantics/validate_scalar_conversions.h"
#include "semantics/validate_const_correctness.h"
#include "semantics/validate_designated_inits.h"
#include "semantics/validate_fallthrough.h"
#include "semantics/validate_member_access.h"
#include "semantics/validate_member_types.h"
#include "semantics/validate_narrowing.h"
#include "semantics/validate_out_of_line_defs.h"
#include "semantics/validate_placeholders.h"
#include "semantics/validate_pointer_init.h"
#include "semantics/validate_redefinitions.h"
#include "semantics/validate_requires.h"
#include "semantics/validate_subscript_arity.h"
#include "semantics/validate_undeclared_names.h"
#include "semantics/validate_void_usage.h"

#include "backends/c/c_generator.h"
#include "backends/cps_interp/cps_interp.h"
#include "backends/native_runner.h"
#include "lir/builder.h"
#include "ir/constexpr_eval.h"
#include "ir/dump.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/named_only.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <deque>
#include <vector>


#if !defined(__cpplet__)
#include <sys/resource.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <unistd.h>
#endif
#endif

namespace {
// Measurement only (CPPLET_PHASE_TIMING): the process's resident set now
// and its high-water mark, in MiB. Linux reads /proc/self/statm (pages);
// macOS asks libproc for the task info; ru_maxrss is bytes on macOS and
// KiB on Linux.
double current_rss_mb() {
#if defined(__cpplet__)
    return 0.0;   // no std/ counterpart for the OS query under self-interpretation
#elif defined(__APPLE__)
    proc_taskinfo ti{};
    if (proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &ti, sizeof ti) != (int)sizeof ti) {
        return 0.0;
    }
    return static_cast<double>(ti.pti_resident_size) / (1024.0 * 1024.0);
#else
    long pages = 0, resident = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * 4096.0 / (1024.0 * 1024.0);
#endif
}
// Reachable-from-root node census by kind (CPPLET_PHASE_TIMING only).
std::uint64_t count_subtree(const Node* root, std::array<std::uint64_t, kNodeKindSlots>* by) {
    if (!root) return 0;
    std::uint64_t total = 0;
    std::vector<const Node*> stack{root};
    while (!stack.empty()) {
        const Node* n = stack.back(); stack.pop_back();
        ++total;
        const auto k = static_cast<std::size_t>(n->kind);
        if (by && k < kNodeKindSlots) ++(*by)[k];
        for (const auto& c : n->children) if (c) stack.push_back(c.get());
    }
    return total;
}
void node_census(const Node& root, const SymbolTable& st, const InstanceRegistry& registry,
                 const std::deque<NodePtr>& hook_owned) {
    std::array<std::uint64_t, kNodeKindSlots> by{};
    const std::uint64_t total = count_subtree(&root, &by);
    std::uint64_t inst_trees = 0, inst_args = 0, inst_n = 0, retired = 0, synth = 0;
    for (const auto& e : registry.entries()) {
        if (!e) continue;
        ++inst_n;
        inst_trees += count_subtree(e->tree.get(), nullptr);
        inst_args += count_subtree(e->synth_args_tree.get(), nullptr)
                   + count_subtree(e->spec_args_owned.get(), nullptr);
    }
    for (const auto& n : registry.retired()) retired += count_subtree(n.get(), nullptr);
    for (const auto& n : st.synth_nodes()) synth += count_subtree(n.get(), nullptr);
    std::uint64_t hook = 0;
    for (const auto& n : hook_owned) hook += count_subtree(n.get(), nullptr);
    std::fprintf(stderr, "[nodes] alive=%llu reachable-from-root=%llu instance-trees=%llu (%llu instances) instance-args=%llu retired=%llu symtab-synth=%llu (%zu parked) key-hook-owned=%llu (%zu entries) unaccounted=%lld\n",
                 (unsigned long long)nodes_alive(), (unsigned long long)total,
                 (unsigned long long)inst_trees, (unsigned long long)inst_n,
                 (unsigned long long)inst_args, (unsigned long long)retired,
                 (unsigned long long)synth, st.synth_nodes().size(),
                 (unsigned long long)hook, hook_owned.size(),
                 (long long)nodes_alive() - (long long)(total + inst_trees + inst_args + retired + synth + hook));
    std::vector<std::size_t> idx;
    for (std::size_t i = 0; i < kNodeKindSlots; ++i) if (by[i]) idx.push_back(i);
    std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return by[a] > by[b]; });
    for (std::size_t i = 0; i < idx.size() && i < 12; ++i) {
        std::fprintf(stderr, "[nodes]   %-28s %llu\n",
                     std::string(node_kind_name(static_cast<NodeKind>(idx[i]))).c_str(),
                     (unsigned long long)by[idx[i]]);
    }
}
double peak_rss_mb() {
#if defined(__cpplet__)
    return 0.0;
#else
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0.0;
#if defined(__APPLE__)
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0;
#endif
#endif
}
}  // namespace

namespace {

// One implementation of "read the top-level input, or say why not". Every
// mode entry point opens with this; before #301 the read and its `cannot
// open` report were copy-pasted at eight sites, the same drift shape
// `run_pipeline` was unified to remove. The report goes into the
// Diagnostics sink rather than straight to stderr so that one sink holds
// every reason a run failed; callers emit it on the way out.
std::optional<VirtualFileSystem::File> read_input(VirtualFileSystem& file_system,
                                                  const std::string& input_path,
                                                  Diagnostics& diagnostics) {
    std::optional<VirtualFileSystem::File> file = file_system.read(input_path);
    if (!file) diagnostics.tool_error("cannot open " + input_path);
    return file;
}

std::vector<PreprocessingToken> tokenize_through_phase_3(
    const std::string& raw_source,
    std::string& spliced_storage,
    Diagnostics& diagnostics,
    std::string_view file_path,
    CppStandard cpp_standard) {
    SourceCharacterMapper mapper(raw_source);
    const std::string mapped_source = mapper.run();
    LineSplicer splicer(mapped_source);
    spliced_storage = splicer.run();
    PreprocessingTokenLexer lexer(spliced_storage, diagnostics, file_path,
                                   cpp_standard, splicer.joints());
    return lexer.run();
}

std::string_view pp_token_kind_name(PreprocessingTokenKind kind) {
    switch (kind) {
        case PreprocessingTokenKind::Identifier:           return "Identifier";
        case PreprocessingTokenKind::PreprocessingNumber:  return "PreprocessingNumber";
        case PreprocessingTokenKind::StringLiteral:        return "StringLiteral";
        case PreprocessingTokenKind::CharacterLiteral:     return "CharacterLiteral";
        case PreprocessingTokenKind::HeaderName:           return "HeaderName";
        case PreprocessingTokenKind::Punctuator:           return "Punctuator";
        case PreprocessingTokenKind::Newline:              return "Newline";
        case PreprocessingTokenKind::EndOfFile:            return "EndOfFile";
        case PreprocessingTokenKind::Invalid:              return "Invalid";
    }
    return "?";
}

std::string_view preprocessed_token_kind_name(PreprocessedTokenKind kind) {
    switch (kind) {
        case PreprocessedTokenKind::Identifier:           return "Identifier";
        case PreprocessedTokenKind::PreprocessingNumber:  return "PreprocessingNumber";
        case PreprocessedTokenKind::StringLiteral:        return "StringLiteral";
        case PreprocessedTokenKind::CharacterLiteral:     return "CharacterLiteral";
        case PreprocessedTokenKind::Punctuator:           return "Punctuator";
        case PreprocessedTokenKind::EndOfFile:            return "EndOfFile";
        case PreprocessedTokenKind::Invalid:              return "Invalid";
    }
    return "?";
}

void write_escaped(std::ostream& out, std::string_view s) {
    out.put('"');
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        switch (c) {
            case '\\': out << "\\\\"; break;
            case '"':  out << "\\\""; break;
            case '\n': out << "\\n";  break;
            case '\t': out << "\\t";  break;
            case '\r': out << "\\r";  break;
            default:
                if (uc < 0x20 || uc == 0x7f) {
                    out << "\\x" << text_format::hex(uc, 2);
                } else {
                    out.put(c);
                }
        }
    }
    out.put('"');
}

// RAII wrapper around the per-input `<path>.trace` sink. Each parse
// run gets a fresh file (the trace is overwritten, not appended) so
// the artefact reflects the most-recent invocation. Opt-in via
// CPPLET_TRACE=1: without it no file is written, so test/agent runs
// don't litter `<input>.trace` next to every compiled source.
struct StepTraceFile {
    std::FILE* f = nullptr;
    StepTraceFile() = default;
    explicit StepTraceFile(const std::string& input_path) {
        const char* on = std::getenv("CPPLET_TRACE");
        if (!on || !*on || *on == '0') return;
        const std::string p = input_path + ".trace";
        f = std::fopen(p.c_str(), "w");
    }
    StepTraceFile(const StepTraceFile&) = delete;
    StepTraceFile& operator=(const StepTraceFile&) = delete;
    ~StepTraceFile() { if (f) std::fclose(f); }
    std::FILE* get() const { return f; }
};

// One spelling of the parser options for both `parse_tokens_spike` call
// sites, so the diagnostics sink (which carries the #298 nesting fatal
// and the #316 non-convergence fatal) can't be wired up in one and
// forgotten in the other.
ParserOptions parser_options(std::FILE* step_trace,
                             Diagnostics& diagnostics,
                             const std::string& input_path,
                             int max_parse_passes) {
    ParserOptions opts;
    opts.step_trace = step_trace;
    opts.diagnostics = &diagnostics;
    opts.input_path = input_path;
    if (max_parse_passes > 0)
        opts.max_parse_passes = static_cast<std::size_t>(max_parse_passes);
    return opts;
}

// #2562 — the GCC / Clang LIBRARY builtins: `__builtin_X` is the C
// library function `X`, callable with no header and no declaration
// (gcc "Other Builtins"; clang "Library Builtins"). ONE table, one row
// per builtin: its name and its definition, written in C++ over what
// cpplet already implements — the copying / filling ones over the
// interpreter's `__cpplet_memcpy` / `__cpplet_memmove` / `__cpplet_memset`
// (the intrinsics std/cstring's `memcpy` / `memmove` / `memset` are), the
// rest the same
// byte loops as std/cstring's, with the C signatures (`strchr` takes
// `const char*` and returns `char*`). `run_pipeline` parses the rows a
// TU NAMES (`library_builtin_prelude`) and puts them in front of the TU's
// own declarations, so a TU that never spells one is unchanged.
struct LibraryBuiltin {
    const char* name;
    const char* definition;
};
constexpr const char* kLibraryBuiltinSupport =
    "extern \"C\" void __cpplet_memcpy(void*, const void*, decltype(sizeof 0));\n"
    "extern \"C\" void __cpplet_memmove(void*, const void*, decltype(sizeof 0));\n"
    "extern \"C\" void __cpplet_memset(void*, int, decltype(sizeof 0));\n";

// #1773 — the GCC / Clang bit-scan builtins, one row each, at every width
// they come in. They are no library function, but they are called the
// same way and need the same thing: a definition the TU need not
// declare. Each is a `constexpr` loop over the operand's own bits, so it
// folds where a constant expression needs it and runs in the interpreter
// otherwise. The widths are the C types the builtins are declared over
// (`unsigned long` is 32 bits on i386). `ctz` / `clz` of 0 is undefined
// ([gcc] "the result is undefined"; Clang rejects it in a constant
// expression), so it reaches `__builtin_trap()` instead of returning a
// width; `ffs` / `popcount` / `parity` / `clrsb` are defined at 0.
#define CPPLET_BITSCAN_WIDTH(UT) "int(sizeof(" UT ") * __CHAR_BIT__)"
#define CPPLET_BITSCAN_CTZ_CLZ(SUF, UT)                                       \
    {"__builtin_ctz" SUF,                                                      \
     "constexpr int __builtin_ctz" SUF "(" UT " __x) {"                        \
     " if (__x == 0) __builtin_trap(); int __n = 0;"                           \
     " while ((__x & 1u) == 0) { __x = __x >> 1; ++__n; } return __n; }\n"},  \
    {"__builtin_clz" SUF,                                                      \
     "constexpr int __builtin_clz" SUF "(" UT " __x) {"                        \
     " if (__x == 0) __builtin_trap();"                                        \
     " const " UT " __top = (" UT ")1 << (" CPPLET_BITSCAN_WIDTH(UT) " - 1);"   \
     " int __n = 0;"                                                           \
     " while ((__x & __top) == 0) { __x = __x << 1; ++__n; } return __n; }\n"}
#define CPPLET_BITSCAN(SUF, UT, ST)                                            \
    CPPLET_BITSCAN_CTZ_CLZ(SUF, UT),                                           \
    {"__builtin_popcount" SUF,                                                 \
     "constexpr int __builtin_popcount" SUF "(" UT " __x) {"                   \
     " int __n = 0;"                                                           \
     " while (__x != 0) { __n += int(__x & 1u); __x = __x >> 1; }"             \
     " return __n; }\n"},                                                      \
    {"__builtin_parity" SUF,                                                   \
     "constexpr int __builtin_parity" SUF "(" UT " __x) {"                     \
     " int __n = 0;"                                                           \
     " while (__x != 0) { __n ^= int(__x & 1u); __x = __x >> 1; }"             \
     " return __n; }\n"},                                                      \
    {"__builtin_ffs" SUF,                                                      \
     "constexpr int __builtin_ffs" SUF "(" ST " __v) {"                        \
     " " UT " __x = (" UT ")__v; if (__x == 0) return 0; int __n = 1;"         \
     " while ((__x & 1u) == 0) { __x = __x >> 1; ++__n; } return __n; }\n"},  \
    {"__builtin_clrsb" SUF,                                                    \
     "constexpr int __builtin_clrsb" SUF "(" ST " __v) {"                      \
     " " UT " __x = __v < 0 ? (" UT ")~__v : (" UT ")__v;"                     \
     " const int __w = " CPPLET_BITSCAN_WIDTH(UT) ";"                          \
     " const " UT " __top = (" UT ")1 << (__w - 1);"                           \
     " int __n = 0;"                                                           \
     " while (__n < __w && (__x & __top) == 0) { __x = __x << 1; ++__n; }"     \
     " return __n - 1; }\n"}

// `__builtin_nan(p)` where `p` is no literal: the `nan` of the C library, whose payload is
// `strtoull(p, 0)` when all of `p` is that number ([std/cmath] `nan_payload`), else 0. `BITS` are
// the low bits of a quiet NaN of the type, `MASK` those of the payload.
#define CPPLET_NAN(SUF, FT, BITS, MASK)                                       \
    {"__builtin_nan" SUF,                                                      \
     "inline " FT " __builtin_nan" SUF "(const char* __s) {"                   \
     " unsigned __b = 10; if (*__s == '0') { __b = 8; ++__s;"                  \
     " if (*__s == 'x' || *__s == 'X') { __b = 16; ++__s; } }"                 \
     " unsigned long long __v = 0; bool __sat = false;"                        \
     " for (; *__s; ++__s) { const char __c = *__s; unsigned __d = 99;"        \
     " if (__c >= '0' && __c <= '9') __d = __c - '0';"                         \
     " else if (__c >= 'a' && __c <= 'f') __d = __c - 'a' + 10;"               \
     " else if (__c >= 'A' && __c <= 'F') __d = __c - 'A' + 10;"               \
     " if (__d >= __b) { __v = 0; break; }"                                    \
     " __sat = __sat || __v > (~0ull - __d) / __b; __v = __v * __b + __d; }"   \
     " if (__sat && !*__s) __v = ~0ull;"                                       \
     " " FT " __r = __builtin_nan" SUF "(\"\"); " BITS " __u;"                 \
     " __cpplet_memcpy(&__u, &__r, sizeof __u); __u |= __v & " MASK ";"        \
     " __cpplet_memcpy(&__r, &__u, sizeof __u); return __r; }\n"}

constexpr LibraryBuiltin kLibraryBuiltins[] = {
    CPPLET_NAN("", "double", "unsigned long long", "0x7ffffffffffffull"),
    CPPLET_NAN("f", "float", "unsigned int", "0x3fffffu"),
    CPPLET_NAN("l", "long double", "unsigned long long",
               "(__LDBL_MANT_DIG__ == 64 ? 0x3fffffffffffffffull : ~0ull)"),
    CPPLET_BITSCAN("", "unsigned int", "int"),
    CPPLET_BITSCAN("l", "unsigned long", "long"),
    CPPLET_BITSCAN("ll", "unsigned long long", "long long"),
    // Clang's `unsigned short` ctz / clz (no ffs / popcount / parity /
    // clrsb at that width in either compiler).
    CPPLET_BITSCAN_CTZ_CLZ("s", "unsigned short"),
    {"__builtin_memcpy",
     "inline void* __builtin_memcpy(void* __d, const void* __s, decltype(sizeof 0) __n)"
     " { __cpplet_memcpy(__d, __s, __n); return __d; }\n"},
    {"__builtin_memmove",
     "inline void* __builtin_memmove(void* __d, const void* __s, decltype(sizeof 0) __n)"
     " { __cpplet_memmove(__d, __s, __n); return __d; }\n"},
    {"__builtin_memset",
     "inline void* __builtin_memset(void* __d, int __c, decltype(sizeof 0) __n)"
     " { __cpplet_memset(__d, __c, __n); return __d; }\n"},
    {"__builtin_memcmp",
     "inline int __builtin_memcmp(const void* __a, const void* __b, decltype(sizeof 0) __n) {"
     " const unsigned char* __p = (const unsigned char*)__a;"
     " const unsigned char* __q = (const unsigned char*)__b;"
     " for (decltype(sizeof 0) __i = 0; __i < __n; ++__i)"
     " { if (__p[__i] != __q[__i]) return __p[__i] < __q[__i] ? -1 : 1; }"
     " return 0; }\n"},
    {"__builtin_memchr",
     "inline void* __builtin_memchr(const void* __s, int __c, decltype(sizeof 0) __n) {"
     " const unsigned char* __p = (const unsigned char*)__s;"
     " for (decltype(sizeof 0) __i = 0; __i < __n; ++__i)"
     " { if (__p[__i] == (unsigned char)__c) return (void*)(__p + __i); }"
     " return nullptr; }\n"},
    {"__builtin_strlen",
     "inline decltype(sizeof 0) __builtin_strlen(const char* __s)"
     " { decltype(sizeof 0) __n = 0; while (__s[__n] != '\\0') ++__n; return __n; }\n"},
    {"__builtin_strcmp",
     "inline int __builtin_strcmp(const char* __a, const char* __b) {"
     " decltype(sizeof 0) __i = 0;"
     " while (__a[__i] != '\\0' && __a[__i] == __b[__i]) ++__i;"
     " if ((unsigned char)__a[__i] == (unsigned char)__b[__i]) return 0;"
     " return (unsigned char)__a[__i] < (unsigned char)__b[__i] ? -1 : 1; }\n"},
    {"__builtin_strncmp",
     "inline int __builtin_strncmp(const char* __a, const char* __b, decltype(sizeof 0) __n) {"
     " for (decltype(sizeof 0) __i = 0; __i < __n; ++__i) {"
     " if ((unsigned char)__a[__i] != (unsigned char)__b[__i])"
     " return (unsigned char)__a[__i] < (unsigned char)__b[__i] ? -1 : 1;"
     " if (__a[__i] == '\\0') return 0; }"
     " return 0; }\n"},
    {"__builtin_strchr",
     "inline char* __builtin_strchr(const char* __s, int __c) {"
     " for (;; ++__s) { if (*__s == (char)__c) return (char*)__s;"
     " if (*__s == '\\0') return nullptr; } }\n"},
    {"__builtin_strrchr",
     "inline char* __builtin_strrchr(const char* __s, int __c) {"
     " const char* __r = nullptr;"
     " for (;; ++__s) { if (*__s == (char)__c) __r = __s;"
     " if (*__s == '\\0') return (char*)__r; } }\n"},
    {"__builtin_strcpy",
     "inline char* __builtin_strcpy(char* __d, const char* __s) {"
     " decltype(sizeof 0) __i = 0;"
     " for (; __s[__i] != '\\0'; ++__i) __d[__i] = __s[__i];"
     " __d[__i] = '\\0'; return __d; }\n"},
    {"__builtin_strncpy",
     "inline char* __builtin_strncpy(char* __d, const char* __s, decltype(sizeof 0) __n) {"
     " decltype(sizeof 0) __i = 0;"
     " for (; __i < __n && __s[__i] != '\\0'; ++__i) __d[__i] = __s[__i];"
     " for (; __i < __n; ++__i) __d[__i] = '\\0';"
     " return __d; }\n"},
    {"__builtin_strcat",
     "inline char* __builtin_strcat(char* __d, const char* __s) {"
     " decltype(sizeof 0) __e = 0; while (__d[__e] != '\\0') ++__e;"
     " decltype(sizeof 0) __i = 0;"
     " for (; __s[__i] != '\\0'; ++__i) __d[__e + __i] = __s[__i];"
     " __d[__e + __i] = '\\0'; return __d; }\n"},
    {"__builtin_strncat",
     "inline char* __builtin_strncat(char* __d, const char* __s, decltype(sizeof 0) __n) {"
     " decltype(sizeof 0) __e = 0; while (__d[__e] != '\\0') ++__e;"
     " decltype(sizeof 0) __i = 0;"
     " for (; __i < __n && __s[__i] != '\\0'; ++__i) __d[__e + __i] = __s[__i];"
     " __d[__e + __i] = '\\0'; return __d; }\n"},
};

// #2469 — [basic.stc.dynamic.general]/2: the replaceable global
// allocation and deallocation functions are implicitly declared in global
// scope in every translation unit, `<new>` or not. Declared here (the forms
// without `std::align_val_t`, which a TU without `<new>` cannot name) for a
// TU that spells an `operator new` / `operator delete` (a call, a
// replacement, a class's own that forwards to `::operator new`) and does
// not include std/new, which declares all of them itself (`nothrow_t` is
// its mark). A call of one the program does not define is served by the
// executor (`callable_select::is_executor_served_allocation_fn`).
constexpr const char* kImplicitAllocationFunctions =
    "void* operator new(decltype(sizeof 0));\n"
    "void* operator new[](decltype(sizeof 0));\n"
    "void operator delete(void*) noexcept;\n"
    "void operator delete[](void*) noexcept;\n"
    "void operator delete(void*, decltype(sizeof 0)) noexcept;\n"
    "void operator delete[](void*, decltype(sizeof 0)) noexcept;\n";

// The definitions of every library builtin `tokens` names, or "" when
// it names none; and the implicit allocation-function declarations
// (#2469) when the TU needs them.
std::string library_builtin_prelude(const std::vector<Token>& tokens) {
    constexpr std::size_t kCount = std::size(kLibraryBuiltins);
    std::vector<bool> named(kCount, false);
    bool any = false;
    bool names_alloc_fn = false, has_std_new = false;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        const Token& t = tokens[k];
        if (t.kind == TokenKind::Keyword && k + 1 < tokens.size()
            && tokens[k + 1].kind == TokenKind::Keyword) {
            const auto* a = std::get_if<KeywordId>(&t.payload);
            const auto* b = std::get_if<KeywordId>(&tokens[k + 1].payload);
            if (a && b && *a == KeywordId::Operator
                && (*b == KeywordId::New || *b == KeywordId::Delete))
                names_alloc_fn = true;
            continue;
        }
        if (t.kind != TokenKind::Identifier) continue;
        if (const auto* id = std::get_if<std::string_view>(&t.payload);
            id && *id == "nothrow_t") {
            has_std_new = true;
            continue;
        }
        const auto* id = std::get_if<std::string_view>(&t.payload);
        if (!id || id->size() < 10 || id->substr(0, 10) != "__builtin_") continue;
        // `__builtin_nan("5")` is a constant (intrinsics.cpp), in `<limits>` and `<cmath>` as well.
        if (id->substr(10, 3) == "nan" && k + 2 < tokens.size() && tokens[k + 2].kind == TokenKind::StringLiteral)
            continue;
        for (std::size_t i = 0; i < kCount; ++i) {
            if (*id == kLibraryBuiltins[i].name) { named[i] = true; any = true; }
        }
    }
    std::string src;
    if (names_alloc_fn && !has_std_new) src = kImplicitAllocationFunctions;
    if (!any) return src;
    src += kLibraryBuiltinSupport;
    for (std::size_t i = 0; i < kCount; ++i)
        if (named[i]) src += kLibraryBuiltins[i].definition;
    return src;
}

#undef CPPLET_NAN
#undef CPPLET_BITSCAN
#undef CPPLET_BITSCAN_CTZ_CLZ
#undef CPPLET_BITSCAN_WIDTH

}  // namespace

Compiler::Compiler(std::string input_path,
                   std::string output_path,
                   VirtualFileSystem& file_system)
    : input_path_(std::move(input_path)),
      output_path_(std::move(output_path)),
      file_system_(file_system),
      target_(&target::default_target()) {}

int Compiler::run() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    std::string spliced_source;
    const std::vector<PreprocessingToken> tokens =
        tokenize_through_phase_3(source_file->contents, spliced_source,
                                 diagnostics_, input_path_, cpp_standard_);

    // TODO: phases 4-7 not yet implemented.
    // Rendered through the driver form directly rather than pushed into the
    // sink: this is the stub mode's status summary, printed ahead of the
    // phase 1-3 diagnostics it counts rather than after them.
    Diagnostics::emit_tool_error(
        std::cerr,
        input_path_ + " -> " + (output_path_.empty() ? "out.wasm" : output_path_) + " (read "
            + std::to_string(source_file->contents.size()) + " bytes, "
            + std::to_string(tokens.size())
            + " preprocessing tokens; pipeline incomplete)");
    diagnostics_.emit_to(std::cerr);
    return 1;
}

int Compiler::dump_pp_tokens() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    std::string spliced_source;
    const std::vector<PreprocessingToken> tokens =
        tokenize_through_phase_3(source_file->contents, spliced_source,
                                 diagnostics_, input_path_, cpp_standard_);

    bool any_invalid = false;
    for (const PreprocessingToken& token : tokens) {
        std::cout << pp_token_kind_name(token.kind) << ' ';
        write_escaped(std::cout, token.lexeme);
        std::cout << ' ' << token.location.line << ':' << token.location.column;
        if (token.at_line_start) std::cout << " start";
        if (token.has_leading_space) std::cout << " ws";
        std::cout << '\n';
        if (token.kind == PreprocessingTokenKind::Invalid) any_invalid = true;
    }
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

int Compiler::dump_preprocessed_tokens() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              *target_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> tokens = preprocessor.run();

    bool any_invalid = false;
    for (const PreprocessedToken& token : tokens) {
        std::cout << preprocessed_token_kind_name(token.kind) << ' ';
        write_escaped(std::cout, token.lexeme);
        std::cout << ' ' << token.location.line << ':' << token.location.column << '\n';
        if (token.kind == PreprocessedTokenKind::Invalid) any_invalid = true;
    }
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

namespace {

void print_preprocessed_tokens(const std::vector<PreprocessedToken>& tokens,
                               bool& any_invalid) {
    for (const PreprocessedToken& token : tokens) {
        std::cout << preprocessed_token_kind_name(token.kind) << ' ';
        write_escaped(std::cout, token.lexeme);
        std::cout << ' ' << token.location.line << ':' << token.location.column << '\n';
        if (token.kind == PreprocessedTokenKind::Invalid) any_invalid = true;
    }
}

}  // namespace

int Compiler::dump_escape_resolved_tokens() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              *target_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    bool any_invalid = false;
    print_preprocessed_tokens(resolved, any_invalid);
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

int Compiler::dump_concatenated_tokens() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              *target_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    bool any_invalid = false;
    print_preprocessed_tokens(concatenated, any_invalid);
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

namespace {

std::string_view token_kind_name(TokenKind kind) {
    switch (kind) {
        case TokenKind::Keyword:          return "Keyword";
        case TokenKind::Identifier:       return "Identifier";
        case TokenKind::IntegerLiteral:   return "IntegerLiteral";
        case TokenKind::FloatingLiteral:  return "FloatingLiteral";
        case TokenKind::CharacterLiteral: return "CharacterLiteral";
        case TokenKind::StringLiteral:    return "StringLiteral";
        case TokenKind::Punctuator:       return "Punctuator";
        case TokenKind::EndOfFile:        return "EndOfFile";
        case TokenKind::Invalid:          return "Invalid";
    }
    return "?";
}

std::string_view keyword_id_name(KeywordId id) {
    switch (id) {
        case KeywordId::Invalid:         return "Invalid";
        case KeywordId::Void:            return "Void";
        case KeywordId::Bool:            return "Bool";
        case KeywordId::Char:            return "Char";
        case KeywordId::Char8T:          return "Char8T";
        case KeywordId::Char16T:         return "Char16T";
        case KeywordId::Char32T:         return "Char32T";
        case KeywordId::WCharT:          return "WCharT";
        case KeywordId::Short:           return "Short";
        case KeywordId::Int:             return "Int";
        case KeywordId::Long:            return "Long";
        case KeywordId::Signed:          return "Signed";
        case KeywordId::Unsigned:        return "Unsigned";
        case KeywordId::Float:           return "Float";
        case KeywordId::Double:          return "Double";
        case KeywordId::Float16:         return "Float16";
        case KeywordId::Float32:         return "Float32";
        case KeywordId::Float64:         return "Float64";
        case KeywordId::Float128:        return "Float128";
        case KeywordId::BFloat16:        return "BFloat16";
        case KeywordId::GnuFloat128:     return "GnuFloat128";
        case KeywordId::Int128:          return "Int128";
        case KeywordId::Const:           return "Const";
        case KeywordId::Volatile:        return "Volatile";
        case KeywordId::Constexpr:       return "Constexpr";
        case KeywordId::Consteval:       return "Consteval";
        case KeywordId::Constinit:       return "Constinit";
        case KeywordId::Mutable:         return "Mutable";
        case KeywordId::Static:          return "Static";
        case KeywordId::Extern:          return "Extern";
        case KeywordId::ThreadLocal:     return "ThreadLocal";
        case KeywordId::Register:        return "Register";
        case KeywordId::Inline:          return "Inline";
        case KeywordId::Auto:            return "Auto";
        case KeywordId::Class:           return "Class";
        case KeywordId::Struct:          return "Struct";
        case KeywordId::Union:           return "Union";
        case KeywordId::Enum:            return "Enum";
        case KeywordId::Public:          return "Public";
        case KeywordId::Private:         return "Private";
        case KeywordId::Protected:       return "Protected";
        case KeywordId::Virtual:         return "Virtual";
        case KeywordId::Friend:          return "Friend";
        case KeywordId::Explicit:        return "Explicit";
        case KeywordId::If:              return "If";
        case KeywordId::Else:            return "Else";
        case KeywordId::Switch:          return "Switch";
        case KeywordId::Case:            return "Case";
        case KeywordId::Default:         return "Default";
        case KeywordId::For:             return "For";
        case KeywordId::While:           return "While";
        case KeywordId::Do:              return "Do";
        case KeywordId::Break:           return "Break";
        case KeywordId::Continue:        return "Continue";
        case KeywordId::Goto:            return "Goto";
        case KeywordId::Return:          return "Return";
        case KeywordId::New:             return "New";
        case KeywordId::Delete:          return "Delete";
        case KeywordId::Try:             return "Try";
        case KeywordId::Catch:           return "Catch";
        case KeywordId::Throw:           return "Throw";
        case KeywordId::Noexcept:        return "Noexcept";
        case KeywordId::StaticCast:      return "StaticCast";
        case KeywordId::DynamicCast:     return "DynamicCast";
        case KeywordId::ConstCast:       return "ConstCast";
        case KeywordId::ReinterpretCast: return "ReinterpretCast";
        case KeywordId::Sizeof:          return "Sizeof";
        case KeywordId::Alignof:         return "Alignof";
        case KeywordId::Alignas:         return "Alignas";
        case KeywordId::Typeid:          return "Typeid";
        case KeywordId::Decltype:        return "Decltype";
        case KeywordId::Typename:        return "Typename";
        case KeywordId::Template:        return "Template";
        case KeywordId::Namespace:       return "Namespace";
        case KeywordId::Using:           return "Using";
        case KeywordId::Typedef:         return "Typedef";
        case KeywordId::Operator:        return "Operator";
        case KeywordId::StaticAssert:    return "StaticAssert";
        case KeywordId::Asm:             return "Asm";
        case KeywordId::Concept:         return "Concept";
        case KeywordId::Requires:        return "Requires";
        case KeywordId::Export:          return "Export";
        case KeywordId::CoAwait:         return "CoAwait";
        case KeywordId::CoReturn:        return "CoReturn";
        case KeywordId::CoYield:         return "CoYield";
        case KeywordId::ContractAssert:  return "ContractAssert";
        case KeywordId::This:            return "This";
        case KeywordId::Nullptr:         return "Nullptr";
        case KeywordId::True:            return "True";
        case KeywordId::False:           return "False";
    }
    return "?";
}

std::string_view punctuator_id_name(PunctuatorId id) {
    switch (id) {
        case PunctuatorId::Invalid:          return "Invalid";
        case PunctuatorId::LeftBrace:        return "LeftBrace";
        case PunctuatorId::RightBrace:       return "RightBrace";
        case PunctuatorId::LeftBracket:      return "LeftBracket";
        case PunctuatorId::RightBracket:     return "RightBracket";
        case PunctuatorId::LeftParen:        return "LeftParen";
        case PunctuatorId::RightParen:       return "RightParen";
        case PunctuatorId::Semicolon:        return "Semicolon";
        case PunctuatorId::Comma:            return "Comma";
        case PunctuatorId::Colon:            return "Colon";
        case PunctuatorId::Question:         return "Question";
        case PunctuatorId::Dot:              return "Dot";
        case PunctuatorId::Ellipsis:         return "Ellipsis";
        case PunctuatorId::ScopeResolution:  return "ScopeResolution";
        case PunctuatorId::Arrow:            return "Arrow";
        case PunctuatorId::ArrowStar:        return "ArrowStar";
        case PunctuatorId::DotStar:          return "DotStar";
        case PunctuatorId::Plus:             return "Plus";
        case PunctuatorId::Minus:            return "Minus";
        case PunctuatorId::Star:             return "Star";
        case PunctuatorId::Slash:            return "Slash";
        case PunctuatorId::Percent:          return "Percent";
        case PunctuatorId::PlusPlus:         return "PlusPlus";
        case PunctuatorId::MinusMinus:       return "MinusMinus";
        case PunctuatorId::Assign:           return "Assign";
        case PunctuatorId::PlusAssign:       return "PlusAssign";
        case PunctuatorId::MinusAssign:      return "MinusAssign";
        case PunctuatorId::StarAssign:       return "StarAssign";
        case PunctuatorId::SlashAssign:      return "SlashAssign";
        case PunctuatorId::PercentAssign:    return "PercentAssign";
        case PunctuatorId::AmpAssign:        return "AmpAssign";
        case PunctuatorId::PipeAssign:       return "PipeAssign";
        case PunctuatorId::CaretAssign:      return "CaretAssign";
        case PunctuatorId::LeftShiftAssign:  return "LeftShiftAssign";
        case PunctuatorId::RightShiftAssign: return "RightShiftAssign";
        case PunctuatorId::Amp:              return "Amp";
        case PunctuatorId::Pipe:             return "Pipe";
        case PunctuatorId::Caret:            return "Caret";
        case PunctuatorId::Tilde:            return "Tilde";
        case PunctuatorId::LeftShift:        return "LeftShift";
        case PunctuatorId::RightShift:       return "RightShift";
        case PunctuatorId::Equal:            return "Equal";
        case PunctuatorId::NotEqual:         return "NotEqual";
        case PunctuatorId::Less:             return "Less";
        case PunctuatorId::Greater:          return "Greater";
        case PunctuatorId::LessEqual:        return "LessEqual";
        case PunctuatorId::GreaterEqual:     return "GreaterEqual";
        case PunctuatorId::Spaceship:        return "Spaceship";
        case PunctuatorId::LogicalNot:       return "LogicalNot";
        case PunctuatorId::LogicalAnd:       return "LogicalAnd";
        case PunctuatorId::LogicalOr:        return "LogicalOr";
        case PunctuatorId::CatEars:          return "CatEars";
        case PunctuatorId::LeftSplice:       return "LeftSplice";
        case PunctuatorId::RightSplice:      return "RightSplice";
        // Parser-internal, never on a lexed token.
        case PunctuatorId::LessOperator:     return "Less";
        case PunctuatorId::GreaterOperator:  return "Greater";
        case PunctuatorId::RightShiftOperator: return "RightShift";
    }
    return "?";
}

void print_token_payload(std::ostream& out, const Token& token) {
    std::visit([&out](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            // nothing
        } else if constexpr (std::is_same_v<T, KeywordId>) {
            out << ' ' << keyword_id_name(value);
        } else if constexpr (std::is_same_v<T, PunctuatorId>) {
            out << ' ' << punctuator_id_name(value);
        } else if constexpr (std::is_same_v<T, std::string_view>) {
            out << ' ';
            write_escaped(out, value);
        } else if constexpr (std::is_same_v<T, IntegerValue>) {
            out << ' ' << value.magnitude << " (";
            // The C++23 `z`/`uz` family names its own types regardless of the
            // unsigned bit position; print it that way for clarity.
            if (value.width == IntegerValue::Width::SizeT) {
                out << (value.is_unsigned ? "size_t" : "ptrdiff_t");
            } else {
                if (value.is_unsigned) out << "unsigned ";
                switch (value.width) {
                    case IntegerValue::Width::Int:      out << "int"; break;
                    case IntegerValue::Width::Long:     out << "long"; break;
                    case IntegerValue::Width::LongLong: out << "long long"; break;
                    case IntegerValue::Width::SizeT:    break;  // handled above
                }
            }
            out << ')';
            if (!value.ud_suffix.empty()) {
                out << " ud=" << value.ud_suffix;
            }
        } else if constexpr (std::is_same_v<T, FloatingValue>) {
            out << ' ' << text_format::general(value.value) << " (";
            switch (value.width) {
                case FloatingValue::Width::Double:     out << "double"; break;
                case FloatingValue::Width::Float:      out << "float"; break;
                case FloatingValue::Width::LongDouble: out << "long double"; break;
                case FloatingValue::Width::Float16:    out << "float16_t"; break;
                case FloatingValue::Width::Float32:    out << "float32_t"; break;
                case FloatingValue::Width::Float64:    out << "float64_t"; break;
                case FloatingValue::Width::Float128:   out << "float128_t"; break;
                case FloatingValue::Width::BFloat16:   out << "bfloat16_t"; break;
                case FloatingValue::Width::GnuFloat128: out << "__float128"; break;
            }
            out << ')';
            if (!value.ud_suffix.empty()) {
                out << " ud=" << value.ud_suffix;
            }
        } else if constexpr (std::is_same_v<T, LiteralContent>) {
            switch (value.prefix) {
                case LiteralPrefix::None:                          break;
                case LiteralPrefix::L:    out << " L";             break;
                case LiteralPrefix::u8:   out << " u8";            break;
                case LiteralPrefix::u:    out << " u";             break;
                case LiteralPrefix::U:    out << " U";             break;
            }
            out << ' ';
            write_escaped(out, value.content);
            if (!value.ud_suffix.empty()) {
                out << " ud=" << value.ud_suffix;
            }
        }
    }, token.payload);
}

}  // namespace

int Compiler::dump_tokens() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              *target_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    bool any_invalid = false;
    for (const Token& token : tokens) {
        std::cout << token_kind_name(token.kind);
        print_token_payload(std::cout, token);
        std::cout << ' ' << token.location.line << ':' << token.location.column << '\n';
        if (token.kind == TokenKind::Invalid) any_invalid = true;
    }
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

int Compiler::dump_ast() {
    auto source_file = read_input(file_system_, input_path_, diagnostics_);
    if (!source_file) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              *target_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_, target_->info);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, parser_options(step_trace.get(), diagnostics_, input_path_, max_parse_passes_));
    // Over-nested input (#298): the tree is deliberately unfinished and
    // `print_ast` is itself recursive — don't walk it.
    if (diagnostics_.has_fatal()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    print_ast(*root, std::cout);
    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

// The five methods below and `execute()` are thin selectors over the ONE
// canonical pipeline in `run_pipeline`. Each just names its stop point; all
// pass-ordering lives in `run_pipeline` so dumps can never again drift from
// `--execute` (issues #289/#445/#446). See docs/pipeline-inventory.md for
// the per-mode segment map this unification is built from.
int Compiler::dump_symbols()         { return run_pipeline(Stage::Symbols); }
int Compiler::dump_resolved_ast()    { return run_pipeline(Stage::ResolvedAst); }
int Compiler::dump_instantiations()  { return run_pipeline(Stage::Instantiations); }
int Compiler::dump_instance_symbols(){ return run_pipeline(Stage::InstanceSymbols); }
int Compiler::dump_tree_ir()         { return run_pipeline(Stage::TreeIr); }
int Compiler::dump_lir()             { return run_pipeline(Stage::Lir); }
int Compiler::emit_c()               { return run_pipeline(Stage::EmitC); }
int Compiler::execute()              { return run_pipeline(Stage::Execute); }

namespace {

// #1738 — the identity of every unnamed class / enum definition of one
// `--program` TU (`struct {`, `struct : B {`, `struct alignas(8) {`,
// `struct [[a]] {`, `enum {`, `enum : char {`), keyed by the head
// keyword's index in the concatenated stream — `TokenLexer::run` maps it
// one-to-one onto the parser's tokens, and this is the last stage whose
// tokens still carry their spelling. The identity is WHAT THE
// DEFINITION EXPANDS TO: an FNV-1a hash of the post-preprocessing token
// spellings from the keyword through the matching `}` and on through
// its declarator list to the `;` that ends it. A header's unnamed tag
// expands to the same tokens in every TU that includes it (under any
// include path, spliced from the header cache or not) and so names ONE
// type there — it is one declaration, part of an enclosing class's ODR
// definition; a header whose tag is configured by a macro (`static
// struct { FIELD } VAR;`, `ANON(T, n)`) expands differently per TU and
// names two types, as two .cpp files' own unnamed tags do. The
// enclosing constructs' heads are folded in too (see `ctx`); the k-th
// repeat of one expansion in one context inside ONE TU (a macro expanded
// twice in one scope) gets `_k`: those are distinct types.
std::unordered_map<std::size_t, std::string> anon_tag_identities(
        const std::vector<PreprocessedToken>& toks) {
    using K = PreprocessedTokenKind;
    const std::size_t n = toks.size();
    auto punct = [&](std::size_t j, std::string_view a,
                     std::string_view b = {}) {
        return j < n && toks[j].kind == K::Punctuator
               && (toks[j].lexeme == a
                   || (!b.empty() && toks[j].lexeme == b));
    };
    auto opens = [&](std::size_t j) {
        return punct(j, "(") || punct(j, "[", "<:") || punct(j, "{", "<%");
    };
    auto closes = [&](std::size_t j) {
        return punct(j, ")") || punct(j, "]", ":>") || punct(j, "}", "%>");
    };
    // Index one past the balanced group opening at `j`, or `n`.
    auto skip_group = [&](std::size_t j) {
        std::size_t depth = 0;
        for (; j < n; ++j) {
            if (opens(j)) {
                ++depth;
            } else if (closes(j) && --depth == 0) {
                return j + 1;
            }
        }
        return n;
    };
    std::unordered_map<std::size_t, std::string> out;
    auto fold = [](std::uint64_t h, std::string_view text) {
        for (const unsigned char c : text) {
            h ^= c;
            h *= 1099511628211ull;
        }
        h ^= 0x1f;  // token separator: `a b` never hashes as `ab`
        return h * 1099511628211ull;
    };
    // The enclosing context: one hash per open `{`, folding its parent's
    // with the tokens of the construct it opens (`struct B`, `namespace
    // n`, `int f()` — back to the previous `;` / `{` / `}`). It is part
    // of the identity, so the same spelling in two contexts (`struct A {
    // struct { int x; } m; };` next to a header's `struct B { struct {
    // int x; } m; };`) is two identities, never an ordinal that depends
    // on what else the TU wrote before the header.
    std::vector<std::uint64_t> ctx{1469598103934665603ull};
    std::size_t head_start = 0;
    std::unordered_map<std::uint64_t, std::size_t> repeats;
    for (std::size_t i = 0; i + 1 < n; ++i) {
        const PreprocessedToken& t = toks[i];
        if (punct(i, "{", "<%")) {
            std::uint64_t c = ctx.back();
            for (std::size_t q = head_start; q < i; ++q) {
                c = fold(c, toks[q].lexeme);
            }
            ctx.push_back(fold(c, "{"));
            head_start = i + 1;
        } else if (punct(i, "}", "%>")) {
            if (ctx.size() > 1) ctx.pop_back();
            head_start = i + 1;
        } else if (punct(i, ";")) {
            head_start = i + 1;
        }
        if (t.kind != K::Identifier) continue;
        if (t.lexeme != "enum" && t.lexeme != "struct"
            && t.lexeme != "class" && t.lexeme != "union") {
            continue;
        }
        // The head: attribute-specifiers and `alignas(…)` may sit
        // between the key and the `{` / `:` of an unnamed tag.
        std::size_t j = i + 1;
        for (;;) {
            if (punct(j, "[", "<:") && punct(j + 1, "[", "<:")) {
                j = skip_group(j);
            } else if (j + 1 < n && toks[j].kind == K::Identifier
                       && (toks[j].lexeme == "alignas"
                           || toks[j].lexeme == "__attribute__")
                       && punct(j + 1, "(")) {
                j = skip_group(j + 1);
            } else {
                break;
            }
        }
        if (punct(j, ":")) {
            // A base clause / enum-base: on to the body's `{`.
            while (j < n && !punct(j, "{", "<%") && !punct(j, ";")
                   && !closes(j)) {
                j = (punct(j, "(") || punct(j, "[", "<:")) ? skip_group(j)
                                                            : j + 1;
            }
        }
        if (!punct(j, "{", "<%")) continue;
        std::size_t end = skip_group(j);
        if (end >= n) continue;
        // The declarator list, to the `;` / enclosing close that ends it.
        while (end < n && !punct(end, ";") && !closes(end)) {
            end = opens(end) ? skip_group(end) : end + 1;
        }
        std::uint64_t h = ctx.back();
        for (std::size_t q = i; q < end; ++q) h = fold(h, toks[q].lexeme);
        std::string id = text_format::hex(h, 16);
        if (const std::size_t k = repeats[h]++; k != 0) {
            id += '_';
            id += std::to_string(k);
        }
        out.emplace(i, std::move(id));
    }
    return out;
}

}  // namespace

int Compiler::run_pipeline(Stage stop) {
    // #291 — a multi-input process runs one Compiler per input; the
    // instantiation module keeps process-lifetime mutable state that
    // would otherwise leak the previous compilation's counters and
    // AST pointers into this one.
    reset_instantiation_process_state();
    // #1212 — same reason, for the cyclic-member-alias store the
    // canonical engine fills: a `--program` run drives one pipeline per
    // TU and must not inherit the previous TU's reports.
    canonical::clear_member_alias_cycles();
    // c6f4b3 — and for deduce_expressions.cpp's call-through-object memo, whose
    // entries hold the previous compilation's AST / scope pointers.
    reset_deduce_process_state();
    // n1-r2 — and for the enumerator fold's per-EnumDecl list memo.
    semantics::reset_fold_constants_process_state();
    // #2723 — and for the unsatisfied-placeholder records drained after
    // the resolve fixpoint.
    reset_resolve_auto_process_state();
    // #1701 — the on-demand materialiser's cap is this run's flag.
    set_instantiation_depth_cap(max_instantiation_depth_);

    // Per-phase timing, opt-in via `CPPLET_PHASE_TIMING=1`. Now uniform
    // across every mode (previously only dump_tree_ir/execute); when the
    // env var is unset the cost is a single probe per pass.
    const bool dbg_timing = std::getenv("CPPLET_PHASE_TIMING") != nullptr;
    // The CB-200 per-round instantiation trace is opt-in via
    // `CPPLET_DBG_CHAIN=1` (it prints on every run, so it must stay off by
    // default: the golden protocol treats any combined stdout+stderr output
    // as failure). Non-convergence itself is NOT gated on the env var any
    // more — both fixpoints below now raise a real diagnostic (#446).
    const char* dbg_chain_env = std::getenv("CPPLET_DBG_CHAIN");
    const bool dbg_chain = dbg_chain_env && *dbg_chain_env == '1';
    using Clock = std::chrono::steady_clock;
    // Memory columns on the same line (2026-09-26, the memory milestone's
    // first instrument): `rss=` is the process's CURRENT resident set after
    // the pass, `peak=` the high-water mark so far (getrusage ru_maxrss —
    // bytes on macOS, KiB on Linux). A pass whose `rss` jump is not
    // matched by the next pass's drop is a pass that RETAINS; the peak
    // column names the pass where the whole run tops out.
    auto timed = [&](const char* name, auto&& fn) {
        // mem2 — the PASS boundary of the key hook's lifetime rule: a
        // reduced tree that no spelling released is not the next pass's.
        canonical::release_instance_lookup_pass();
        if (!dbg_timing) { fn(); return; }
        auto t0 = Clock::now();
        fn();
        auto t1 = Clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::fprintf(stderr, "[phase] %-46s %5lld ms  rss=%6.0f MB  peak=%6.0f MB  nodes=%llu\n",
                     name, (long long)ms, current_rss_mb(), peak_rss_mb(),
                     (unsigned long long)nodes_alive());
    };
    // `--dump-after=<pass>`: dump the AST right after the named pass and stop.
    auto want_stop = [&](const char* name) {
        return !dump_after_pass_.empty() && dump_after_pass_ == name;
    };

    NodePtr root;
    SymbolTable st(*target_);
    InstanceRegistry registry;
    // c6f4b — read-only view for the key hook's `decltype` reduction
    // (see `SymbolTable::instance_registry`). `st` is declared first
    // and so outlives `registry`; the guard clears the view before the
    // registry goes away.
    st.set_instance_registry(&registry);
    struct InstanceRegistryViewGuard {
        SymbolTable& st;
        ~InstanceRegistryViewGuard() { st.set_instance_registry(nullptr); }
    } instance_registry_view_guard{st};

    // C-5a (#1193) — the ONE environment datum the canonical engine's
    // instance-member alias leg needs (canonical_name.h):
    // `Head::member` -> the member's TYPE, reduced from the PRIMARY's
    // body with the head's arguments. Installed HERE, for the whole
    // pipeline, so every spelling contract and every key site sees the
    // same answer — a key spelled with the leg and one spelled without
    // it must never both exist (#1040). The registry is deliberately
    // NOT reachable from it: the reduction needs no instance, so the
    // engine gets no door through which it could request one.
    //
    // mem2 — the reduced trees are OWNED BY THE SCOPE, and they live for
    // the SPELLING that asked, not for the pipeline: the engine releases
    // a tree reduced inside a spelling when the outermost spelling entry
    // returns, and `timed` releases the rest (a `peel_alias_target`
    // asked outside any spelling) at every pass boundary. So no pointer
    // the engine hands out through these callbacks may be stored or
    // held across a pass (canonical_name.h, `InstanceLookupScope`).
    // Before mem2 `owned` here was pipeline-scoped and nothing was ever
    // popped: 2.45 M trees / 3.45 M nodes on src/compiler.cpp, 81 % of
    // every live AST node — each resolve_overloads round re-reduced the
    // same arguments and kept every answer.
    //
    // #1313 — the SECOND callback installed here, the alias-TEMPLATE
    // reduction, and it is installed for exactly the same reason: it
    // used to be carried per-contract by the CB-212 `PreSpellHook`,
    // which only the registry path passes, so
    // `initializer_list<remove_cv_t<const char>>` was FILED reduced
    // (`initializer_list<char>`) and every hook-less contract asked
    // for the verbatim spelling and missed it. `hook` is built once
    // and lives in the ctx, so the `std::function`'s captured
    // SymbolTable reference outlives every spelling.
    struct InstanceLookupCtx {
        SymbolTable* st;
        canonical::PreSpellHook hook;
    } instance_lookup_ctx{&st, alias_reduce_hook(st)};
    canonical::InstanceLookupScope instance_alias_lookup(
        [](void* ctx, const Node& qname) -> NodePtr {
            auto* c = static_cast<InstanceLookupCtx*>(ctx);
            // instantiate_members.cpp's member-alias reduction — the one the
            // three C-5 reducers each called for themselves. No
            // registry argument: it substitutes the primary's body and
            // materialises nothing.
            return reduce_member_alias_for_key(qname, *c->st);
        },
        [](void* ctx, const Node& arg) -> NodePtr {
            auto* c = static_cast<InstanceLookupCtx*>(ctx);
            return c->hook(arg);
        },
        &instance_lookup_ctx);
    // `enum { bytes = sizeof(S) };`: an enumerator is read through its
    // Declaration alone, so the compilation is at hand here.
    semantics::EnumeratorInitializerScope enumerator_initializers(st);
    // w12-r2 — [expr.cond]/4's SAME-type half for the value-category
    // classifier and the IR's lvalue conditional (value_category.h,
    // `ternary_arms_provably_differ_in_type`).
    value_category::TernaryArmTypeOracleScope ternary_arm_type_oracle(
        [](void* ctx, const Node& ternary) -> bool {
            return ternary_arm_types_provably_differ(
                ternary, *static_cast<SymbolTable*>(ctx));
        },
        &st);

    auto finish_ast_dump = [&]() {
        print_ast(*root, std::cout);
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    };

    // Run one pass under timing; if it is the `--dump-after` target, dump the
    // AST and return from `run_pipeline` immediately.
    #define STEP(NAME, ...) \
        do { \
            clear_satisfaction_cache(); \
            timed((NAME), [&] { __VA_ARGS__; }); \
            if (want_stop((NAME))) return finish_ast_dump(); \
        } while (0)

    // ---- FRONT END: phases 1-7 + parse, once per TU --------------------------
    // The CHARACTER owners must outlive the whole pipeline: parser AST
    // nodes (`Node::text`, `ud_suffix`, literal content), the header token
    // cache's entries and the merged program tree hold `string_view`s into
    // them, so they stay in function scope, exactly as the six former
    // pipeline copies each kept them in method scope. They are the
    // Preprocessor (the spliced source buffers of the TU and of every
    // header it read, plus synthetic lexemes: stringizing, `##`,
    // `__LINE__`), the LiteralEscapeResolver (`resolved_storage_`: every
    // literal whose escapes it decoded) and the StringLiteralConcatenator
    // (`merged_storage_`: every adjacent-literal merge). `--program`
    // (#711) additionally keeps EVERY TU's owners alive together — the
    // program-arena rule from docs/build-system.md. Each TU gets a fresh
    // Preprocessor, so macros do not leak between TUs.
    //
    // The TOKEN VECTORS are NOT owners (mem4): a `PreprocessedToken` is a
    // kind, a view into the character owners above and a location by
    // value; a `Token` is the same with its payload decoded (views again,
    // or numbers). Each stage reads its input vector and produces a fresh
    // one, the parser copies every Token into a leaf Node before it rewrites
    // anything (`wrap_token_as_node`), and diagnostics copy locations by
    // value — so nothing holds an address INTO a vector once the next
    // stage has run. They are locals of the per-TU loop below and each is
    // released as soon as its consumer is done (`preprocessed` after the
    // resolver, `resolved` after the concatenator, `concatenated` after
    // the token lexer, `tokens` after the parse): keeping them for the
    // whole run cost ~20 MB per TU for nothing. The `--dump-*-tokens`
    // modes do not come through here (dump_pp_tokens … dump_tokens above
    // keep their own locals).
    struct TuFrontEnd {
        std::unique_ptr<Preprocessor> preprocessor;
        std::unique_ptr<LiteralEscapeResolver> resolver;
        std::unique_ptr<StringLiteralConcatenator> concatenator;
        // #2562 — the front end of the library-builtin definitions this
        // TU names (`library_builtin_prelude`); null when it names none.
        std::unique_ptr<Preprocessor> builtin_preprocessor;
        std::unique_ptr<LiteralEscapeResolver> builtin_resolver;
        std::unique_ptr<StringLiteralConcatenator> builtin_concatenator;
        NodePtr root;
    };
    std::vector<std::string> tu_paths;
    tu_paths.reserve(1 + program_inputs_.size());
    tu_paths.push_back(input_path_);
    tu_paths.insert(tu_paths.end(), program_inputs_.begin(),
                    program_inputs_.end());
    // #481 (`--diag-paths`): in a single-TU pipeline every diagnostic
    // position belongs to this input's preprocessed stream, so the sink
    // may attribute file-less locations to it wholesale. A merged
    // multi-TU tree has no such single answer — there the default stays
    // unset and only emitters that know their TU (the ProgramMerger
    // below) fill in a file. The sink applies this only under the flag.
    if (program_inputs_.empty())
        diagnostics_.set_default_file(input_path_);
    // L0 header token cache (docs/build-system.md "Header sharing"), opt-in
    // via CPPLET_HEADER_CACHE=1: ONE cache shared by every TU's
    // Preprocessor, so a header fingerprinted in TU 1 splices into TU 2
    // without being re-read. Declared alongside `tus` because its entries
    // hold string_views into the TU front ends' buffers — the same
    // program-arena lifetime rule that already governs everything here.
    const char* header_cache_env = std::getenv("CPPLET_HEADER_CACHE");
    std::unique_ptr<HeaderTokenCache> header_cache;
    if (header_cache_env != nullptr && *header_cache_env == '1')
        header_cache = std::make_unique<HeaderTokenCache>();
    // ---- LINK (--program, #711), STREAMED into the front end (mem3) -------
    // "Linking" is an in-process symbol merge: the TU roots' children are
    // concatenated in argv order, so scope build and every validator see
    // ONE program, and `stamp_tu_order` below gives the merged tree a
    // single document order (= global-init order). `ProgramMerger` dedups
    // header-shared entities across TUs on the way in — a token-identical
    // repeat of an already-merged definition is dropped, a differing one
    // is a real ODR `redefinition` diagnostic (see merge_program.h for
    // the full contract). Single-TU runs take their root as-is, merger
    // untouched.
    //
    // Each TU is linked AS SOON AS IT IS PARSED — stamp, observe, merge —
    // and its (now empty) tree released before the next TU is read. The
    // merge drops the header-shared subtrees an earlier TU already
    // contributed, which is the bulk of every tree, so the process holds
    // the merged root plus ONE TU's parse instead of every TU's parse at
    // once (the whole-program peak: ~105 MB per TU, 198 TUs). The
    // streaming is exact, not approximate: `merge_into(TU i)` decides a
    // drop from the key's FIRST observing TU, which is fixed once TUs
    // 0..i are observed, and the ODR verdict reads only the records, so
    // it still runs once over the whole picture after the last TU (#800 —
    // argv-order-independent, one diagnostic per conflicting key). The
    // TU's CHARACTER owners (the Preprocessor buffers, the resolver's and the concatenator's storage) stay alive — the token vectors are freed after their consumers (mem4): the merged nodes hold
    // `string_view`s into them.
    const bool linking = tu_paths.size() > 1;
    const auto tokens_of = [&](TuFrontEnd& tu, VirtualFileSystem::File file, const std::string& path,
                               Diagnostics& diagnostics, std::unordered_map<std::size_t, std::string>* anon_ids) {
        tu.preprocessor = std::make_unique<Preprocessor>(
            file_system_, diagnostics, *target_, std::move(file.path),
            std::move(file.contents), cpp_standard_, header_cache.get());
        // Each token vector is a local released right after its one
        // consumer (see the TuFrontEnd comment: they hold views into the
        // owners above, nothing holds a view into them).
        std::vector<PreprocessedToken> preprocessed = tu.preprocessor->run();
        tu.resolver = std::make_unique<LiteralEscapeResolver>(diagnostics, path, target_->info);
        std::vector<PreprocessedToken> resolved = tu.resolver->run(preprocessed);
        std::vector<PreprocessedToken>().swap(preprocessed);
        tu.concatenator = std::make_unique<StringLiteralConcatenator>(diagnostics, path, target_->info);
        std::vector<PreprocessedToken> concatenated = tu.concatenator->run(resolved);
        std::vector<PreprocessedToken>().swap(resolved);
        if (anon_ids) *anon_ids = anon_tag_identities(concatenated);
        TokenLexer token_lexer(diagnostics, path);
        return token_lexer.run(concatenated);
    };
    semantics::ProgramMerger merger(diagnostics_);
    std::vector<std::unique_ptr<TuFrontEnd>> tus;
    for (std::size_t tu_i = 0; tu_i < tu_paths.size(); ++tu_i) {
        const std::string& path = tu_paths[tu_i];
        auto source_file = read_input(file_system_, path, diagnostics_);
        if (!source_file) {
            diagnostics_.emit_to(std::cerr);
            return 1;
        }
        auto tu = std::make_unique<TuFrontEnd>();
        std::unordered_map<std::size_t, std::string> anon_ids;
        std::vector<Token> tokens =
            tokens_of(*tu, std::move(*source_file), path, diagnostics_, linking ? &anon_ids : nullptr);
        StepTraceFile step_trace(path);
        // Hand-rolled STEP: the macro's `--dump-after` path prints the
        // merged `root`, which doesn't exist yet — dump this TU's tree
        // instead (in program mode that means the first TU, then stop).
        timed("parse_tokens_spike", [&] {
            ParserOptions popts = parser_options(
                step_trace.get(), diagnostics_, path, max_parse_passes_);
            if (linking) popts.anon_tag_identity = &anon_ids;
            tu->root = parse_tokens_spike(tokens, popts);
        });
        // #2562 — the library builtins this TU names, defined in front of
        // its first declaration. Parsed on their own (the TU's token
        // indices key `anon_ids`), at line 0: before every line of the TU.
        if (std::string prelude = library_builtin_prelude(tokens);
            !prelude.empty() && tu->root) {
            const std::string bpath = "<cpplet-library-builtins>";
            tu->builtin_preprocessor = std::make_unique<Preprocessor>(
                file_system_, diagnostics_, *target_, bpath,
                std::move(prelude), cpp_standard_, nullptr);
            std::vector<Token> btokens;
            {
                std::vector<PreprocessedToken> pp =
                    tu->builtin_preprocessor->run();
                tu->builtin_resolver = std::make_unique<LiteralEscapeResolver>(
                    diagnostics_, bpath, target_->info);
                std::vector<PreprocessedToken> res =
                    tu->builtin_resolver->run(pp);
                tu->builtin_concatenator =
                    std::make_unique<StringLiteralConcatenator>(
                        diagnostics_, bpath, target_->info);
                std::vector<PreprocessedToken> cat =
                    tu->builtin_concatenator->run(res);
                TokenLexer blexer(diagnostics_, bpath);
                btokens = blexer.run(cat);
            }
            for (Token& t : btokens) t.location = SourceLocation{0, 0, 0};
            NodePtr broot = parse_tokens_spike(
                btokens, parser_options(nullptr, diagnostics_, bpath,
                                        max_parse_passes_));
            if (broot) {
                auto& kids = tu->root->children;
                kids.insert(kids.begin(),
                            std::make_move_iterator(broot->children.begin()),
                            std::make_move_iterator(broot->children.end()));
            }
        }
        // Every Token is now a leaf Node's copy; the vector is dead.
        std::vector<Token>().swap(tokens);
        if (want_stop("parse_tokens_spike")) {
            print_ast(*tu->root, std::cout);
            diagnostics_.emit_to(std::cerr);
            return diagnostics_.has_errors() ? 1 : 0;
        }
        // Over-nested input (#298). Every pass below this line recurses on
        // the native stack, so the only safe move is to stop here.
        if (diagnostics_.has_fatal()) {
            diagnostics_.emit_to(std::cerr);
            return 1;
        }
        if (linking) {
            // #798: stamp TU identity BEFORE the concatenation, while the
            // tree is still separable. Once the children are one Root, the
            // stamp is the only thing that still says "this declaration was
            // written in TU 3" — which is what TU-local visibility (unnamed
            // namespaces, file-scope `static`, namespace aliases) is keyed
            // off in scope_builder / lookup. Single-TU runs skip this
            // entirely and keep `tu_index == 0` everywhere, so every
            // TU-locality check there stands down by construction.
            timed("stamp_tu_index", [&] {
                stamp_tu_index(*tu->root,
                               static_cast<std::uint32_t>(tu_i + 1));
            });
            timed("merger_observe", [&] { merger.observe(*tu->root, path); });
        }
        if (tu_i == 0) {
            // TU 0's tree IS the program root; it is never merged into
            // itself.
            root = std::move(tu->root);
        } else {
            timed("merger_merge_into",
                  [&] { merger.merge_into(*root, *tu->root); });
            // Every surviving child was MOVED into `root`; what is left is
            // the empty Root node (the dropped duplicates were freed by the
            // merge itself).
            tu->root.reset();
        }
        tus.push_back(std::move(tu));
    }

    // Cache effectiveness counters, opt-in separately from the cache
    // itself: the golden protocol asserts on combined stdout+stderr, so
    // the byte-identical flag-on suite runs must stay silent.
    if (header_cache != nullptr
        && std::getenv("CPPLET_HEADER_CACHE_STATS") != nullptr) {
        std::fprintf(stderr,
                     "[header-cache] hits=%zu misses=%zu spliced_tokens=%zu\n",
                     header_cache->hits, header_cache->misses,
                     header_cache->spliced_tokens);
    }

    // ---- LINK, the verdict: judge the whole picture at once (#800) --------
    // Every TU is observed and merged by now; the verdict reads only the
    // merger's records, never a tree.
    if (linking) {
        timed("merger_diagnose_conflicts",
              [&] { merger.diagnose_conflicts(); });
    }

    // ---- PRE: pre-scope desugars + scope build -------------------------------
    STEP("name_decltype_bases", name_decltype_bases(st, *root));
    // #682: freeze the TU's document order while the tree still IS the
    // parse tree. Two-phase lookup needs "declared before this point"
    // and `SourceLocation` can't answer that across `#include`s.
    STEP("stamp_tu_order", stamp_tu_order(*root));
    STEP("parser_rescue", semantics::parser_rescue(*root));
    // #2300 T5 — a soft-format (x87) literal's exact value, for its value
    // identity (template arguments): stamped once, with this target.
    STEP("stamp_float_literal_values",
         semantics::stamp_float_literal_values(*root, target_->info));
    STEP("name_types_of_constant_decltypes",
         semantics::name_types_of_constant_decltypes(*root, target_->info));
    STEP("name_unnamed_parameters", name_unnamed_parameters(st, *root));
    // `template <class T> T C<T>::f() { … }` — fold the out-of-line
    // definition back into the primary template's ClassBody so every
    // later phase sees an ordinary in-class member (see the header).
    STEP("merge_out_of_line_template_members",
         semantics::merge_out_of_line_template_members(*root));
    STEP("validate_requires_placement", validate_requires_placement(*root, diagnostics_));
    STEP("validate_fold_operands", validate_fold_operands(*root, diagnostics_));
    // #2723 — `C auto x = e;` / `C auto f()` deduce as `auto`; the
    // constraint rides on the `auto` node (abbreviated_templates.h).
    STEP("unconstrain_declared_placeholders", unconstrain_declared_placeholders(*root));
    STEP("replace_predefined_function_names", replace_predefined_function_names(st, *root));
    STEP("name_template_parameter_objects", name_template_parameter_objects(st, *root));
    STEP("lower_lambdas", lower_lambdas(st, *root));
    STEP("derive_comparison_ops", derive_comparison_ops(*root));
    STEP("abbreviate_function_templates", abbreviate_function_templates(st, *root));
    // #2977 — an out-of-line definition of an ABBREVIATED member
    // (`int X::f(auto k) { … }`) becomes a member template only now, so
    // the merge above (which needs the TemplateDecl) left it unbound.
    STEP("merge_out_of_line_template_members#abbreviated",
         semantics::merge_out_of_line_template_members(*root));
    STEP("fold_noexcept_operator", semantics::fold_noexcept_operator(*root, target_->info));
    STEP("desugar_range_for_loops", desugar_range_for_loops(st, *root));
    // #2300 T7d-1 — P2741: a non-literal static_assert message becomes
    // `__cpplet_static_assert_message(M.data(), M.size())`.
    STEP("desugar_static_assert_messages", desugar_static_assert_messages(*root));
    // C5 / P1306 — expand `template for (T e : { … }) body` into a Block of
    // N inner Blocks before scope-builder runs so the per-iteration local
    // decls register normally and the substituted body sees its literal
    // element value at fold time.
    STEP("expand_template_for", semantics::expand_template_for(*root));
    STEP("synth_coroutine_frames", synth_coroutine_frames(st, *root));
    // #1779 / #1759 — a multi-TU link registers every namespace-scope
    // name with the TU that declares it, so lookup from TU i never finds
    // a name only ANOTHER TU declares. Only the initial build of the
    // merged tree is tracked: what later passes synthesise is never
    // filtered.
    if (linking) {
        st.begin_tu_name_tracking(std::move(merger.shared_nodes),
                                  std::move(merger.dropped_names));
    }
    STEP("build_scopes", build_scopes(st, *root));
    st.end_tu_name_tracking();
    STEP("rewrite_array_range_fors", rewrite_array_range_fors(st, *root));
    STEP("bind_capture_types", bind_capture_types(st, *root));
    STEP("expand_structured_binding_packs", expand_structured_binding_packs(st, *root));
    STEP("desugar_tuple_like_bindings", desugar_tuple_like_bindings(st, *root));
    STEP("carry_out_of_line_default_args", carry_out_of_line_default_args(st));
    STEP("validate_target_float_kinds",
         semantics::validate_target_float_kinds(*root, diagnostics_, st.target_info()));
    STEP("validate_designated_inits", validate_designated_inits(st, diagnostics_, *root));
    STEP("validate_void_usage", validate_void_usage(st, diagnostics_, *root));
    STEP("validate_undeclared_names", validate_undeclared_names(st, diagnostics_, *root));
    STEP("validate_narrowing", validate_narrowing(st, diagnostics_, *root));
    STEP("validate_integer_literals", validate_integer_literals(st, diagnostics_, *root));
    STEP("validate_pointer_init", validate_pointer_init(st, diagnostics_, *root));
    STEP("validate_member_access", validate_member_access(st, diagnostics_, *root));
    STEP("validate_const_correctness", validate_const_correctness(st, diagnostics_, *root));
    STEP("validate_ambiguous_calls", validate_ambiguous_calls(st, diagnostics_, *root));
    STEP("validate_redefinitions", validate_redefinitions(st, diagnostics_, *root));
    STEP("validate_out_of_line_defs", validate_out_of_line_defs(st, diagnostics_, *root));
    STEP("validate_subscript_arity", validate_subscript_arity(st, diagnostics_, *root));
    STEP("validate_fallthrough", validate_fallthrough(st, diagnostics_, *root));
    STEP("validate_aggregate_init", validate_aggregate_init(st, diagnostics_, *root));
    STEP("validate_class_completeness", validate_class_completeness(st, diagnostics_, *root));

    // --dump-symbols: snapshot the symbol table after scope build. It runs an
    // early `resolve_coroutine_promise_types` (the CORO head) so coroutine
    // promise types show up, then dumps — it never runs the resolve /
    // instantiate machinery. (Intentional early stop; see inventory.)
    if (stop == Stage::Symbols) {
        STEP("resolve_coroutine_promise_types", resolve_coroutine_promise_types(st, *root, diagnostics_));
        st.dump(std::cout);
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    }

    // ---- GATE 1 (#299): stop before PRELUDE if the front end rejected the TU.
    // Everything below re-walks the tree recursively (resolve, instantiate,
    // lowering, and finally the interpreter). Running those passes over an AST
    // the validators already called ill-formed buys nothing: the extra
    // diagnostics they produce are cascades of the first error, and the walks
    // themselves are the malformed-input crash surface the audit flagged. The
    // thirteen `validate_*` passes above all ran, so this gate never costs a
    // diagnostic that a later validator would have found — only later-PHASE
    // noise. Dump stages that stop above (--dump-ast, --dump-symbols) keep
    // printing their snapshot: they are debugging tools, and their whole job
    // is to show what the broken tree looks like.
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    // ---- PRELUDE: ambiguity + dependent-name + reflection/splice folding ----
    STEP("resolve_ambiguous", resolve_ambiguous(st, *root));
    STEP("validate_resolved_call_arity", validate_resolved_call_arity(st, diagnostics_, *root));
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    STEP("mark_dependent_names", mark_dependent_names(st, *root));
    STEP("name_anonymous_unions", name_anonymous_unions(st, *root));
    STEP("name_inherited_classes", name_inherited_classes(st, *root));
    STEP("validate_dependent_base_names", validate_dependent_base_names(st, diagnostics_, *root));
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    STEP("settle_operators_of_enumerations", semantics::settle_operators_of_enumerations(*root, st));
    STEP("type_listed_enumerators", type_listed_enumerators(st, *root));
    // #2599 — `int t[] = {1, 2};` is an `int[2]` to every reader from
    // here on.
    STEP("complete_array_bounds", complete_array_bounds(st, *root));
    // `fold_reflection_operator` runs before `fold_intrinsics` so that `^^X`
    // operand NameRefs (already resolved by `mark_dependent_names`) propagate
    // to the wrapping `ReflectionExpr.resolved_decl` BEFORE the metafunction
    // folder reads it (`identifier_of(^^Foo)` needs the pinned Declaration).
    STEP("fold_reflection_operator", semantics::fold_reflection_operator(*root, st));
    STEP("fold_splicer", semantics::fold_splicer(*root, st));
    // Splicer rewrites can introduce new `QualifiedName(NameRef, …)` shapes
    // and bare NameRefs that previously sat behind a `SpliceExpr` shell —
    // re-mark so those names get `resolved_decl` pinned (idempotent).
    STEP("mark_dependent_names#splice", mark_dependent_names(st, *root));
    // C++26 reflection Tier 13 — `define_aggregate` recognised
    // pre-`fold_intrinsics`; if anything fired, re-run dependent-name
    // resolution so references to synth'd members can bind.
    {
        bool any_completed = false;
        STEP("complete_aggregates", any_completed = semantics::complete_aggregates(st, *root));
        if (any_completed)
            STEP("mark_dependent_names#aggregates", mark_dependent_names(st, *root));
    }
    // `noexcept(condition)` that names an entity (`N > 0`, `K::value`, a
    // constexpr call): decided now that the names are pinned, then every
    // `noexcept(e)` operator that waited on one is folded
    // (fold_constants.h, pass 2 of the noexcept fold).
    STEP("stamp_exception_specs", semantics::stamp_exception_specs(*root, st));
    STEP("validate_noexcept_conditions",
         semantics::validate_noexcept_conditions(*root, diagnostics_, st.target_info()));
    STEP("validate_selected_exception_specs",
         semantics::validate_selected_exception_specs(*root, diagnostics_, st));

    // ---- INST: variable-template + intrinsic fold, CTAD, instantiation ------
    // --dump-resolved-ast intentionally runs a REDUCED instantiation phase:
    // just `fold_intrinsics`, leaving explicit TemplateIds raw (tests that
    // need full instantiation use --dump-instantiations). Every other mode
    // runs the full block. The post-instantiate mark/fold only matters for
    // lowering/execution, so the dump-only instantiation snapshots
    // (--dump-instantiations / --dump-instance-symbols) skip it.
    const bool reduced_inst  = (stop == Stage::ResolvedAst);
    const bool full_pipeline = (stop >= Stage::TreeIr);
    if (!full_pipeline) registry.stop_waiting_for_verdicts();   // no later round reads them
    if (reduced_inst) {
        STEP("fold_intrinsics", semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_));
    } else {
        // Inline-expand variable templates (`is_class_v<T>` →
        // `is_class<T>::value`) BEFORE `fold_intrinsics` so intrinsic calls
        // in the var-template body (`__is_class(T)`) — and the class-template
        // refs the substitution creates — flow through the same fold/inst
        // passes as hand-written code.
        // `Tmpl<Concrete>::alias` in template-arg position must reduce to
        // the underlying type BEFORE the var-template fold below matches
        // specializations against the arg nodes — the symbolic form always
        // fell through to the primary (#494).
        // Before any two types are compared: `C<n>` is `C<3>` with `std::integral_constant<int, 3> n;`.
        STEP("convert_objects_to_constants", convert_objects_to_constants(st, registry, diagnostics_, *root));
        STEP("fold_concept_id_args", semantics::fold_concept_id_args(*root, st));
        STEP("reduce_member_alias_args", reduce_member_alias_args(*root, st));
        STEP("validate_volatile_template_args", semantics::validate_volatile_template_args(*root, diagnostics_, st.target_info()));
        // A fold may free the root of a requires-clause; no re-bind is
        // needed after it, because `Declaration::associated_constraints()` reads
        // the root out of its clause on every call (CB-213, which this
        // spot used to answer with a `rebind_constraint_exprs` pass that
        // missed every non-template constrained member).
        STEP("fold_variable_templates", semantics::fold_variable_templates(*root, &st));
        STEP("fold_intrinsics", semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_));
        // C5 second pass — `template for (auto m : nonstatic_data_members_of(
        // ^^Cls))` shapes only become recognisable after `fold_intrinsics`
        // turns the metafunction into an InitList of synth reflections.
        STEP("expand_template_for#pass2", semantics::expand_template_for(*root));
        STEP("expand_template_for_tuple_like", semantics::expand_template_for_tuple_like(st, *root));
        STEP("mark_dependent_names#tfor", mark_dependent_names(st, *root));
        STEP("apply_ctad", semantics::apply_ctad(st, *root));
        STEP("fold_intrinsics#tfor", semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_));
        STEP("fold_template_arg_constants", semantics::fold_template_arg_constants(*root, st));
        STEP("instantiate_all", instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_));
        // #3307 — an initializer whose type is a member of a class template
        // instance (`std::pair{make().get(), 2}`, a `co_await` on an awaiter
        // that is one) has that type only now: deduce what the first pass left,
        // as long as a deduced specialisation gives the next one its type.
        for (int round = 0; round < 8; ++round) {
            bool deduced = false;
            STEP("apply_ctad#post-instantiate", deduced = semantics::apply_ctad_with_instances(st, *root, registry));
            if (!deduced) break;
            STEP("instantiate_all#post-ctad", instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_));
        }
        if (full_pipeline) {
            // Re-fold intrinsics on the instance bodies — pre-instantiate
            // bails on dependent args; after substitution `__is_integral(T)`
            // becomes `__is_integral(char)` and folds. `_with_instances` is
            // essential: instance bodies reference other instances by
            // canonical name, resolvable only once every instance has landed.
            STEP("mark_dependent_names#post-instantiate", mark_dependent_names_with_instances(st, *root, registry));
            // #2678 r4 — a structured binding whose source is typed only
            // now (a range-for over an instance's iterator, a call) is
            // decided tuple-like HERE, before the post-instantiate folds
            // read `decltype` of its names — exactly where the member-wise
            // typer used to answer it. The resolve fixpoint re-asks the
            // ones still undecidable.
            STEP("desugar_tuple_like_bindings#post-instantiate",
                 desugar_tuple_like_bindings_late_all(st, *root, registry));
            // Re-fold variable templates on the newly
            // materialised instance bodies (CB-197). Substituted bodies can
            // reveal fresh `Var<int>` TemplateIds the pre-instantiate fold
            // never saw; without this the picker can't see tag-typed args and
            // fails overload resolution (e.g. coroutine promise member-calls
            // left as Placeholders). This pass (with the constraint re-bind
            // that `associated_constraints()` made unnecessary) was historically only
            // in dump_tree_ir — see docs/pipeline-inventory.md divergence #6;
            // they are load-bearing, so the unified pipeline runs them in both
            // --dump-tree-ir and --execute.
            const ClassInstancesForLayout sizes(registry, diagnostics_);
            bool waiting = false;
            STEP("fold_variable_templates#post-instantiate", waiting = semantics::fold_variable_templates(*root, &st));
            // `requires requires { W<T>(); } constexpr bool v<T> = true;`: the requirement asks
            // for the class it creates, and `v<int>` has its value when that class is made.
            waiting |= refold_waiting_instances(st, registry, diagnostics_);
            for (int round = 0; waiting && round < 8 && has_object_call_requests(st); ++round) {
                STEP("drain_object_call_requests#folds", drain_object_call_requests(st, registry, diagnostics_));
                STEP("instantiate_all#folds", instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_));
                STEP("mark_dependent_names#folds", mark_dependent_names_with_instances(st, *root, registry));
                STEP("fold_variable_templates#folds", waiting = semantics::fold_variable_templates(*root, &st));
                waiting |= refold_waiting_instances(st, registry, diagnostics_);
            }
            STEP("fold_intrinsics#post-instantiate", semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_));
        }
        // `&st` enables the #876 concept-id fold — `if constexpr
        // (C<T>)` is not a constant expression, so without a symbol
        // table to evaluate the concept against, both arms survive
        // into the resolve chain and lowering.
        STEP("evaluate_if_constexpr",
             semantics::evaluate_if_constexpr_with_instances(*root, registry,
                                                             st));
    }

    // ---- CHAIN: auto deduction + overload resolution (iterate to fixpoint) --
    // Each (resolve_overloads, resolve_auto) pair makes one hop along the
    // auto-deduction chain; the picker's bool return says whether it made
    // progress. `sync_closure_init_resolutions` mirrors the first pass's
    // capture-init pins onto hoisted closure fields. The loop runs until the
    // picker reports no progress; `max_overload_hops_` is a runaway backstop,
    // not a budget (#446 — it used to be a hard 3 and template-heavy std TUs
    // exceeded it, handing an under-resolved AST to the CB-200 loop below).
    STEP("resolve_auto_types#1", resolve_auto_types_with_instances(st, *root, registry));
    // #941 — a PLAIN capture of an `auto`-declared variable got the
    // `auto` ANCHOR spliced into its closure field back at
    // `bind_capture_types` (~140 passes ago), and nothing revisits a
    // field that has no initializer. Now that the outer declaration
    // has a type, bind the field — before the overload fixpoint, so
    // the closure body's member calls resolve on the first hop.
    STEP("resolve_capture_auto_types", resolve_capture_auto_types(st, *root));
    {
        // Hops 0-2 keep their historical STEP labels so `--dump-after=` and
        // CPPLET_PHASE_TIMING output stay stable; later hops get `#hopN`
        // labels (NOT `#chainN` — the CB-200 loop below already owns those).
        const char* ro_labels[3]   = {"resolve_overloads", "resolve_overloads#chain", "resolve_overloads#chain2"};
        const char* auto_labels[3] = {"resolve_auto_types#2", "resolve_auto_types#chain", "resolve_auto_types#chain2"};
        bool progress = false;
        int hop = 0;
        for (; hop < max_overload_hops_; ++hop) {
            const std::string ro_name =
                hop < 3 ? std::string(ro_labels[hop])
                        : "resolve_overloads#hop" + std::to_string(hop);
            const std::string auto_name =
                hop < 3 ? std::string(auto_labels[hop])
                        : "resolve_auto_types#hop" + std::to_string(hop);
            const std::string cap_name =
                "resolve_capture_auto_types#hop" + std::to_string(hop);
            // #2791 — the variable-template objects an instance body
            // declared since the last round join the tree before the
            // round reads it.
            semantics::drain_var_template_objects(*root, st);
            // The loop below ends with a walk over everything.
            const auto what = hop > 0 && full_pipeline ? ResolveScope::Unsettled : ResolveScope::Everything;
            STEP(ro_name.c_str(), progress = resolve_overloads(st, registry, diagnostics_, *root, what));
            // #1701 — a chain an instance BODY kept requesting was
            // refused for depth; every later pass would re-request it
            // and be refused again: stop here, loud. (A depth refusal
            // of `instantiate_all`'s own worklist is not this flag —
            // that chain ends by itself and the run goes on as before.)
            if (instantiation_depth_exceeded()) {
                diagnostics_.emit_to(std::cerr);
                return 1;
            }
            // The mirror runs after the FIRST resolve pass whether or
            // not that pass pinned anything new: the capture inits it
            // copies were pinned by the pre-loop passes, so a program
            // whose hop 0 makes no progress (an init-capture lambda
            // that is never called, `auto l = [v = a + 10]{ return v; };`)
            // still needs its closure field typed — breaking first left
            // the field `auto`, its init unpinned and `operator()`'s
            // `auto` return undeducible (an untyped `return v`).
            if (hop == 0)
                STEP("sync_closure_init_resolutions", sync_closure_init_resolutions(st, *root));
            if (!progress) break;
            STEP(auto_name.c_str(), resolve_auto_types_with_instances(st, *root, registry));
            // #1283 C2 gap 4g — the pre-loop run above bailed on every
            // capture whose outer `auto` local is deduced only once
            // its initializer has been overload-resolved (`auto p =
            // std::make_unique<S>();`), and nothing revisited the
            // field: it kept the `auto` ANCHOR, lowered to
            // `(Field p (Reference ?))` and trapped. Re-run after each
            // auto hop; the pass is a no-op for a field already bound.
            STEP(cap_name.c_str(), resolve_capture_auto_types(st, *root));
        }
        if (hop == max_overload_hops_ && progress) {
            diagnostics_.error({},
                "overload resolution did not converge after "
                + std::to_string(max_overload_hops_)
                + " hops (--max-overload-hops); refusing to continue with an"
                  " unresolved AST");
            diagnostics_.emit_to(std::cerr);
            return 1;
        }
    }

    // The requests of the hops are served before the loop below counts its instances: each one served
    // inside it costs a whole round.
    STEP("drain_object_call_requests#hops", drain_object_call_requests(st, registry, diagnostics_));

    // ---- CB200: transitive residual instantiation loop (fixpoint) -----------
    // Full pipeline only. Iterate (instantiate, mark, fold, resolve_overloads,
    // resolve_auto) until no new instances AND no new callsite resolutions.
    if (full_pipeline) {
        int chain_round = 0;
        // #2845 — a round that ends with deferred requests PENDING
        // (a constraint's `decltype` class, a #1618 `operator()`) has a
        // reason to run again that the request itself carries: each key
        // is raised once, ever, and is filed one level deeper than the
        // instance whose body raised it (#1701), so a chain of NEW keys
        // — `f<N>`'s constraint needs `C<N>`, whose body calls `f<N-1>`
        // — climbs one level per round and stops LOUDLY at
        // `--max-instantiation-depth`. Such rounds extend the
        // `--max-resolve-rounds` backstop instead of spending it.
        int request_rounds = 0;
        DeclaredTypeSweepState decl_type_sweep;   // #1618
        for (; chain_round < max_resolve_rounds_ + request_rounds; ++chain_round) {
            registry.begin_round();
            const std::size_t entries_before = registry.entries().size();
            const std::string suffix = (chain_round > 0) ? std::to_string(chain_round + 1) : std::string();
            int inst_created = 0;
            // #1618 — the object-call inference arm's deferred
            // requests (a template `operator()` a concrete `decltype`
            // needs, overload_selection.cpp `defer_object_call_request`) are
            // filed here, at the round's head, through the one request
            // path; the instances they add keep the loop going, so the
            // round's resolve + auto passes deduce their returns.
            semantics::drain_var_template_objects(*root, st);   // #2791
            timed(("sweep_declared_type_object_calls#chain" + suffix).c_str(), [&] {
                const DecltypeAnswersKept one_question;
                sweep_declared_type_object_calls(st, *root, registry, decl_type_sweep);
            });
            timed(("drain_object_call_requests#chain" + suffix).c_str(), [&] {
                inst_created += drain_object_call_requests(st, registry, diagnostics_);
            });
            // `B b(id(4));`: the argument has a type since the last round.
            bool class_deduced = false;
            timed(("apply_ctad#chain" + suffix).c_str(), [&] {
                class_deduced = semantics::apply_ctad_with_instances(st, *root, registry);
            });
            timed(("instantiate_all#chain" + suffix).c_str(), [&] {
                const DecltypeAnswersKept one_question;
                inst_created += instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_);
            });
            if (dbg_chain)
                std::fprintf(stderr, "[DBG-CHAIN] round=%d inst_created=%d\n",
                             chain_round + 1, inst_created);
            timed(("mark_dependent_names#chain" + suffix).c_str(), [&] {
                const DecltypeAnswersKept one_question;
                mark_dependent_names_with_instances(st, *root, registry);
            });
            bool arguments_decided = false;   // the next round makes the classes they are for
            timed(("refold_waiting_instances#chain" + suffix).c_str(), [&] {
                refold_waiting_instances(st, registry, diagnostics_, &arguments_decided);
            });
            timed(("fold_intrinsics#chain" + suffix).c_str(), [&] {
                const DecltypeAnswersKept one_question;
                semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_);
            });
            // #772 — an instance born in THIS round still carries both
            // arms of every `if constexpr` in its body; `auto` return
            // deduction over `if constexpr (…) return sentinel; else
            // return iterator{…};` then sees two conflicting returns and
            // gives up, and every `auto x = r.end()` downstream stays
            // untyped. The one-shot `evaluate_if_constexpr` pass above
            // ran before this loop, so late instances never got it.
            timed(("evaluate_if_constexpr#chain" + suffix).c_str(), [&] {
                semantics::evaluate_if_constexpr_with_instances(*root, registry, st);
            });
            bool ro_progress = false;
            timed(("resolve_overloads#chain3" + suffix).c_str(), [&] {
                const DecltypeAnswersKept one_question;
                // The round that may be the last one asks everything again.
                const bool may_end = registry.entries().size() == entries_before && !class_deduced;
                ro_progress = resolve_overloads(st, registry, diagnostics_, *root,
                                                may_end ? ResolveScope::Everything : ResolveScope::Unsettled);
            });
            if (instantiation_depth_exceeded()) {   // #1701, as above
                diagnostics_.emit_to(std::cerr);
                return 1;
            }
            // #577 — RE-LANDED (2026-08-21): the first landing of this
            // term was non-convergent (night-7: 325/832 std failures
            // under libstdc++) and got reverted, but the real culprit
            // was the COUNTER, not the term: `resolve_auto_types*`
            // counted self-confirming deductions — `auto v = g();`
            // with g's own `auto` return still undeduced infers to
            // `auto`, the splice swapped `auto` for `auto`, and the
            // same ~158 template-body sites reported "progress" every
            // round forever. resolve_auto.cpp now rejects an inferred
            // type that still contains an auto anchor, which makes the
            // count monotone (a real deduction removes the anchor, so
            // a site can fire at most once per node), and the term is
            // convergent by construction. Without it the loop breaks
            // one round too early and truncates real deduction chains
            // (proven live: entries stabilise at round 2 while rounds
            // 2-3 still deduce 3+2 real sites).
            int auto_progress = 0;
            timed(("resolve_auto_types#chain3" + suffix).c_str(), [&] {
                auto_progress = resolve_auto_types_with_instances(st, *root, registry);
            });
            if (dbg_chain && auto_progress)
                std::fprintf(stderr, "[DBG-CHAIN] round=%d auto_deduced=%d\n",
                             chain_round + 1, auto_progress);
            // #1283 C2 gap 4g — same companion as in the hop loop
            // above: a capture of an `auto` local whose deduction only
            // lands in THIS round (an instance's body, a late
            // callsite) must still get its closure field bound, and
            // the field's binding may unblock a member call in the
            // closure body, so it is a progress term of the fixpoint.
            // Monotone by construction: a bind REMOVES the `auto`
            // anchor the pass looks for, so a field fires at most once.
            int cap_progress = 0;
            timed(("resolve_capture_auto_types#chain" + suffix).c_str(), [&] {
                cap_progress = resolve_capture_auto_types(st, *root);
            });
            const std::size_t entries_after = registry.entries().size();
            if (entries_after == entries_before && !ro_progress
                && !auto_progress && !cap_progress && !class_deduced && !arguments_decided
                && !has_object_call_requests(st)) {
                // Converged. An operator expression left untyped for a
                // user `operator@` the resolver never pinned is the
                // built-in operator: one more round types it so (see
                // `SymbolTable::operator_typing_deferred`) and resolves
                // the calls and deductions that read its type.
                if (!st.operator_pins_final() && st.operator_typing_deferred()
                    && chain_round + 1 < max_resolve_rounds_ + request_rounds) {
                    st.set_operator_pins_final(true);
                    continue;
                }
                // `if constexpr (requires { a.size(); }) return a.size(); else return a;` with a satisfied
                // requirement: the type is that of the one `return`, and what uses the call has one now.
                bool settled = false;
                timed(("settle_if_constexpr_of_undeduced_returns" + suffix).c_str(), [&] {
                    settled = semantics::settle_if_constexpr_of_undeduced_returns(registry, st);
                });
                if (settled || registry.stop_waiting_for_verdicts()) {
                    if (request_rounds < max_instantiation_depth_) ++request_rounds;
                    continue;
                }
                break;
            }
            if ((has_object_call_requests(st) || (entries_after != entries_before && some_classes_are_deferred()))
                && request_rounds < max_instantiation_depth_) {
                ++request_rounds;
            }
        }
        if (chain_round == max_resolve_rounds_ + request_rounds) {
            diagnostics_.error({},
                "residual instantiation/resolution loop did not converge after "
                + std::to_string(chain_round)
                + " rounds (--max-resolve-rounds); refusing to continue with an"
                  " unresolved AST");
            diagnostics_.emit_to(std::cerr);
            return 1;
        }
        // The fixpoint has converged, so an operator expression still
        // unpinned is the built-in operator: from here on its type is the
        // built-in reading, also where a user `operator@` looked viable
        // before the resolver judged it (deduce_operators.cpp `enum_operands_reading`).
        st.set_operator_pins_final(true);
        // #1394 — the resolve fixpoint has CONVERGED: the loop broke on
        // a round that created no instance, pinned no callsite and
        // deduced no `auto`, so the last `resolve_overloads` walk saw
        // the final tree. A call that walk found NO viable candidate
        // for will never acquire one — report it now instead of
        // letting the pin ordinary lookup gave it lower and run.
        // Errors land in the same sink as the validators and stop the
        // TU at GATE 2 below (#299).
        STEP("report_unviable_calls", report_unviable_calls(diagnostics_));
        STEP("report_unsatisfied_placeholders",
             report_unsatisfied_placeholders(diagnostics_));
    }

    // ---- CORO: coroutine promise resolution + lowering ----------------------
    STEP("resolve_coroutine_promise_types", resolve_coroutine_promise_types(st, *root, diagnostics_));
    STEP("lower_coroutines", lower_coroutines(st, *root, diagnostics_));
    STEP("resolve_auto_types#coro", resolve_auto_types_with_instances(st, *root, registry));

    // #1212 — the cyclic member aliases the canonical engine met while
    // spelling keys. `A<T>::x = typename B<T>::y` with `B<T>::y =
    // typename A<T>::x` is ill-formed ([temp.alias]; clang: "no type
    // named 'x' in 'A<int>'"), and before this drain cpplet cut the
    // expansion silently and RAN the program. The engine records
    // instead of reporting — it is a speller, it has no sink and must
    // not acquire one — so the pipeline turns each report into an
    // error here, one segment before GATE 2, which is what stops
    // lowering and execution (#299). Every dump stage below sees it
    // too, so `--dump-instantiations` on a cyclic TU exits 1.
    std::size_t cycles_told = 0;
    const auto tell_member_alias_cycles = [&] {
        const std::vector<canonical::MemberAliasCycleReport>& cycles = canonical::member_alias_cycles();
        for (; cycles_told < cycles.size(); ++cycles_told) {
            DiagnosticLocation loc;
            loc.line = static_cast<std::uint32_t>(cycles[cycles_told].line);
            loc.column = static_cast<std::uint32_t>(cycles[cycles_told].column);
            diagnostics_.error(loc, cycles[cycles_told].message);
        }
    };
    tell_member_alias_cycles();

    // Modes that stop after CORO with their own AST / symbol output.
    if (stop == Stage::ResolvedAst) {
        print_ast(*root, std::cout);
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    }
    if (stop == Stage::Instantiations) {
        print_ast(*root, std::cout);
        std::cout << '\n';
        print_instances(registry, std::cout);
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    }
    if (stop == Stage::InstanceSymbols) {
        st.dump(std::cout);
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    }

    // ---- GATE 2 (#299): stop before lowering if resolve/instantiate/CORO
    // rejected the TU. Same contract as GATE 1 one segment later: the three
    // dump stages that want to see a half-resolved tree have already returned
    // above, so only `--dump-tree-ir` and `--execute` reach here, and neither
    // has anything honest to say about an AST that failed semantic analysis.
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    // ---- FINAL: last mark/fold before lowering (tree_ir + execute) ----------
    // Overload resolution may have triggered lazy instantiations whose bodies
    // still carry `__is_integral(T)`-shaped calls that bailed pre-substitution.
    STEP("mark_dependent_names#final", mark_dependent_names(st, *root));
    {
        const ClassInstancesForLayout sizes(registry, diagnostics_);
        bool made_objects = false;
        STEP("fold_variable_ids_over_calls",
             made_objects = semantics::fold_variable_ids_over_calls(*root, registry, st));
        if (made_objects) {
            // `const auto& n = std::tuple_size_v<decltype(t)>;`: the class that the initializer names.
            STEP("instantiate_all#objects", instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_));
            STEP("mark_dependent_names#objects", mark_dependent_names_with_instances(st, *root, registry));
            STEP("resolve_overloads#objects", resolve_overloads(st, registry, diagnostics_, *root));
        }
    }
    STEP("fold_declared_sizes", semantics::fold_declared_sizes(*root, registry, st));
    STEP("fold_intrinsics#final", semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_, /*final_pass=*/true));
    // #876 — a SECOND `if constexpr` fold, here at the last possible
    // moment before lowering. The INST-segment call above cannot see
    // the instances that matter most: a function template called with
    // deduced arguments (`g(a)` for `template<class T> int g(const T&)`)
    // is materialised by the picker during `resolve_overloads`, i.e.
    // AFTER that call ran, so its body's `if constexpr` had never been
    // folded at all and BOTH arms were lowered. Running it here means
    // the tree the fold reads is byte-identical to the tree
    // `lower_to_ir` is about to read, so the arm this deletes is
    // exactly the arm the lowering would have discarded — the fold and
    // the lowerer share one evaluator (`evaluate_concept_id_to_bool`)
    // and now also one input.
    STEP("evaluate_if_constexpr#final",
         semantics::evaluate_if_constexpr_with_instances(*root, registry, st, /*final_pass=*/true));

    // #2182: auto reference deduction can reveal const qualification only
    // after PRE. Recheck the root's existing diagnostic ownership after the
    // final fold; eagerly materialized instance bodies are not root children.
    for (const auto& refusal : st.constraint_layout_refusals()) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(refusal.location.line);
        loc.column = static_cast<std::uint32_t>(refusal.location.column);
        loc.tu_index = refusal.tu_index;
        if (!diagnostics_.has_error_at(loc)) diagnostics_.error(loc, refusal.reason);
    }
    STEP("validate_array_initializers", validate_array_initializers(st, diagnostics_, *root));
    STEP("validate_member_types", validate_member_types(st, registry, diagnostics_, *root));
    tell_member_alias_cycles();   // those that the search for the class of a member type has met
    STEP("validate_enumerators", semantics::validate_enumerators(*root, registry, target_->info, diagnostics_));
    STEP("validate_placeholders", validate_placeholders(st, registry, diagnostics_, *root));
    STEP("validate_deduced_const_mutations",
         validate_deduced_const_mutations(st, diagnostics_, *root));
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }

    // ---- LOWER: AST → Tree IR → backend compile -----------------------------
    std::unique_ptr<ir::Module> module;
    timed("mark_superseded_pattern_closures", [&] { mark_superseded_pattern_closures(st, *root, registry); });
    semantics::drain_var_template_objects(*root, st);   // #2791
    timed("lower_to_ir", [&] { module = ir::lower_to_ir(*root, st, diagnostics_, registry, *target_, input_path_); });
    // C2 / P2900 — thread TU-level contract config into the module so the
    // tree-interp's `ContractCheck` handler picks the semantic + reports the
    // source path on violations.
    module->contracts_semantic = static_cast<int>(contracts_semantic_);
    module->source_file_path = input_path_;
    // #951 — hand the lowered module the argv-order path table so a
    // node's `tu_index` can be turned back into a file name. A
    // single-TU run stamps `tu_index == 0` everywhere and prints no
    // file regardless, so this is set unconditionally: the table is
    // the ANSWER, the stamp is the question.
    module->tu_paths = tu_paths;
    // The one interpreter, in its two roles: the constant evaluator of every
    // compilation, and under `--execute` the runner of the program.
    ir::CpsInterpBackend interpreter;
    // C++26 reflection — let the interpreter route runtime metafunction calls
    // back through the SymbolTable's reflection registry.
    interpreter.set_symbol_table(&st);
    ir::ConstantEvaluator& evaluator = interpreter;
    timed("load_module", [&] { evaluator.load(*module); });

    // Second wave: backend-aware NTTP fold (CallExpr in template args) AND
    // consteval enforcement (every consteval call must fold at compile time).
    // Either may rewrite the AST; if so, re-instantiate + re-lower.
    bool any_folded = false;
    // First: the passes below may remove a node that the lowering has written down.
    timed("fold_unread_constants_with_backend", [&] {
        any_folded = semantics::fold_unread_constants_with_backend(*root, registry, *module, evaluator);
    });
    timed("fold_template_arg_constants_with_backend", [&] {
        semantics::show_calls_behind_aliases(*root, registry, st);
        if (semantics::fold_template_arg_constants_with_backend(*root, st, *module, evaluator, diagnostics_)) any_folded = true;
        if (semantics::fold_instance_template_args_with_backend(registry, *module, evaluator))
            any_folded = true;
    });
    timed("compute_calls_left_to_the_backend", [&] {
        if (semantics::compute_calls_left_to_the_backend(*module, evaluator)) any_folded = true;
    });
    timed("enforce_consteval_calls", [&] {
        any_folded = semantics::enforce_consteval_calls(*root, st, *module, evaluator, diagnostics_) || any_folded;
    });
    timed("validate_constants_of_declarations", [&] {
        semantics::validate_constants_of_declarations(*root, *module, evaluator, diagnostics_);
    });
    timed("fold_enum_constants_with_backend", [&] {
        any_folded = semantics::fold_enum_constants_with_backend(
            *root, registry, *module, evaluator, diagnostics_) || any_folded;
    });
    // Again for what hangs on the values of the wave before: `char a[g(sizeof(S))]` where `S` has a member `char m[g(7)]`.
    for (int wave = 0; any_folded && wave < max_resolve_rounds_; ++wave) {
        // A call that has its function only now, `f(Kind<S<g(4)>>::value)`, can make one with requests of its own.
        for (int round = 0; round < max_resolve_rounds_; ++round) {
            timed("instantiate_all#2", [&] { instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_); });
            // `same<Is<f(4)>, Is<4>>` waited for the value of `f(4)`: its specialization is known now.
            timed("fold_variable_templates#2", [&] {
                const ClassInstancesForLayout sizes(registry, diagnostics_);
                (void)semantics::fold_variable_templates(*root, &st);
                (void)refold_waiting_instances(st, registry, diagnostics_);
            });
            semantics::drain_var_template_objects(*root, st);   // #2791
            // `Kind<S<f(4)>>::value`: the class is there now, and its member has a type.
            timed("mark_dependent_names#2", [&] { mark_dependent_names_with_instances(st, *root, registry); });
            // So did `__is_same(array<int, f(4)>, array<int, 4>)`.
            timed("fold_intrinsics#2", [&] { semantics::fold_intrinsics(*root, st, input_path_, &registry, &diagnostics_, /*final_pass=*/true); });
            timed("evaluate_if_constexpr#2", [&] { semantics::evaluate_if_constexpr_with_instances(*root, registry, st, /*final_pass=*/true); });
            timed("resolve_auto_types#3", [&] { resolve_auto_types_with_instances(st, *root, registry); });
            const std::size_t before_calls = registry.entries().size();
            timed("resolve_overloads#2", [&] { resolve_overloads(st, registry, diagnostics_, *root); });
            timed("resolve_auto_types#4", [&] { resolve_auto_types_with_instances(st, *root, registry); });
            if (registry.entries().size() == before_calls) break;
        }
        timed("mark_superseded_pattern_closures#2", [&] { mark_superseded_pattern_closures(st, *root, registry); });
        // #2791 — the objects the instances of this second wave named
        // (`resolve_overloads#2` files member-template instances too).
        semantics::drain_var_template_objects(*root, st);
        timed("lower_to_ir#2", [&] { module = ir::lower_to_ir(*root, st, diagnostics_, registry, *target_, input_path_); });
        // Re-lowering builds a FRESH Module, so the driver-side fields
        // have to be restamped before the interpreter sees it (#951).
        module->contracts_semantic = static_cast<int>(contracts_semantic_);
        module->source_file_path = input_path_;
        module->tu_paths = tu_paths;
        timed("load_module#2", [&] { evaluator.load(*module); });
        any_folded = semantics::fold_unread_constants_with_backend(*root, registry, *module, evaluator);
        if (semantics::compute_calls_left_to_the_backend(*module, evaluator)) any_folded = true;
    }

    semantics::record_immediate_calls_in_instances(*root, st, *module);

    // Direct concept values may first be queried by lowering, after the
    // pre-lowering refusal drain. Preserve the same explicit layout error.
    for (const auto& refusal : st.constraint_layout_refusals()) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(refusal.location.line);
        loc.column = static_cast<std::uint32_t>(refusal.location.column);
        loc.tu_index = refusal.tu_index;
        if (!diagnostics_.has_error_at(loc)) diagnostics_.error(loc, refusal.reason);
    }

    // [temp.inst]/3 (#1398) — the eager-instantiation boundary, applied
    // to the FINAL module: an instance member body cpplet materialised
    // eagerly and that nothing reachable can name leaves `functions`,
    // so neither the dump nor the interpreter sees a specialization a
    // conforming compiler never instantiated. AFTER the fold wave
    // above on purpose — `fold_template_arg_constants_with_backend` /
    // `enforce_consteval_calls` map an AST callee onto its
    // `ir::Function` by scanning `Module::functions`, and they may
    // re-lower the whole module — and BEFORE `evaluate_static_asserts`,
    // whose conditions are roots of the walk.
    timed("drop_unreferenced_instance_bodies",
          [&] { ir::drop_unreferenced_instance_bodies(*module); });
    ir::report_dynamic_constructions(*module);

    // #2300 T7d-2a review r2 — a class object stored into a non-class
    // slot (lower_byval.cpp `verify_class_into_scalar_stores`): always a
    // lowering bug, so always an error, knob or not — in a body of the
    // module that RUNS. AFTER the drop above: an eagerly materialised
    // instance body nothing reachable names (`vector<const Node*>::
    // vector<Node*>(Node*, Node*)`, a constructor-template probe whose
    // `construct(p, *first)` stores a `Node` into a `const Node*`) is
    // one a conforming compiler never instantiates.
    //
    // Before it, `long n = m;` with no conversion from `m`: the lowering says more
    // where a function comes near, "is explicit", and nothing where none does.
    const bool lowering_refused = diagnostics_.has_errors();
    timed("validate_scalar_conversions", [&] { validate_scalar_conversions(st, diagnostics_, *root); });
    bool body_error_reported = !lowering_refused && diagnostics_.has_errors();
    if (!body_error_reported
        && (!module->class_into_scalar_sites.empty() || !module->deferred_error_sites.empty())) {
        std::unordered_set<const ir::Function*> live;
        for (const auto& f : module->functions) live.insert(f.get());
        const auto report = [&](const std::vector<ir::Module::UntypedSite>& sites, bool unless_reported) {
            for (const auto& site : sites) {
                if (site.unless_reported != unless_reported || (site.fn && !live.count(site.fn))) continue;
                DiagnosticLocation loc;
                loc.line = site.line;
                loc.column = site.column;
                loc.tu_index = site.tu_index;
                const auto& said = diagnostics_.entries();
                if (unless_reported && std::any_of(said.begin(), said.end(), [&](const Diagnostic& d) {
                        return d.location.line == loc.line && d.location.tu_index == loc.tu_index; })) continue;
                diagnostics_.error(loc, site.text);
                body_error_reported = true;
            }
        };
        report(module->class_into_scalar_sites, false);
        report(module->deferred_error_sites, false);
        report(module->deferred_error_sites, true);
    }

    // CPPLET_UNTYPED_STRICT=1 (C6 arming knob, docs/design/
    // consolidation.md §5): the untyped census's NON-EXEMPT sites of the
    // FINAL module — the one that runs — become errors in the one sink,
    // so the gates below (static asserts / execute) exit 1 before the
    // program runs (the consteval fold wave above has already evaluated
    // calls — compile-time, not the program). Empty unless the
    // knob is set. Silent beside an error above: the operand is untyped
    // because its call was refused (the census's `after-error` rule).
    if (!body_error_reported) {
        for (const auto& site : module->strict_untyped_sites) {
            DiagnosticLocation loc;
            loc.line = site.line;
            loc.column = site.column;
            diagnostics_.error(loc, site.text);
        }
    }

    // The question of a failed `static_assert` in a class template's instance. The trees are read
    // again for it: the ones here have been worked on.
    std::vector<std::unique_ptr<TuFrontEnd>> read_again;
    std::unique_ptr<ir::NamedOnly> named_only;
    const auto only_named = [&](const Node& instance) {
        if (!named_only) {
            Diagnostics unheard;
            std::vector<NodePtr> written;
            for (const std::string& path : tu_paths) {
                auto source_file = read_input(file_system_, path, unheard);
                if (!source_file) return false;
                read_again.push_back(std::make_unique<TuFrontEnd>());
                const std::vector<Token> tokens =
                    tokens_of(*read_again.back(), std::move(*source_file), path, unheard, nullptr);
                written.push_back(parse_tokens_spike(
                    tokens, parser_options(nullptr, unheard, path, max_parse_passes_)));
            }
            if (unheard.has_errors()) return false;
            named_only = std::make_unique<ir::NamedOnly>(registry, *module, target_->info, std::move(written));
        }
        return named_only->holds(instance);
    };

    // --dump-tree-ir: run compile-time static asserts, then print the module.
    if (stop == Stage::TreeIr) {
        timed("evaluate_static_asserts", [&] { ir::evaluate_static_asserts(*module, evaluator, diagnostics_, only_named); });
        timed("check_constant_expressions", [&] { ir::check_constant_expressions(*module, evaluator, diagnostics_); });
        if (dbg_timing) node_census(*root, st, registry, instance_alias_lookup.owned());
        timed("dump_module", [&] { ir::dump_module(std::cout, *module); });
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    }

    // ---- GENERATE / RUN (--dump-lir, --emit-c, --execute) --------------------
    if (!module->entry) {
        diagnostics_.tool_error("no main() entry point to execute");
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    // Compile-time checks — abort the run if any static_assert fails.
    ir::evaluate_static_asserts(*module, evaluator, diagnostics_, only_named);
    ir::check_constant_expressions(*module, evaluator, diagnostics_);
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    // #843 — entry-point arity. [basic.start.main]/2 gives exactly two
    // portable forms, and the interpreter binds a missing parameter to
    // `default_value(type)`, so any other arity would have run with a
    // silently half-bound frame (argc = 0, argv = null). Reject it here
    // instead — including the `envp` third parameter, which is NOT
    // supported: the environment is the `std::getenv` surface's job
    // (std/cstdlib today, host-backed by #842), not a fourth thing to
    // marshal into the entry frame.
    const std::size_t entry_arity = module->entry->params.size();
    if (entry_arity != 0 && entry_arity != 2) {
        std::string msg =
            "main() declares " + std::to_string(entry_arity)
            + " parameter" + (entry_arity == 1 ? "" : "s")
            + "; only `int main()` and `int main(int argc, char** argv)`"
              " are supported";
        if (entry_arity >= 3)
            msg += " (the third `envp` parameter is not implemented — read"
                   " the environment through std::getenv instead)";
        diagnostics_.tool_error(msg);
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    if (stop == Stage::Lir || stop == Stage::EmitC) {
        std::vector<lir::Problem> problems;
        std::unique_ptr<lir::Module> program;
        timed("build_lir", [&] { program = lir::build(*module, evaluator, problems); });
        for (lir::Problem& p : problems) {
            // A line alone does not name the place in a program of many files.
            if (diagnostics_.paths_enabled() && !p.function.empty()) p.what += " (in '" + p.function + "')";
            if (p.line == 0) { diagnostics_.tool_error(p.what); continue; }
            DiagnosticLocation loc;
            loc.line = p.line;
            loc.column = p.column;
            diagnostics_.error(loc, p.what);
        }
        if (program && stop == Stage::Lir) {
            lir::dump(std::cout, *program);
        } else if (program) {
            CGenerator generator;
            std::ofstream file;
            std::ostream* out = &std::cout;
            if (!output_path_.empty()) {
                file.open(output_path_, std::ios::binary);
                out = &file;
            }
            std::string error;
            if (!generator.generate(*program, *out, error)) diagnostics_.tool_error(error);
            else if (!out->flush()) diagnostics_.tool_error("cannot write '" + output_path_ + "'");
        }
        diagnostics_.emit_to(std::cerr);
        return diagnostics_.has_errors() ? 1 : 0;
    }
    // argv[0] is this compilation's primary input path — the single-TU
    // input, or the first TU under `--program` — and argv[1..] the CLI tail
    // after `--`.
    std::vector<std::string> guest_argv;
    guest_argv.reserve(guest_args_.size() + 1);
    guest_argv.push_back(input_path_);
    for (const std::string& a : guest_args_) guest_argv.push_back(a);
    // `__cpplet_*` IO / filesystem intrinsics route through the host.
    DefaultRuntimeHost runtime_host;
    CGenerator generator;
    NativeRunner native(evaluator, generator, native_runtime_);
    ProgramRunner& runner = native_runtime_.empty() ? static_cast<ProgramRunner&>(interpreter) : native;
    const RunResult result = runner.run(*module, guest_argv, runtime_host);
    // #906 — however the run ended: "ran, then trapped" and "never ran" are
    // different verdicts. The `return 1`s above keep the default, which is
    // already `entered_main == false`: nothing ran there.
    execution_liveness_ = result.liveness;
    if (!result.failure.empty()) diagnostics_.tool_error(result.failure);
    diagnostics_.emit_to(std::cerr);
    return result.exit_code;

    #undef STEP
}
