#include "target/target.h"

#include <utility>

#include "target/cxx_abi.h"

namespace target {

namespace {

// Every fact below was read off the oracle, not written from memory:
// `clang++ --target=<triple> -fsyntax-only` and `g++ [-m32]
// -fsyntax-only` over static_asserts, `-dM -E` for the predefined
// `__SIZEOF_*__` / `__*_TYPE__` / `__STDCPP_DEFAULT_NEW_ALIGNMENT__`
// set, and glibc's <stdint.h> for the int_fast choices (clang 18 /
// g++ 13, 2026-10-28). `tools/target-oracle.sh` re-checks all of it
// through `--dump-target`; a fact edited here without the script
// passing is a regression. Where the oracles disagree the description
// follows g++ / glibc (§0 decision 3) and the script lists the
// divergence by fact id.

void set_int(TargetInfo& t, IntKind k, std::uint16_t width, std::uint16_t size,
             std::uint16_t align, bool is_signed) {
    const std::size_t i = TargetInfo::index(k);
    t.int_reps[i] = ScalarRep{width, size, align};
    t.int_signed[i] = is_signed;
    t.int_field_align[i] = align;
}

// The width is the format's (`format_width_bits`), never a second literal.
void set_float(TargetInfo& t, FloatKind k, FloatFormat f, std::uint16_t size,
               std::uint16_t align) {
    const std::size_t i = TargetInfo::index(k);
    t.float_formats[i] = f;
    t.float_reps[i] = ScalarRep{format_width_bits(f), size, align};
    t.float_field_align[i] = align;
    t.float_presence[i] = TargetInfo::Presence::Present;
}

// A floating kind the target does not have (its g++ refuses the type).
void set_float_absent(TargetInfo& t, FloatKind k) {
    t.float_presence[TargetInfo::index(k)] = TargetInfo::Presence::Absent;
}

void set_pointers(TargetInfo& t, std::uint16_t width, std::uint16_t size,
                  std::uint16_t align) {
    t.pointer_reps[TargetInfo::index(AddressSpace::Data)] = ScalarRep{width, size, align};
    t.pointer_reps[TargetInfo::index(AddressSpace::Code)] = ScalarRep{width, size, align};
}

// The facts every Linux / glibc description shares, whatever its
// architecture: the OS and C library, the integer kinds whose
// representation the data models cpplet describes (ILP32, LP64) and every
// psABI they run on agree about, `float` as IEEE binary32, and glibc's
// typedef choices that do not depend on the data model. `bool`'s width is
// 1 ([basic.fundamental]/10 gives it the values true/false; its storage
// is the 1-byte `size`). Nothing here is an x86 fact: `char`'s and
// `wchar_t`'s signedness, byte order, the extended floating kinds, the
// alignment and atomics facts and the bit-field rules are the psABI's
// (`set_x86_psabi`), and the data model is each description's own.
// Every two-NaN <cmath> entry of `r` at once (a description then states
// the functions that differ).
void set_libm(NanRules& r, LibmTwoNan pick, bool quiets_args) {
    for (LibmNanFn& f : r.libm) f = LibmNanFn{pick, quiets_args};
}

void set_linux_glibc(TargetInfo& t) {
    t.os = OS::Linux;
    t.environment = Environment::GNU;
    t.char_bit = 8;
    set_int(t, IntKind::Bool, 1, 1, 1, false);
    set_int(t, IntKind::SChar, 8, 1, 1, true);
    set_int(t, IntKind::UChar, 8, 1, 1, false);
    set_int(t, IntKind::Char8, 8, 1, 1, false);
    set_int(t, IntKind::Char16, 16, 2, 2, false);
    set_int(t, IntKind::Char32, 32, 4, 4, false);
    set_int(t, IntKind::Short, 16, 2, 2, true);
    set_int(t, IntKind::UShort, 16, 2, 2, false);
    set_int(t, IntKind::Int, 32, 4, 4, true);
    set_int(t, IntKind::UInt, 32, 4, 4, false);
    set_float(t, FloatKind::Float, FloatFormat::IEEESingle, 4, 4);
    // ISO `_Float32` (#2571): binary32, `float`'s layout, its own type
    set_float(t, FloatKind::Float32, FloatFormat::IEEESingle, 4, 4);
    t.wint_type = IntKind::UInt;
    t.sig_atomic_type = IntKind::Int;
    t.time_type = IntKind::Long;
    t.clock_type = IntKind::Long;
    t.off_type = IntKind::Long;
    t.int_least[0] = IntKind::SChar;
    t.int_least[1] = IntKind::Short;
    t.int_least[2] = IntKind::Int;
    t.int_exact[0] = IntKind::SChar;
    t.int_exact[1] = IntKind::Short;
    t.int_exact[2] = IntKind::Int;
    t.int_fast[0] = IntKind::SChar;
    // GCC / Clang on every Itanium target (target.h).
    t.enum_underlying_policy = EnumUnderlyingPolicy::UnsignedIfNonNegative;
}

// The facts the two x86 psABIs (SysV x86_64, SysV i386) share.
void set_x86_psabi(TargetInfo& t) {
    t.endian = Endian::Little;
    set_int(t, IntKind::Char, 8, 1, 1, true);  // `char` is signed on x86 SysV
    set_int(t, IntKind::WChar, 32, 4, 4, true);  // glibc: 32-bit signed
    // binary128 twice (#2300 T6 S4): ISO `_Float128` and GNU `__float128`,
    // two types g++ overloads on, both on x86_64 and i386 (measured)
    set_float(t, FloatKind::Float128, FloatFormat::IEEEQuad, 16, 16);
    set_float(t, FloatKind::GnuFloat128, FloatFormat::IEEEQuad, 16, 16);
    // A conversion from x87's format (X87Reading, measured against g++ on
    // every x87 encoding class): to binary32 / binary64 it is the unit's
    // FSTP; to binary16, bfloat16 and binary128 libgcc soft-fp's
    // __truncxfhf2 / __truncxfbf2 / __extendxftf2, which ignore J.
    t.x87_reading_by_format[static_cast<std::size_t>(FloatFormat::IEEESingle)] = X87Reading::Unit;
    t.x87_reading_by_format[static_cast<std::size_t>(FloatFormat::IEEEDouble)] = X87Reading::Unit;
    t.x87_reading_by_format[static_cast<std::size_t>(FloatFormat::IEEEHalf)] = X87Reading::IgnoreJ;
    t.x87_reading_by_format[static_cast<std::size_t>(FloatFormat::BFloat16)] = X87Reading::IgnoreJ;
    t.x87_reading_by_format[static_cast<std::size_t>(FloatFormat::IEEEQuad)] = X87Reading::IgnoreJ;
    t.max_align = 16;
    t.max_align_size = 32;
    t.default_new_align = 16;
    t.function_align = 16;           // g++ / clang -O2 on x86: 16
    t.max_atomic_inline_width = 64;  // 16-byte atomics need -mcx16
    t.bitfield_policy = BitFieldPolicy::SysV;
    // #2300 T6 S2 — NaN results and the C library's choices
    // (tools/nan-oracle.sh: measured natively, compared bit for bit; every
    // field set, `NanRules`). binary32 / binary64 on x86_64 are SSE's and
    // glibc's SSE code; binary16 / bfloat16 are computed in SSE `float`
    // and narrowed, so they answer as binary32. The x87 format is the x87
    // unit's and glibc's x87 code. `__float128` is libgcc soft-fp's and
    // glibc's *f128 code (below). i386 overrides binary32 / binary64
    // (make_i386_linux_gnu).
    NanRules sse;
    sse.propagation = NanPropagation::FirstNaN;
    sse.default_negative = true;
    sse.default_payload_all_ones = false;
    sse.commutative_operands_swapped = false;
    // glibc's ifunc picks the FMA3 code on a CPU that has it (measured);
    // the soft path's order differs — nan-oracle.py's two-NaN allowance.
    sse.fma = FmaNanOrder::FirstOfBAC;
    // Both NaNs: glibc's `x op y` (SSE's rule: the first) for most; `y op
    // x` for atan2 and nextafter. fmod and remainder vary by glibc build
    // (nan-oracle.py: their two-NaN allowance); here glibc 2.39's.
    set_libm(sse, LibmTwoNan::Arithmetic, false);
    sse.fn(LibmFn::Atan2).two_nan = LibmTwoNan::Swapped;
    sse.fn(LibmFn::NextAfter).two_nan = LibmTwoNan::Swapped;
    sse.libm_minmax_equal = MinMaxEqual::Second;
    // cvtsd2si's / fistp's integer indefinite, every x86 format but
    // binary128 (measured: lrint / llrint / lround / llround of a NaN, an
    // infinity, 1e30, 2^63 all -2^63; i386's 32-bit lrint -2^31)
    sse.libm_lrint_out_of_range = IntOutOfRange::Indefinite;
    sse.libm_x87 = false;
    sse.libm_quiets_args = false;
    sse.libm_log_nan_generated = true;
    sse.libm_log10_nan_generated = false;
    sse.libm_asin_acos_nan_generated = false;
    sse.libm_tgamma_nan_generated = false;
    sse.libm_log1p_nan_unsigned = false;
    sse.libm_ilogb_int_min = true;   // glibc's x86 bits/fp-logb.h, every format
    // every format on x86 generates these (measured: the default NaN,
    // negative, never the positive constant)
    sse.libm_sqrt_nan_generated = true;
    sse.libm_acosh_atanh_nan_generated = true;
    sse.libm_fmod_remainder_nan_generated = true;
    sse.libm_pow_nan_generated = true;
    NanRules sse64 = sse;
    sse64.fn(LibmFn::Remainder).two_nan = LibmTwoNan::Swapped;   // binary32's: the first
    // nexttoward's `x + y` in long double: a binary64 x is widened through
    // x87's `fld` (quieted), a binary32 one added from memory (it signals)
    sse64.fn(LibmFn::NextToward).quiets_args = true;
    NanRules x87 = sse;
    x87.propagation = NanPropagation::X87;
    x87.fma = FmaNanOrder::ProductFirst;
    set_libm(x87, LibmTwoNan::Arithmetic, false);   // glibc's x87 code: `x op y`
    x87.libm_minmax_equal = MinMaxEqual::X87Fcmov;
    x87.libm_x87 = true;
    x87.libm_log_nan_generated = false;
    x87.libm_log10_nan_generated = false;
    x87.libm_asin_acos_nan_generated = false;
    x87.libm_tgamma_nan_generated = false;
    x87.libm_log1p_nan_unsigned = false;
    // `__float128` (T6 S3; tools/quad-oracle.sh against libgcc and glibc's
    // *f128, tools/softmath-oracle.sh's binary128 leg bit for bit).
    // `propagation` is libgcc soft-fp's x86 `_FP_CHOOSENAN` (`SoftFp`): a
    // quiet NaN beats a signalling one, of two of a kind the larger
    // significand, of two EQUAL ones the operation decides — unlike the
    // x87 unit, which takes the positive. The <cmath> fields are glibc's
    // *f128 functions (the C library's <cmath> for the format; libquadmath
    // differs in two documented ways the oracle checks), all MEASURED bit
    // for bit, NaN sign and quietness included: fma, fmod, remainder,
    // remquo, nextafter, fdim, fmin / fmax, the eight C23 fmaximum /
    // fminimum, atan2 / pow / hypot, every domain error's NaN (the
    // generated default NaN, negative on x86) and log1p's unsigned NaN.
    // UNMEASURED: nexttoward's entry (a binary32 / binary64 x, not this
    // format) and the `quiets_args` flags (no x87 path reaches this
    // format), binary32's copies.
    NanRules softfp = sse;
    softfp.propagation = NanPropagation::SoftFp;
    // glibc's fmaf128: soft-fp's FP_FMA (FmaNanOrder::SoftFp);
    // fminf128 / fmaxf128: glibc's generic template (a signalling NaN:
    // `x + y`; two quiet ones: the first), and the first of equal operands
    softfp.fma = FmaNanOrder::SoftFp;
    softfp.fn(LibmFn::FminFmax).two_nan = LibmTwoNan::SignalingArithmeticElseFirst;
    // nextafterf128's `x + y` (binary32's is `y + x`: the same choice but
    // for two NaNs of equal payload)
    softfp.fn(LibmFn::NextAfter).two_nan = LibmTwoNan::Arithmetic;
    softfp.libm_minmax_equal = MinMaxEqual::First;
    // glibc's ldbl-128 llrintf128 / llroundf128 (tools/quad-oracle.sh)
    softfp.libm_lrint_out_of_range = IntOutOfRange::SaturateBySign;
    // glibc's ldbl-128 code GENERATES every domain error's NaN (`(x - x)
    // / (x - x)`): the default NaN, negative on x86 — log, log2, log10,
    // asin / acos, tgamma alike (measured against glibc's *f128,
    // tools/quad-oracle.sh math mode)
    softfp.libm_log_nan_generated = true;
    softfp.libm_log10_nan_generated = true;
    softfp.libm_asin_acos_nan_generated = true;
    softfp.libm_tgamma_nan_generated = true;
    softfp.libm_log1p_nan_unsigned = true;   // log1pf128(-NaN) is +NaN
    // `_Float16` / `__bf16` (#2300 T6 S4 review B2, measured by
    // tools/nan-oracle.sh's binary16 / bfloat16 leg on x86_64): g++
    // computes them in SSE `float` — the widening quiets a signalling NaN,
    // SSE takes the first NaN — but hands `+` and `*` their operands
    // swapped, so of two NaNs those return the SECOND operand's; `-` and
    // `/` the first's. Their <cmath> entries are binary32's copies and
    // UNREACHABLE: std/cmath has no binary16 / bfloat16 overloads, a call
    // is refused (#2572, which must measure them when it adds them).
    NanRules half = sse;
    half.commutative_operands_swapped = true;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEHalf)] = half;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::BFloat16)] = half;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEESingle)] = sse;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEDouble)] = sse64;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::X87DoubleExtended)] = x87;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEQuad)] = softfp;
}

// LP64, glibc, x87 80-bit `long double` padded to 16.
TargetInfo make_x86_64_linux_gnu() {
    TargetInfo t;
    t.triple = "x86_64-unknown-linux-gnu";
    t.arch = Arch::X86_64;
    set_linux_glibc(t);
    set_x86_psabi(t);
    set_int(t, IntKind::Long, 64, 8, 8, true);
    set_int(t, IntKind::ULong, 64, 8, 8, false);
    set_int(t, IntKind::LongLong, 64, 8, 8, true);
    set_int(t, IntKind::ULongLong, 64, 8, 8, false);
    set_int(t, IntKind::Int128, 128, 16, 16, true);
    set_int(t, IntKind::UInt128, 128, 16, 16, false);
    set_float(t, FloatKind::Double, FloatFormat::IEEEDouble, 8, 8);
    set_float(t, FloatKind::Float64, FloatFormat::IEEEDouble, 8, 8);  // #2571
    set_float(t, FloatKind::LongDouble, FloatFormat::X87DoubleExtended, 16, 16);
    // The text base of a non-PIE x86_64 ELF; data above 2^32 (so a
    // pointer squeezed through 32 bits loses bits here too) and below the
    // top of the 47-bit user range.
    t.address_layout.code_base = 0x400000;
    t.address_layout.code_limit = 0x10000000;
    t.address_layout.data_base = 0x100000000000ull;
    t.address_layout.data_limit = 0x7fff00000000ull;
    set_float(t, FloatKind::Float16, FloatFormat::IEEEHalf, 2, 2);
    set_float(t, FloatKind::BFloat16, FloatFormat::BFloat16, 2, 2);
    set_pointers(t, 64, 8, 8);
    t.size_type = IntKind::ULong;
    t.ptrdiff_type = IntKind::Long;
    t.intptr_type = IntKind::Long;
    t.uintptr_type = IntKind::ULong;
    t.intmax_type = IntKind::Long;
    t.uintmax_type = IntKind::ULong;
    t.wchar_type = IntKind::Int;
    t.int_least[3] = IntKind::Long;
    t.int_exact[3] = IntKind::Long;
    // glibc: every fast type wider than 8 bits is `long` on LP64.
    t.int_fast[1] = IntKind::Long;
    t.int_fast[2] = IntKind::Long;
    t.int_fast[3] = IntKind::Long;
    t.jmp_buf_elem = IntKind::Long;  // glibc __jmp_buf: long[8]
    t.jmp_buf_count = 8;
    t.flt_eval_method = 0;  // SSE: float in float, double in double
    return t;
}

// ILP32, glibc. `long long` and `double` have `alignof` 4 (both alone and
// as a member; the 8 of `__alignof__` is the preferred alignment, not
// modelled), x87 `long double` is 12 bytes aligned 4. No `__int128`; no
// `_Float16` / `__bf16` (clang 18 and g++ -m32 both refuse them: "not
// supported on this target").
TargetInfo make_i386_linux_gnu() {
    TargetInfo t;
    t.triple = "i386-unknown-linux-gnu";
    t.arch = Arch::X86;
    set_linux_glibc(t);
    set_x86_psabi(t);
    set_int(t, IntKind::Long, 32, 4, 4, true);
    set_int(t, IntKind::ULong, 32, 4, 4, false);
    set_int(t, IntKind::LongLong, 64, 8, 4, true);
    set_int(t, IntKind::ULongLong, 64, 8, 4, false);
    set_float(t, FloatKind::Double, FloatFormat::IEEEDouble, 8, 4);
    // ISO `_Float64` (#2571): `double`'s mode, so `double`'s i386 layout
    set_float(t, FloatKind::Float64, FloatFormat::IEEEDouble, 8, 4);
    set_float(t, FloatKind::LongDouble, FloatFormat::X87DoubleExtended, 12, 4);
    // GCC i686 (no SSE2 by default) has neither `_Float16` nor `__bf16`
    // ("not supported on this target", measured)
    set_float_absent(t, FloatKind::Float16);
    set_float_absent(t, FloatKind::BFloat16);
    set_pointers(t, 32, 4, 4);
    t.size_type = IntKind::UInt;
    t.ptrdiff_type = IntKind::Int;
    t.intptr_type = IntKind::Int;
    t.uintptr_type = IntKind::UInt;
    t.intmax_type = IntKind::LongLong;
    t.uintmax_type = IntKind::ULongLong;
    // glibc's i386 <stddef.h> wchar_t typedef, as g++ -m32 publishes it;
    // clang 18 says `int` — a documented divergence (design §3.2).
    t.wchar_type = IntKind::Long;
    t.int_least[3] = IntKind::LongLong;
    t.int_exact[3] = IntKind::LongLong;
    t.int_fast[1] = IntKind::Int;
    t.int_fast[2] = IntKind::Int;
    t.int_fast[3] = IntKind::LongLong;
    // glibc >= 2.26 malloc and g++'s max_align_t (it includes
    // `__float128`): 16. clang 18 says 8 for both — a documented
    // divergence in tools/target-oracle.sh.
    t.max_align = 16;
    t.max_align_size = 48;  // g++ -m32: + __float128
    t.default_new_align = 16;
    t.jmp_buf_elem = IntKind::Int;   // glibc __jmp_buf: int[6]
    t.jmp_buf_count = 6;
    // The i386 ELF text base region; data up to the 3 GiB user split.
    t.address_layout.code_base = 0x400000;
    t.address_layout.code_limit = 0x10000000;
    t.address_layout.data_base = 0x10000000;
    t.address_layout.data_limit = 0xc0000000;
    // x87 arithmetic: every float and double operation in long double
    // (both oracles publish 2).
    t.flt_eval_method = 2;
    // binary32 / binary64 on i386 live in x87 registers: every operation
    // is the x87 unit's (FLT_EVAL_METHOD 2), and glibc computes <cmath>
    // with x87 code, which loads its arguments into x87 (a signalling NaN
    // arrives quiet) — measured natively, the operands passed bit for bit
    // (tools/nan-oracle.sh). Per function (review F1): fmax / fmin / pow
    // return the FIRST of two NaNs, the rest follow x87 over the quieted
    // pair; binary32's powf / hypotf / nextafterf are generic C code that
    // reads the operands' bits (a signalling NaN stays signalling), and
    // hypotf / nextafterf add y from memory to x loaded into x87.
    NanRules x87f = t.nan_rules(FloatFormat::X87DoubleExtended);
    x87f.fma = FmaNanOrder::FirstOfBAC;
    set_libm(x87f, LibmTwoNan::Arithmetic, true);
    x87f.fn(LibmFn::FminFmax).two_nan = LibmTwoNan::First;
    x87f.fn(LibmFn::Pow).two_nan = LibmTwoNan::First;
    x87f.libm_minmax_equal = MinMaxEqual::First;   // glibc's i386 fmax / fmin
    x87f.libm_quiets_args = true;
    x87f.libm_log_nan_generated = true;   // the generic code (measured)
    NanRules x87s = x87f;
    x87s.fn(LibmFn::Pow).quiets_args = false;
    x87s.fn(LibmFn::NextToward).quiets_args = false;   // as on x86_64
    x87s.fn(LibmFn::Hypot) = LibmNanFn{LibmTwoNan::X87LoadedFirst, false};
    x87s.fn(LibmFn::NextAfter) = LibmNanFn{LibmTwoNan::X87LoadedFirst, false};
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEESingle)] = x87s;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEDouble)] = x87f;
    return t;
}

// LP64, glibc, AAPCS64 (the Procedure Call Standard for the Arm 64-bit
// Architecture) and its C++ ABI (#2300 T6 S5). Every fact measured with
// aarch64-linux-gnu-g++ 13 (static_asserts, `-dM -E`, and programs run
// under qemu-aarch64) and clang++ --target=aarch64-linux-gnu 18, and
// re-checked by tools/target-oracle.sh; none is inherited from x86.
TargetInfo make_aarch64_linux_gnu() {
    TargetInfo t;
    t.triple = "aarch64-unknown-linux-gnu";
    t.arch = Arch::AArch64;
    set_linux_glibc(t);
    t.endian = Endian::Little;   // aarch64-linux-gnu (aarch64_be is another triple)
    set_int(t, IntKind::Char, 8, 1, 1, false);   // AAPCS64: `char` is unsigned
    set_int(t, IntKind::WChar, 32, 4, 4, false);  // glibc: `unsigned int`
    set_int(t, IntKind::Long, 64, 8, 8, true);
    set_int(t, IntKind::ULong, 64, 8, 8, false);
    set_int(t, IntKind::LongLong, 64, 8, 8, true);
    set_int(t, IntKind::ULongLong, 64, 8, 8, false);
    set_int(t, IntKind::Int128, 128, 16, 16, true);
    set_int(t, IntKind::UInt128, 128, 16, 16, false);
    set_float(t, FloatKind::Double, FloatFormat::IEEEDouble, 8, 8);
    set_float(t, FloatKind::Float64, FloatFormat::IEEEDouble, 8, 8);  // #2571
    // `long double` IS binary128 (AAPCS64 §5.1.2), and so is `_Float128`
    // — two distinct types of one format (g++ overloads on them). GCC has
    // no `__float128` here ("not supported on this target"; clang
    // neither), so its `q` suffix is refused too.
    set_float(t, FloatKind::LongDouble, FloatFormat::IEEEQuad, 16, 16);
    set_float(t, FloatKind::Float128, FloatFormat::IEEEQuad, 16, 16);
    set_float_absent(t, FloatKind::GnuFloat128);
    set_float(t, FloatKind::Float16, FloatFormat::IEEEHalf, 2, 2);
    set_float(t, FloatKind::BFloat16, FloatFormat::BFloat16, 2, 2);
    set_pointers(t, 64, 8, 8);
    t.size_type = IntKind::ULong;
    t.ptrdiff_type = IntKind::Long;
    t.intptr_type = IntKind::Long;
    t.uintptr_type = IntKind::ULong;
    t.intmax_type = IntKind::Long;
    t.uintmax_type = IntKind::ULong;
    t.wchar_type = IntKind::UInt;
    t.int_least[3] = IntKind::Long;
    t.int_exact[3] = IntKind::Long;
    // glibc: every fast type wider than 8 bits is `long` on LP64.
    t.int_fast[1] = IntKind::Long;
    t.int_fast[2] = IntKind::Long;
    t.int_fast[3] = IntKind::Long;
    t.jmp_buf_elem = IntKind::ULongLong;   // glibc __jmp_buf: unsigned long long[22]
    t.jmp_buf_count = 22;
    // max_align_t {long long; long double}: 32 bytes aligned 16.
    t.max_align = 16;
    t.max_align_size = 32;
    t.default_new_align = 16;
    // A64 instructions are 4 bytes and 4-aligned; clang -O2 aligns a
    // function to 4, g++ -O2 to 16 only when that costs at most 11 bytes
    // (`.p2align 4,,11` after `.align 2`) — so 4 is what both guarantee.
    t.function_align = 4;
    // g++: `__atomic_always_lock_free(16, 0)` is false (16-byte atomics go
    // through libatomic); clang says 128 bits — a documented divergence.
    t.max_atomic_inline_width = 64;
    t.bitfield_policy = BitFieldPolicy::AAPCS64;
    t.flt_eval_method = 0;   // every operation in its own type
    // The non-PIE AArch64 ELF text base; data above 2^32 and below the
    // top of the 48-bit user range.
    t.address_layout.code_base = 0x400000;
    t.address_layout.code_limit = 0x10000000;
    t.address_layout.data_base = 0x100000000000ull;
    t.address_layout.data_limit = 0xffff00000000ull;
    // NaN rules (tools/nan-oracle.sh, measured under qemu-aarch64 with
    // FPCR.DN = 0 and glibc 2.39's aarch64 libm; every field set).
    // binary32 / binary64: the FPU's — a signalling NaN operand first,
    // else the first NaN; the default NaN positive; FMADD carries the
    // addend first — and glibc's generic C code (`x op y`, atan2's `y op
    // x`), whose fmax / fmin are FMAXNM / FMINNM (-0 < +0).
    NanRules hw;
    hw.propagation = NanPropagation::SignalingFirst;
    hw.default_negative = false;
    hw.default_payload_all_ones = false;
    hw.commutative_operands_swapped = false;
    hw.fma = FmaNanOrder::AddendFirst;
    set_libm(hw, LibmTwoNan::Arithmetic, false);
    hw.fn(LibmFn::Atan2).two_nan = LibmTwoNan::Swapped;
    hw.libm_minmax_equal = MinMaxEqual::OrderedZeros;
    // FRINTX + FCVTZS: saturating, a NaN 0 (measured)
    hw.libm_lrint_out_of_range = IntOutOfRange::Saturate;
    hw.libm_x87 = false;
    hw.libm_quiets_args = false;
    hw.libm_log_nan_generated = true;     // the default NaN: positive here
    hw.libm_log10_nan_generated = false;
    hw.libm_asin_acos_nan_generated = false;
    hw.libm_tgamma_nan_generated = false;
    hw.libm_log1p_nan_unsigned = false;
    // glibc's generic bits/fp-logb.h: FP_ILOGB0 -INT_MAX, FP_ILOGBNAN
    // INT_MAX, every format (binary128 included; measured)
    hw.libm_ilogb_int_min = false;
    // indistinguishable for the FPU's formats (the default NaN IS the
    // positive constant here); stated as glibc's code does it
    hw.libm_sqrt_nan_generated = true;
    hw.libm_acosh_atanh_nan_generated = true;
    hw.libm_fmod_remainder_nan_generated = true;
    hw.libm_pow_nan_generated = true;
    // nexttoward / nexttowardf of a NaN: glibc's `x + y` in binary128,
    // after the widening (libgcc's __extendsftf2 / __extenddftf2) quiets
    // a signalling x; of two NaNs nexttowardf returns x's, nexttoward y's
    // (measured: the build adds them in the other order).
    NanRules hw32 = hw;
    hw32.fn(LibmFn::NextToward) = LibmNanFn{LibmTwoNan::Arithmetic, true};
    NanRules hw64 = hw;
    hw64.fn(LibmFn::NextToward) = LibmNanFn{LibmTwoNan::Swapped, true};
    // binary128 (`long double`, `_Float128`): libgcc soft-fp with
    // aarch64's sfp-machine.h — `_FP_CHOOSENAN` takes the second operand
    // only when the first is quiet and the second signalling, which is
    // SignalingFirst; `_FP_NANSIGN_Q` 0, the default NaN positive — and
    // glibc's ldbl-128 <cmath> code, the same as x86's *f128.
    NanRules quad = hw;
    quad.default_payload_all_ones = true;   // `_FP_NANFRAC_Q`: every fraction bit
    quad.fma = FmaNanOrder::SoftFp;
    quad.fn(LibmFn::FminFmax).two_nan = LibmTwoNan::SignalingArithmeticElseFirst;
    quad.fn(LibmFn::Atan2).two_nan = LibmTwoNan::Swapped;
    quad.libm_minmax_equal = MinMaxEqual::First;
    // glibc's ldbl-128 llrintl: +NaN LLONG_MAX, -NaN LLONG_MIN, and
    // nextafterl(2^63, 0) rounds to 2^63 and wraps to LLONG_MIN (measured)
    quad.libm_lrint_out_of_range = IntOutOfRange::SaturateBySign;
    // glibc's `long double` wrappers return the positive `NAN` constant
    // for these domain errors (measured: 7fff8000…0, not soft-fp's
    // 7fffffff…f); log1p, remquo and sin / cos / tan of an infinity
    // generate theirs.
    quad.libm_log_nan_generated = false;
    quad.libm_log10_nan_generated = false;
    quad.libm_asin_acos_nan_generated = false;
    quad.libm_tgamma_nan_generated = false;
    quad.libm_sqrt_nan_generated = false;
    quad.libm_acosh_atanh_nan_generated = false;
    quad.libm_fmod_remainder_nan_generated = false;
    quad.libm_pow_nan_generated = false;
    quad.libm_log1p_nan_unsigned = true;
    // `_Float16` / `__bf16` (#2300 T6 S4 review B2, measured under qemu
    // by tools/nan-oracle.sh's binary16 / bfloat16 leg): armv8-a g++
    // widens each operand to binary32 with FCVT, which QUIETS a
    // signalling NaN, before the FPU's operation — so of two NaNs the
    // first operand's wins whatever their kinds (`FirstNaN`), not the
    // FPU's SignalingFirst. The default NaN is the FPU's (positive, quiet
    // bit alone). <cmath> entries: binary32's copies, UNREACHABLE (no
    // binary16 / bfloat16 overloads in std/cmath, #2572).
    NanRules half = hw;
    half.propagation = NanPropagation::FirstNaN;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEHalf)] = half;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::BFloat16)] = half;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEESingle)] = hw32;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEDouble)] = hw64;
    t.nan_rules_by_format[static_cast<std::size_t>(FloatFormat::IEEEQuad)] = quad;
    return t;
}

// Strip an optional vendor (`unknown` / `pc`) from `arch-vendor-rest`, so
// `x86_64-pc-linux-gnu` and `x86_64-linux-gnu` both read as
// `x86_64` + `linux-gnu`.
bool split_triple(std::string_view triple, std::string_view& arch,
                  std::string_view& os_env) {
    const std::size_t dash = triple.find('-');
    if (dash == std::string_view::npos) return false;
    arch = triple.substr(0, dash);
    std::string_view rest = triple.substr(dash + 1);
    if (rest.substr(0, 8) == "unknown-") rest = rest.substr(8);
    else if (rest.substr(0, 3) == "pc-") rest = rest.substr(3);
    os_env = rest;
    return true;
}

}  // namespace

const char* arch_macro(Arch a) {
    switch (a) {
    case Arch::X86: return "__i386__";
    case Arch::X86_64: return "__x86_64__";
    case Arch::AArch64: return "__aarch64__";
    }
    return "?";
}

const char* format_name(FloatFormat f) {
    switch (f) {
    case FloatFormat::IEEEHalf: return "IEEEHalf";
    case FloatFormat::BFloat16: return "BFloat16";
    case FloatFormat::IEEESingle: return "IEEESingle";
    case FloatFormat::IEEEDouble: return "IEEEDouble";
    case FloatFormat::X87DoubleExtended: return "X87DoubleExtended";
    case FloatFormat::IEEEQuad: return "IEEEQuad";
    case FloatFormat::PPCDoubleDouble: return "PPCDoubleDouble";
    }
    return "?";
}

std::uint16_t format_width_bits(FloatFormat f) {
    switch (f) {
    case FloatFormat::IEEEHalf: return 16;
    case FloatFormat::BFloat16: return 16;
    case FloatFormat::IEEESingle: return 32;
    case FloatFormat::IEEEDouble: return 64;
    case FloatFormat::X87DoubleExtended: return 80;
    case FloatFormat::IEEEQuad: return 128;
    case FloatFormat::PPCDoubleDouble: return 128;
    }
    return 0;
}

// Read off the formats themselves (IEEE 754-2008 table 3.5, the x87
// manual's double-extended format, bfloat16 = binary32 truncated to 8
// significand bits) and checked through the published macros by
// tools/target-oracle.sh.
FormatParams format_params(FloatFormat f) {
    switch (f) {
    case FloatFormat::IEEEHalf: return {11, 16, -13, true, true, true};
    case FloatFormat::BFloat16: return {8, 128, -125, true, true, true};
    case FloatFormat::IEEESingle: return {24, 128, -125, true, true, true};
    case FloatFormat::IEEEDouble: return {53, 1024, -1021, true, true, true};
    case FloatFormat::X87DoubleExtended: return {64, 16384, -16381, true, true, true};
    case FloatFormat::IEEEQuad: return {113, 16384, -16381, true, true, true};
    case FloatFormat::PPCDoubleDouble: return {};
    }
    return {};
}

IntKind unsigned_counterpart(IntKind k) {
    switch (k) {
    case IntKind::Char:
    case IntKind::SChar: return IntKind::UChar;
    case IntKind::Short: return IntKind::UShort;
    case IntKind::Int: return IntKind::UInt;
    case IntKind::Long: return IntKind::ULong;
    case IntKind::LongLong: return IntKind::ULongLong;
    case IntKind::Int128: return IntKind::UInt128;
    default: return k;
    }
}

IntKind signed_counterpart(IntKind k) {
    switch (k) {
    case IntKind::UChar: return IntKind::SChar;
    case IntKind::UShort: return IntKind::Short;
    case IntKind::UInt: return IntKind::Int;
    case IntKind::ULong: return IntKind::Long;
    case IntKind::ULongLong: return IntKind::LongLong;
    case IntKind::UInt128: return IntKind::Int128;
    default: return k;
    }
}

const char* spelling(IntKind k) {
    switch (k) {
    case IntKind::Bool: return "bool";
    case IntKind::Char: return "char";
    case IntKind::SChar: return "signed char";
    case IntKind::UChar: return "unsigned char";
    case IntKind::WChar: return "wchar_t";
    case IntKind::Char8: return "char8_t";
    case IntKind::Char16: return "char16_t";
    case IntKind::Char32: return "char32_t";
    case IntKind::Short: return "short";
    case IntKind::UShort: return "unsigned short";
    case IntKind::Int: return "int";
    case IntKind::UInt: return "unsigned int";
    case IntKind::Long: return "long";
    case IntKind::ULong: return "unsigned long";
    case IntKind::LongLong: return "long long";
    case IntKind::ULongLong: return "unsigned long long";
    case IntKind::Int128: return "__int128";
    case IntKind::UInt128: return "unsigned __int128";
    }
    return "?";
}

const char* float_spelling(FloatKind k) {
    switch (k) {
    case FloatKind::Float: return "float";
    case FloatKind::Double: return "double";
    case FloatKind::LongDouble: return "long double";
    case FloatKind::Float16: return "_Float16";
    case FloatKind::BFloat16: return "__bf16";
    case FloatKind::Float128: return "_Float128";
    case FloatKind::GnuFloat128: return "__float128";
    case FloatKind::Float32: return "_Float32";
    case FloatKind::Float64: return "_Float64";
    }
    return "?";
}

const char* NanRules::first_unset() const {
    if (propagation == NanPropagation::Unset) return "propagation";
    if (!default_negative) return "default_negative";
    if (!default_payload_all_ones) return "default_payload_all_ones";
    if (!commutative_operands_swapped) return "commutative_operands_swapped";
    if (fma == FmaNanOrder::Unset) return "fma";
    static const char* const fn_names[kLibmFnCount] = {
        "libm[NextAfter]", "libm[NextToward]", "libm[Fmod]", "libm[Remainder]", "libm[Remquo]", "libm[Atan2]",
        "libm[Pow]", "libm[Hypot]", "libm[FminFmax]", "libm[Fdim]", "libm[MinMax23]"};
    for (std::size_t i = 0; i < kLibmFnCount; ++i)
        if (libm[i].two_nan == LibmTwoNan::Unset || !libm[i].quiets_args) return fn_names[i];
    if (libm_minmax_equal == MinMaxEqual::Unset) return "libm_minmax_equal";
    if (libm_lrint_out_of_range == IntOutOfRange::Unset) return "libm_lrint_out_of_range";
    if (!libm_x87) return "libm_x87";
    if (!libm_quiets_args) return "libm_quiets_args";
    if (!libm_log_nan_generated) return "libm_log_nan_generated";
    if (!libm_log10_nan_generated) return "libm_log10_nan_generated";
    if (!libm_asin_acos_nan_generated) return "libm_asin_acos_nan_generated";
    if (!libm_tgamma_nan_generated) return "libm_tgamma_nan_generated";
    if (!libm_sqrt_nan_generated) return "libm_sqrt_nan_generated";
    if (!libm_acosh_atanh_nan_generated) return "libm_acosh_atanh_nan_generated";
    if (!libm_fmod_remainder_nan_generated) return "libm_fmod_remainder_nan_generated";
    if (!libm_pow_nan_generated) return "libm_pow_nan_generated";
    if (!libm_log1p_nan_unsigned) return "libm_log1p_nan_unsigned";
    if (!libm_ilogb_int_min) return "libm_ilogb_int_min";
    return nullptr;
}

void TargetInfo::absent_float_kind(FloatKind k) {
    throw std::logic_error(std::string("target: the format of `") + float_spelling(k)
                           + "`, a type this target does not have (internal: the"
                           " presence question was skipped)");
}

Target::Target(TargetInfo ti, CXXABIKind abi_kind, ItaniumVariant itanium)
    : info(std::move(ti)) {
    // A target with x87's format states how a conversion from it to each
    // of its other formats reads J (#2300 T6 S4).
    bool has_x87 = false;
    for (std::size_t k = 0; k < kFloatKindCount; ++k)
        if (info.float_presence[k] == TargetInfo::Presence::Present
            && info.float_formats[k] == FloatFormat::X87DoubleExtended)
            has_x87 = true;
    for (std::size_t k = 0; has_x87 && k < kFloatKindCount; ++k) {
        if (info.float_presence[k] != TargetInfo::Presence::Present) continue;
        const FloatFormat f = info.float_formats[k];
        if (f != FloatFormat::X87DoubleExtended && info.x87_conversion_reading(f) == X87Reading::Unset)
            throw std::logic_error(std::string("target description: how a conversion from x87 to ")
                                   + float_spelling(static_cast<FloatKind>(k))
                                   + " reads its source (X87Reading) is unset");
    }
    for (std::size_t k = 0; k < kFloatKindCount; ++k)
        if (info.float_presence[k] == TargetInfo::Presence::Unset)
            throw std::logic_error(std::string("target description: whether it has `")
                                   + float_spelling(static_cast<FloatKind>(k))
                                   + "` is unset");
    // Every floating format the description uses has COMPLETE NaN rules
    // (#2300 T6 S2 review F4): a missing fact is a description bug, found
    // here when the registry is built, never a silent x86 default later.
    for (std::size_t k = 0; k < kFloatKindCount; ++k) {
        if (info.float_presence[k] != TargetInfo::Presence::Present) continue;
        const FloatFormat f = info.float_formats[k];
        const char* unset = info.nan_rules(f).first_unset();
        if (unset)
            throw std::logic_error(std::string("target description: the NaN rules of ")
                                   + float_spelling(static_cast<FloatKind>(k))
                                   + "'s format leave '" + unset + "' unset");
    }
    // FP_ILOGB0 / FP_ILOGBNAN are ONE pair of macros per C library
    // (<cmath>, published as __CPPLET_FP_ILOGB0__ / __CPPLET_FP_ILOGBNAN__),
    // so every format's `libm_ilogb_int_min` must agree.
    {
        std::optional<bool> ilogb_min;
        for (std::size_t k = 0; k < kFloatKindCount; ++k) {
            if (info.float_presence[k] != TargetInfo::Presence::Present) continue;
            const bool v = *info.nan_rules(info.float_formats[k]).libm_ilogb_int_min;
            if (ilogb_min && *ilogb_min != v)
                throw std::logic_error("target description: the formats disagree on"
                                       " 'libm_ilogb_int_min' (FP_ILOGB0 is one macro)");
            ilogb_min = v;
        }
    }
    switch (abi_kind) {
        case CXXABIKind::Itanium:
            if (itanium.member_function_virtual_bit == ItaniumVariant::VirtualBit::Unset)
                throw std::logic_error("target description: the Itanium variant's member"
                                       " function pointer form is unset");
            cxx_abi_ = new ItaniumCXXABI(info, itanium);
            break;
    }
}

Target::~Target() { delete cxx_abi_; }

std::vector<std::string> canonical_triples() {
    return {"x86_64-unknown-linux-gnu", "i386-unknown-linux-gnu", "aarch64-unknown-linux-gnu"};
}

const Target* lookup(std::string_view triple) {
    // Built once, on first use, and immutable afterwards: the registry is
    // shared, a "current" target is not.
    // Every description uses the Itanium C++ ABI: the x86 ones its
    // generic variant, aarch64 the ARM member-function-pointer form (its
    // array cookie is the generic one — measured: `new S[3]` of a class
    // with a destructor is preceded by {sizeof, count}).
    ItaniumVariant generic;
    generic.member_function_virtual_bit = ItaniumVariant::VirtualBit::InPtr;
    ItaniumVariant arm;
    arm.member_function_virtual_bit = ItaniumVariant::VirtualBit::InAdj;
    static const Target x86_64(make_x86_64_linux_gnu(),
                               Target::CXXABIKind::Itanium, generic);
    static const Target i386(make_i386_linux_gnu(),
                             Target::CXXABIKind::Itanium, generic);
    static const Target aarch64(make_aarch64_linux_gnu(),
                                Target::CXXABIKind::Itanium, arm);

    std::string_view arch;
    std::string_view os_env;
    if (!split_triple(triple, arch, os_env)) return nullptr;
    if (os_env != "linux-gnu") return nullptr;
    if (arch == "x86_64") return &x86_64;
    if (arch == "i386" || arch == "i686") return &i386;
    if (arch == "aarch64") return &aarch64;
    return nullptr;
}

const Target& default_target() {
    return *lookup("x86_64-unknown-linux-gnu");
}

}  // namespace target
