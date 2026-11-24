#include "target/target.h"

#include <cstdint>
#include <cstdlib>
#include <string>

// `TargetInfo::predefine_macros` (#2300, design §3.2): the target
// description published as the predefined macros of a GCC/Clang
// compatible preprocessor, so std/ derives every width, limit and typedef
// from them and `clang --target=<t> -dM -E` / `g++ [-m32] -dM -E` are a
// golden for the whole set (tools/target-oracle.sh compares each macro by
// value AND type, `--dump-predefined-macros` prints them).
//
// Every value is computed from the tables of `TargetInfo` and from
// `format_params`; no macro is spelled per target. Spelling conventions,
// where the two oracles differ in spelling but not in value or type:
//   - types as clang spells them (`unsigned long`, not g++'s `long
//     unsigned int`) — the one `spelling(IntKind)` table;
//   - integer limits in decimal with the suffix of the literal's type
//     (clang), not g++'s hex; a kind narrower than `int` has the `int`
//     literal both oracles give it;
//   - floating constants as HEX-FLOAT literals (`0x1.fffffep+127F`): exact
//     by construction from the format's parameters, with no host floating
//     arithmetic and no multi-precision decimal conversion (which the
//     self-interpreted driver would pay for on every TU). The oracle
//     compares them with its own decimal spellings by exact value.
// Where one oracle defines a macro the other does not (g++'s
// `__WCHAR_MIN__` / `__INT64_C(c)`, clang's `__INT64_C_SUFFIX__` /
// `__LLONG_WIDTH__`), cpplet publishes both: the union is what code
// written against either compiler can rely on.
namespace target {

namespace {

std::string str(long long v) { return std::to_string(v); }

class Emitter {
public:
    Emitter(const TargetInfo& t, MacroSink& sink) : t_(t), sink_(sink) {}

    void def(const std::string& name, const std::string& body) { sink_.define(name, body); }
    // One name per argument type: an overload set here meets #2302 under
    // self-interpretation (the sweep compiles this TU with cpplet).
    void num(const std::string& name, long long v) { def(name, str(v)); }

    unsigned width(IntKind k) const { return t_.int_rep(k).width_bits; }

    // The suffix of an integer literal of kind `k` — of `int` for a kind
    // narrower than `int`, whose values are `int` literals ([conv.prom]
    // is what a use sees anyway; both oracles spell them so).
    std::string suffix(IntKind k) const {
        if (t_.int_rep(k).width_bits < t_.int_rep(IntKind::Int).width_bits) return "";
        switch (k) {
        case IntKind::UInt: return "U";
        case IntKind::Long: return "L";
        case IntKind::ULong: return "UL";
        case IntKind::LongLong: return "LL";
        case IntKind::ULongLong: return "ULL";
        default: return "";
        }
    }

    // The largest value of a kind, as a literal of that kind. Widths up
    // to 64 bits (every kind whose limit is published); a wider one would
    // need a wider printer, not a different formula.
    std::string max_literal(IntKind k) const {
        const unsigned w = width(k);
        const unsigned value_bits = t_.is_signed(k) ? w - 1 : w;
        std::uint64_t v = 0;
        for (unsigned i = 0; i < value_bits; ++i) v = (v << 1) | 1u;
        return std::to_string(v) + suffix(k);
    }

    // `__X_MAX__` and, where `with_min`, `__X_MIN__` in g++'s
    // `(-__X_MAX__ - 1)` spelling (two's complement, [basic.fundamental]/3).
    void limits(const std::string& stem, IntKind k, bool with_min) {
        def("__" + stem + "_MAX__", max_literal(k));
        if (!with_min) return;
        def("__" + stem + "_MIN__", t_.is_signed(k) ? "(-__" + stem + "_MAX__ - 1)"
                                                    : "0" + suffix(k));
    }

    void type(const std::string& stem, IntKind k) {
        def("__" + stem + "_TYPE__", spelling(k));
    }
    void width_of(const std::string& stem, IntKind k) {
        num("__" + stem + "_WIDTH__", width(k));
    }

    // `__INTn_C(c)` (g++) and `__INTn_C_SUFFIX__` (clang): an integer
    // constant of `k`'s promoted type ([cstdint.syn] INTn_C).
    void constant_macro(const std::string& stem, IntKind k) {
        const std::string s = suffix(k);
        def("__" + stem + "_C(c)", s.empty() ? std::string("c") : "c ## " + s);
        def("__" + stem + "_C_SUFFIX__", s);
    }

    // clang's `__X_FMTd__ "ld"` family: the printf/scanf conversions of a
    // typedef, length modifier from its kind — what <cinttypes>'s PRI* /
    // SCN* are spelled with, so they follow the typedef by construction.
    void fmt(const std::string& stem, IntKind k) {
        std::string mod;
        switch (k) {
        case IntKind::SChar:
        case IntKind::UChar: mod = "hh"; break;
        case IntKind::Short:
        case IntKind::UShort: mod = "h"; break;
        case IntKind::Long:
        case IntKind::ULong: mod = "l"; break;
        case IntKind::LongLong:
        case IntKind::ULongLong: mod = "ll"; break;
        default: break;
        }
        const char* const convs = t_.is_signed(k) ? "di" : "ouxX";
        for (const char* c = convs; *c != '\0'; ++c)
            def("__" + stem + "_FMT" + *c + "__", "\"" + mod + *c + "\"");
    }

    const TargetInfo& t_;
    MacroSink& sink_;
};

const long long kE15 = 1000000000000000LL;  // 10^15

// floor(num / 10^15), rounding toward minus infinity.
long long floor_e15(long long num) {
    return num >= 0 ? num / kE15 : -((-num + kE15 - 1) / kE15);
}

// floor(n * log10(2) + bias / 10^15) for |n| <= 30000 (no overflow), by
// integer arithmetic only: log10(2) is bracketed by L/10^15 and
// (L+1)/10^15, and both brackets must floor to the same integer. log10(2)
// is irrational, so n * log10(2) is never an integer for n != 0, and the
// brackets only disagree for a value within 3*10^-11 of an integer, which
// no format parameter reaches. A disagreement aborts loudly instead of
// publishing a digit count that might be off by one.
long long floor_n_log10_2(long long n, long long bias) {
    const long long lo_l = 301029995663981LL;  // floor(log10(2) * 10^15)
    const long long lo = floor_e15(n * lo_l + bias);
    const long long hi = floor_e15(n * (lo_l + 1) + bias);
    if (lo != hi) std::abort();  // see above: unreachable for real formats
    return lo;
}

// A power of two as a hex-float literal: `0x1p-126`.
std::string hex_pow2(long long e, const std::string& suf) {
    return "0x1p" + std::string(e >= 0 ? "+" : "") + str(e) + suf;
}

void float_family(Emitter& em, const TargetInfo& t, FloatKind k, const std::string& stem,
                  const std::string& suf) {
    const FormatParams f = format_params(t.float_format(k));
    // A format without parameters publishes nothing; no description names
    // one (format_params).
    if (f.mant_dig == 0) return;
    const long long p = f.mant_dig;
    const std::string pre = "__" + stem + "_";
    em.num(pre + "MANT_DIG__", p);
    // [c.limits] via C 5.2.4.2.2/11, radix 2: DIG = floor((p-1) log10 2),
    // DECIMAL_DIG = ceil(1 + p log10 2) = 2 + floor(p log10 2) (never an
    // integer), MIN_10_EXP = ceil((min_exp-1) log10 2), and MAX_10_EXP =
    // floor(log10((1 - 2^-p) 2^max_exp)). The (1 - 2^-p) factor lowers that
    // logarithm by less than 2^-p / ln 10 <= 2.2*10^-4 (p >= 11), so it
    // cannot move the floor of max_exp log10 2 unless that value's
    // fractional part is below the margin; the floor is taken twice, with
    // and without a 10^-3 margin, and must agree (else abort — a format
    // this simple method does not cover).
    em.num(pre + "DIG__", floor_n_log10_2(p - 1, 0));
    em.num(pre + "DECIMAL_DIG__", 2 + floor_n_log10_2(p, 0));
    em.def(pre + "MIN_EXP__", "(" + str(f.min_exp) + ")");
    em.num(pre + "MAX_EXP__", f.max_exp);
    em.def(pre + "MIN_10_EXP__", "(" + str(-floor_n_log10_2(-(f.min_exp - 1), 0)) + ")");
    const long long max10 = floor_n_log10_2(f.max_exp, 0);
    if (floor_n_log10_2(f.max_exp, -kE15 / 1000) != max10) std::abort();
    em.num(pre + "MAX_10_EXP__", max10);
    // The constants, exact: largest finite (1 - 2^-p) 2^max_exp = 0x1.ff…f
    // (p-1 one bits after the point) p+(max_exp-1); smallest normal
    // 2^(min_exp-1); epsilon 2^(1-p); smallest subnormal 2^(min_exp-p).
    const std::string hex_digits = "0123456789abcdef";
    std::string frac;
    long long bits = p - 1;
    for (; bits >= 4; bits -= 4) frac += 'f';
    if (bits > 0) frac += hex_digits[((1 << bits) - 1) << (4 - bits)];
    em.def(pre + "MAX__", "0x1." + frac + "p+" + str(f.max_exp - 1) + suf);
    em.def(pre + "MIN__", hex_pow2(f.min_exp - 1, suf));
    em.def(pre + "EPSILON__", hex_pow2(1 - p, suf));
    em.def(pre + "DENORM_MIN__", f.has_denorm ? hex_pow2(f.min_exp - p, suf)
                                              : hex_pow2(f.min_exp - 1, suf));
    em.num(pre + "HAS_DENORM__", f.has_denorm ? 1 : 0);
    em.num(pre + "HAS_INFINITY__", f.has_infinity ? 1 : 0);
    em.num(pre + "HAS_QUIET_NAN__", f.has_quiet_nan ? 1 : 0);
}

}  // namespace

void TargetInfo::predefine_macros(MacroSink& sink) const {
    Emitter em(*this, sink);
    const ScalarRep ptr = pointer_rep(AddressSpace::Data);

    // ---- the triple
    switch (arch) {
    case Arch::X86_64:
        em.num("__x86_64__", 1);
        em.num("__x86_64", 1);
        em.num("__amd64__", 1);
        em.num("__amd64", 1);
        break;
    case Arch::X86:
        // The i386 description is an i686 baseline (target.h, registry).
        em.num("__i386__", 1);
        em.num("__i386", 1);
        em.num("__i686__", 1);
        em.num("__i686", 1);
        break;
    case Arch::AArch64:
        // The architecture family as both g++ and clang publish it for
        // aarch64-linux-gnu (armv8-a, the AAPCS64 PCS, little-endian).
        em.num("__aarch64__", 1);
        em.num("__AARCH64EL__", 1);
        em.num("__ARM_64BIT_STATE", 1);
        em.num("__ARM_ARCH", 8);
        em.num("__ARM_ARCH_ISA_A64", 1);
        em.num("__ARM_PCS_AAPCS64", 1);
        break;
    }
    switch (os) {
    case OS::Linux:
        em.num("__linux__", 1);
        em.num("__linux", 1);
        if (environment == Environment::GNU) em.num("__gnu_linux__", 1);
        em.num("__unix__", 1);
        em.num("__unix", 1);
        em.num("__ELF__", 1);
        break;
    }

    // ---- the data model
    const unsigned int_w = int_rep(IntKind::Int).width_bits;
    const unsigned long_w = int_rep(IntKind::Long).width_bits;
    if (int_w == 32 && long_w == 64 && ptr.width_bits == 64) {
        em.num("__LP64__", 1);
        em.num("_LP64", 1);
    } else if (int_w == 32 && long_w == 32 && ptr.width_bits == 32) {
        em.num("__ILP32__", 1);
        em.num("_ILP32", 1);
    }
    em.num("__CHAR_BIT__", char_bit);
    // GCC's byte-order constants. The values are a naming convention, not
    // a target fact: read from the lowest address up, each digit is the
    // significance rank of that byte of a 32-bit word (1 = least
    // significant), so little-endian is 1234 and big-endian 4321.
    em.num("__ORDER_LITTLE_ENDIAN__", 1234);
    em.num("__ORDER_BIG_ENDIAN__", 4321);
    em.num("__ORDER_PDP_ENDIAN__", 3412);
    em.def("__BYTE_ORDER__", endian == Endian::Little ? "__ORDER_LITTLE_ENDIAN__"
                                                      : "__ORDER_BIG_ENDIAN__");
    if (!is_signed(IntKind::Char)) em.num("__CHAR_UNSIGNED__", 1);
    if (!is_signed(wchar_type)) em.num("__WCHAR_UNSIGNED__", 1);
    // clang's (g++ has no such macro; cpplet publishes the union).
    if (!is_signed(wint_type)) em.num("__WINT_UNSIGNED__", 1);

    // ---- sizes
    em.num("__SIZEOF_SHORT__", int_rep(IntKind::Short).size);
    em.num("__SIZEOF_INT__", int_rep(IntKind::Int).size);
    em.num("__SIZEOF_LONG__", int_rep(IntKind::Long).size);
    em.num("__SIZEOF_LONG_LONG__", int_rep(IntKind::LongLong).size);
    em.num("__SIZEOF_POINTER__", ptr.size);
    em.num("__SIZEOF_FLOAT__", float_rep(FloatKind::Float).size);
    em.num("__SIZEOF_DOUBLE__", float_rep(FloatKind::Double).size);
    em.num("__SIZEOF_LONG_DOUBLE__", float_rep(FloatKind::LongDouble).size);
    em.num("__SIZEOF_SIZE_T__", int_rep(size_type).size);
    em.num("__SIZEOF_PTRDIFF_T__", int_rep(ptrdiff_type).size);
    em.num("__SIZEOF_WCHAR_T__", int_rep(IntKind::WChar).size);
    em.num("__SIZEOF_WINT_T__", int_rep(wint_type).size);
    // `__SIZEOF_FLOAT128__`: where the target HAS GNU `__float128` (x86_64
    // and i386; not aarch64), which the front end and the executor compile
    // and run since #2300 T6 S4.
    if (has_float(FloatKind::GnuFloat128))
        em.num("__SIZEOF_FLOAT128__", float_rep(FloatKind::GnuFloat128).size);
    // `__SIZEOF_INT128__` is WITHHELD although the fact is true (x86_64 has
    // the kind): it is how code feature-tests `__int128`, which cpplet's
    // front end cannot compile yet (#2304). Publish it from int_rep(Int128)
    // when it can; tools/target-macro-oracle.py lists it as a `missing:`
    // divergence tied to #2304 until then.

    // ---- the C library's typedefs, their limits and widths
    em.type("SIZE", size_type);
    em.type("PTRDIFF", ptrdiff_type);
    em.type("INTPTR", intptr_type);
    em.type("UINTPTR", uintptr_type);
    em.type("INTMAX", intmax_type);
    em.type("UINTMAX", uintmax_type);
    em.type("WCHAR", wchar_type);
    em.type("WINT", wint_type);
    em.type("SIG_ATOMIC", sig_atomic_type);
    // char16_t / char32_t have uint_least16_t / uint_least32_t as their
    // underlying types ([basic.fundamental]/9).
    em.type("CHAR16", unsigned_counterpart(int_least[1]));
    em.type("CHAR32", unsigned_counterpart(int_least[2]));

    em.limits("SCHAR", IntKind::SChar, false);
    em.limits("SHRT", IntKind::Short, false);
    em.limits("INT", IntKind::Int, false);
    em.limits("LONG", IntKind::Long, false);
    em.limits("LONG_LONG", IntKind::LongLong, false);
    em.limits("WCHAR", wchar_type, true);
    em.limits("WINT", wint_type, true);
    em.limits("SIG_ATOMIC", sig_atomic_type, true);
    em.limits("PTRDIFF", ptrdiff_type, false);
    em.limits("SIZE", size_type, false);
    em.limits("INTMAX", intmax_type, false);
    em.limits("UINTMAX", uintmax_type, false);
    em.limits("INTPTR", intptr_type, false);
    em.limits("UINTPTR", uintptr_type, false);

    em.width_of("SCHAR", IntKind::SChar);
    em.width_of("SHRT", IntKind::Short);
    em.width_of("INT", IntKind::Int);
    em.width_of("LONG", IntKind::Long);
    em.width_of("LONG_LONG", IntKind::LongLong);  // g++
    em.width_of("LLONG", IntKind::LongLong);      // clang
    em.width_of("WCHAR", wchar_type);
    em.width_of("WINT", wint_type);
    em.width_of("SIG_ATOMIC", sig_atomic_type);
    em.width_of("PTRDIFF", ptrdiff_type);
    em.width_of("SIZE", size_type);
    em.width_of("INTMAX", intmax_type);
    em.width_of("UINTMAX", uintmax_type);
    em.width_of("INTPTR", intptr_type);
    em.width_of("UINTPTR", uintptr_type);
    em.num("__POINTER_WIDTH__", ptr.width_bits);

    // The <stdint.h> families, n = 8/16/32/64: exact, least, fast.
    const char* const n[4] = {"8", "16", "32", "64"};
    for (int i = 0; i < 4; ++i) {
        const std::string bits = n[i];
        em.type("INT" + bits, int_exact[i]);
        em.type("UINT" + bits, unsigned_counterpart(int_exact[i]));
        em.limits("INT" + bits, int_exact[i], false);
        em.limits("UINT" + bits, unsigned_counterpart(int_exact[i]), false);
        em.constant_macro("INT" + bits, int_least[i]);
        em.constant_macro("UINT" + bits, unsigned_counterpart(int_least[i]));
        em.fmt("INT" + bits, int_exact[i]);
        em.fmt("UINT" + bits, unsigned_counterpart(int_exact[i]));
        const char* const families[2] = {"LEAST", "FAST"};
        for (int f = 0; f < 2; ++f) {
            const IntKind k = f == 0 ? int_least[i] : int_fast[i];
            const std::string stem = std::string("INT_") + families[f] + bits;
            em.type(stem, k);
            em.type("U" + stem, unsigned_counterpart(k));
            em.limits(stem, k, false);
            em.limits("U" + stem, unsigned_counterpart(k), false);
            em.width_of(stem, k);
            em.fmt(stem, k);
            em.fmt("U" + stem, unsigned_counterpart(k));
        }
    }
    em.constant_macro("INTMAX", intmax_type);
    em.constant_macro("UINTMAX", uintmax_type);
    em.fmt("INTMAX", intmax_type);
    em.fmt("UINTMAX", uintmax_type);
    em.fmt("INTPTR", intptr_type);
    em.fmt("UINTPTR", uintptr_type);
    em.fmt("PTRDIFF", ptrdiff_type);
    em.fmt("SIZE", size_type);

    // ---- floating
    em.num("__FLT_RADIX__", 2);
    float_family(em, *this, FloatKind::Float, "FLT", "F");
    float_family(em, *this, FloatKind::Double, "DBL", "");
    float_family(em, *this, FloatKind::LongDouble, "LDBL", "L");
    // #2603 — the extended floating types the target HAS, g++'s families
    // (each constant spelled with the type's own literal suffix), and the
    // [cpp.predefined]/2 `__STDCPP_FLOATN_T__` / `__STDCPP_BFLOAT16_T__`
    // that say <stdfloat> / <limits> may name them — exactly where g++
    // -std=c++23 defines them (measured: x86_64 and aarch64 all five,
    // i386 no `_Float16` / `__bf16`). `__float128` publishes none (g++
    // neither): it is not a C++23 extended type.
    struct Extended { FloatKind kind; const char* stem; const char* suffix; const char* stdcpp; };
    static constexpr Extended kExtended[] = {
        {FloatKind::Float16, "FLT16", "F16", "__STDCPP_FLOAT16_T__"},
        {FloatKind::Float32, "FLT32", "F32", "__STDCPP_FLOAT32_T__"},
        {FloatKind::Float64, "FLT64", "F64", "__STDCPP_FLOAT64_T__"},
        {FloatKind::Float128, "FLT128", "F128", "__STDCPP_FLOAT128_T__"},
        {FloatKind::BFloat16, "BFLT16", "BF16", "__STDCPP_BFLOAT16_T__"},
    };
    for (const Extended& x : kExtended) {
        if (!has_float(x.kind)) continue;
        float_family(em, *this, x.kind, x.stem, x.suffix);
        em.num(x.stdcpp, 1);
    }
    // DECIMAL_DIG: for the widest supported floating type (C 5.2.4.2.2/11).
    {
        const FormatParams ld = format_params(float_format(FloatKind::LongDouble));
        em.num("__DECIMAL_DIG__", 2 + floor_n_log10_2(ld.mant_dig, 0));
    }
    em.num("__FLT_EVAL_METHOD__", flt_eval_method);

    // ---- alignment and atomics
    // [cpp.predefined]/1: "an integer literal of type std::size_t" — so
    // the suffix is size_t's (clang's spelling; g++'s plain `16` is an
    // `int`, a documented divergence).
    em.def("__STDCPP_DEFAULT_NEW_ALIGNMENT__", str(default_new_align) + em.suffix(size_type));
    // The largest alignment any type of the target requires. On both
    // descriptions it IS alignof(max_align_t) (16, both g++s; clang's i386
    // max_align_t is 8 — a divergence of max_align, not of this macro), so
    // it is published from `max_align` until a description separates them
    // (x86_64 with -mavx would: 32 vs 16) — then it becomes its own fact.
    em.num("__BIGGEST_ALIGNMENT__", max_align);

    // ---- the C library's facts no compiler predefines (design §3.2): under
    // cpplet's own names, so no oracle macro is shadowed. std/ derives
    // time_t, clock_t, fpos_t, jmp_buf and max_align_t's size from them;
    // the target corpus checks them against glibc / libstdc++.
    em.type("CPPLET_TIME", time_type);
    em.type("CPPLET_CLOCK", clock_type);
    em.type("CPPLET_OFF", off_type);
    em.type("CPPLET_JMP_BUF_ELEM", jmp_buf_elem);
    em.num("__CPPLET_JMP_BUF_COUNT__", jmp_buf_count);
    em.num("__CPPLET_MAX_ALIGN_SIZE__", max_align_size);
    // ilogb of a zero / a NaN (C 7.12/8; glibc's bits/fp-logb.h), one
    // fact for every format (`NanRules::libm_ilogb_int_min`, checked
    // consistent by `Target::Target`): std/cmath's FP_ILOGB0 / FP_ILOGBNAN.
    {
        const bool int_min =
            nan_fact(nan_rules(float_format(FloatKind::Double)).libm_ilogb_int_min,
                     "libm_ilogb_int_min");
        // INT_MAX / INT_MIN spelled from `int`'s width, as <climits> does
        const std::string imax =
            str((1ull << (int_rep(IntKind::Int).width_bits - 1)) - 1);
        const std::string imin = "(-" + imax + " - 1)";
        em.def("__CPPLET_FP_ILOGB0__", int_min ? imin : "(-" + imax + ")");
        em.def("__CPPLET_FP_ILOGBNAN__", int_min ? imin : imax);
    }
    // GCC's convention: 2 = always lock-free (a power-of-two size the
    // target's atomic instructions cover), 1 = sometimes (libatomic).
    const unsigned inline_bytes = max_atomic_inline_width / char_bit;
    auto lock_free = [inline_bytes](unsigned size) {
        const bool pow2 = size != 0 && (size & (size - 1)) == 0;
        return pow2 && size <= inline_bytes ? 2 : 1;
    };
    const char* const atomic_names[10] = {"BOOL",    "CHAR",  "CHAR8_T", "CHAR16_T", "CHAR32_T",
                                          "WCHAR_T", "SHORT", "INT",     "LONG",     "LLONG"};
    const IntKind atomic_kinds[10] = {IntKind::Bool,   IntKind::Char,   IntKind::Char8,
                                      IntKind::Char16, IntKind::Char32, IntKind::WChar,
                                      IntKind::Short,  IntKind::Int,    IntKind::Long,
                                      IntKind::LongLong};
    for (int i = 0; i < 10; ++i)
        em.num(std::string("__GCC_ATOMIC_") + atomic_names[i] + "_LOCK_FREE",
               lock_free(int_rep(atomic_kinds[i]).size));
    em.num("__GCC_ATOMIC_POINTER_LOCK_FREE", lock_free(ptr.size));
}

}  // namespace target
