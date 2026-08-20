#include "diagnostics/diagnostics.h"

#include <utility>

void Diagnostics::note(DiagnosticLocation location, std::string message) {
    push(DiagnosticSeverity::Note, std::move(location), std::move(message));
}

void Diagnostics::warning(DiagnosticLocation location, std::string message) {
    push(DiagnosticSeverity::Warning, std::move(location), std::move(message));
}

void Diagnostics::error(DiagnosticLocation location, std::string message) {
    push(DiagnosticSeverity::Error, std::move(location), std::move(message));
    ++error_count_;
}

void Diagnostics::fatal(DiagnosticLocation location, std::string message) {
    push(DiagnosticSeverity::Fatal, std::move(location), std::move(message));
    ++fatal_count_;
}

void Diagnostics::tool_error(std::string message) {
    push(DiagnosticSeverity::Error, DiagnosticLocation{}, std::move(message));
    entries_.back().tool_level = true;
    ++error_count_;
}

void Diagnostics::emit_tool_error(std::ostream& out, std::string_view message) {
    out << "cpplet: " << message << '\n';
}

void Diagnostics::push(DiagnosticSeverity severity,
                       DiagnosticLocation location,
                       std::string message) {
    Diagnostic entry;
    entry.severity = severity;
    entry.location = std::move(location);
    entry.message = std::move(message);
    entries_.push_back(std::move(entry));
}

std::string_view Diagnostics::severity_label(DiagnosticSeverity s) {
    switch (s) {
        case DiagnosticSeverity::Note:    return "note";
        case DiagnosticSeverity::Warning: return "warning";
        case DiagnosticSeverity::Error:   return "error";
        case DiagnosticSeverity::Fatal:   return "fatal error";
    }
    return "diagnostic";
}

// Whether some earlier pass already reported an error AT this exact
// source position. A later pass that would restate the same fact in its
// own words uses this to stay quiet: two passes can legitimately reach
// the same verdict about one construct — the PRE-segment arity validator
// and the lowering-time member picker both diagnose an arity-dead member
// call (#530) — and two messages about one call site read as two
// separate problems.
bool Diagnostics::has_error_at(const DiagnosticLocation& location) const {
    for (const Diagnostic& d : entries_) {
        if (d.severity != DiagnosticSeverity::Error
            && d.severity != DiagnosticSeverity::Fatal) {
            continue;
        }
        // A tool-level error carries no position; its empty location must
        // not answer "was there already an error here?" for a pass that
        // asks about a genuinely unknown location.
        if (d.tool_level) continue;
        if (d.location.file == location.file
            && d.location.line == location.line
            && d.location.column == location.column) {
            return true;
        }
    }
    return false;
}

void Diagnostics::emit_to(std::ostream& out) const {
    for (const Diagnostic& d : entries_) {
        if (d.tool_level) {
            emit_tool_error(out, d.message);
            continue;
        }
        if (!d.location.file.empty()) {
            out << d.location.file;
        } else if (paths_enabled_ && !default_file_.empty()
                   && d.location.line > 0) {
            out << default_file_;
        } else {
            out << "<unknown>";
        }
        if (d.location.line > 0) {
            out << ':' << d.location.line;
            if (d.location.column > 0) {
                out << ':' << d.location.column;
            }
        }
        out << ": " << severity_label(d.severity) << ": " << d.message << '\n';
    }
}
