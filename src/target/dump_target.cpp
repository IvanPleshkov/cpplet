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
// `__STDCPP_DEFAULT_NEW_ALIGNMENT__`, `__WINT_TYPE__`) are the only
// spelling of those facts without a hosted header.
namespace target {

namespace {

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

const char* spelling(FloatKind k) {
    switch (k) {
    case FloatKind::Float: return "float";
    case FloatKind::Double: return "double";
    case FloatKind::LongDouble: return "long double";
    case FloatKind::Float16: return "_Float16";
    case FloatKind::BFloat16: return "__bf16";
    case FloatKind::Float128: return "__float128";
    }
    return "?";
}

// The unsigned counterpart of a signed standard kind ([basic.fundamental]/2);
// the unsigned typedefs of <stdint.h> name it ([cstdint.syn]/3).
IntKind unsigned_of(IntKind k) {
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

// A format is identified by its significand digits (`*_MANT_DIG`) and
// its minimum normal exponent (`*_MIN_EXP - 1`); the file recomputes
// both by constexpr arithmetic in the type itself. 0 = no static check.
struct FormatFacts {
    int mant_dig;
    int min_exp;  // emin: 2^emin is the smallest normal
};

FormatFacts facts_of(FloatFormat f) {
    switch (f) {
    case FloatFormat::IEEEHalf: return {11, -14};
    case FloatFormat::BFloat16: return {8, -126};
    case FloatFormat::IEEESingle: return {24, -126};
    case FloatFormat::IEEEDouble: return {53, -1022};
    case FloatFormat::X87DoubleExtended: return {64, -16382};
    case FloatFormat::IEEEQuad: return {113, -16382};
    case FloatFormat::PPCDoubleDouble: return {0, 0};
    }
    return {0, 0};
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
    FloatKind::Float16, FloatKind::BFloat16, FloatKind::Float128,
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
            out << "// " << ty << ": not on this target\n";
            continue;
        }
        layout(out, ty, rep, t.record_field_align(k), ty);
        check(out, std::string(t.is_signed(k) ? "" : "!") + "((" + ty + ")-1 < (" + ty + ")0)",
              "signed:" + ty);
        // The value width, exactly, for every kind with no sign bit; a
        // signed kind's width is its unsigned counterpart's
        // ([basic.fundamental]/3), and `bool`'s is 1 by definition.
        if (!t.is_signed(k) && k != IntKind::Bool)
            check(out, "((" + ty + ")~(" + ty + ")0 >> " + std::to_string(rep.width_bits - 1)
                           + ") == 1",
                  "width:" + ty);
    }

    out << "\n// ---- floating kinds: size, align, member offset, format\n";
    for (FloatKind k : kAllFloats) {
        const ScalarRep rep = t.float_rep(k);
        const std::string ty = spelling(k);
        if (rep.width_bits == 0) {
            out << "// " << ty << ": not on this target\n";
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
    const char* const bits[4] = {"8", "16", "32", "64"};
    for (int i = 0; i < 4; ++i) {
        const std::string n = bits[i];
        same(out, "int" + n + "_t", t.int_exact[i], "int" + n + "_t");
        same(out, "uint" + n + "_t", unsigned_of(t.int_exact[i]), "uint" + n + "_t");
        same(out, "int_least" + n + "_t", t.int_least[i], "int_least" + n + "_t");
        same(out, "uint_least" + n + "_t", unsigned_of(t.int_least[i]),
             "uint_least" + n + "_t");
        same(out, "int_fast" + n + "_t", t.int_fast[i], "int_fast" + n + "_t");
        same(out, "uint_fast" + n + "_t", unsigned_of(t.int_fast[i]),
             "uint_fast" + n + "_t");
    }

    out << "\n// ---- alignment limits, atomics, bit-fields\n";
    check(out, "alignof(max_align_t) == " + std::to_string(t.max_align), "max_align");
    check(out, "__STDCPP_DEFAULT_NEW_ALIGNMENT__ == " + std::to_string(t.default_new_align),
          "default_new_align");
    const unsigned atomic_bytes = t.max_atomic_inline_width / t.char_bit;
    check(out, "__atomic_always_lock_free(" + std::to_string(atomic_bytes) + ", 0)",
          "max_atomic_inline_width");
    check(out, "!__atomic_always_lock_free(" + std::to_string(2 * atomic_bytes) + ", 0)",
          "max_atomic_inline_width");
    // SysV packs `b` into the `int` unit that already holds `a`;
    // Microsoft starts a new unit when the declared type changes.
    out << "struct tgt_bitfield { char a; int b : 4; };\n";
    const unsigned int_size = t.int_rep(IntKind::Int).size;
    check(out, "sizeof(tgt_bitfield) == "
                   + std::to_string(t.bitfield_policy == BitFieldPolicy::SysV ? int_size
                                                                              : 2 * int_size),
          "bitfield_policy");
}

}  // namespace target
