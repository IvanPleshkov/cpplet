#include "lexer/line_splicer.h"

namespace {

// If a raw-string-literal token begins at `pos` (optional encoding
// prefix + `R"delim( ... )delim"`), return its full byte length;
// otherwise 0. Phase-2 line splicing must NOT touch the content of a
// raw string literal ([lex.phases]/1.2) — a backslash-newline inside
// `R"(...)"` is part of the string's value, not a splice.
std::size_t raw_string_length_at(std::string_view s, std::size_t pos) {
    // Asked at every character of every source file.
    if (const char c = s[pos]; c != 'R' && c != 'u' && c != 'U' && c != 'L') return 0;
    // Optional encoding prefix immediately before `R"`. Longest first.
    static constexpr std::string_view kIntros[] = {
        "u8R\"", "uR\"", "UR\"", "LR\"", "R\"",
    };
    std::size_t intro = 0;
    for (std::string_view p : kIntros) {
        if (s.compare(pos, p.size(), p) == 0) { intro = p.size(); break; }
    }
    if (intro == 0) return 0;
    // The token must start at an identifier boundary, else the letters
    // are the tail of a longer identifier (`fooR"x"` is `fooR` + `"x"`).
    if (pos > 0) {
        const char prev = s[pos - 1];
        const bool ident = (prev >= 'a' && prev <= 'z')
            || (prev >= 'A' && prev <= 'Z')
            || (prev >= '0' && prev <= '9') || prev == '_';
        if (ident) return 0;
    }
    // d-char-sequence up to the opening `(` (≤16 chars, no whitespace /
    // `(` / `)` / backslash).
    std::size_t p = pos + intro;
    const std::size_t delim_start = p;
    while (p < s.size() && (p - delim_start) <= 16) {
        const char ch = s[p];
        if (ch == '(') break;
        if (ch == ')' || ch == '\\' || ch == ' '
            || ch == '\t' || ch == '\n') {
            return 0;   // malformed prefix — let the normal lexer report it
        }
        ++p;
    }
    if (p >= s.size() || s[p] != '(') return 0;
    const std::string_view delim = s.substr(delim_start, p - delim_start);
    ++p;  // past `(`
    // Closing sequence `)delim"`.
    std::string close = ")";
    close.append(delim);
    close.push_back('"');
    const std::size_t end = s.find(close, p);
    if (end == std::string_view::npos) return 0;   // unterminated
    return (end + close.size()) - pos;
}

}  // namespace

LineSplicer::LineSplicer(std::string_view source) : source_(source) {}

std::string LineSplicer::run() {
    std::string out;
    out.reserve(source_.size() + 1);

    std::size_t i = 0;
    while (i < source_.size()) {
        // A raw string literal is exempt from line splicing — copy it
        // (intro + content + close) verbatim.
        if (const std::size_t rl = raw_string_length_at(source_, i); rl > 0) {
            out.append(source_.data() + i, rl);
            i += rl;
            continue;
        }
        if (source_[i] == '\\') {
            // C++23 allows horizontal whitespace (space / tab) between the
            // backslash and the newline; older standards required them to be
            // immediately adjacent. We accept the lenient form.
            std::size_t j = i + 1;
            while (j < source_.size()
                   && (source_[j] == ' ' || source_[j] == '\t')) {
                ++j;
            }
            if (j < source_.size() && source_[j] == '\n') {
                // Splice: delete the backslash, the optional whitespace and
                // the newline. Skip past all three.
                i = j + 1;
                joints_.push_back(out.size());
                continue;
            }
        }
        out.push_back(source_[i]);
        ++i;
    }

    // C++23: a non-empty translation unit that does not end with a newline
    // gets one appended. Empty input stays empty.
    if (!out.empty() && out.back() != '\n') {
        out.push_back('\n');
    }

    return out;
}
