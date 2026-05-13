#include "lexer/token_lexer.h"

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {

// Detects a floating-point pp-number by scanning for `.`, decimal exponent
// `e`/`E`, or hex exponent `p`/`P`. We have to know the base to interpret
// `e`/`E` correctly: in `0xFF` the `E` would be a hex digit, not an exponent.
bool is_floating_pp_number(std::string_view lexeme) {
    std::size_t i = 0;
    bool is_hex = false;
    if (lexeme.size() >= 2 && lexeme[0] == '0'
        && (lexeme[1] == 'x' || lexeme[1] == 'X')) {
        is_hex = true;
        i = 2;
    }
    for (; i < lexeme.size(); ++i) {
        const char c = lexeme[i];
        if (c == '.') return true;
        if (is_hex && (c == 'p' || c == 'P')) return true;
        if (!is_hex && (c == 'e' || c == 'E')) return true;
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
    if (overflow) return std::nullopt;

    // Parse optional integer suffix: any case-insensitive combination of one
    // `U`/`u` and either `L`/`l` or `LL`/`ll`.
    bool is_unsigned = false;
    int long_count = 0;
    while (i < lexeme.size()) {
        const char c = lexeme[i];
        if ((c == 'u' || c == 'U') && !is_unsigned) {
            is_unsigned = true;
            ++i;
            continue;
        }
        if ((c == 'l' || c == 'L') && long_count < 2) {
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
        return std::nullopt;  // unrecognised suffix character
    }

    IntegerValue value;
    value.magnitude = magnitude;
    value.is_unsigned = is_unsigned;
    value.width = (long_count == 0) ? IntegerValue::Width::Int
               : (long_count == 1) ? IntegerValue::Width::Long
                                    : IntegerValue::Width::LongLong;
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

    if (lexeme.empty() || lexeme.back() != expected_quote) return std::nullopt;
    const std::size_t content_end = lexeme.size() - 1;
    if (content_end < i) return std::nullopt;  // unterminated

    LiteralContent result;
    result.prefix = prefix;
    result.content = lexeme.substr(i, content_end - i);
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

    // Detect the optional one-letter type suffix (F/f or L/l).
    FloatingValue::Width width = FloatingValue::Width::Double;
    std::size_t numeric_end = lexeme.size();
    if (numeric_end > 0) {
        const char last = lexeme[numeric_end - 1];
        if (last == 'F' || last == 'f') {
            width = FloatingValue::Width::Float;
            --numeric_end;
        } else if (last == 'L' || last == 'l') {
            width = FloatingValue::Width::LongDouble;
            --numeric_end;
        }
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
    result.width = width;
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
        {"asm",           KeywordId::Asm},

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
    };
    return kTable;
}

}  // namespace

TokenLexer::TokenLexer() = default;

std::vector<Token> TokenLexer::run(const std::vector<PreprocessedToken>& input) {
    std::vector<Token> out;
    out.reserve(input.size());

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
                    token.kind = TokenKind::Invalid;
                }
                break;
            }
            case PreprocessedTokenKind::StringLiteral: {
                if (auto literal = parse_string_or_character_literal(pp.lexeme, '"')) {
                    token.kind = TokenKind::StringLiteral;
                    token.payload = *literal;
                } else {
                    token.kind = TokenKind::Invalid;
                }
                break;
            }
            case PreprocessedTokenKind::CharacterLiteral: {
                if (auto literal = parse_string_or_character_literal(pp.lexeme, '\'')) {
                    token.kind = TokenKind::CharacterLiteral;
                    token.payload = *literal;
                } else {
                    token.kind = TokenKind::Invalid;
                }
                break;
            }
            case PreprocessedTokenKind::Invalid:
                token.kind = TokenKind::Invalid;
                break;
        }
        out.push_back(token);
    }

    return out;
}
