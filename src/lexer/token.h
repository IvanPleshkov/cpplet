#pragma once

#include "lexer/source_location.h"

#include <cstdint>
#include <string_view>
#include <variant>

// Final-form token: the output of phase 7 and the input to the parser.
// Identifiers have been resolved to keywords where applicable, pp-numbers
// parsed into their actual values, string and character literals reduced to
// just their decoded content plus encoding-prefix info, and punctuators
// mapped to a closed enum.

enum class TokenKind {
    Keyword,
    Identifier,
    IntegerLiteral,
    FloatingLiteral,
    CharacterLiteral,
    StringLiteral,
    Punctuator,
    EndOfFile,
    Invalid,
};

enum class KeywordId {
    Invalid,

    // Fundamental types
    Void, Bool, Char, Char8T, Char16T, Char32T, WCharT,
    Short, Int, Long, Signed, Unsigned, Float, Double,
    // C++23 extended floating-point types ([basic.fundamental]/12).
    // Treated as primary type-keywords; the parser folds them into
    // a `BuiltinType` with one of these keyword_ids so lowering can
    // map them to the appropriate IR `Float` width.
    Float16, Float32, Float64, Float128, BFloat16,
    // GNU `__float128` (#2300 T6 S4): a type of its own, distinct from
    // `_Float128` (g++ overloads on the two), where the target has it.
    GnuFloat128,
    // GNU `__int128`, alone or after `signed` / `unsigned`, where the target has it.
    Int128,

    // Type modifiers
    Const, Volatile, Constexpr, Consteval, Constinit, Mutable,
    Static, Extern, ThreadLocal, Register, Inline, Auto,

    // Class / aggregate
    Class, Struct, Union, Enum,
    Public, Private, Protected, Virtual, Friend, Explicit,

    // Control flow
    If, Else, Switch, Case, Default, For, While, Do,
    Break, Continue, Goto, Return,

    // Memory
    New, Delete,

    // Exceptions
    Try, Catch, Throw, Noexcept,

    // Casts
    StaticCast, DynamicCast, ConstCast, ReinterpretCast,

    // Misc
    Sizeof, Alignof, Alignas, Typeid, Decltype, Typename, Template,
    Namespace, Using, Typedef, Operator, StaticAssert, Asm,

    // C++20 modules / concepts / coroutines
    Concept, Requires, Export,
    CoAwait, CoReturn, CoYield,

    // C++26 contracts
    ContractAssert,

    // Pseudo-literals (keywords per the standard)
    This, Nullptr, True, False,
};

enum class PunctuatorId {
    Invalid,

    // Brackets
    LeftBrace, RightBrace,                  // { }
    LeftBracket, RightBracket,              // [ ]
    LeftParen, RightParen,                  // ( )

    // Punctuation
    Semicolon, Comma, Colon, Question, Dot, Ellipsis,
    ScopeResolution,                        // ::
    Arrow, ArrowStar, DotStar,              // -> ->* .*

    // Arithmetic
    Plus, Minus, Star, Slash, Percent,

    // Increment / decrement
    PlusPlus, MinusMinus,

    // Assignment
    Assign,                                 // =
    PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
    AmpAssign, PipeAssign, CaretAssign,
    LeftShiftAssign, RightShiftAssign,

    // Bitwise
    Amp, Pipe, Caret, Tilde,
    LeftShift, RightShift,

    // Comparison
    Equal, NotEqual,                        // == !=
    Less, Greater, LessEqual, GreaterEqual,
    Spaceship,                              // <=> (C++20 three-way compare)

    // Logical
    LogicalNot, LogicalAnd, LogicalOr,      // ! && ||

    // C++26 reflection
    CatEars,                                // ^^ (reflection operator)
    LeftSplice,                             // [: (splicer open)
    RightSplice,                            // :] (splicer close)

    // Never made by the lexer: a `<` `>` `>>` the parser knows for an
    // operator, no angle of a template-argument list (parser/angle_roles.h).
    LessOperator, GreaterOperator, RightShiftOperator,
};

enum class LiteralPrefix {
    None,
    L,
    u8,
    u,
    U,
};

// Holds the magnitude of a parsed integer literal with enough range to cover
// every C++ standard integer type (including the maximum `unsigned long long`,
// which is 2^64 - 1). Sign is not represented: a leading minus comes through
// as a separate Punctuator token.
//
// Width::SizeT is the C++23 `z`/`Z` suffix family: signed → std::ptrdiff_t,
// unsigned (paired with U/u) → std::size_t.
struct IntegerValue {
    enum class Width { Int, Long, LongLong, SizeT };

    std::uint64_t magnitude = 0;
    bool is_unsigned = false;        // U / u suffix present
    bool magnitude_overflow = false; // numeric UDL body exceeds uint64_t
    bool non_decimal = false;        // 0x / 0b / leading-0 octal ([lex.icon]/3)
    Width width = Width::Int;        // L / LL / z suffix
    // User-defined-literal suffix per [lex.ext]. Empty when the literal has
    // no UDL suffix. The view points into the same buffer as the token
    // lexeme (preprocessor source storage), which outlives the token.
    std::string_view ud_suffix;
    // #2214: begin of the source body; ud_suffix.data() is its end.
    // Both point into the same source buffer. A pointer keeps Token size fixed.
    const char* ud_spelling_begin = nullptr;
};

// FloatingValue::Width covers both the classic C suffixes (f, l) and the
// C++23 fixed-width extended types: f16/f32/f64/f128 (std::floatN_t) and
// bf16 (std::bfloat16_t). The `value` field always carries the parsed
// magnitude as a host double; precision-loss for f128 is acceptable since
// we don't constant-fold at compile time.
struct FloatingValue {
    enum class Width {
        Double,
        Float,
        LongDouble,
        Float16,
        Float32,
        Float64,
        Float128,
        BFloat16,
        GnuFloat128,   // the GNU `q` / `Q` suffix: a `__float128`
    };

    double value = 0.0;
    // #2300 T5 — the spelling rounded ONCE to IEEE binary32 (`strtof`),
    // widened exactly: the value of an `f` / `f32` literal on a target
    // whose `float` is IEEESingle (every description). Rounding `value`
    // to binary32 instead would round twice, and a spelling just past a
    // binary32 halfway point would land on the wrong neighbour.
    double single_value = 0.0;
    // #2300 T5 — the numeric body as spelled (no suffix), a view into the
    // source like `ud_suffix`: a wider format's value is read from it.
    std::string_view spelling;
    Width width = Width::Double;
    std::string_view ud_suffix;      // empty when no UDL suffix
    const char* ud_spelling_begin = nullptr; // body ends at ud_suffix.data()
};

// Decoded content of a string or character literal, together with the
// encoding prefix that determines its actual C++ type (`L`, `u8`, `u`, `U`)
// and the optional C++11 user-defined-literal suffix.
struct LiteralContent {
    std::string_view content;
    LiteralPrefix prefix = LiteralPrefix::None;
    std::string_view ud_suffix;
};

using TokenPayload = std::variant<
    std::monostate,        // EndOfFile, Invalid
    KeywordId,             // Keyword
    PunctuatorId,          // Punctuator
    std::string_view,      // Identifier
    IntegerValue,          // IntegerLiteral
    FloatingValue,         // FloatingLiteral
    LiteralContent         // CharacterLiteral, StringLiteral
>;

struct Token {
    TokenKind kind = TokenKind::Invalid;
    SourceLocation location;
    TokenPayload payload;
};
