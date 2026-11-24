#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// The target description (#2300; design: docs/design/target-abi.md §3).
//
// The bottom of the dependency graph: nothing here includes anything else
// from src/, and nothing here may use what cpplet cannot itself compile —
// no `__int128`, no host `long double`, no compiler builtins — because the
// self-interp sweep compiles every src/ TU under cpplet.
//
// A target is DATA: one table-driven `TargetInfo` per description, queried
// by kind, never by width (§0 decision 7: `int_rep(IntKind::Long)`, not
// "64"). `Target` is the object a compilation selects: the `TargetInfo`
// and the C++ ABI built on it (`CXXABI`, cxx_abi.h, T4) — no interface
// lands ahead of its first caller (§4, last paragraph). Its first
// consumer is the preprocessor (T1, §3.2):
// `TargetInfo::predefine_macros` publishes the description as the
// GCC/Clang-compatible predefined macros std/ derives everything from.
//
// There is no "current target": `Compiler` owns the selected one and the
// IR `Module` carries it (`Module::target`), so two compilations of
// different targets in one process — the linked harness runs many — never
// see each other's.
namespace target {

// Every scalar kind the C and C++ type systems distinguish. A kind is
// IDENTITY; its width and signedness are target facts. `_BitInt(N)` is a
// separate type constructor (the width is in the type), not an IntKind.
enum class IntKind : std::uint8_t {
    Bool, Char, SChar, UChar, WChar, Char8, Char16, Char32,
    Short, UShort, Int, UInt, Long, ULong, LongLong, ULongLong,
    Int128, UInt128,
};
constexpr std::size_t kIntKindCount = 18;
static_assert(kIntKindCount == static_cast<std::size_t>(IntKind::UInt128) + 1,
              "the IntKind tables are sized by kIntKindCount");

// `Float128` is ISO `_Float128`, `GnuFloat128` GNU `__float128`: two types
// (g++ overloads on them) of one format where a target has both (x86),
// and a target may have either without the other (aarch64: `_Float128`
// only). Whether a target HAS a kind is its fact (`float_present`).
// `Float32` / `Float64` are ISO `_Float32` / `_Float64` (`std::float32_t`
// / `std::float64_t`), types of their own (#2571) that share `float` /
// `double`'s format on every described target but never their identity:
// g++ overloads on them, and `float + _Float32` is a `_Float32`
// ([conv.rank]/2.5: equal rank, greater subrank).
enum class FloatKind : std::uint8_t {
    Float, Double, LongDouble, Float16, BFloat16, Float128, GnuFloat128,
    Float32, Float64,
};
constexpr std::size_t kFloatKindCount = 9;
static_assert(kFloatKindCount == static_cast<std::size_t>(FloatKind::Float64) + 1,
              "the FloatKind tables are sized by kFloatKindCount");

enum class FloatFormat : std::uint8_t {
    IEEEHalf, BFloat16, IEEESingle, IEEEDouble,
    X87DoubleExtended, IEEEQuad, PPCDoubleDouble,
};
constexpr std::size_t kFloatFormatCount = 7;
static_assert(kFloatFormatCount == static_cast<std::size_t>(FloatFormat::PPCDoubleDouble) + 1,
              "the FloatFormat tables are sized by kFloatFormatCount");

// #2300 T6 S2 — what a NaN result IS. IEEE 754 fixes when an operation
// returns a NaN but leaves its sign and which operand's payload survives
// to the implementation (6.2.3), and the implementations differ: the
// executor answers them as the TARGET does, never as the host it runs on
// (cpplet on an aarch64 host must still give x86's answer for x86_64).
// Every value is read off the target's own hardware and C library
// (tools/nan-oracle.sh: x86 natively, aarch64 under qemu).
enum class NanPropagation : std::uint8_t {
    Unset,           // no rules: the executor refuses (a description bug)
    // SSE: the first operand if it is a NaN, else the second, quieted —
    // a signalling second operand does not win over a quiet first.
    FirstNaN,
    // AArch64 (FPCR.DN = 0, Linux's default) and libgcc's soft-fp: the
    // first signalling NaN operand, else the first quiet one, quieted.
    SignalingFirst,
    // x87 (Intel SDM vol. 1, table 4-7): an SNaN and a QNaN give the
    // QNaN; two of a kind the larger significand, of two equal ones the
    // positive; an invalid encoding is an invalid operand.
    X87,
    // x86's libgcc soft-fp (`_FP_CHOOSENAN`, binary128): as X87, except
    // that of two equal significands the OPERATION decides — `+` and `*`
    // the first operand, `-` and `/` the second (measured: the x87 unit
    // takes the positive one; tools/quad-oracle.sh).
    SoftFp,
};
// #2300 T6 S4 — how a conversion from x87's format READS its source (the
// J bit): the operation the target emits for it decides — the x87 unit
// (FLD / FSTP) or libgcc soft-fp's routines. Stated per destination
// format (`TargetInfo::x87_conversion_reading`); ir/softfloat.h
// (`X87Reading`) documents each reading.
enum class X87Reading : std::uint8_t { Unset, Unit, IgnoreJ };

// The NaN operand a fused multiply-add's result carries — `fma(a, b, c)`
// with a NaN among its operands (a C-library fact: which code runs is
// glibc's choice, per CPU on x86_64).
enum class FmaNanOrder : std::uint8_t {
    Unset,
    // glibc's x87 fmal: `propagation` over the product's operands (a, b),
    // then over that and the addend.
    ProductFirst,
    // glibc's binary32 / binary64 fma on x86 (x86_64 with FMA3, and
    // i386; measured): the first NaN of b, a, c, quieted — signalling or
    // not (the FMA3 instruction's operand order).
    FirstOfBAC,
    // libgcc soft-fp's FP_FMA (glibc's fmaf128, binary128 on x86): the
    // product's NaN — two NaN factors chosen by `propagation` over '*',
    // one quieted, an invalid `inf * 0` the DEFAULT NaN — then that and a
    // NaN addend by `propagation` over '+' (measured, all 729 combinations
    // of {2, ±qNaN, ±sNaN} x 3; tools/quad-oracle.sh).
    SoftFp,
    // AArch64 FMADD (FPProcessNaNs3 over addend, op1, op2): the first
    // signalling NaN of addend, op1, op2, else the first quiet one; and a
    // quiet NaN addend of an `inf * 0` product gives the DEFAULT NaN.
    AddendFirst,
};
// lrint / llrint / lround / llround of a value whose rounded result does
// not fit the destination (a NaN, an infinity, |result| >= 2^(N-1)): the
// C standard leaves the result unspecified, the targets differ (#2300 T6
// S5, measured with each triple's g++ and glibc, every format):
//   Indefinite      the integer indefinite, -2^(N-1), whatever the value
//                   (x86: cvtsd2si / fistp, every format).
//   Saturate        the nearest bound by sign, a NaN 0 (AArch64's FCVTZS:
//                   binary32 / binary64).
//   SaturateBySign  the nearest bound by sign, a NaN's included; a
//                   positive value that only ROUNDS to 2^(N-1) wraps to
//                   -2^(N-1) (glibc's ldbl-128 code: its integer path
//                   overflows, |x| >= 2^(N-1) goes through the soft-fp
//                   conversion — binary128, x86 and aarch64 alike).
enum class IntOutOfRange : std::uint8_t { Unset, Indefinite, Saturate, SaturateBySign };
// fmin / fmax of two EQUAL operands (`fmax(+0, -0)`): a C-library fact.
enum class MinMaxEqual : std::uint8_t {
    Unset,
    Second,         // glibc on x86_64 (maxsd / minsd): the second operand
    First,          // glibc's i386 code: the first
    X87Fcmov,       // glibc's x86_64 fmaxl / fminl (fcmov): fmax y, fmin x
    OrderedZeros,   // AArch64 FMAXNM / FMINNM: -0 < +0
};
// The two-operand <cmath> functions whose NaN result, when both operands
// are NaNs, is the C library's choice — one entry each in
// `NanRules::libm` (#2300 T6 S2 review F1: glibc chooses PER FUNCTION;
// i386's fmax returns the first NaN where its fmod follows x87).
enum class LibmFn : std::uint8_t {
    NextAfter,   // nextafter, and nexttowardl (glibc's is nextafterl)
    NextToward,  // nexttoward / nexttowardf of a NaN: glibc's `x + y` in
                 // long double. `quiets_args`, per x's format: x reaches
                 // the add quiet (widened through x87's `fld`: binary64 on
                 // x86) or signalling (added from memory: binary32 on
                 // x86, measured); `two_nan`, in the long double format:
                 // the add's choice
    Fmod,
    Remainder,
    Remquo,      // its own entry: glibc's remquo is not its remainder
                 // (x86_64 binary64: the first NaN against the second)
    Atan2,
    Pow,
    Hypot,       // the two-operand hypot (C++17's three-operand one is
                 // the C++ library's code, std/cmath `__hypot3`)
    FminFmax,
    Fdim,
    MinMax23,    // the eight C23 fmaximum / fminimum functions
};
constexpr std::size_t kLibmFnCount = 11;
// Which NaN such a function returns when BOTH operands are NaNs (one NaN
// operand is always that NaN, quieted).
enum class LibmTwoNan : std::uint8_t {
    Unset,
    // glibc's `x op y`: `propagation` over (x, y).
    Arithmetic,
    // `propagation` over (y, x): glibc's `y op x` (atan2 everywhere;
    // nextafter and binary64 remainder on x86_64 — under SSE's rule the
    // second NaN, quieted).
    Swapped,
    // the first operand, quieted (glibc's i386 fmax / fmin / pow).
    First,
    // x87 over (x quieted, y as it is): glibc's i386 hypotf / nextafterf,
    // which load x into x87 (quieting it) and add y from memory — a
    // signalling y loses to the quiet x.
    X87LoadedFirst,
    // a signalling NaN among them: `x op y` (`propagation` over (x, y));
    // two quiet NaNs: the first — glibc's generic fmin / fmax template
    // (`issignaling (x) || issignaling (y)` → `x + y`, else the non-NaN
    // or x), binary128's fminf128 / fmaxf128 (measured).
    SignalingArithmeticElseFirst,
};
struct LibmNanFn {
    LibmTwoNan two_nan = LibmTwoNan::Unset;
    // A signalling NaN argument reaches this function QUIET (as
    // `NanRules::libm_quiets_args`; i386's binary32 powf / hypotf read
    // their operands' bits, so `powf(sNaN, 0)` is a NaN there).
    std::optional<bool> quiets_args;
};
// Every field is a FACT the description states: an unset one is a loud
// internal error wherever it is read (`nan_fact`, the enums' Unset arms),
// and the registry refuses a description whose rules for a format it
// uses are incomplete (`Target::Target`) — no field silently means "what
// x86 does" (#2300 T6 S2 review F4).
struct NanRules {
    NanPropagation propagation = NanPropagation::Unset;
    // The sign of the default NaN an invalid operation produces (`inf -
    // inf`, `0 * inf`, `sqrt(-1)`): x86's "real indefinite" is negative,
    // AArch64's default NaN positive.
    std::optional<bool> default_negative;
    // The default NaN's payload: the quiet bit alone (the hardware units
    // measured: SSE, x87, the AArch64 FPU — and x86's libgcc soft-fp), or
    // EVERY fraction bit set (AArch64's libgcc soft-fp, `_FP_NANFRAC_Q`:
    // aarch64's binary128 `inf - inf` is 7fff ffff … ffff, measured under
    // qemu-aarch64; #2300 T6 S5).
    std::optional<bool> default_payload_all_ones;
    // Of two NaN operands of a COMMUTATIVE operator (`+`, `*`), the rule
    // above is applied to (b, a): what g++ makes of `a + b` for
    // `_Float16` / `__bf16` on x86_64 — it widens both to binary32 and
    // hands SSE the second operand first (`-` and `/` keep their order;
    // measured, tools/nan-oracle.sh's binary16 / bfloat16 leg). False
    // for every other format of every target (measured). Read by the soft
    // engine's operators; a hardware-computed format must state false.
    std::optional<bool> commutative_operands_swapped;
    FmaNanOrder fma = FmaNanOrder::Unset;
    // ---- the C library's <cmath> in this format (glibc's code for the
    // target; tools/nan-oracle.sh)
    LibmNanFn libm[kLibmFnCount];
    MinMaxEqual libm_minmax_equal = MinMaxEqual::Unset;
    // lrint / llrint / lround / llround out of range (`IntOutOfRange`).
    IntOutOfRange libm_lrint_out_of_range = IntOutOfRange::Unset;
    // glibc computes this format's functions with x87 code: the x87
    // `long double` on x86, and binary32 / binary64 on i386. Its NaN and
    // special-value choices are x87's (floor / ceil / trunc / rint quiet a
    // signalling NaN, acos drops a NaN's sign, log of a negative is +NaN,
    // a signalling NaN beats a number in fmaximum_num, …).
    std::optional<bool> libm_x87;
    // A binary32 / binary64 argument reaches a function with no `libm`
    // entry through the x87 stack (glibc's i386 code loads, and returns,
    // every float in x87): a signalling NaN argument arrives QUIET.
    std::optional<bool> libm_quiets_args;
    // The domain error of log / log2 (and, apart, of log10) of a negative
    // number: true when the library GENERATES it (`(x - x) / 0`: the
    // default NaN, of `default_negative`'s sign), false when it returns
    // the positive `NAN` constant. glibc's binary32 / binary64 log and
    // log2 generate it; its log10 and its x87 code return the constant
    // (measured).
    std::optional<bool> libm_log_nan_generated;
    std::optional<bool> libm_log10_nan_generated;
    // Likewise for asin / acos of |x| > 1 (and acos(±inf)), and for
    // tgamma of a negative integer or -inf: generated (the default NaN)
    // or the positive constant. glibc's binary32 / binary64 / x87 code
    // returns the constant; its ldbl-128 code (binary128) generates it —
    // so on x86 binary128's is NEGATIVE (#2300 T6 S3 review, measured).
    std::optional<bool> libm_asin_acos_nan_generated;
    std::optional<bool> libm_tgamma_nan_generated;
    // Likewise for sqrt of a negative, acosh / atanh out of domain, fmod /
    // remainder of an infinity or by zero (remquo is computed apart and
    // always generates), and pow of a negative to a non-integer: true on
    // x86 in every format (measured, the default NaN negative); false for
    // aarch64's binary128 `long double`, whose glibc wrappers return the
    // positive `NAN` constant there while its soft-fp default NaN has
    // every fraction bit set (#2300 T6 S5, measured under qemu).
    std::optional<bool> libm_sqrt_nan_generated;
    std::optional<bool> libm_acosh_atanh_nan_generated;
    std::optional<bool> libm_fmod_remainder_nan_generated;
    std::optional<bool> libm_pow_nan_generated;
    // log1p of a NaN returns it WITHOUT its sign (glibc's ldbl-128 log1p;
    // its other formats' keep the sign — measured).
    std::optional<bool> libm_log1p_nan_unsigned;
    // ilogb of a zero and of a NaN: true when both are INT_MIN (glibc's
    // __FP_LOGB0_IS_MIN / __FP_LOGBNAN_IS_MIN: x86, i386 and x86_64,
    // every format), false when FP_ILOGB0 is -INT_MAX and FP_ILOGBNAN
    // INT_MAX (glibc's generic bits/fp-logb.h: aarch64, every format).
    // Measured with each triple's gcc and glibc (#2300 T6 S6).
    std::optional<bool> libm_ilogb_int_min;

    // The format has rules at all (a format the target never names has
    // none, and an operation that needs them is refused).
    bool set() const { return propagation != NanPropagation::Unset; }
    // The first field left unset, or nullptr — what `Target::Target`
    // checks for every format the description uses.
    const char* first_unset() const;
    const LibmNanFn& fn(LibmFn f) const { return libm[static_cast<std::size_t>(f)]; }
    LibmNanFn& fn(LibmFn f) { return libm[static_cast<std::size_t>(f)]; }
};
// A boolean NaN fact, or a loud internal error when the description left
// it unset (`what` names it).
inline bool nan_fact(const std::optional<bool>& v, const char* what) {
    if (!v)
        throw std::logic_error(std::string("target NaN rules: '") + what
                               + "' is unset (a description bug)");
    return *v;
}
// The value bits of a format (80 for x87: sign, 15 exponent bits, a 64-bit
// significand with its explicit integer bit). The ONE source of a floating
// kind's `width_bits`: the registry derives it, so a description cannot
// claim a width its format does not have.
std::uint16_t format_width_bits(FloatFormat f);
// The format's name (`X87DoubleExtended`) — `--dump-target`'s comments
// and the executor's "floating format not implemented" refusal (T5).
const char* format_name(FloatFormat f);
// The decimal parameters of a binary format in C's <float.h> convention
// ([c.limits]/C 5.2.4.2.2): `mant_dig` significand digits p (the hidden
// bit included), `max_exp` = emax + 1 and `min_exp` = emin + 1, so the
// largest finite value is (1 - 2^-p) * 2^max_exp and the smallest normal
// 2^(min_exp - 1). The ONE source of the published `__FLT_*__` /
// `__DBL_*__` / `__LDBL_*__` set; every constant is derived from these
// (predefine_macros.cpp), never spelled. `mant_dig == 0`: no parameters
// (PPCDoubleDouble is not binary-exponent-regular; no description names it).
struct FormatParams {
    int mant_dig = 0;
    int max_exp = 0;
    int min_exp = 0;
    bool has_denorm = false;
    bool has_infinity = false;
    bool has_quiet_nan = false;
};
FormatParams format_params(FloatFormat f);
enum class Endian : std::uint8_t { Little, Big };
// The architecture and operating system of a triple: what the arch/OS
// macros (`__x86_64__`, `__linux__`, …) are derived from. `X86` is the
// 32-bit i386/i686 description (§7); `AArch64` the 64-bit Arm
// architecture's A64 state (#2300 T6 S5).
enum class Arch : std::uint8_t { X86, X86_64, AArch64 };
// The ONE macro that names the architecture, the one GCC and Clang both
// define (`__x86_64__`, `__i386__`): what `--dump-target` asserts. The
// whole family (`__amd64__`, `__i686__`, …) is `predefine_macros`'.
const char* arch_macro(Arch a);
enum class OS : std::uint8_t { Linux };
// The environment (C library ABI) of the triple: `-gnu` is glibc, which
// the typedef choices below and `__gnu_linux__` follow.
enum class Environment : std::uint8_t { GNU };
// Function pointers may live in a different space than data pointers.
enum class AddressSpace : std::uint8_t { Data, Code };
constexpr std::size_t kAddressSpaceCount = 2;
static_assert(kAddressSpaceCount == static_cast<std::size_t>(AddressSpace::Code) + 1,
              "the AddressSpace table is sized by kAddressSpaceCount");
// How a bit-field is placed and what it contributes to its record:
//   * `SysV` — the x86 psABIs (g++ / clang on x86_64 and i386): a
//     bit-field packs at the next bit unless it would cross a boundary of
//     its declared type's size from an offset aligned to that type, width
//     0 closes the unit, and an UNNAMED bit-field pads without raising the
//     record's alignment.
//   * `AAPCS64` — the Arm 64-bit procedure call standard (§10.1.8 / C++
//     ABI for AArch64; g++ and clang): the same placement, but every
//     bit-field, named or not and of any width, raises the record's
//     alignment to its declared type's (`struct { char a; int : 0; char
//     b; }` is 8 bytes aligned 4, SysV's 5 aligned 1 — measured under
//     qemu-aarch64 with aarch64-linux-gnu-g++).
//   * `Microsoft` — named for a description to come; no layout yet.
enum class BitFieldPolicy : std::uint8_t { SysV, Microsoft, AAPCS64 };
// [dcl.enum]/7 leaves the underlying type of an enumeration with no fixed
// type to the implementation, as long as it holds every enumerator. The
// choice is an ABI fact (it is `sizeof` and `std::underlying_type` of the
// enumeration), so a description names it, as it names `BitFieldPolicy`:
//   * `UnsignedIfNonNegative` — GCC / Clang on every Itanium target: the
//     first of `unsigned int`, `unsigned long`, `unsigned long long`
//     holding every value when none is negative, else the first of
//     `int`, `long`, `long long` (`enum { a = 1 }` is `unsigned int`,
//     `enum { a = 1LL << 32 }` `unsigned long` on LP64, `unsigned long
//     long` on ILP32 — g++, clang++, g++ -m32 and clang --target=i386).
// Its integral PROMOTION is not a target choice: [conv.prom]/3 promotes
// by the enumeration's value range (`semantics::unfixed_enum_promoted_
// kind`), so `enum { a = 1 }` promotes to `int` everywhere (#2314).
enum class EnumUnderlyingPolicy : std::uint8_t { UnsignedIfNonNegative };

// Where `predefine_macros` sends the macros. The preprocessor implements
// it (src/preprocessor/); `name` is the macro name, followed directly by a
// parameter list for a function-like macro (`__INT64_C(c)`), `body` the
// replacement list as source text — both exactly as after `#define`.
class MacroSink {
public:
    virtual void define(const std::string& name, const std::string& body) = 0;

protected:
    ~MacroSink() = default;
};

// The representation of one scalar kind, in bits (`width_bits` — the
// VALUE bits: 80 for x87 `long double`, 1 for `bool`) and bytes (`size`
// is the storage size, `sizeof`; `align` is `alignof`, the ABI alignment
// — NOT the larger "preferred" alignment `__alignof__` reports for a
// standalone i386 `double`).
//
// `width_bits == 0` means the kind does not exist on this target
// (`__int128` on i386); every other field is then 0 too.
struct ScalarRep {
    std::uint16_t width_bits = 0;
    std::uint16_t size = 0;
    std::uint16_t align = 0;
};

// The language-neutral layer: data model, float formats, byte order, the
// C library's typedef choices. Built only by the registry (target.cpp);
// consumers read it through the queries, which are table reads — the
// interpreter's arithmetic will ask them on its hot path (T5).
struct TargetInfo {
    // The canonical triple of the description, whatever alias selected it.
    std::string triple;
    Arch arch = Arch::X86_64;
    OS os = OS::Linux;
    Environment environment = Environment::GNU;
    std::uint8_t char_bit = 8;  // 8 for every description; asserted by the heap
    Endian endian = Endian::Little;

    ScalarRep int_rep(IntKind k) const { return int_reps[index(k)]; }
    // Char and WChar are the target-dependent ones; the rest are fixed by
    // the language but answered here too, so a consumer never special-
    // cases a kind.
    bool is_signed(IntKind k) const { return int_signed[index(k)]; }
    // A kind the target does not HAVE has no format: asking is an internal
    // error (#2300 T6 S4), never a default (the zero format is binary16).
    // The front end diagnoses a use of such a type first
    // (validate_target_float_kinds), so a reader that reaches this throw
    // skipped the presence question.
    FloatFormat float_format(FloatKind k) const {
        if (float_presence[index(k)] != Presence::Present) absent_float_kind(k);
        return float_formats[index(k)];
    }
    bool has_float(FloatKind k) const { return float_presence[index(k)] == Presence::Present; }
    [[noreturn]] static void absent_float_kind(FloatKind k);
    // x87: width 80, size 16 (LP64) / 12 (i386).
    ScalarRep float_rep(FloatKind k) const { return float_reps[index(k)]; }
    ScalarRep pointer_rep(AddressSpace s) const { return pointer_reps[index(s)]; }

    // The types the standard library's typedefs name ([support.types],
    // [cstdint.syn]) — a C library ABI fact (glibc's choices for -gnu),
    // so it lives here. `int_least` / `int_fast` / `int_exact` are indexed
    // 8/16/32/64 → 0..3 and hold the SIGNED kind; the unsigned typedef is
    // its unsigned counterpart ([cstdint.syn]/3).
    // No defaults that look like an answer: an unset field reads `Bool`,
    // which every oracle rejects.
    IntKind size_type = {};
    IntKind ptrdiff_type = {};
    IntKind intptr_type = {};
    IntKind uintptr_type = {};
    IntKind intmax_type = {};
    IntKind uintmax_type = {};
    IntKind wint_type = {};
    // The type C's `wchar_t` typedef names (`__WCHAR_TYPE__`): the C
    // library's choice, NOT the C++ kind `WChar`, which has its own
    // identity and only shares width and signedness with it. glibc: `int`
    // on x86_64, `long` on i386 (clang says `int` there — a documented
    // divergence, design §3.2).
    IntKind wchar_type = {};
    IntKind sig_atomic_type = {};  // C's `sig_atomic_t` ([csignal.syn])
    // The C library's other ABI typedefs ([ctime.syn], [cstdio.syn],
    // [csetjmp.syn]) — glibc's: `time_t` and `clock_t` are `long` on every
    // glibc description, `off_t` (the position in `fpos_t`) `long`, and
    // `jmp_buf`'s register save area `__jmp_buf` is `jmp_buf_count`
    // elements of `jmp_buf_elem` — glibc's per-architecture choice
    // (bits/setjmp.h: x86_64 `long[8]`, i386 `int[6]`), described as the
    // element kind and the count, never as a count of some fixed type. No
    // compiler predefines these, so they are published under cpplet's own
    // names (`__CPPLET_TIME_TYPE__`, … — design §3.2).
    IntKind time_type = {};
    IntKind clock_type = {};
    IntKind off_type = {};
    IntKind jmp_buf_elem = {};
    std::uint8_t jmp_buf_count = 0;
    IntKind int_least[4] = {};
    IntKind int_fast[4] = {};
    IntKind int_exact[4] = {};

    std::uint16_t max_align = 0;          // alignof(max_align_t)
    // sizeof(max_align_t): GCC's <stddef.h> struct is {long long, long
    // double} plus, on i386, a __float128 member, each at its PREFERRED
    // alignment (not modelled) — 32 on x86_64, 48 on i386 (g++; clang's
    // i386 one is 24). A fact, so std/cstddef needs no layout guess.
    std::uint16_t max_align_size = 0;
    std::uint16_t default_new_align = 0;  // __STDCPP_DEFAULT_NEW_ALIGNMENT__
    // #2300 T7a — the process image of a program this target RUNS: where
    // the executor's virtual address space (src/backends/address_space.h)
    // places functions and data. The OS's layout (the ELF text base, the
    // user data range), not a compiler fact: no predefined macro or
    // `--dump-target` assertion publishes it. Null is 0 and below
    // `code_base` nothing is ever allocated.
    struct AddressLayout {
        std::uint64_t code_base = 0, code_limit = 0;   // [base, limit)
        std::uint64_t data_base = 0, data_limit = 0;
    };
    AddressLayout address_layout;
    // The alignment of a function's address in the executor's code
    // region. NOT an ABI fact (the psABIs require none beyond the
    // instruction set's): the value g++ / clang give a function entry at
    // -O2 on this target, which a program comparing function addresses
    // may observe; an implementation choice like the layout above.
    std::uint16_t function_align = 0;
    // In BITS, as clang's MaxAtomicInlineWidth: the widest object an
    // atomic operation handles without a lock (`__atomic_always_lock_free`).
    std::uint16_t max_atomic_inline_width = 0;
    // C's FLT_EVAL_METHOD ([c.limits]/C 5.2.4.2.2/9): 0 = every operation
    // in its own type (SSE on x86_64), 2 = in long double (x87 on i386).
    std::int8_t flt_eval_method = 0;
    // The kind an operation of kind `k` is EVALUATED in under
    // `flt_eval_method` (`k` itself when the method keeps it): 1 widens
    // `float`'s format to `double`, 2 `float`'s and `double`'s to `long
    // double`. By FORMAT, as g++'s excess-precision rule (by machine
    // mode), so `_Float32` / `_Float64` widen as `float` / `double` do
    // (#2571). The ONE answer for every consumer (#1052).
    FloatKind evaluation_float_kind(FloatKind k) const {
        if ((flt_eval_method != 1 && flt_eval_method != 2) || !has_float(k)) return k;
        const FloatFormat f = float_format(k);
        if (flt_eval_method == 1)
            return f == float_format(FloatKind::Float) ? FloatKind::Double : k;
        return f == float_format(FloatKind::Float)
                       || f == float_format(FloatKind::Double)
                   ? FloatKind::LongDouble
                   : k;
    }
    // #2300 T6 S2 — the NaN rules of each floating FORMAT on this target
    // (the soft engine and the host arithmetic both ask by format). A
    // format the target never names has no rules (`!set()`), and an
    // operation that needs them is refused.
    const NanRules& nan_rules(FloatFormat f) const {
        return nan_rules_by_format[static_cast<std::size_t>(f)];
    }

    // The alignment of a (non-bit-field) member of this kind inside a
    // record. Equal to `align` on both T0 descriptions — C++ `alignof` of
    // an i386 `double` is already the member alignment 4 — but kept apart
    // because it is the question the layout engine asks
    // (`ItaniumCXXABI::layout`, T4), and the targets where it differs (AIX
    // power alignment) answer it here.
    std::uint16_t record_field_align(IntKind k) const { return int_field_align[index(k)]; }
    std::uint16_t record_field_align(FloatKind k) const { return float_field_align[index(k)]; }
    BitFieldPolicy bitfield_policy = BitFieldPolicy::SysV;
    EnumUnderlyingPolicy enum_underlying_policy =
        EnumUnderlyingPolicy::UnsignedIfNonNegative;

    // Publish the description as the predefined macros of a GCC/Clang
    // compatible preprocessor (design §3.2; predefine_macros.cpp): the
    // `__SIZEOF_*__` / `__*_TYPE__` / `__*_MAX__` / `__*_WIDTH__` set, the
    // data-model, arch, OS and byte-order macros, the `__FLT_*__` family
    // and the alignment and atomics facts — every value derived from the
    // tables here, none spelled per target. `--dump-predefined-macros`
    // prints them, tools/target-oracle.sh compares them with the oracles.
    void predefine_macros(MacroSink& sink) const;

    // ---- the tables behind the queries (filled by the registry) ----------
    ScalarRep int_reps[kIntKindCount] = {};
    bool int_signed[kIntKindCount] = {};
    std::uint16_t int_field_align[kIntKindCount] = {};
    FloatFormat float_formats[kFloatKindCount] = {};
    // Whether the target has each floating kind, stated per description
    // (`set_float` / `set_float_absent`; `Target::Target` refuses one left
    // unset): GCC i686 has no `_Float16` / `__bf16`, aarch64 no
    // `__float128` — measured with each triple's g++.
    enum class Presence : std::uint8_t { Unset, Present, Absent };
    Presence float_presence[kFloatKindCount] = {};
    // How a conversion from the x87 format to each format reads its J bit
    // (X87Reading): stated for every present format other than x87's own
    // on a target that has x87 (`Target::Target` checks); unread elsewhere.
    X87Reading x87_reading_by_format[kFloatFormatCount] = {};
    X87Reading x87_conversion_reading(FloatFormat to) const {
        return x87_reading_by_format[static_cast<std::size_t>(to)];
    }
    ScalarRep float_reps[kFloatKindCount] = {};
    std::uint16_t float_field_align[kFloatKindCount] = {};
    ScalarRep pointer_reps[kAddressSpaceCount] = {};
    NanRules nan_rules_by_format[kFloatFormatCount] = {};

    static std::size_t index(IntKind k) { return static_cast<std::size_t>(k); }
    static std::size_t index(FloatKind k) { return static_cast<std::size_t>(k); }
    static std::size_t index(AddressSpace s) { return static_cast<std::size_t>(s); }
};

class CXXABI;

// The documented variants of the Itanium C++ ABI a description selects —
// parameters of the family's one implementation (`ItaniumCXXABI`), never
// a subclass per triple. Every field is stated by each description
// (`Target::Target` refuses an unset one).
struct ItaniumVariant {
    // Where a pointer to member function `{ptr, adj}` marks its VIRTUAL
    // form:
    //   InPtr  the generic ABI (§2.3): `ptr` is 1 + the slot's vtable
    //          offset (odd), `adj` the `this` adjustment; a non-virtual
    //          `ptr` is the function's address (even).
    //   InAdj  the ARM variant (C++ ABI for the Arm 64-bit Architecture
    //          §3.2.1; GCC `ptrmemfunc_vbit_in_delta`, clang
    //          `UseARMMethodPtrABI`): `ptr` is the vtable offset itself
    //          and `adj` is 2 * adjustment + 1; a non-virtual `adj` is
    //          2 * adjustment. Code addresses need no free low bit.
    // Measured: `&B::w` (the second virtual) is {9, 0} under x86_64 g++
    // and {8, 1} under aarch64-linux-gnu-g++ + qemu.
    enum class VirtualBit : std::uint8_t { Unset, InPtr, InAdj };
    VirtualBit member_function_virtual_bit = VirtualBit::Unset;
};

// What a compilation selects: the language-neutral description and the
// C++ ABI built on it (cxx_abi.h, #2300 T4). The `Target` OWNS its
// `CXXABI`, which reads `info` — so a `Target` is built in place by the
// registry and never copied or moved (the ABI would keep reading the
// source's `info`).
class Target {
public:
    // The C++ ABI family of a description; its variants are parameters of
    // the family's implementation (`ItaniumVariant`).
    enum class CXXABIKind : std::uint8_t { Itanium };

    Target(TargetInfo ti, CXXABIKind abi_kind, ItaniumVariant itanium);
    ~Target();
    Target(const Target&) = delete;
    Target& operator=(const Target&) = delete;

    TargetInfo info;

    // Record layout and member-pointer representation (T4); later the
    // vtable layout, the member-pointer encoding, the array cookie, class
    // passing and the RTTI model (design §4).
    const CXXABI& cxx_abi() const { return *cxx_abi_; }

private:
    const CXXABI* cxx_abi_ = nullptr;   // owned
};

// The registry. Accepted spellings — kept small on purpose:
//
//   x86_64-unknown-linux-gnu   (canonical; the default, §0 decision 3)
//   x86_64-pc-linux-gnu, x86_64-linux-gnu
//   i386-unknown-linux-gnu     (canonical; the ILP32 leak detector, §7)
//   i386-pc-linux-gnu, i386-linux-gnu, and the same three with i686
//   aarch64-unknown-linux-gnu  (canonical; binary128 `long double`, #2300 T6)
//   aarch64-pc-linux-gnu, aarch64-linux-gnu
//
// i386 and i686 name ONE description: no fact in `TargetInfo` differs
// between them (the oracles' i386 default is already an i686 baseline —
// 64-bit `cmpxchg8b` atomics). Anything else, including other i?86
// spellings, is unknown. Returns nullptr for an unknown triple; the
// pointee lives for the whole process and never changes.
const Target* lookup(std::string_view triple);

// The canonical triple of every description, default first — for the
// driver's diagnostics and usage text, so no list of triples is spelled
// outside the registry.
std::vector<std::string> canonical_triples();

// The default target, `x86_64-unknown-linux-gnu`. For embedders that build
// a `Compiler` without naming one (the harness, the self-interp probes).
const Target& default_target();

// The unsigned / signed counterpart of a standard or extended integer
// kind ([basic.fundamental]/2-3; `char` and `signed char` both map to
// `unsigned char`, and `unsigned char` back to `signed char`); every other
// kind (bool, the character types, a kind that already is the answer) is
// returned unchanged. Kind algebra, the same on every target: the
// unsigned typedefs of <stdint.h> name it ([cstdint.syn]/3), and
// semantics' [expr.arith.conv]/1.5.5 and `z` literal rules ask it.
IntKind unsigned_counterpart(IntKind k);
IntKind signed_counterpart(IntKind k);

// The C++ spelling of a kind (`unsigned long`, `__int128`). The ONE
// table: `predefine_macros` spells `__*_TYPE__` with it and
// `--dump-target` its typedef identities.
const char* spelling(IntKind k);
// The same for a floating kind (`long double`, `__float128`). A separate
// name, not an overload of `spelling`: an overload set on the argument
// type meets #2302 under self-interpretation. The IR's diagnostics and
// `typeid` spell a type's kind with these two (T3).
const char* float_spelling(FloatKind k);

// `--dump-target`: the description AS C++ — a self-contained file of
// `static_assert`s over every fact, which `clang++ --target=<triple>` and
// g++ check (tools/target-oracle.sh). Each assertion line ends in a
// `// fact:<id>` tag, so the oracle script can name the fact that failed
// and excuse a documented per-oracle divergence by id. Includes only the
// freestanding C headers `<stddef.h>` / `<stdint.h>` (the typedef
// identities); everything else is spelled with no header.
void print_target_as_cpp(const Target& t, std::ostream& out);

}  // namespace target
