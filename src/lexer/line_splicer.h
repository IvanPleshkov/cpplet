#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// Phase 2: line splicing. Each backslash immediately followed by a newline
// is deleted; the two physical lines become one logical line.
class LineSplicer {
public:
    explicit LineSplicer(std::string_view source);

    std::string run();

    // The offsets in the result of `run` where a new physical line begins without a newline.
    const std::vector<std::size_t>& joints() const { return joints_; }

private:
    std::string_view source_;
    std::vector<std::size_t> joints_;
};
