#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

// Lookup table for C++23 named character escapes `\N{NAME}`.
//
// The data is a path-compressed trie (radix-trie) of ~5500 curated Unicode
// names embedded as a constexpr byte blob in named_character_table_data.cpp.
// We can't ship all 40K+ official names (too large) so the curated subset
// covers commonly hand-typed characters: ASCII control aliases, Latin
// diacritics, Greek, Cyrillic, Math operators, Currency, Arrows, Punctuation,
// Box drawing, and a small set of emoji. Names that aren't in the table
// produce U+FFFD (matching the behaviour of `\u{...}` for unknown code points).
//
// Binary format (see tools/unicode/generate_named_chars.py for the writer):
//
//   Root node sits at offset 0. Each node:
//
//     1 byte header:
//       bit 7   — accept flag (this node represents a complete name)
//       bits 0-6 — edge_count (0..127)
//     if accept:
//       3 bytes — code point value, little-endian
//     for each edge (sorted lexicographically by label):
//       1 byte  — label length L (1..255 ASCII bytes)
//       L bytes — label
//       varint  — unsigned delta in bytes from the byte just past the varint
//                 to the child node's start offset (always >=0 because of
//                 DFS preorder layout).
//
//   Varint: 7 payload bits per byte, high bit = continuation, LSB-first.
//
// Lookup walks edges greedily by leading character; on each step the label
// must be a prefix of the remaining name. A successful match arrives at a
// node with accept=1 after the name is fully consumed.
std::optional<std::uint32_t> lookup_named_character(std::string_view name);
