#include "target/target.h"

#include <ostream>
#include <string>

// `--dump-target` (#2300): a target description printed as a C++ file of
// static_asserts — the bridge to the oracle. The file is checked by
// `clang++ --target=<triple>` and by g++ (tools/target-oracle.sh); a fact
// that is wrong here fails there, by `// fact:<id>` tag.
//
// Design of the output: no std/ include (std/ is cpplet's own), only the
// freestanding C headers <stddef.h> / <stdint.h> for the typedef
// identities, which every oracle provides without a target libc
// installed. A typedef is compared against a plain spelling (`long`),
// never against `__INT64_TYPE__` — that would be the compiler checking
// itself. The predefined macros it does use (`__BYTE_ORDER__`,
// `__STDCPP_DEFAULT_NEW_ALIGNMENT__`, `__WINT_TYPE__`, `__WCHAR_TYPE__`,
// `__SIG_ATOMIC_WIDTH__`, `__FLT_EVAL_METHOD__` and the arch/OS
// macros) are the only spelling of those facts without a hosted header.
// The full predefined-macro set is checked separately, macro by macro
// (`--dump-predefined-macros`, the second half of the oracle script).
namespace target {

namespace {

// A format is identified by its significand digits (`*_MANT_DIG`) and
// its minimum normal exponent (`*_MIN_EXP - 1`); the file recomputes
// both by constexpr arithmetic in the type itself. 0 = no static check.
//
// `exp_bits` / `explicit_int_bit` complete the encoding, so the file can
// cross-check `format_width_bits` (target.cpp) against THIS independent
// table, whose digits and exponent the oracle measures: width = sign +
// exponent + significand, less the hidden bit unless it is explicit (x87).
struct FormatFacts {
    int mant_dig;
    int min_exp;  // emin: 2^emin is the smallest normal
    int exp_bits;
    bool explicit_int_bit;
};

FormatFacts facts_of(FloatFormat f) {
    switch (f) {
    case FloatFormat::IEEEHalf: return {11, -14, 5, false};
    case FloatFormat::BFloat16: return {8, -126, 8, false};
    case FloatFormat::IEEESingle: return {24, -126, 8, false};
    case FloatFormat::IEEEDouble: return {53, -1022, 11, false};
    case FloatFormat::X87DoubleExtended: return {64, -16382, 15, true};
    case FloatFormat::IEEEQuad: return {113, -16382, 15, false};
    case FloatFormat::PPCDoubleDouble: return {0, 0, 0, false};
    }
    return {0, 0, 0, false};
}

// A kind the description says does NOT exist cannot be static_asserted
// away, so the file carries a guarded use of it. tools/target-oracle.sh
// compiles the file once per probe with the macro defined and requires
// the oracle to REJECT that line; a cpplet run never defines it.
void absent_probe(std::ostream& out, const std::string& type) {
    std::string id;
    for (char c : type)
        id += ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                  ? c
                  : '_';
    out << "// " << type << ": not on this target (the oracle must reject the probe)\n"
        << "#ifdef TGT_ABSENT_PROBE_" << id << "\n"
        << type << " tgt_absent_probe_" << id << "; // fact:absent:" << type << "\n"
        << "#endif\n";
}

// One assertion per line, tagged, so a failing line names its fact.
void check(std::ostream& out, const std::string& cond, const std::string& fact) {
    out << "static_assert(" << cond << "); // fact:" << fact << '\n';
}

// sizeof / alignof / member offset of one scalar type.
void layout(std::ostream& out, const std::string& type, const ScalarRep& rep,
            unsigned field_align, const std::string& id) {
    check(out, "sizeof(" + type + ") == " + std::to_string(rep.size), "size:" + id);
    check(out, "alignof(" + type + ") == " + std::to_string(rep.align), "align:" + id);
    check(out, "__builtin_offsetof(tgt_field<" + type + ">, m) == "
                   + std::to_string(field_align),
          "field:" + id);
}

void same(std::ostream& out, const std::string& actual, IntKind expected,
          const std::string& id) {
    check(out, std::string("tgt_same<") + actual + ", " + spelling(expected)
                   + ">::value",
          "typedef:" + id);
}

const IntKind kAllInts[] = {
    IntKind::Bool, IntKind::Char, IntKind::SChar, IntKind::UChar,
    IntKind::WChar, IntKind::Char8, IntKind::Char16, IntKind::Char32,
    IntKind::Short, IntKind::UShort, IntKind::Int, IntKind::UInt,
    IntKind::Long, IntKind::ULong, IntKind::LongLong, IntKind::ULongLong,
    IntKind::Int128, IntKind::UInt128,
};
const FloatKind kAllFloats[] = {
    FloatKind::Float, FloatKind::Double, FloatKind::LongDouble,
    FloatKind::Float16, FloatKind::BFloat16, FloatKind::Float128, FloatKind::GnuFloat128,
    FloatKind::Float32, FloatKind::Float64,
};

}  // namespace

void print_target_as_cpp(const Target& tgt, std::ostream& out) {
    const TargetInfo& t = tgt.info;
    const std::string cb = std::to_string(t.char_bit);
    out << "// cpplet --dump-target: " << t.triple << "\n"
           "// Every fact of the target description as a static_assert. Check with\n"
           "//   clang++ --target=" << t.triple << " -std=c++23 -fsyntax-only\n"
           "// and g++ (tools/target-oracle.sh; -ffreestanding where the target's libc\n"
           "// headers are not installed); a failing line names its fact.\n"
           "#include <stddef.h>\n"
           "#include <stdint.h>\n"
           "\n"
           "template <class A, class B> struct tgt_same { static constexpr bool value = false; };\n"
           "template <class A> struct tgt_same<A, A> { static constexpr bool value = true; };\n"
           "template <class T> struct tgt_field { char c; T m; };\n"
           "// Significand digits: halve an epsilon until 1 + e/2 rounds back to 1.\n"
           "template <class T> constexpr int tgt_mant_dig() {\n"
           "    T one = 1;\n"
           "    T e = 1;\n"
           "    int n = 1;\n"
           "    for (;;) {\n"
           "        T h = e / 2;\n"
           "        T s = one + h;\n"
           "        if (s == one) return n;\n"
           "        e = h;\n"
           "        ++n;\n"
           "    }\n"
           "}\n"
           "// Halvings of 1 until 0: mant_dig - emin (the last subnormal rounds to 0).\n"
           "template <class T> constexpr int tgt_halvings_to_zero() {\n"
           "    T x = 1;\n"
           "    int n = 0;\n"
           "    while (x != 0) {\n"
           "        x = x / 2;\n"
           "        ++n;\n"
           "    }\n"
           "    return n;\n"
           "}\n";

    out << "\n// ---- the triple: architecture, OS, environment\n";
    {
        // One macro per fact, the one both oracles define; the full
        // arch/OS family is compared by the predefined-macro oracle.
        const char* arch = arch_macro(t.arch);
        const char* os = t.os == OS::Linux ? "__linux__" : "?";
        const char* env = t.environment == Environment::GNU ? "__gnu_linux__" : "?";
        const char* const macros[3] = {arch, os, env};
        const char* const ids[3] = {"arch", "os", "environment"};
        for (int i = 0; i < 3; ++i)
            out << "#ifndef " << macros[i] << "\nstatic_assert(false, \"" << macros[i]
                << "\"); // fact:" << ids[i] << "\n#endif\n";
    }

    out << "\n// ---- bytes\n";
    check(out, "(unsigned char)-1 == (1u << " + cb + ") - 1", "char_bit");
    check(out, std::string("__BYTE_ORDER__ == ")
                   + (t.endian == Endian::Little ? "__ORDER_LITTLE_ENDIAN__"
                                                 : "__ORDER_BIG_ENDIAN__"),
          "endian");

    out << "\n// ---- integer kinds: size, align, member offset, signedness, width\n";
    for (IntKind k : kAllInts) {
        const ScalarRep rep = t.int_rep(k);
        const std::string ty = spelling(k);
        if (rep.width_bits == 0) {
            absent_probe(out, ty);
            continue;
        }
        layout(out, ty, rep, t.record_field_align(k), ty);
        check(out, std::string(t.is_signed(k) ? "" : "!") + "((" + ty + ")-1 < (" + ty + ")0)",
              "signed:" + ty);
        // The value width, exactly. Unsigned: all-ones shifted down by
        // w-1 leaves 1 (a shift >= the real width does not fold). Signed:
        // bit w-1 converts to a negative value and bit w-2 to a positive
        // one ([conv.integral]/3 is modular since C++20). `bool`'s width
        // is 1 by definition ([basic.fundamental]/10), so that is all a
        // description may claim.
        const std::string w = std::to_string(rep.width_bits);
        if (k == IntKind::Bool) {
            check(out, w + " == 1", "width:" + ty);
        } else if (t.is_signed(k)) {
            const std::string one = rep.width_bits > 64 ? "(unsigned __int128)1"
                                                        : "(unsigned long long)1";
            check(out, "(" + ty + ")(" + one + " << " + std::to_string(rep.width_bits - 1)
                           + ") < (" + ty + ")0 && (" + ty + ")(" + one + " << "
                           + std::to_string(rep.width_bits - 2) + ") > (" + ty + ")0",
                  "width:" + ty);
        } else {
            check(out, "((" + ty + ")~(" + ty + ")0 >> " + std::to_string(rep.width_bits - 1)
                           + ") == 1",
                  "width:" + ty);
        }
    }

    out << "\n// ---- floating kinds: size, align, member offset, format\n";
    for (FloatKind k : kAllFloats) {
        const ScalarRep rep = t.float_rep(k);
        const std::string ty = float_spelling(k);
        if (rep.width_bits == 0) {
            absent_probe(out, ty);
            continue;
        }
        const FloatFormat f = t.float_format(k);
        out << "// " << ty << ": " << format_name(f) << ", " << rep.width_bits
            << " value bits\n";
        layout(out, ty, rep, t.record_field_align(k), ty);
        const FormatFacts ff = facts_of(f);
        if (ff.mant_dig == 0) {
            out << "// (no static check for this format)\n";
            continue;
        }
        check(out, "tgt_mant_dig<" + ty + ">() == " + std::to_string(ff.mant_dig),
              "format:" + ty);
        check(out, "tgt_halvings_to_zero<" + ty + ">() == "
                       + std::to_string(ff.mant_dig - ff.min_exp),
              "format:" + ty);
        const int implied = 1 + ff.exp_bits + ff.mant_dig - (ff.explicit_int_bit ? 0 : 1);
        check(out, std::to_string(rep.width_bits) + " == " + std::to_string(implied),
              "width:" + ty);
    }

    out << "\n// ---- pointers\n";
    layout(out, "void*", t.pointer_rep(AddressSpace::Data),
           t.pointer_rep(AddressSpace::Data).align, "data pointer");
    layout(out, "void (*)()", t.pointer_rep(AddressSpace::Code),
           t.pointer_rep(AddressSpace::Code).align, "code pointer");

    out << "\n// ---- the C library's typedefs\n";
    same(out, "decltype(sizeof 0)", t.size_type, "size_t");
    same(out, "size_t", t.size_type, "size_t");
    same(out, "decltype((char*)0 - (char*)0)", t.ptrdiff_type, "ptrdiff_t");
    same(out, "ptrdiff_t", t.ptrdiff_type, "ptrdiff_t");
    same(out, "intptr_t", t.intptr_type, "intptr_t");
    same(out, "uintptr_t", t.uintptr_type, "uintptr_t");
    same(out, "intmax_t", t.intmax_type, "intmax_t");
    same(out, "uintmax_t", t.uintmax_type, "uintmax_t");
    same(out, "__WINT_TYPE__", t.wint_type, "wint_t");
    // C's `wchar_t` typedef (a keyword in C++, so only the macro spells it).
    same(out, "__WCHAR_TYPE__", t.wchar_type, "wchar_t(C)");
    // <signal.h> is hosted-only; its width is the freestanding spelling
    // (the type itself is compared with g++'s `__SIG_ATOMIC_TYPE__` by the
    // macro oracle).
    check(out, "__SIG_ATOMIC_WIDTH__ == "
                   + std::to_string(t.int_rep(t.sig_atomic_type).width_bits),
          "sig_atomic_t");
    const char* const bits[4] = {"8", "16", "32", "64"};
    for (int i = 0; i < 4; ++i) {
        const std::string n = bits[i];
        same(out, "int" + n + "_t", t.int_exact[i], "int" + n + "_t");
        same(out, "uint" + n + "_t", unsigned_counterpart(t.int_exact[i]), "uint" + n + "_t");
        same(out, "int_least" + n + "_t", t.int_least[i], "int_least" + n + "_t");
        same(out, "uint_least" + n + "_t", unsigned_counterpart(t.int_least[i]),
             "uint_least" + n + "_t");
        same(out, "int_fast" + n + "_t", t.int_fast[i], "int_fast" + n + "_t");
        same(out, "uint_fast" + n + "_t", unsigned_counterpart(t.int_fast[i]),
             "uint_fast" + n + "_t");
    }

    check(out, "__FLT_EVAL_METHOD__ == " + std::to_string(t.flt_eval_method),
          "flt_eval_method");

    out << "\n// ---- alignment limits, atomics, bit-fields\n";
    check(out, "alignof(max_align_t) == " + std::to_string(t.max_align), "max_align");
    check(out, "sizeof(max_align_t) == " + std::to_string(t.max_align_size), "max_align_size");
    check(out, "__STDCPP_DEFAULT_NEW_ALIGNMENT__ == " + std::to_string(t.default_new_align),
          "default_new_align");
    const unsigned atomic_bytes = t.max_atomic_inline_width / t.char_bit;
    check(out, "__atomic_always_lock_free(" + std::to_string(atomic_bytes) + ", 0)",
          "max_atomic_inline_width");
    check(out, "!__atomic_always_lock_free(" + std::to_string(2 * atomic_bytes) + ", 0)",
          "max_atomic_inline_width");
    // SysV and AAPCS64 pack `b` into the `int` unit that already holds
    // `a`; Microsoft starts a new unit when the declared type changes.
    // An unnamed bit-field raises the record's alignment under AAPCS64
    // only: `{ char; int : 0; char; }` is 5 bytes aligned 1 under SysV
    // (the `: 0` moves `b` to the next `int` boundary), 8 aligned 4 under
    // AAPCS64.
    out << "struct tgt_bitfield { char a; int b : 4; };\n"
           "struct tgt_bitfield_unnamed { char a; int : 0; char b; };\n";
    const unsigned int_size = t.int_rep(IntKind::Int).size;
    const unsigned int_align = t.int_rep(IntKind::Int).align;
    unsigned packed = 0, unnamed_size = 0, unnamed_align = 0;
    switch (t.bitfield_policy) {
        case BitFieldPolicy::SysV:
            packed = int_size;
            unnamed_size = int_size + 1;
            unnamed_align = 1;
            break;
        case BitFieldPolicy::AAPCS64:
            packed = int_size;
            unnamed_size = 2 * int_align;
            unnamed_align = int_align;
            break;
        case BitFieldPolicy::Microsoft:
            packed = 2 * int_size;
            break;
    }
    check(out, "sizeof(tgt_bitfield) == " + std::to_string(packed), "bitfield_policy");
    if (unnamed_size) {
        check(out, "sizeof(tgt_bitfield_unnamed) == " + std::to_string(unnamed_size),
              "bitfield_policy");
        check(out, "alignof(tgt_bitfield_unnamed) == " + std::to_string(unnamed_align),
              "bitfield_policy");
    }
    // [dcl.enum]/7 — the underlying type of an enumeration with no fixed
    // type (`EnumUnderlyingPolicy`), read with the `__underlying_type`
    // builtin both oracles provide (no <type_traits> here).
    out << "enum tgt_enum_nonneg { tgt_enum_nonneg_a = 1 };\n"
           "enum tgt_enum_neg { tgt_enum_neg_a = -1, tgt_enum_neg_b = 1 };\n";
    const bool unsigned_if_nonneg =
        t.enum_underlying_policy == EnumUnderlyingPolicy::UnsignedIfNonNegative;
    check(out, std::string("tgt_same<__underlying_type(tgt_enum_nonneg), ")
                   + spelling(unsigned_if_nonneg ? IntKind::UInt : IntKind::Int)
                   + ">::value",
          "enum_underlying_policy");
    check(out, std::string("tgt_same<__underlying_type(tgt_enum_neg), ")
                   + spelling(IntKind::Int) + ">::value",
          "enum_underlying_policy");
}

}  // namespace target
