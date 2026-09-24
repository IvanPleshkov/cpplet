#pragma once

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

// Compiler diagnostics collected during a compilation. Each phase pushes
// notes/warnings/errors via the corresponding method; processing continues
// on errors so a single run reports as many problems as possible.
// `has_errors()` / `has_fatal()` let the driver decide the final exit code.
//
// Design notes:
//   - File path is stored as an owning `std::string` per diagnostic. The
//     overhead is negligible (we don't expect huge volumes) and it sidesteps
//     lifetime puzzles for synthesised location strings (`#line "fake.h"`,
//     command-line origins, etc.).
//   - Messages are similarly owning so callers can build them with whatever
//     formatter they prefer (snprintf, std::to_string, ostringstream).
//   - Emission format is `path:line:col: severity: message`, one diagnostic
//     per line, matching the Clang/GCC convention so existing tooling can
//     parse the output.
//   - Tool-level diagnostics (see `tool_error`) are the one exception: they
//     describe the run rather than a construct in a source file, so they
//     have no location and render as `cpplet: message`.
enum class DiagnosticSeverity {
    Note,     // informational, attached to a previous diagnostic
    Warning,  // does not fail the build
    Error,    // contributes to has_errors(); build fails but processing continues
    Fatal,    // contributes to has_fatal(); processing should stop ASAP
};

struct DiagnosticLocation {
    std::string file;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    // Which translation unit `line`/`column` count in under `--program`
    // (1-based, `NodePayload::tu_index`); 0 = single-TU run or an emitter
    // that does not know its TU. Never rendered and never compared by
    // `has_error_at` — its one reader is the untyped census's
    // `after-error` exemption (lower_byval.cpp `verify_typed_operands`),
    // which must not let an error in TU 1 exempt TU 2's sites.
    std::uint32_t tu_index = 0;
};

struct Diagnostic {
    DiagnosticSeverity severity = DiagnosticSeverity::Error;
    DiagnosticLocation location;
    std::string message;
    // Set by `Diagnostics::tool_error`: this diagnostic is about the run,
    // not about a position in a source file, so `location` is empty by
    // construction and emission uses the `cpplet: ` driver form.
    bool tool_level = false;
};

class Diagnostics {
public:
    void note(DiagnosticLocation location, std::string message);
    void warning(DiagnosticLocation location, std::string message);
    void error(DiagnosticLocation location, std::string message);
    void fatal(DiagnosticLocation location, std::string message);

    // A *tool-level* error: the run as a whole failed (input that cannot be
    // opened, no entry point to execute, a runtime error that escaped the
    // interpreter) rather than a construct in some source file being wrong,
    // so there is no position to point at. Counts as an Error — `has_errors()`
    // stays the single answer to "did this run fail" — and renders as
    // `cpplet: message`, the driver form Clang/GCC use for the same class of
    // message. Driver code should use this instead of writing to stderr on
    // its own, so one sink holds every reason a run failed (#301).
    void tool_error(std::string message);

    // The same rendering with no sink behind it, for the paths that run
    // before a Diagnostics object exists (command-line parsing) or after the
    // owning Compiler is gone (main()'s top-level catch). Living here is the
    // point: the `cpplet: ` prefix is spelled in exactly one place.
    static void emit_tool_error(std::ostream& out, std::string_view message);

    bool empty() const { return entries_.empty(); }
    std::size_t count() const { return entries_.size(); }
    std::size_t error_count() const { return error_count_; }
    std::size_t fatal_count() const { return fatal_count_; }

    // `has_errors()` is true if any Error or Fatal has been emitted; this is
    // what the driver should check to decide the exit code.
    bool has_errors() const { return error_count_ > 0 || fatal_count_ > 0; }
    // `has_fatal()` is the early-out signal: a phase should stop processing
    // the current file when this becomes true.
    bool has_fatal() const { return fatal_count_ > 0; }
    // True when an Error/Fatal was already reported at exactly this
    // position. A later pass that would only restate an earlier pass's
    // verdict about the same construct checks this and stays quiet.
    bool has_error_at(const DiagnosticLocation& location) const;

    // #481 slice: `--diag-paths` — render real input paths where a
    // diagnostic would otherwise print `<unknown>`. Opt-in because ~50
    // existing goldens pin the `<unknown>` spelling; flipping the default
    // is a future bless-wave. When enabled, a diagnostic whose location
    // has a position (line > 0) but no file falls back to `default_file_`
    // — the pipeline sets it to the input path for single-TU runs, where
    // every position belongs to that TU's preprocessed stream. Multi-TU
    // (`--program`) runs leave it unset (a merged-tree position is
    // ambiguous across TUs); there, emitters that know their TU set
    // `location.file` explicitly (the ProgramMerger ODR diagnostics do).
    // The fallback is applied at EMIT time, never stored, so
    // `has_error_at`'s empty-file position matching is unaffected.
    void set_paths_enabled(bool on) { paths_enabled_ = on; }
    bool paths_enabled() const { return paths_enabled_; }
    void set_default_file(std::string path) { default_file_ = std::move(path); }

    const std::vector<Diagnostic>& entries() const { return entries_; }

    // Render all accumulated diagnostics to `out` in source order.
    void emit_to(std::ostream& out) const;

    // Convenience: spelling for a severity ("error", "warning", ...).
    static std::string_view severity_label(DiagnosticSeverity s);

private:
    void push(DiagnosticSeverity severity,
              DiagnosticLocation location,
              std::string message);

    std::vector<Diagnostic> entries_;
    std::size_t error_count_ = 0;
    std::size_t fatal_count_ = 0;
    bool paths_enabled_ = false;
    std::string default_file_;
};
