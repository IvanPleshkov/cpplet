#pragma once

// printf-free text spellings for cpplet's own compile path (w83,
// driver-rung mechanism 17). Under self-interpretation cpplet's std/ is
// the guest library, and its C printf family is a deliberate `throw 0;`
// stub until the C-surface design (#603 / #1973) lands — so a key, a
// dump or a diagnostic spelled through `snprintf` kills the inner
// cpplet. Every helper here produces the SAME bytes as the printf
// format it replaces (named per helper), through <charconv> / <ostream>
// only. Debug traces under CPPLET_DBG_* knobs keep their fprintf.

#include <charconv>
#include <cstdint>
#include <sstream>
#include <string>

namespace text_format {

// `%0<width>llx` (`%0<width>llX` with `upper`) of `v`, appended to
// `out`. A value wider than `width` digits is spelled in full, as
// printf does.
inline void append_hex(std::string& out, std::uint64_t v, int width,
                       bool upper = false) {
    char buf[16];
    const std::to_chars_result r = std::to_chars(buf, buf + sizeof buf, v, 16);
    const int len = static_cast<int>(r.ptr - buf);
    for (int i = len; i < width; ++i) out += '0';
    for (int i = 0; i < len; ++i) {
        char c = buf[i];
        if (upper && c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
        out += c;
    }
}

inline std::string hex(std::uint64_t v, int width, bool upper = false) {
    std::string s;
    append_hex(s, v, width, upper);
    return s;
}

// `%g` of `v`: the default ostream floating format IS `%g` at precision
// 6 ([facet.num.put.virtuals] stage 1: floatfield unset -> `%g`), on a
// fresh stream so no caller's flags leak in.
inline std::string general(double v) {
    std::ostringstream os;
    os << v;
    return os.str();
}

}  // namespace text_format
