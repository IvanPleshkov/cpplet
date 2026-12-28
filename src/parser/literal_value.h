#pragma once

#include "lexer/literal_encoding.h"
#include "parser/ast.h"
#include "target/target.h"

#include <cstdint>
#include <optional>

namespace ast_literals {

// [lex.ccon] / [lex.string]: the character KIND of a character or string
// literal's encoding prefix, which the lexer stashes on `keyword_id`:
// none `char`, `L` `wchar_t`, `u8` `char8_t`, `u` `char16_t`, `U`
// `char32_t`. THE mapping — semantics' `character_literal_kind_of` and
// every payload decoder read it.
inline target::IntKind encoding_kind(const Node& literal) {
    switch (literal.keyword_id) {
        case KeywordId::WCharT:  return target::IntKind::WChar;
        case KeywordId::Char8T:  return target::IntKind::Char8;
        case KeywordId::Char16T: return target::IntKind::Char16;
        case KeywordId::Char32T: return target::IntKind::Char32;
        default:                 return target::IntKind::Char;
    }
}

// [lex.ccon]/3 — an ORDINARY character literal whose payload is more than
// one byte (`'ab'`, `'\x12\x34'`, a UTF-8 `'é'` g++ accepts) is a
// multicharacter literal: of type `int`, never `char`. A prefixed one is
// ill-formed (a single code unit is all its payload may hold), and a
// string literal is never one.
inline bool is_multicharacter(const Node& literal) {
    return literal.kind == NodeKind::CharLit
        && encoding_kind(literal) == target::IntKind::Char
        && literal.text.size() > 1;
}

// The literal's TYPE as an integer kind: the encoding's character type,
// or `int` for a multicharacter literal.
inline target::IntKind character_kind(const Node& literal) {
    if (is_multicharacter(literal)) return target::IntKind::Int;
    return encoding_kind(literal);
}

// D12 (#2300 T4) — phase 5 encodes a literal's payload in code units of
// the TARGET's size for the prefix's kind (`TargetInfo::int_rep(kind)
// .size`, lexer/literal_encoding.h), little-endian, so a prefixed
// character literal's payload is exactly one code unit and its size IS
// the unit's. This reads that unit zero-extended, with no target: the one
// reader that has none is the parser's conversion-function-id speller
// (ast.cpp), whose spelling is compared only with itself; for an
// ordinary multicharacter literal it reads the first byte (its VALUE is
// `character_value`'s). Nullopt for a non-CharLit and a payload wider
// than 8 bytes.
inline std::optional<std::uint64_t> character_code_unit(const Node& literal) {
    if (literal.kind != NodeKind::CharLit) return std::nullopt;
    if (literal.text.empty()) return std::uint64_t{0};
    if (encoding_kind(literal) == target::IntKind::Char) {
        return static_cast<std::uint64_t>(
            static_cast<unsigned char>(literal.text[0]));
    }
    if (literal.text.size() > 8) return std::nullopt;
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < literal.text.size(); ++i) {
        value |= static_cast<std::uint64_t>(
                     static_cast<unsigned char>(literal.text[i])) << (8 * i);
    }
    return value;
}

// The VALUE of a character literal on the target (`literal_encoding::character_value`). A suffix is
// deliberately ignored: cooked literal operators consume this same payload. Expression evaluators
// must handle the suffix.
inline std::optional<std::int64_t> character_value(const Node& literal,
                                                   const target::TargetInfo& ti) {
    if (literal.kind != NodeKind::CharLit) return std::nullopt;
    return literal_encoding::character_value(encoding_kind(literal), literal.text, ti);
}

}  // namespace ast_literals
