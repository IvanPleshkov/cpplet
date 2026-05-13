#include "lexer/named_character_table.h"

#include <cstddef>
#include <cstdint>

namespace named_character_table_detail {

extern const std::size_t kBlobSize;
extern const std::uint8_t kBlob[];

}  // namespace named_character_table_detail

namespace {

using named_character_table_detail::kBlob;
using named_character_table_detail::kBlobSize;

// Decode an unsigned LEB128-style varint starting at *pos; advance *pos.
std::uint32_t decode_varint(std::size_t& pos) {
    std::uint32_t value = 0;
    int shift = 0;
    while (pos < kBlobSize) {
        const std::uint8_t b = kBlob[pos++];
        value |= static_cast<std::uint32_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) break;
        shift += 7;
    }
    return value;
}

}  // namespace

std::optional<std::uint32_t> lookup_named_character(std::string_view name) {
    if (kBlobSize == 0) return std::nullopt;

    std::size_t node = 0;       // current node start offset
    std::size_t name_pos = 0;   // bytes consumed from `name`

    while (true) {
        if (node >= kBlobSize) return std::nullopt;
        const std::uint8_t header = kBlob[node];
        const bool accept = (header & 0x80) != 0;
        const std::size_t edge_count = header & 0x7F;

        std::size_t cursor = node + 1;
        std::uint32_t value = 0;
        if (accept) {
            value = static_cast<std::uint32_t>(kBlob[cursor])
                  | (static_cast<std::uint32_t>(kBlob[cursor + 1]) << 8)
                  | (static_cast<std::uint32_t>(kBlob[cursor + 2]) << 16);
            cursor += 3;
        }

        if (name_pos == name.size()) {
            return accept ? std::optional<std::uint32_t>{value} : std::nullopt;
        }

        // Scan edges, which are sorted lexicographically by label.
        const char first = name[name_pos];
        bool advanced = false;
        for (std::size_t e = 0; e < edge_count; ++e) {
            const std::size_t label_len = kBlob[cursor++];
            const std::uint8_t* label = &kBlob[cursor];
            cursor += label_len;
            const std::uint32_t delta = decode_varint(cursor);
            // `cursor` is now the byte just past the varint, which is the
            // reference point for the delta.

            const char label_first = static_cast<char>(label[0]);
            if (label_first != first) {
                if (label_first > first) return std::nullopt;
                continue;
            }
            if (name.size() - name_pos < label_len) return std::nullopt;
            bool matched = true;
            for (std::size_t k = 1; k < label_len; ++k) {
                if (name[name_pos + k] != static_cast<char>(label[k])) {
                    matched = false;
                    break;
                }
            }
            if (!matched) return std::nullopt;

            node = cursor + delta;
            name_pos += label_len;
            advanced = true;
            break;
        }
        if (!advanced) return std::nullopt;
    }
}
