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
};

struct Diagnostic {
    DiagnosticSeverity severity = DiagnosticSeverity::Error;
    DiagnosticLocation location;
    std::string message;
};

class Diagnostics {
public:
    void note(DiagnosticLocation location, std::string message);
    void warning(DiagnosticLocation location, std::string message);
    void error(DiagnosticLocation location, std::string message);
    void fatal(DiagnosticLocation location, std::string message);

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
};
