#pragma once

#include "parser/ast.h"
#include "target/target.h"

#include <cstdint>
#include <optional>
#include <string_view>

// T2 of docs/design/target-abi.md (§3.1, #2300): the semantics side's ONE
// bridge between the AST's builtin types and the target description, and
// the language rules that depend on the data model, written in KINDS plus
// width queries — never in widths (§0 decision 7).
//
//   * `int_kind_of` / `float_kind_of` are THE mapping from a `BuiltinType`
//     node to `target::IntKind` / `target::FloatKind`; `int_kind_type_node`
//     / `float_kind_type_node` spell a kind back as a node. Every semantics
//     reader that needs a width, a signedness, a size or a rank asks the
//     kind, then the target — there is no keyword -> width table outside
//     `src/target/`.
//   * `promoted_int_kind` ([conv.prom]), `usual_arithmetic_int_kind`
//     ([expr.arith.conv]/1.5), `integer_literal_kind` ([lex.icon]/3) and
//     `unfixed_enum_underlying_kind` ([dcl.enum]/7) are the ONE copy of
//     each rule. Every one takes the `TargetInfo` explicitly — there is
//     no process-wide target (design §2): a caller passes the one its
//     context holds (`SymbolTable::target_info()`, the folder's
//     `EvalCtx`, the key speller's `Contract`, the IR `Module`).
//
// No overload sets on argument type: an overload set meets #2302 under
// self-interpretation (the sweep compiles this TU with cpplet).
class Diagnostics;

namespace semantics {

// ---- the mapping ---------------------------------------------------------

// The integer kind a `BuiltinType` node names: `int` + its width /
// sign modifiers, the character types, `bool`. `signed` matters for
// `char` alone ([basic.fundamental]/1). Nullopt for every other node
// (floating, `void`, `auto`, `nullptr_t`, a non-BuiltinType); cv is NOT
// peeled — the caller's type reader does that.
std::optional<target::IntKind> int_kind_of(const Node& t);

// Does the keyword name a floating TYPE ([basic.fundamental]/12): `float`,
// `double` (with `long`, `long double`) and every extended floating type
// (`_Float16`, `_Float32`, `_Float64`, `_Float128`, `__bf16`,
// `__float128`). A type-classification question, target-independent;
// one predicate so no trait lists the standard three alone.
bool is_floating_type_keyword(KeywordId k);

// The floating kind a `BuiltinType` names (`long double` arrives as
// `double` + `long`, or `float` + `long`). Every floating keyword names
// its OWN kind: `std::float32_t` / `std::float64_t` (`_Float32` /
// `_Float64`) are `FloatKind::Float32` / `Float64`, never the `float` /
// `double` of their format (#2571). Whether the target HAS the kind is
// `TargetInfo::has_float`'s question, not this one's.
std::optional<target::FloatKind> float_kind_of(const Node& t,
                                               const target::TargetInfo& ti);

// A fresh `BuiltinType` spelling `k` (`unsigned long` is Int + Unsigned
// + Long), located at `loc`. The inverse of `int_kind_of`.
NodePtr int_kind_type_node(target::IntKind k, const Node& loc);
NodePtr float_kind_type_node(target::FloatKind k, const Node& loc);

// ---- kind algebra (language facts, no target) ----------------------------

// [conv.rank]/1: the integer conversion rank, as an ordinal (bool lowest;
// the character types rank with the integer type they are not; the
// unsigned type with its signed counterpart). Only the ORDER is meaningful.
int integer_conversion_rank(target::IntKind k);

// ---- target facts by kind ------------------------------------------------

// The value bits of `k` (`bool`: 1) and whether it is signed — the two
// facts every rule below needs.
unsigned int_width(target::IntKind k, const target::TargetInfo& ti);
bool int_is_signed(target::IntKind k, const target::TargetInfo& ti);

// Can `to` represent every value of `from`? A WIDTH comparison: a signed
// type holds an unsigned one only with a spare bit.
bool int_kind_holds_all_of(target::IntKind to, target::IntKind from,
                           const target::TargetInfo& ti);

// An integral VALUE as the folder carries it: `bits` is the value when
// `is_u64` is false, and the bit pattern of a value in (INT64_MAX,
// UINT64_MAX] when it is true (an `unsigned long long` above INT64_MAX).
// Does `k` hold that value?
bool int_kind_holds_value(target::IntKind k, std::int64_t bits, bool is_u64,
                          const target::TargetInfo& ti);

// [conv.integral]/3 — `v` converted to `k`, modulo 2^width, as the folder
// stores it (sign-extended for a signed kind, zero-extended otherwise; a
// 64-bit unsigned value as its bit pattern). `bool` is the truth test
// ([conv.bool]). A kind wider than 64 bits is not representable in the
// folder's `int64_t`: `v` is returned unchanged and the caller must not
// fold such a kind (`int_kind_fits_folder`).
std::int64_t convert_to_int_kind(std::int64_t v, target::IntKind k,
                                 const target::TargetInfo& ti);
bool int_kind_fits_folder(target::IntKind k, const target::TargetInfo& ti);

// ---- the §3.1 rules ------------------------------------------------------

// [conv.prom]/1-2, /6: the type a prvalue of kind `k` promotes to — `bool`
// and every kind of lower rank than `int` (except the character types of
// /2) to `int` if `int` holds all its values, else `unsigned int`; `wchar_t`
// / `char8_t` / `char16_t` / `char32_t` to the FIRST of int, unsigned int,
// long, unsigned long, long long, unsigned long long that holds all its
// values; every other kind is unchanged.
target::IntKind promoted_int_kind(target::IntKind k,
                                  const target::TargetInfo& ti);

// [conv.prom]/5: a bit-field of `width` bits of kind `k` — `int` if it
// holds every value of the field, else `unsigned int` if that does; a
// wider field does not promote (nullopt: the ordinary rule for `k`
// applies, which for such a field leaves it unchanged).
std::optional<target::IntKind> promoted_bit_field_kind(
    target::IntKind k, unsigned width, const target::TargetInfo& ti);

// [expr.arith.conv]/1.5: the common type of two integer operands, each
// first promoted. Same signedness: the greater rank. Otherwise the
// unsigned operand's type if its rank is >= the signed one's; else the
// signed type if it can represent every value of the unsigned one (a
// WIDTH question: `long` vs `unsigned int` is `long` on LP64 and
// `unsigned long` on ILP32); else the unsigned counterpart of the signed
// type.
target::IntKind usual_arithmetic_int_kind(target::IntKind a, target::IntKind b,
                                          const target::TargetInfo& ti);

// [lex.icon]/3 (Table 8): an integer literal's type, from its magnitude,
// its suffix and whether its base is decimal. The suffix names the
// candidate list (`u`, `l`, `ll`, `z` and their `u` forms; `z` names the
// signed type corresponding to `std::size_t` and `uz` `std::size_t`
// itself), the base picks the decimal list or the binary / octal / hex
// one (which also admits the unsigned types), and the value picks the
// first candidate that holds it. A magnitude no candidate holds has NO
// type (nullopt): [lex.icon]/4 allows only an extended integer type
// there, cpplet has none (#2304), so such a literal makes the program
// ill-formed — `validate_integer_literals` (validate_narrowing.h)
// reports it as an error. (g++ instead gives an unsuffixed decimal
// `__int128` with a pedantic warning, clang `unsigned long long` with a
// warning; cpplet takes neither extension — design §3.1.)
enum class IntLiteralSize : std::uint8_t { None, Long, LongLong, Size };
struct IntLiteralForm {
    bool is_unsigned = false;     // `u` / `U`
    IntLiteralSize size = IntLiteralSize::None;
    bool non_decimal = false;     // binary, octal or hexadecimal
};
std::optional<target::IntKind> integer_literal_kind(
    std::uint64_t magnitude, IntLiteralForm form, const target::TargetInfo& ti);

// The same for an `IntegerLit` node (its `type_modifiers` carry the `u` /
// `l` / `ll` suffix and `int_literal_form` the base and the `z` suffix;
// `int_value` the magnitude, wrapped negative above INT64_MAX). Nullopt
// for a non-IntegerLit and for a user-defined literal (a call, not a
// literal of builtin type).
std::optional<target::IntKind> integer_literal_kind_of(
    const Node& lit, const target::TargetInfo& ti);

// The IntegerLit encoding of an integral VALUE of kind `k`, for the
// passes that synthesise one (the constant folder, an NTTP argument
// stamped with its parameter's type): `kIntLitExactKind` plus the kind
// itself in `int_literal_form` (and the suffix that names it, where one
// does), so `integer_literal_kind_of` reads `k` back for every value — a
// negative one included (a source literal's magnitude is negative only
// above INT64_MAX). Every integer kind can be stamped — `short`, `char`,
// `wchar_t` included (a non-type argument has its PARAMETER's type,
// [temp.arg.nontype]/2) — except `bool`, which is a BoolLit's (false,
// the node untouched).
bool stamp_int_literal_kind(Node& lit, target::IntKind k);

// [lex.ccon] / [lex.string]: the type of a character literal, and of the
// elements of a string literal, from its encoding prefix (which the lexer
// stashes on `keyword_id`): none `char`, `L` `wchar_t`, `u8` `char8_t`,
// `u` `char16_t`, `U` `char32_t` (`ast_literals::character_kind`, the
// one mapping). The TYPE only — the payload's code units are the target's
// size of that kind (D12, lexer/literal_encoding.h).
target::IntKind character_literal_kind_of(const Node& lit);

// [lex.fcon]/1: a floating literal's type from its suffix (`f` float,
// `l` long double, none double). Nullopt for a non-FloatLit and a
// user-defined literal.
// #2300 T6 S4 — refuse every use of a floating type the target does not
// have, in its g++'s words (builtin_kinds.cpp).
void validate_target_float_kinds(const Node& root, ::Diagnostics& diag,
                                 const target::TargetInfo& ti);
std::optional<target::FloatKind> floating_literal_kind_of(const Node& lit,
                                                          const target::TargetInfo& ti);

// #2300 T5 — stamp every floating literal under `root` whose type's format
// on `ti` is a soft (wider than binary64) format with its exact value in
// that format, rounded once from its spelling (Node::float_ext_*). The
// value identity of such a literal compares the stamp.
void stamp_float_literal_values(Node& root, const target::TargetInfo& ti);
// The same for ONE FloatLit (any other node is left alone): what a pass
// that synthesises a literal after parsing calls (#2574's builtin NaNs).
void stamp_float_literal_value(Node& lit, const target::TargetInfo& ti);
// `decltype(sizeof 0)`, `decltype(0)`: the type is known before any name is, so
// the tree gets it at once — an alias of it is then an alias of a builtin type
// for every pass that asks. An operand that holds a name keeps its decltype.
void name_types_of_constant_decltypes(Node& root, const target::TargetInfo& ti);
// Do two floating literals denote the same value? `float_value` and, for
// a stamped (soft-format) literal, the exact stamp.
bool same_float_literal_value(const Node& a, const Node& b);

// [dcl.enum]/7 for an enumeration WITHOUT a fixed underlying type, given
// the least and greatest enumerator values (`hi_is_u64`: `hi` is the bit
// pattern of a value above INT64_MAX; an empty list passes 0, 0): the
// type the TARGET ABI stores it in (`TargetInfo::enum_underlying_policy`
// — on every Itanium description the first of unsigned int, unsigned
// long, unsigned long long holding every value when none is negative,
// else the first of int, long, long long holding both; #2314). This is
// `sizeof` and `std::underlying_type`; it is NOT the promotion, which
// `unfixed_enum_promoted_kind` answers. Nullopt when no type holds them.
std::optional<target::IntKind> unfixed_enum_underlying_kind(
    std::int64_t lo, std::int64_t hi, bool hi_is_u64,
    const target::TargetInfo& ti);

// The same for an enumeration whose head carries GNU `packed` (ast.h
// `gnu_packed_enum`): the first of unsigned char, unsigned short,
// unsigned int, unsigned long, unsigned long long holding every value
// when none is negative, else the first of signed char, short, int,
// long, long long holding both — GCC's and Clang's choice on every
// target (`enum [[gnu::packed]] { A = -1, B = 127 }` is a `signed
// char`, `{ A = 300 }` an `unsigned short`). Nullopt when none does.
std::optional<target::IntKind> packed_enum_underlying_kind(
    std::int64_t lo, std::int64_t hi, bool hi_is_u64,
    const target::TargetInfo& ti);

// [conv.prom]/3 for the same enumeration: the first of int, unsigned int,
// long, unsigned long, long long, unsigned long long that can represent
// every value of its RANGE ([dcl.enum]/8) — a language rule, the same on
// every ABI. Every ladder kind has a full-width range, so holding the
// least and greatest enumerators is holding the range. `enum { a = 1 }`
// promotes to `int` though it is stored in `unsigned int`. Nullopt when
// none does.
std::optional<target::IntKind> unfixed_enum_promoted_kind(
    std::int64_t lo, std::int64_t hi, bool hi_is_u64,
    const target::TargetInfo& ti);

// [expr.arith.conv]/1.4 for two FLOATING kinds: the one of greater
// floating-point conversion rank ([conv.rank]/2 — `float` < `double` <
// `long double`; an extended kind ranks by its format's set of values
// against each standard kind's, on the target), and of two of equal rank
// the one of greater subrank (the extended one). Nullopt when the ranks
// are unordered (`_Float16` and `__bf16`): the expression is ill-formed.
std::optional<target::FloatKind> usual_arithmetic_float_kind(
    target::FloatKind a, target::FloatKind b, const target::TargetInfo& ti);

// #2574 — GCC's floating special-value builtins `__builtin_huge_val*`,
// `__builtin_inf*`, `__builtin_nan*`, `__builtin_nans*`: the suffix names
// the result's kind (none `double`, `f` `float`, `l` `long double`,
// `f16` / `f32` / `f64` / `f128` the `_FloatN`, `q` `__float128`, `f16b`
// `__bf16` — `__builtin_nansf16b` alone, the only one GCC 13 has), the
// base the value. Nullopt for any other name.
struct BuiltinFloatSpecial {
    enum class What { Inf, QuietNaN, SignalingNaN };
    target::FloatKind kind;
    What what;
};
std::optional<BuiltinFloatSpecial> builtin_float_special(std::string_view name);

// [conv.rank]/2: do two floating kinds have EQUAL floating-point
// conversion rank on the target (`float` and `_Float32`, `double` and
// `_Float64`; a kind with itself)? The question [over.ics.rank]/4.3 asks
// of a floating argument's conversions (#2571).
bool equal_floating_conversion_rank(target::FloatKind a, target::FloatKind b,
                                    const target::TargetInfo& ti);

// The `std::size_t` / `std::ptrdiff_t` builtin of the target, as a fresh
// node ([expr.sizeof]/6, [expr.add]/5): `sizeof`, `alignof`, `sizeof...`
// yield `size_type`, a pointer difference `ptrdiff_type`.
NodePtr size_t_type_node(const Node& loc, const target::TargetInfo& ti);
NodePtr ptrdiff_t_type_node(const Node& loc, const target::TargetInfo& ti);

// [expr.sizeof] for a builtin-shaped type node, in bytes: the target's
// size of an integer / floating kind, of a data pointer (`PointerType`;
// a member pointer is not a pointer here), of the referenced type for a
// reference ([expr.sizeof]/2); cv peeled. -1 for every shape the AST
// alone cannot size (classes, unresolved names, arrays, `void`).
std::int64_t builtin_sizeof(const Node& t, const target::TargetInfo& ti);

// [expr.alignof] for the same shapes: the target's alignment of the kind
// (`int_rep` / `float_rep` — i386 `double` is 4, its `sizeof` 8), of a data
// pointer, of the referenced type for a reference (/3), of the element
// for an array (/3); cv peeled. -1 for every shape `builtin_sizeof`
// refuses (classes, unresolved names, `void`).
std::int64_t builtin_alignof(const Node& t, const target::TargetInfo& ti);

// The value of a builtin-shaped `sizeof(T)` / `alignof(T)` node
// (`SizeofExpr` / `SizeofType`; `keyword_id` says which), or -1. The ONE
// reader for the front end's folders that have no symbol table (the
// constant folder, the canonical key speller): before #2300 T4 they
// folded an `alignof` as the operand's SIZE.
std::int64_t builtin_sizeof_or_alignof(const Node& sizeof_node,
                                       const target::TargetInfo& ti);

}  // namespace semantics
