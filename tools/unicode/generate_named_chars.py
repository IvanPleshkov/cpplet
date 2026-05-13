#!/usr/bin/env python3
"""Generate src/lexer/named_character_table_data.cpp from curated_names.txt.

Format of curated_names.txt:
    HHHHHH;UNICODE NAME    (one entry per line, HHHHHH is hex code point)

Binary blob layout (radix-trie, DFS preorder, root at offset 0):

    For each node:
        1 byte header:
            bit 7   — accept flag (this node corresponds to a complete name)
            bits 0-6 — edge_count (0..127)
        if accept:
            3 bytes — code point value, little-endian
        for each edge (in lexicographic order):
            1 byte  — label length L (1..255, ASCII)
            L bytes — label
            varint  — unsigned delta from "byte just after the varint" to the
                      child node's start offset. Always forward (>=0) because
                      children come after their parent in DFS preorder.

Varint encoding: each byte holds 7 payload bits with continuation in the high
bit (LSB-first). Value 0 takes 1 byte, value 127 takes 1 byte, 128 takes 2.

Lookup walks the blob: at each node, scan its edges for one whose label is a
prefix of the remaining name; consume it and follow the delta. Match succeeds
when name is fully consumed AND the landing node has accept=1; the 3-byte
value field then carries the code point.

Run from the repo root:
    python3 tools/unicode/generate_named_chars.py
"""

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))

NAMES_PATH = os.path.join(HERE, "curated_names.txt")
OUTPUT_PATH = os.path.join(REPO, "src", "lexer", "named_character_table_data.cpp")


def load_pairs():
    pairs = []
    with open(NAMES_PATH) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            hex_part, name = line.split(";", 1)
            pairs.append((int(hex_part, 16), name))
    return pairs


# ---- Radix-trie construction ---------------------------------------------

class Node:
    __slots__ = ("edges", "value")

    def __init__(self):
        self.edges = []   # list of [label, Node], kept sorted by label[0]
        self.value = None # int code point if this node accepts


def insert(root, name, value):
    cur = root
    pos = 0
    while pos < len(name):
        ch = name[pos]
        for i, entry in enumerate(cur.edges):
            label, child = entry
            if label[0] != ch:
                continue
            lcp = 0
            while (lcp < len(label) and pos + lcp < len(name)
                   and label[lcp] == name[pos + lcp]):
                lcp += 1
            if lcp == len(label):
                cur = child
                pos += lcp
                break
            split = Node()
            split.edges.append([label[lcp:], child])
            cur.edges[i] = [label[:lcp], split]
            if pos + lcp == len(name):
                split.value = value
            else:
                leaf = Node()
                leaf.value = value
                split.edges.append([name[pos + lcp:], leaf])
            return
        else:
            leaf = Node()
            leaf.value = value
            cur.edges.append([name[pos:], leaf])
            return
    cur.value = value


def sort_edges(node):
    node.edges.sort(key=lambda e: e[0])
    for _, child in node.edges:
        sort_edges(child)


# ---- Varint helpers -------------------------------------------------------

def varint_len(value):
    if value == 0:
        return 1
    n = 0
    v = value
    while v:
        n += 1
        v >>= 7
    return n


def encode_varint(value, out):
    while value >= 0x80:
        out.append((value & 0x7F) | 0x80)
        value >>= 7
    out.append(value & 0x7F)


# ---- Serialization (DFS preorder with fixed-point varint sizing) ---------

def serialize(root):
    # Collect nodes in DFS preorder for stable indexing.
    order = []
    stack = [root]
    while stack:
        n = stack.pop()
        order.append(n)
        for _, child in reversed(n.edges):
            stack.append(child)
    idx_of = {id(n): i for i, n in enumerate(order)}

    # Each node has a list of varint sizes (one per edge); start at 1 byte.
    varint_sizes = [[1] * len(n.edges) for n in order]

    while True:
        # Pass 1: compute node start offsets given current varint sizes.
        pos = [0] * len(order)
        cur = 0
        order_stack = [root]
        visited = set()
        while order_stack:
            node = order_stack.pop()
            if id(node) in visited:
                continue
            visited.add(id(node))
            i = idx_of[id(node)]
            pos[i] = cur
            cur += 1  # header
            if node.value is not None:
                cur += 3
            for ei, (label, _child) in enumerate(node.edges):
                cur += 1 + len(label) + varint_sizes[i][ei]
            for _label, child in reversed(node.edges):
                order_stack.append(child)
        blob_size = cur

        # Pass 2: check whether any varint actually needs more bytes.
        changed = False
        for i, node in enumerate(order):
            edge_offset = pos[i] + 1
            if node.value is not None:
                edge_offset += 3
            for ei, (label, child) in enumerate(node.edges):
                edge_offset += 1 + len(label)
                end_of_varint = edge_offset + varint_sizes[i][ei]
                child_pos = pos[idx_of[id(child)]]
                delta = child_pos - end_of_varint
                if delta < 0:
                    raise RuntimeError("unexpected negative delta in DFS layout")
                need = varint_len(delta)
                if need > varint_sizes[i][ei]:
                    varint_sizes[i][ei] = need
                    changed = True
                edge_offset += varint_sizes[i][ei]
        if not changed:
            break

    # Emit bytes.
    out = bytearray()
    for i, node in enumerate(order):
        assert len(out) == pos[i]
        edge_count = len(node.edges)
        if edge_count > 127:
            raise RuntimeError(f"node has {edge_count} edges; max 127")
        header = edge_count & 0x7F
        if node.value is not None:
            header |= 0x80
        out.append(header)
        if node.value is not None:
            cp = node.value
            if cp > 0xFFFFFF:
                raise RuntimeError(f"code point {cp:X} doesn't fit in 3 bytes")
            out.append(cp & 0xFF)
            out.append((cp >> 8) & 0xFF)
            out.append((cp >> 16) & 0xFF)
        for ei, (label, child) in enumerate(node.edges):
            if len(label) == 0 or len(label) > 255:
                raise RuntimeError(f"label length {len(label)} out of range")
            for c in label:
                if ord(c) > 0x7F:
                    raise RuntimeError(f"non-ASCII char {c!r} in label")
            out.append(len(label))
            out.extend(label.encode("ascii"))
            end_of_varint = len(out) + varint_sizes[i][ei]
            delta = pos[idx_of[id(child)]] - end_of_varint
            before = len(out)
            encode_varint(delta, out)
            assert len(out) - before == varint_sizes[i][ei]

    assert len(out) == blob_size
    return bytes(out)


# ---- C++ emission ---------------------------------------------------------

CPP_HEADER = """\
// Auto-generated by tools/unicode/generate_named_chars.py. DO NOT EDIT.
//
// Binary blob backing \\N{NAME} lookup. The format is documented in
// src/lexer/named_character_table.h.

#include "lexer/named_character_table.h"

#include <cstddef>
#include <cstdint>

namespace named_character_table_detail {

"""

CPP_FOOTER = """\

}  // namespace named_character_table_detail
"""


def emit_cpp(blob, num_entries):
    # External linkage is needed so named_character_table.cpp can reach
    # these definitions via `extern const`. Plain `const` at namespace scope
    # would default to internal linkage and fail to link.
    lines = [CPP_HEADER]
    lines.append(f"// {num_entries} curated Unicode names; "
                 f"{len(blob)} bytes of radix-trie data.\n")
    lines.append(f"extern const std::size_t kBlobSize = {len(blob)};\n\n")
    lines.append(f"extern const std::uint8_t kBlob[{len(blob)}] = {{\n")
    # 16 bytes per line, hex.
    for off in range(0, len(blob), 16):
        chunk = blob[off:off + 16]
        hex_bytes = ", ".join(f"0x{b:02X}" for b in chunk)
        lines.append(f"    {hex_bytes},\n")
    lines.append("};\n")
    lines.append(CPP_FOOTER)
    return "".join(lines)


def main():
    pairs = load_pairs()
    print(f"Entries: {len(pairs)}", file=sys.stderr)
    root = Node()
    for cp, name in pairs:
        insert(root, name, cp)
    sort_edges(root)

    blob = serialize(root)
    print(f"Blob size: {len(blob)} bytes ({len(blob)/1024:.1f} KiB)",
          file=sys.stderr)

    text = emit_cpp(blob, len(pairs))
    os.makedirs(os.path.dirname(OUTPUT_PATH), exist_ok=True)
    with open(OUTPUT_PATH, "w") as f:
        f.write(text)
    print(f"Wrote {OUTPUT_PATH}", file=sys.stderr)


if __name__ == "__main__":
    main()
