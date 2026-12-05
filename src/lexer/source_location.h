#pragma once

#include <cstddef>
#include <cstdint>

// 32-bit fields: every AST node carries two of these and every IR node one,
// so the width is paid ~3 times per node of a template-heavy compile. A
// source buffer (one spliced file) past 4 GiB is not a supported input.
struct SourceLocation {
    std::uint32_t offset = 0;
    std::uint32_t line = 1;
    std::uint32_t column = 1;
};
