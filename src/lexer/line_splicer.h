#pragma once

#include <string>
#include <string_view>

// Phase 2: line splicing. Each backslash immediately followed by a newline
// is deleted; the two physical lines become one logical line.
class LineSplicer {
public:
    explicit LineSplicer(std::string_view source);

    std::string run();

private:
    std::string_view source_;
};
