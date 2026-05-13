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

void Diagnostics::emit_to(std::ostream& out) const {
    for (const Diagnostic& d : entries_) {
        if (!d.location.file.empty()) {
            out << d.location.file;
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
