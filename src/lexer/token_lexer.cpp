#include "lexer/token_lexer.h"

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {

// Detects a floating-point pp-number by scanning for `.`, decimal exponent
// `e`/`E`, or hex exponent `p`/`P` within the numeric body only. Suffix
// characters (standard or user-defined) are skipped — a trailing `_size`
// must not trick us into seeing the `e` as a decimal exponent.
bool is_floating_pp_number(std::string_view lexeme) {
    std::size_t i = 0;
    bool is_hex = false;
    if (lexeme.size() >= 2 && lexeme[0] == '0'
        && (lexeme[1] == 'x' || lexeme[1] == 'X')) {
        is_hex = true;
        i = 2;
    }
    auto is_body_digit = [is_hex](char c) {
        if (c >= '0' && c <= '9') return true;
        if (is_hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return true;
        }
        return false;
    };
    while (i < lexeme.size()) {
        const char c = lexeme[i];
        if (is_body_digit(c) || c == '\'') {
            ++i;
            continue;
        }
        if (c == '.') return true;
        if (is_hex && (c == 'p' || c == 'P')) return true;
        if (!is_hex && (c == 'e' || c == 'E')) return true;
        break;  // anything else: we've left the numeric body
    }
    return false;
}

// Parses an integer pp-number lexeme into an IntegerValue. Returns nullopt if
// the lexeme is not a valid integer (e.g. is a floating literal, has an
// unknown suffix, or overflows uint64_t).
std::optional<IntegerValue> parse_integer_literal(std::string_view lexeme) {
    if (is_floating_pp_number(lexeme)) return std::nullopt;

    int base = 10;
    std::size_t i = 0;
    if (lexeme.size() >= 2 && lexeme[0] == '0'
        && (lexeme[1] == 'x' || lexeme[1] == 'X')) {
        base = 16;
        i = 2;
    } else if (lexeme.size() >= 2 && lexeme[0] == '0'
               && (lexeme[1] == 'b' || lexeme[1] == 'B')) {
        base = 2;
        i = 2;
    } else if (!lexeme.empty() && lexeme[0] == '0') {
        // Leading zero with no x/b -> octal. (Plain "0" also lands here and
        // simply parses to zero, which is the same as decimal-zero anyway.)
        base = 8;
        i = 1;
    }

    std::uint64_t magnitude = 0;
    bool overflow = false;
    while (i < lexeme.size()) {
        const char c = lexeme[i];
        if (c == '\'') {
            ++i;
            continue;
        }
        int digit = -1;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = 10 + (c - 'a');
        else if (c >= 'A' && c <= 'F') digit = 10 + (c - 'A');
        if (digit < 0 || digit >= base) break;
        const std::uint64_t limit =
            (UINT64_MAX - static_cast<std::uint64_t>(digit)) /
            static_cast<std::uint64_t>(base);
        if (magnitude > limit) overflow = true;
        magnitude = magnitude * static_cast<std::uint64_t>(base)
                    + static_cast<std::uint64_t>(digit);
        ++i;
    }

    const std::size_t body_end = i;

    // Parse optional integer suffix: any case-insensitive combination of one
    // `U`/`u` with either `L`/`l`, `LL`/`ll`, or C++23 `Z`/`z` (size_t /
    // ptrdiff_t). The size suffix `z` cannot combine with `l`/`ll`.
    bool is_unsigned = false;
    int long_count = 0;
    bool has_size = false;
    while (i < lexeme.size()) {
        const char c = lexeme[i];
        if ((c == 'u' || c == 'U') && !is_unsigned) {
            is_unsigned = true;
            ++i;
            continue;
        }
        if ((c == 'l' || c == 'L') && long_count < 2 && !has_size) {
            if (long_count == 0
                && i + 1 < lexeme.size()
                && (lexeme[i + 1] == 'l' || lexeme[i + 1] == 'L')) {
                long_count = 2;
                i += 2;
            } else {
                long_count = 1;
                ++i;
            }
            continue;
        }
        if ((c == 'z' || c == 'Z') && !has_size && long_count == 0) {
            has_size = true;
            ++i;
            continue;
        }
        break;  // anything else may be a user-defined-literal suffix
    }

    // What's left, if any, must be a valid identifier — the C++11
    // user-defined-literal suffix.
    std::string_view ud_suffix;
    if (i < lexeme.size()) {
        const char c = lexeme[i];
        const bool ident_start = (c == '_')
            || (c >= 'a' && c <= 'z')
            || (c >= 'A' && c <= 'Z');
        if (!ident_start) return std::nullopt;
        const std::size_t suffix_start = i;
        while (i < lexeme.size()) {
            const char cc = lexeme[i];
            const bool cont = (cc == '_')
                || (cc >= 'a' && cc <= 'z')
                || (cc >= 'A' && cc <= 'Z')
                || (cc >= '0' && cc <= '9');
            if (!cont) return std::nullopt;
            ++i;
        }
        ud_suffix = lexeme.substr(suffix_start, i - suffix_start);
    }

    // A user-defined suffix is one identifier, never a standard suffix
    // followed by another suffix: `42us` names `us`, not `s` (#2214).
    if (!ud_suffix.empty()) {
        ud_suffix = lexeme.substr(body_end);
        is_unsigned = false;
        long_count = 0;
        has_size = false;
    }
    // Raw and character-pack numeric UDLs consume spelling, not a numeric
    // value. Defer their range check until the cooked protocol is selected.
    if (overflow && ud_suffix.empty()) return std::nullopt;
    IntegerValue value;
    value.magnitude_overflow = overflow;
    value.non_decimal = base != 10;
    value.magnitude = magnitude;
    value.is_unsigned = is_unsigned;
    if (has_size) {
        value.width = IntegerValue::Width::SizeT;
    } else if (long_count == 2) {
        value.width = IntegerValue::Width::LongLong;
    } else if (long_count == 1) {
        value.width = IntegerValue::Width::Long;
    } else {
        value.width = IntegerValue::Width::Int;
    }
    value.ud_suffix = ud_suffix;
    if (!ud_suffix.empty())
        value.ud_spelling_begin = lexeme.data();
    return value;
}

// Splits a string- or character-literal lexeme of the form
// `prefix + " + content + "` (or with single quotes) into the encoding
// prefix and the content view. The content is a view into the same buffer
// as the input lexeme (phase 5/6 storage), so the caller must keep that
// storage alive for as long as the produced Token is in use.
std::optional<LiteralContent> parse_string_or_character_literal(
    std::string_view lexeme, char expected_quote) {
    LiteralPrefix prefix = LiteralPrefix::None;
    std::size_t i = 0;
    if (i < lexeme.size() && lexeme[i] == 'L') {
        prefix = LiteralPrefix::L;
        ++i;
    } else if (i < lexeme.size() && lexeme[i] == 'u') {
        ++i;
        if (i < lexeme.size() && lexeme[i] == '8') {
            prefix = LiteralPrefix::u8;
            ++i;
        } else {
            prefix = LiteralPrefix::u;
        }
    } else if (i < lexeme.size() && lexeme[i] == 'U') {
        prefix = LiteralPrefix::U;
        ++i;
    }

    if (i >= lexeme.size() || lexeme[i] != expected_quote) return std::nullopt;
    ++i;  // past opening quote

    // Phase-5 output has all escapes resolved into raw bytes, so the
    // closing quote is the *last* matching quote in the lexeme. Anything
    // following it is the C++11 user-defined-literal suffix and must form
    // an identifier (cannot itself contain the quote character).
    const std::size_t close = lexeme.rfind(expected_quote);
    if (close < i) return std::nullopt;  // unterminated

    std::string_view ud_suffix;
    if (close + 1 < lexeme.size()) {
        const std::string_view tail = lexeme.substr(close + 1);
        const char c0 = tail.front();
        const bool ident_start = (c0 == '_')
            || (c0 >= 'a' && c0 <= 'z')
            || (c0 >= 'A' && c0 <= 'Z');
        if (!ident_start) return std::nullopt;
        for (std::size_t k = 1; k < tail.size(); ++k) {
            const char c = tail[k];
            const bool cont = (c == '_')
                || (c >= 'a' && c <= 'z')
                || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9');
            if (!cont) return std::nullopt;
        }
        ud_suffix = tail;
    }

    LiteralContent result;
    result.prefix = prefix;
    result.content = lexeme.substr(i, close - i);
    result.ud_suffix = ud_suffix;
    return result;
}

// Parses a floating pp-number into a FloatingValue. Returns nullopt for
// pp-numbers that aren't floats or that fail to parse cleanly.
//
// std::strtod is used because it natively handles both the decimal form
// (e.g. `3.14`, `1e-5`, `.5`) and the C99/C++17 hexadecimal form
// (e.g. `0x1.8p+3`, `0x1p10`), so a single backend covers 7.6 and 7.7.
std::optional<FloatingValue> parse_floating_literal(std::string_view lexeme) {
    if (!is_floating_pp_number(lexeme)) return std::nullopt;

    // Find where the numeric body ends so we can cleanly split off the
    // optional standard suffix and an optional C++11 user-defined-literal
    // suffix. The body is digits/`.`/`'` plus an optional `e`/`E`/`p`/`P`
    // exponent with sign and decimal digits.
    std::size_t body_end = 0;
    bool is_hex = false;
    if (lexeme.size() >= 2 && lexeme[0] == '0'
        && (lexeme[1] == 'x' || lexeme[1] == 'X')) {
        is_hex = true;
        body_end = 2;
    }
    auto is_body_digit = [is_hex](char c) {
        if (c >= '0' && c <= '9') return true;
        if (is_hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return true;
        }
        return false;
    };
    while (body_end < lexeme.size()) {
        const char c = lexeme[body_end];
        if (is_body_digit(c) || c == '.' || c == '\'') {
            ++body_end;
            continue;
        }
        const bool is_exponent_marker = is_hex
            ? (c == 'p' || c == 'P')
            : (c == 'e' || c == 'E');
        if (is_exponent_marker) {
            ++body_end;
            if (body_end < lexeme.size()
                && (lexeme[body_end] == '+' || lexeme[body_end] == '-')) {
                ++body_end;
            }
            while (body_end < lexeme.size()
                   && lexeme[body_end] >= '0' && lexeme[body_end] <= '9') {
                ++body_end;
            }
        }
        break;
    }

    // Match the longest standard floating-point suffix starting at body_end.
    // The C++23 fixed-width suffixes contain digits, so we have to look at
    // multiple lengths (4, 3, 1) and pick the first that matches.
    struct SuffixEntry {
        std::string_view spelling;
        FloatingValue::Width width;
    };
    static constexpr SuffixEntry kSuffixes[] = {
        {"f128", FloatingValue::Width::Float128},
        {"F128", FloatingValue::Width::Float128},
        {"bf16", FloatingValue::Width::BFloat16},
        {"BF16", FloatingValue::Width::BFloat16},
        {"f16",  FloatingValue::Width::Float16},
        {"F16",  FloatingValue::Width::Float16},
        {"f32",  FloatingValue::Width::Float32},
        {"F32",  FloatingValue::Width::Float32},
        {"f64",  FloatingValue::Width::Float64},
        {"F64",  FloatingValue::Width::Float64},
        {"f",    FloatingValue::Width::Float},
        {"F",    FloatingValue::Width::Float},
        {"l",    FloatingValue::Width::LongDouble},
        {"L",    FloatingValue::Width::LongDouble},
        // GNU: `1.0q` is a `__float128` (g++ accepts it in every mode)
        {"q",    FloatingValue::Width::GnuFloat128},
        {"Q",    FloatingValue::Width::GnuFloat128},
    };

    FloatingValue::Width width = FloatingValue::Width::Double;
    std::size_t numeric_end = body_end;
    std::size_t suffix_end = body_end;
    for (const SuffixEntry& s : kSuffixes) {
        if (lexeme.size() - body_end >= s.spelling.size()
            && lexeme.compare(body_end, s.spelling.size(), s.spelling) == 0) {
            width = s.width;
            suffix_end = body_end + s.spelling.size();
            break;
        }
    }

    // Anything past the standard suffix is the C++11 ud-suffix and must
    // form a valid identifier.
    std::string_view ud_suffix;
    if (suffix_end < lexeme.size()) {
        const char c0 = lexeme[suffix_end];
        const bool ident_start = (c0 == '_')
            || (c0 >= 'a' && c0 <= 'z')
            || (c0 >= 'A' && c0 <= 'Z');
        if (!ident_start) return std::nullopt;
        std::size_t k = suffix_end + 1;
        while (k < lexeme.size()) {
            const char c = lexeme[k];
            const bool cont = (c == '_')
                || (c >= 'a' && c <= 'z')
                || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9');
            if (!cont) return std::nullopt;
            ++k;
        }
        ud_suffix = lexeme.substr(suffix_end, k - suffix_end);
    }

    // As for integer literals, the entire identifier is the UDL suffix.
    if (!ud_suffix.empty()) {
        ud_suffix = lexeme.substr(body_end);
        width = FloatingValue::Width::Double;
    }

    // strtod doesn't understand `'` digit separators, so strip them.
    std::string clean;
    clean.reserve(numeric_end);
    for (std::size_t i = 0; i < numeric_end; ++i) {
        if (lexeme[i] != '\'') clean.push_back(lexeme[i]);
    }
    if (clean.empty()) return std::nullopt;

    char* end_ptr = nullptr;
    const double value = std::strtod(clean.c_str(), &end_ptr);
    if (end_ptr != clean.c_str() + clean.size()) {
        return std::nullopt;  // strtod didn't consume the whole numeric body
    }

    FloatingValue result;
    result.value = value;
    result.single_value =
        static_cast<double>(std::strtof(clean.c_str(), nullptr));
    result.spelling = lexeme.substr(0, numeric_end);
    result.width = width;
    result.ud_suffix = ud_suffix;
    if (!ud_suffix.empty())
        result.ud_spelling_begin = lexeme.data();
    return result;
}

const std::unordered_map<std::string_view, KeywordId>& keyword_table() {
    static const std::unordered_map<std::string_view, KeywordId> kTable = {
        // Fundamental types
        {"void",        KeywordId::Void},
        {"bool",        KeywordId::Bool},
        {"char",        KeywordId::Char},
        {"char8_t",     KeywordId::Char8T},
        {"char16_t",    KeywordId::Char16T},
        {"char32_t",    KeywordId::Char32T},
        {"wchar_t",     KeywordId::WCharT},
        {"short",       KeywordId::Short},
        {"int",         KeywordId::Int},
        {"long",        KeywordId::Long},
        {"signed",      KeywordId::Signed},
        {"unsigned",    KeywordId::Unsigned},
        {"float",       KeywordId::Float},
        {"double",      KeywordId::Double},
        {"_Float16",    KeywordId::Float16},
        {"_Float32",    KeywordId::Float32},
        {"_Float64",    KeywordId::Float64},
        {"_Float128",   KeywordId::Float128},
        {"__bf16",      KeywordId::BFloat16},
        {"__float128",  KeywordId::GnuFloat128},
        {"__int128",    KeywordId::Int128},

        // Type modifiers
        {"const",        KeywordId::Const},
        {"volatile",     KeywordId::Volatile},
        {"constexpr",    KeywordId::Constexpr},
        {"consteval",    KeywordId::Consteval},
        {"constinit",    KeywordId::Constinit},
        {"mutable",      KeywordId::Mutable},
        {"static",       KeywordId::Static},
        {"extern",       KeywordId::Extern},
        {"thread_local", KeywordId::ThreadLocal},
        {"register",     KeywordId::Register},
        {"inline",       KeywordId::Inline},
        {"auto",         KeywordId::Auto},

        // Class / aggregate
        {"class",     KeywordId::Class},
        {"struct",    KeywordId::Struct},
        {"union",     KeywordId::Union},
        {"enum",      KeywordId::Enum},
        {"public",    KeywordId::Public},
        {"private",   KeywordId::Private},
        {"protected", KeywordId::Protected},
        {"virtual",   KeywordId::Virtual},
        {"friend",    KeywordId::Friend},
        {"explicit",  KeywordId::Explicit},

        // Control flow
        {"if",       KeywordId::If},
        {"else",     KeywordId::Else},
        {"switch",   KeywordId::Switch},
        {"case",     KeywordId::Case},
        {"default",  KeywordId::Default},
        {"for",      KeywordId::For},
        {"while",    KeywordId::While},
        {"do",       KeywordId::Do},
        {"break",    KeywordId::Break},
        {"continue", KeywordId::Continue},
        {"goto",     KeywordId::Goto},
        {"return",   KeywordId::Return},

        // Memory
        {"new",    KeywordId::New},
        {"delete", KeywordId::Delete},

        // Exceptions
        {"try",      KeywordId::Try},
        {"catch",    KeywordId::Catch},
        {"throw",    KeywordId::Throw},
        {"noexcept", KeywordId::Noexcept},

        // Casts
        {"static_cast",      KeywordId::StaticCast},
        {"dynamic_cast",     KeywordId::DynamicCast},
        {"const_cast",       KeywordId::ConstCast},
        {"reinterpret_cast", KeywordId::ReinterpretCast},

        // Misc
        {"sizeof",        KeywordId::Sizeof},
        {"alignof",       KeywordId::Alignof},
        {"alignas",       KeywordId::Alignas},
        {"typeid",        KeywordId::Typeid},
        {"decltype",      KeywordId::Decltype},
        {"typename",      KeywordId::Typename},
        {"template",      KeywordId::Template},
        {"namespace",     KeywordId::Namespace},
        {"using",         KeywordId::Using},
        {"typedef",       KeywordId::Typedef},
        {"operator",      KeywordId::Operator},
        {"static_assert", KeywordId::StaticAssert},
        // C11/C23 spelling — same compile-time check semantics as
        // the C++ `static_assert`. cpplet's parser treats both as
        // the same keyword id, so the existing `static-assert-decl`
        // rule handles both spellings uniformly.
        {"_Static_assert", KeywordId::StaticAssert},
        {"asm",           KeywordId::Asm},
        {"__asm__",       KeywordId::Asm},
        {"__asm",         KeywordId::Asm},
        // GNU's other spellings of keywords.
        {"__volatile__",  KeywordId::Volatile},
        {"__volatile",    KeywordId::Volatile},
        {"__const__",     KeywordId::Const},
        {"__const",       KeywordId::Const},
        {"__inline__",    KeywordId::Inline},
        {"__inline",      KeywordId::Inline},
        {"__signed__",    KeywordId::Signed},
        {"__signed",      KeywordId::Signed},
        {"__thread",      KeywordId::ThreadLocal},
        {"__decltype",    KeywordId::Decltype},

        // C++20 modules / concepts / coroutines
        {"concept",   KeywordId::Concept},
        {"requires",  KeywordId::Requires},
        {"export",    KeywordId::Export},
        {"co_await",  KeywordId::CoAwait},
        {"co_return", KeywordId::CoReturn},
        {"co_yield",  KeywordId::CoYield},

        // C++26 contracts
        {"contract_assert", KeywordId::ContractAssert},

        // Pseudo-literals
        {"this",    KeywordId::This},
        {"nullptr", KeywordId::Nullptr},
        {"true",    KeywordId::True},
        {"false",   KeywordId::False},
    };
    return kTable;
}

// Alternative tokens per [lex.digraph]: spellings of identifiers that the
// standard defines as exact synonyms of punctuators. They emit Punctuator
// tokens, not Keyword tokens, so the parser doesn't need to special-case them.
const std::unordered_map<std::string_view, PunctuatorId>& alternative_token_table() {
    static const std::unordered_map<std::string_view, PunctuatorId> kTable = {
        {"and",    PunctuatorId::LogicalAnd},
        {"or",     PunctuatorId::LogicalOr},
        {"not",    PunctuatorId::LogicalNot},
        {"bitand", PunctuatorId::Amp},
        {"bitor",  PunctuatorId::Pipe},
        {"xor",    PunctuatorId::Caret},
        {"compl",  PunctuatorId::Tilde},
        {"and_eq", PunctuatorId::AmpAssign},
        {"or_eq",  PunctuatorId::PipeAssign},
        {"xor_eq", PunctuatorId::CaretAssign},
        {"not_eq", PunctuatorId::NotEqual},
    };
    return kTable;
}

const std::unordered_map<std::string_view, PunctuatorId>& punctuator_table() {
    // Order doesn't matter here: phase 3's longest-match scan already picked
    // the right lexeme. We just map that lexeme to its enum value.
    static const std::unordered_map<std::string_view, PunctuatorId> kTable = {
        {"{",   PunctuatorId::LeftBrace},
        {"}",   PunctuatorId::RightBrace},
        {"[",   PunctuatorId::LeftBracket},
        {"]",   PunctuatorId::RightBracket},
        {"(",   PunctuatorId::LeftParen},
        {")",   PunctuatorId::RightParen},

        {";",   PunctuatorId::Semicolon},
        {",",   PunctuatorId::Comma},
        {":",   PunctuatorId::Colon},
        {"?",   PunctuatorId::Question},
        {".",   PunctuatorId::Dot},
        {"...", PunctuatorId::Ellipsis},
        {"::",  PunctuatorId::ScopeResolution},
        {"->",  PunctuatorId::Arrow},
        {"->*", PunctuatorId::ArrowStar},
        {".*",  PunctuatorId::DotStar},

        {"+",   PunctuatorId::Plus},
        {"-",   PunctuatorId::Minus},
        {"*",   PunctuatorId::Star},
        {"/",   PunctuatorId::Slash},
        {"%",   PunctuatorId::Percent},

        {"++",  PunctuatorId::PlusPlus},
        {"--",  PunctuatorId::MinusMinus},

        {"=",   PunctuatorId::Assign},
        {"+=",  PunctuatorId::PlusAssign},
        {"-=",  PunctuatorId::MinusAssign},
        {"*=",  PunctuatorId::StarAssign},
        {"/=",  PunctuatorId::SlashAssign},
        {"%=",  PunctuatorId::PercentAssign},
        {"&=",  PunctuatorId::AmpAssign},
        {"|=",  PunctuatorId::PipeAssign},
        {"^=",  PunctuatorId::CaretAssign},
        {"<<=", PunctuatorId::LeftShiftAssign},
        {">>=", PunctuatorId::RightShiftAssign},

        {"&",   PunctuatorId::Amp},
        {"|",   PunctuatorId::Pipe},
        {"^",   PunctuatorId::Caret},
        {"~",   PunctuatorId::Tilde},
        {"<<",  PunctuatorId::LeftShift},
        {">>",  PunctuatorId::RightShift},

        {"==",  PunctuatorId::Equal},
        {"!=",  PunctuatorId::NotEqual},
        {"<",   PunctuatorId::Less},
        {">",   PunctuatorId::Greater},
        {"<=",  PunctuatorId::LessEqual},
        {">=",  PunctuatorId::GreaterEqual},
        {"<=>", PunctuatorId::Spaceship},

        {"!",   PunctuatorId::LogicalNot},
        {"&&",  PunctuatorId::LogicalAnd},
        {"||",  PunctuatorId::LogicalOr},

        // C++26 reflection operator (the "cat-ears"). The lexer only
        // emits `^^` as a single lexeme under `-std=c++26`; under
        // c++23 it falls back to two `^` lexemes, each of which maps
        // through this same table to `PunctuatorId::Caret`.
        {"^^",  PunctuatorId::CatEars},
        // C++26 splicer brackets. Same c++26 gate as `^^`.
        {"[:",  PunctuatorId::LeftSplice},
        {":]",  PunctuatorId::RightSplice},
    };
    return kTable;
}

}  // namespace

TokenLexer::TokenLexer(Diagnostics& diagnostics, std::string_view file_path)
    : diagnostics_(diagnostics), file_path_(file_path) {}

std::vector<Token> TokenLexer::run(const std::vector<PreprocessedToken>& input) {
    std::vector<Token> out;
    out.reserve(input.size());

    auto emit_error = [&](const PreprocessedToken& pp, std::string msg) {
        DiagnosticLocation dloc;
        dloc.file = std::string(file_path_);
        dloc.line = pp.location.line;
        dloc.column = pp.location.column;
        diagnostics_.error(std::move(dloc), std::move(msg));
    };

    for (const PreprocessedToken& pp : input) {
        Token token;
        token.location = pp.location;
        switch (pp.kind) {
            case PreprocessedTokenKind::EndOfFile:
                token.kind = TokenKind::EndOfFile;
                break;
            case PreprocessedTokenKind::Punctuator: {
                const auto& table = punctuator_table();
                const auto it = table.find(pp.lexeme);
                if (it == table.end()) {
                    emit_error(pp, "unknown punctuator '"
                                   + std::string(pp.lexeme) + "'");
                    token.kind = TokenKind::Invalid;
                } else {
                    token.kind = TokenKind::Punctuator;
                    token.payload = it->second;
                }
                break;
            }
            case PreprocessedTokenKind::Identifier: {
                // Lookup order: keyword table -> alternative-token table ->
                // plain identifier. This matches [lex.digraph]: alternative
                // tokens behave exactly like their punctuator equivalents.
                const auto& keywords = keyword_table();
                const auto kw_it = keywords.find(pp.lexeme);
                if (kw_it != keywords.end()) {
                    token.kind = TokenKind::Keyword;
                    token.payload = kw_it->second;
                    break;
                }
                const auto& alternatives = alternative_token_table();
                const auto alt_it = alternatives.find(pp.lexeme);
                if (alt_it != alternatives.end()) {
                    token.kind = TokenKind::Punctuator;
                    token.payload = alt_it->second;
                    break;
                }
                token.kind = TokenKind::Identifier;
                token.payload = pp.lexeme;
                break;
            }
            case PreprocessedTokenKind::PreprocessingNumber: {
                if (auto integer = parse_integer_literal(pp.lexeme)) {
                    token.kind = TokenKind::IntegerLiteral;
                    token.payload = *integer;
                } else if (auto floating = parse_floating_literal(pp.lexeme)) {
                    token.kind = TokenKind::FloatingLiteral;
                    token.payload = *floating;
                } else {
                    emit_error(pp, "invalid numeric literal '"
                                   + std::string(pp.lexeme) + "'");
                    token.kind = TokenKind::Invalid;
                }
                break;
            }
            case PreprocessedTokenKind::StringLiteral: {
                if (auto literal = parse_string_or_character_literal(pp.lexeme, '"')) {
                    token.kind = TokenKind::StringLiteral;
                    token.payload = *literal;
                } else {
                    emit_error(pp, "invalid string literal");
                    token.kind = TokenKind::Invalid;
                }
                break;
            }
            case PreprocessedTokenKind::CharacterLiteral: {
                if (auto literal = parse_string_or_character_literal(pp.lexeme, '\'')) {
                    token.kind = TokenKind::CharacterLiteral;
                    token.payload = *literal;
                } else {
                    emit_error(pp, "invalid character literal");
                    token.kind = TokenKind::Invalid;
                }
                break;
            }
            case PreprocessedTokenKind::Invalid:
                // Diagnostic was already emitted in an earlier phase.
                token.kind = TokenKind::Invalid;
                break;
        }
        out.push_back(token);
    }

    return out;
}
