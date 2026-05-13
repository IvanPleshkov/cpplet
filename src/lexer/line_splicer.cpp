#include "lexer/line_splicer.h"

LineSplicer::LineSplicer(std::string_view source) : source_(source) {}

std::string LineSplicer::run() {
    std::string out;
    out.reserve(source_.size() + 1);

    std::size_t i = 0;
    while (i < source_.size()) {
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
