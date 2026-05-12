#include "lexer/source_character_mapper.h"

SourceCharacterMapper::SourceCharacterMapper(std::string_view source)
    : source_(source) {}

std::string SourceCharacterMapper::run() {
    std::string_view input = source_;

    // Strip a leading UTF-8 BOM (EF BB BF) if present. The standard permits
    // implementations to accept and ignore it, and most editors emit it.
    if (input.size() >= 3
        && static_cast<unsigned char>(input[0]) == 0xef
        && static_cast<unsigned char>(input[1]) == 0xbb
        && static_cast<unsigned char>(input[2]) == 0xbf) {
        input.remove_prefix(3);
    }

    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '\r') {
            out.push_back('\n');
            if (i + 1 < input.size() && input[i + 1] == '\n') {
                ++i;  // collapse CRLF into a single LF
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}
