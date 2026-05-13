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
struct IntegerValue {
    enum class Width { Int, Long, LongLong };

    std::uint64_t magnitude = 0;
    bool is_unsigned = false;        // U / u suffix present
    Width width = Width::Int;        // L / LL suffix
};

struct FloatingValue {
    enum class Width { Double, Float, LongDouble };

    double value = 0.0;
    Width width = Width::Double;     // F -> Float, L -> LongDouble
};

// Decoded content of a string or character literal, together with the
// encoding prefix that determines its actual C++ type (`L`, `u8`, `u`, `U`).
struct LiteralContent {
    std::string_view content;
    LiteralPrefix prefix = LiteralPrefix::None;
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
