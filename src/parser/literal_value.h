#pragma once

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
inline target::IntKind character_kind(const Node& literal) {
    switch (literal.keyword_id) {
        case KeywordId::WCharT:  return target::IntKind::WChar;
        case KeywordId::Char8T:  return target::IntKind::Char8;
        case KeywordId::Char16T: return target::IntKind::Char16;
        case KeywordId::Char32T: return target::IntKind::Char32;
        default:                 return target::IntKind::Char;
    }
}

// D12 (#2300 T4) — phase 5 encodes a literal's payload in code units of
// the TARGET's size for the prefix's kind (`TargetInfo::int_rep(kind)
// .size`, lexer/literal_encoding.h), little-endian, so a prefixed
// character literal's payload is exactly one code unit and its size IS
// the unit's. This reads that unit zero-extended, with no target: the one
// reader that has none is the parser's conversion-function-id speller
// (ast.cpp), whose spelling is compared only with itself. An ordinary
// multicharacter literal has an implementation-defined value; cpplet's
// policy is its first byte. Nullopt for a non-CharLit and a payload wider
// than 8 bytes.
inline std::optional<std::uint64_t> character_code_unit(const Node& literal) {
    if (literal.kind != NodeKind::CharLit) return std::nullopt;
    if (literal.text.empty()) return std::uint64_t{0};
    if (character_kind(literal) == target::IntKind::Char) {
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

// The VALUE of a character literal on the target: its code unit read with
// the kind's size and signedness there (`char` and `wchar_t` are signed
// on both x86 descriptions, `char8_t` / `char16_t` / `char32_t` never).
// A prefixed payload that is not exactly one code unit is refused (the
// literal is ill-formed: [lex.ccon]/3). A suffix is deliberately ignored:
// cooked literal operators consume this same payload. Expression
// evaluators must handle the suffix.
inline std::optional<std::int64_t> character_value(const Node& literal,
                                                   const target::TargetInfo& ti) {
    if (literal.kind != NodeKind::CharLit) return std::nullopt;
    const target::IntKind k = character_kind(literal);
    const target::ScalarRep rep = ti.int_rep(k);
    if (rep.size == 0 || rep.size > 8) return std::nullopt;
    if (k != target::IntKind::Char && !literal.text.empty()
        && literal.text.size() != rep.size)
        return std::nullopt;
    const std::optional<std::uint64_t> unit = character_code_unit(literal);
    if (!unit) return std::nullopt;
    // An ordinary multicharacter literal: the first byte, as it always was
    // (implementation-defined, [lex.ccon]/5).
    if (k == target::IntKind::Char && literal.text.size() > 1)
        return static_cast<std::int64_t>(*unit);
    const unsigned bits = static_cast<unsigned>(rep.size) * 8;
    std::int64_t value = static_cast<std::int64_t>(*unit);
    if (bits < 64 && ti.is_signed(k)
        && (*unit & (std::uint64_t{1} << (bits - 1)))) {
        value -= std::int64_t{1} << bits;
    }
    return value;
}

}  // namespace ast_literals
