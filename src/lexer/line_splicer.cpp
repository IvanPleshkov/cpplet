#include "lexer/line_splicer.h"

LineSplicer::LineSplicer(std::string_view source) : source_(source) {}

std::string LineSplicer::run() {
    std::string out;
    out.reserve(source_.size());
    for (std::size_t i = 0; i < source_.size(); ++i) {
        if (source_[i] == '\\'
            && i + 1 < source_.size()
            && source_[i + 1] == '\n') {
            ++i;  // skip the newline; the backslash is dropped by not emitting it
        } else {
            out.push_back(source_[i]);
        }
    }
    return out;
}
