#pragma once

#include "parser/ast.h"
#include "target/target.h"

#include <cstdint>
#include <optional>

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
//     each rule. They take the `TargetInfo` explicitly; only their
//     context-free callers (the constant folder, the key speller) read it
//     through `compilation_target()`.
//
// No overload sets on argument type: an overload set meets #2302 under
// self-interpretation (the sweep compiles this TU with cpplet).
namespace semantics {

// The target of the running compilation — the semantic passes' view of
// the `Target` `Compiler` owns. Installed by `SymbolTable` for its whole
// lifetime (a SymbolTable IS the semantics compilation context, and is
// built from the target: `SymbolTable st(target)`), so every pass, the
// lowering and the context-free helpers below see the same description,
// and two compilations of different targets in one process (the linked
// harness runs many) each see their own. Reading it with no SymbolTable
// alive is an internal error (a loud abort), never a default target: a
// silently assumed LP64 answer is exactly the leak T2 removes.
const target::TargetInfo& compilation_target();

// RAII — what `SymbolTable` holds. Nests (the previous binding is
// restored), so a SymbolTable built while another is alive — a probe, a
// nested compilation — shadows it for its lifetime and no longer.
class CompilationTargetScope {
public:
    explicit CompilationTargetScope(const target::TargetInfo& t);
    ~CompilationTargetScope();
    CompilationTargetScope(const CompilationTargetScope&) = delete;
    CompilationTargetScope& operator=(const CompilationTargetScope&) = delete;

private:
    const target::TargetInfo* previous_;
};

// ---- the mapping ---------------------------------------------------------

// The integer kind a `BuiltinType` node names: `int` + its width /
// sign modifiers, the character types, `bool`. `signed` matters for
// `char` alone ([basic.fundamental]/1). Nullopt for every other node
// (floating, `void`, `auto`, `nullptr_t`, a non-BuiltinType); cv is NOT
// peeled — the caller's type reader does that.
std::optional<target::IntKind> int_kind_of(const Node& t);

// The floating kind a `BuiltinType` names (`long double` arrives as
// `double` + `long`, or `float` + `long`). `std::float32_t` /
// `std::float64_t` (`_Float32` / `_Float64`) are distinct TYPES with no
// kind of their own; for a REPRESENTATION question they answer the kind
// whose format they have ([basic.extended.fp]/2-3: binary32 / binary64),
// and only when the target's `float` / `double` has exactly that format —
// otherwise nullopt. Never use this to compare type identity.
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
// first candidate that holds it. A magnitude no candidate holds would
// need an extended integer type ([lex.icon]/4), which cpplet does not
// model: it gets the first UNSIGNED counterpart of a candidate that holds
// it (g++'s "integer constant is so large that it is unsigned", and the
// pre-T2 answer) — nullopt only when not even that exists.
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
// stamped with its parameter's type): the suffix that names `k` (`u`,
// `l`, `ul`, `ll`, `ull`, none for `int`) plus `kIntLitExactKind`, so
// `integer_literal_kind_of` reads `k` back for every value — a negative
// one included (a source literal's magnitude is negative only above
// INT64_MAX, which the ladder reads as a 64-bit unsigned value).
// False — the node untouched — for a kind no suffix names (narrower than
// `int`, a character type, `bool`, a 128-bit kind): an integer literal
// can never have such a type.
bool stamp_int_literal_kind(Node& lit, target::IntKind k);

// [lex.ccon] / [lex.string]: the type of a character literal, and of the
// elements of a string literal, from its encoding prefix (which the lexer
// stashes on `keyword_id`): none `char`, `L` `wchar_t`, `u8` `char8_t`,
// `u` `char16_t`, `U` `char32_t`. The TYPE only — the bytes of the
// lexer's payload are an encoding of their own (D12 of the inventory).
target::IntKind character_literal_kind_of(const Node& lit);

// [lex.fcon]/1: a floating literal's type from its suffix (`f` float,
// `l` long double, none double). Nullopt for a non-FloatLit and a
// user-defined literal.
std::optional<target::FloatKind> floating_literal_kind_of(const Node& lit);

// [dcl.enum]/7 for an enumeration WITHOUT a fixed underlying type, given
// the least and greatest enumerator values (`hi_is_u64`: `hi` is the bit
// pattern of a value above INT64_MAX; an empty list passes 0, 0): the
// first of int, unsigned int, long, unsigned long, long long, unsigned
// long long that holds both — the same type [conv.prom]/3 promotes the
// enumeration to, so one answer serves storage and promotion. Nullopt
// when none does.
std::optional<target::IntKind> unfixed_enum_underlying_kind(
    std::int64_t lo, std::int64_t hi, bool hi_is_u64,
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

}  // namespace semantics
