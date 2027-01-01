#include "gnu_builtins.h"

#include "semantics/builtin_kinds.h"
#include "target/target.h"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <variant>

namespace {

// How often a row stands for a function, and what `{…}` in its name and its
// definition is each time.
enum class Family {
    One,
    // {s} the suffix, {U} and {S} the type: `popcount`, `popcountl`, `popcountll`.
    Width,
    // {s} the suffix, {F} the type, {M} the function of the executor that
    // computes in that format, {M}_i the one with an integer result:
    // `sqrt`, `sqrtf`, `sqrtl`. The number it takes first is ir/softmath.h's
    // `SoftMathOp`, as in std/cmath.
    Format,
};

struct Row {
    const char* name;
    const char* definition;
    Family family = Family::One;
    // Whether the target has it, null: every one.
    bool (*present)(const target::TargetInfo&) = nullptr;
};

struct Variant {
    const char* suffix;
    const char* type;       // {U}, {F}
    const char* second;     // {S}, {M}
};
constexpr Variant kOne[] = {{"", "", ""}};
constexpr Variant kWidths[] = {
    {"", "unsigned int", "int"},
    {"l", "unsigned long", "long"},
    {"ll", "unsigned long long", "long long"},
};
constexpr Variant kFormats[] = {
    {"", "double", "__cpplet_dmath"},
    {"f", "float", "__cpplet_fmath"},
    {"l", "long double", "__cpplet_ldmath"},
};

bool is_x86(const target::TargetInfo& ti) {
    return ti.arch == target::Arch::X86_64 || ti.arch == target::Arch::X86;
}
bool has_float128(const target::TargetInfo& ti) { return ti.has_float(target::FloatKind::Float128); }

// Shapes of the functions of <math.h>.
#define MATH1(NAME, OP) {"__builtin_" NAME "{s}", \
    "constexpr {F} __builtin_" NAME "{s}({F} __x) noexcept { return {M}(" #OP ", __x, 0, 0, 0); }\n", Family::Format}
#define MATH2(NAME, OP) {"__builtin_" NAME "{s}", \
    "constexpr {F} __builtin_" NAME "{s}({F} __x, {F} __y) noexcept { return {M}(" #OP ", __x, __y, 0, 0); }\n", Family::Format}
#define MATH_SCALE(NAME, INT) {"__builtin_" NAME "{s}", \
    "constexpr {F} __builtin_" NAME "{s}({F} __x, " INT " __n) noexcept { return {M}(6, __x, 0, 0, __n); }\n", Family::Format}
#define MATH_INT(NAME, INT, OP) {"__builtin_" NAME "{s}", \
    "constexpr " INT " __builtin_" NAME "{s}({F} __x) noexcept { return " INT "({M}_i(" #OP ", __x, 0, 8 * (long long)sizeof(" INT "))); }\n", Family::Format}
// `make_signed` and `make_unsigned` ([meta.trans.sign]) with `T`, the member of `__cpplet_int_of_size`; `KIND` is `signed`
// or `unsigned`.
#define MAKE_SIGN(NAME, T, KIND) {NAME, \
    "template <class _T> requires ((__is_integral(_T) && !__is_same(_T, bool)) || __is_enum(_T))\n" \
    "struct __cpplet_" #KIND "_of { using type = typename __cpplet_int_of_size<sizeof(_T)>::" T "; };\n" \
    "template <class _T> struct __cpplet_" #KIND "_of<const _T> { using type = const typename __cpplet_" #KIND "_of<_T>::type; };\n" \
    "template <class _T> struct __cpplet_" #KIND "_of<volatile _T>" \
    " { using type = volatile typename __cpplet_" #KIND "_of<_T>::type; };\n" \
    "template <class _T> struct __cpplet_" #KIND "_of<const volatile _T>" \
    " { using type = const volatile typename __cpplet_" #KIND "_of<_T>::type; };\n" \
    "template <> struct __cpplet_" #KIND "_of<long> { using type = " #KIND " long; };\n" \
    "template <> struct __cpplet_" #KIND "_of<unsigned long> { using type = " #KIND " long; };\n" \
    "template <> struct __cpplet_" #KIND "_of<long long> { using type = " #KIND " long long; };\n" \
    "template <> struct __cpplet_" #KIND "_of<unsigned long long> { using type = " #KIND " long long; };\n" \
    "template <class _T> using " NAME " = typename __cpplet_" #KIND "_of<_T>::type;\n"}
// `BODY` of the values `__x` and `__y`, of any two floating types.
#define COMPARE(NAME, BODY) {"__builtin_" NAME, \
    "template <class _A, class _B> constexpr int __builtin_" NAME "(_A __x, _B __y) noexcept { return " BODY "; }\n"}
#define CLASSIFY(NAME, BODY) {"__builtin_" NAME, \
    "template <class _F> constexpr int __builtin_" NAME "(_F __x) noexcept { return " BODY "; }\n"}
// `__builtin_sadd_overflow`, `__builtin_uaddll_overflow`, …
#define OVERFLOW_TYPED(OP) \
    {"__builtin_s" OP "{s}_overflow", \
     "constexpr bool __builtin_s" OP "{s}_overflow({S} __a, {S} __b, {S}* __r) noexcept" \
     " { return __builtin_" OP "_overflow(__a, __b, __r); }\n", Family::Width}, \
    {"__builtin_u" OP "{s}_overflow", \
     "constexpr bool __builtin_u" OP "{s}_overflow({U} __a, {U} __b, {U}* __r) noexcept" \
     " { return __builtin_" OP "_overflow(__a, __b, __r); }\n", Family::Width}
// The value before and the value after. A pointer counts in bytes, and what
// the processor has no operation for is a loop.
#define ATOMIC_FETCH(OP, NUMBER, EXPR) \
    {"__atomic_fetch_" OP, \
     "template <class _T, class _V> inline _T __atomic_fetch_" OP "(volatile _T* __p, _V __v, int __o) noexcept {\n" \
     "    if constexpr (" #NUMBER " >= 0 && !__is_pointer(_T) && sizeof(_T) <= 8)\n" \
     "        return (_T)__cpplet_atomic_fetch(__p, (long long)__v, sizeof(_T), " #NUMBER ", __o);\n" \
     "    else {\n" \
     "        using _U = typename __cpplet_atomic_operand<_T, __is_pointer(_T)>::type;\n" \
     "        _T __old = __atomic_load_n(__p, 0);\n" \
     "        for (;;) {\n" \
     "            const _U __a = (_U)__old; const auto __b = __cpplet_atomic_operand<_T, __is_pointer(_T)>::of(__v);\n" \
     "            _T __new = (_T)(" EXPR ");\n" \
     "            if (__cpplet_atomic_compare_exchange(__p, &__old, &__new, sizeof(_T), __o, 0)) return __old;\n" \
     "        }\n" \
     "    }\n" \
     "}\n"}, \
    {"__atomic_" OP "_fetch", \
     "template <class _T, class _V> inline _T __atomic_" OP "_fetch(volatile _T* __p, _V __v, int __o) noexcept {\n" \
     "    using _U = typename __cpplet_atomic_operand<_T, __is_pointer(_T)>::type;\n" \
     "    const _U __a = (_U)__atomic_fetch_" OP "(__p, __v, __o);\n" \
     "    const auto __b = __cpplet_atomic_operand<_T, __is_pointer(_T)>::of(__v);\n" \
     "    return (_T)(" EXPR ");\n" \
     "}\n"}, \
    {"__sync_fetch_and_" OP, \
     "template <class _T, class _V> inline _T __sync_fetch_and_" OP "(volatile _T* __p, _V __v) noexcept" \
     " { return __atomic_fetch_" OP "(__p, __v, 5); }\n"}, \
    {"__sync_" OP "_and_fetch", \
     "template <class _T, class _V> inline _T __sync_" OP "_and_fetch(volatile _T* __p, _V __v) noexcept" \
     " { return __atomic_" OP "_fetch(__p, __v, 5); }\n"}

// A definition may use every other row, one that stands below it as well.
constexpr Row kRows[] = {
    // What the executor does itself. `constexpr`, because the evaluator of
    // constants can do it too.
    {"__cpplet_memcpy", "extern \"C\" constexpr void __cpplet_memcpy(void*, const void*, decltype(sizeof 0));\n"},
    {"__cpplet_memmove", "extern \"C\" constexpr void __cpplet_memmove(void*, const void*, decltype(sizeof 0));\n"},
    {"__cpplet_memset", "extern \"C\" constexpr void __cpplet_memset(void*, int, decltype(sizeof 0));\n"},
    {"__cpplet_malloc", "extern \"C\" void* __cpplet_malloc(decltype(sizeof 0), decltype(sizeof 0));\n"},
    {"__cpplet_realloc", "extern \"C\" void* __cpplet_realloc(void*, decltype(sizeof 0));\n"},
    {"__cpplet_free", "extern \"C\" void __cpplet_free(void*);\n"},
    {"__cpplet_exit", "extern \"C\" [[noreturn]] void __cpplet_exit(int, int);\n"},
    {"__cpplet_dmath", "extern \"C\" constexpr double __cpplet_dmath(int, double, double, double, long long);\n"},
    {"__cpplet_dmath_i", "extern \"C\" constexpr long long __cpplet_dmath_i(int, double, double, long long);\n"},
    {"__cpplet_fmath", "extern \"C\" constexpr float __cpplet_fmath(int, float, float, float, long long);\n"},
    {"__cpplet_fmath_i", "extern \"C\" constexpr long long __cpplet_fmath_i(int, float, float, long long);\n"},
    {"__cpplet_ldmath",
     "extern \"C\" constexpr long double __cpplet_ldmath(int, long double, long double, long double, long long);\n"},
    {"__cpplet_ldmath_i",
     "extern \"C\" constexpr long long __cpplet_ldmath_i(int, long double, long double, long long);\n"},
    {"__cpplet_f128math",
     "extern \"C\" constexpr _Float128 __cpplet_f128math(int, _Float128, _Float128, _Float128, long long);\n"},
    {"__cpplet_atomic_load",
     "extern \"C\" void __cpplet_atomic_load(const volatile void*, void*, decltype(sizeof 0), int);\n"},
    {"__cpplet_atomic_store",
     "extern \"C\" void __cpplet_atomic_store(volatile void*, const void*, decltype(sizeof 0), int);\n"},
    {"__cpplet_atomic_exchange",
     "extern \"C\" void __cpplet_atomic_exchange(volatile void*, const void*, void*, decltype(sizeof 0), int);\n"},
    {"__cpplet_atomic_compare_exchange",
     "extern \"C\" int __cpplet_atomic_compare_exchange(volatile void*, void*, const void*, decltype(sizeof 0), int, int);\n"},
    {"__cpplet_atomic_fetch",
     "extern \"C\" long long __cpplet_atomic_fetch(volatile void*, long long, decltype(sizeof 0), int, int);\n"},
    {"__cpplet_atomic_fence", "extern \"C\" void __cpplet_atomic_fence(int);\n"},

    // --- bits (#1773). `ctz` and `clz` of 0 have no value: they trap.
    {"__builtin_popcount{s}",
     "constexpr int __builtin_popcount{s}({U} __x) noexcept {\n"
     "    __x = __x - ((__x >> 1) & ({U})0x5555555555555555ull);\n"
     "    __x = (__x & ({U})0x3333333333333333ull) + ((__x >> 2) & ({U})0x3333333333333333ull);\n"
     "    __x = (__x + (__x >> 4)) & ({U})0x0f0f0f0f0f0f0f0full;\n"
     "    return int(__x * ({U})0x0101010101010101ull >> (sizeof(__x) * 8 - 8));\n"
     "}\n", Family::Width},
    {"__builtin_ctz{s}",
     "constexpr int __builtin_ctz{s}({U} __x) noexcept {\n"
     "    if (__x == 0) __builtin_trap();\n"
     "    return __builtin_popcount{s}((__x & (0 - __x)) - 1);\n"
     "}\n", Family::Width},
    {"__builtin_clz{s}",
     "constexpr int __builtin_clz{s}({U} __x) noexcept {\n"
     "    if (__x == 0) __builtin_trap();\n"
     "    for (unsigned __n = 1; __n < sizeof(__x) * 8; __n *= 2) __x |= __x >> __n;\n"
     "    return int(sizeof(__x) * 8) - __builtin_popcount{s}(__x);\n"
     "}\n", Family::Width},
    {"__builtin_parity{s}",
     "constexpr int __builtin_parity{s}({U} __x) noexcept { return __builtin_popcount{s}(__x) & 1; }\n", Family::Width},
    {"__builtin_ffs{s}",
     "constexpr int __builtin_ffs{s}({S} __x) noexcept { return __x == 0 ? 0 : __builtin_ctz{s}(({U})__x) + 1; }\n",
     Family::Width},
    {"__builtin_clrsb{s}",
     "constexpr int __builtin_clrsb{s}({S} __x) noexcept {\n"
     "    const {U} __m = __x < 0 ? ~({U})__x : ({U})__x;\n"
     "    return __m == 0 ? int(sizeof(__x) * 8) - 1 : __builtin_clz{s}(__m) - 1;\n"
     "}\n", Family::Width},
    // Clang's two for `unsigned short`.
    {"__builtin_ctzs",
     "constexpr int __builtin_ctzs(unsigned short __x) noexcept { return __builtin_ctz(__x); }\n"},
    {"__builtin_clzs",
     "constexpr int __builtin_clzs(unsigned short __x) noexcept { return __builtin_clz(__x) - 16; }\n"},
    {"__builtin_bswap16",
     "constexpr __UINT16_TYPE__ __builtin_bswap16(__UINT16_TYPE__ __x) noexcept"
     " { return __UINT16_TYPE__(__x << 8 | __x >> 8); }\n"},
    {"__builtin_bswap32",
     "constexpr __UINT32_TYPE__ __builtin_bswap32(__UINT32_TYPE__ __x) noexcept"
     " { return __x << 24 | (__x & 0xff00u) << 8 | (__x >> 8 & 0xff00u) | __x >> 24; }\n"},
    {"__builtin_bswap64",
     "constexpr __UINT64_TYPE__ __builtin_bswap64(__UINT64_TYPE__ __x) noexcept"
     " { return (__UINT64_TYPE__)__builtin_bswap32((__UINT32_TYPE__)__x) << 32"
     " | __builtin_bswap32((__UINT32_TYPE__)(__x >> 32)); }\n"},

    // --- hints
    {"__builtin_expect", "constexpr long __builtin_expect(long __x, long) noexcept { return __x; }\n"},
    {"__builtin_expect_with_probability",
     "constexpr long __builtin_expect_with_probability(long __x, long, double) noexcept { return __x; }\n"},
    {"__builtin_assume_aligned",
     "constexpr void* __builtin_assume_aligned(const void* __p, decltype(sizeof 0), long long = 0) noexcept"
     " { return const_cast<void*>(__p); }\n"},
    {"__builtin_prefetch", "constexpr void __builtin_prefetch(const void*, int = 0, int = 3) noexcept {}\n"},
    // What is written as a constant is one (semantics/intrinsics.cpp); the
    // value of anything else is known where constants are evaluated.
    {"__builtin_constant_p",
     "template <class _T> constexpr int __builtin_constant_p(const _T&) noexcept"
     " { if consteval { return 1; } else { return 0; } }\n"},
    {"__builtin_is_constant_evaluated",
     "constexpr bool __builtin_is_constant_evaluated() noexcept"
     " { if consteval { return true; } else { return false; } }\n"},
    // --- a type from a type, `__remove_cvref(T)`: read as `__remove_cvref<T>` (`write_type_builtins_as_templates`).
    // (`__restrict` is no part of a type here.)
    {"__cpplet_type", "template <class _T> struct __cpplet_type { using type = _T; };\n"},
    {"__remove_const",
     "template <class _T> struct __cpplet_no_const : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_const<const _T> : __cpplet_type<_T> {};\n"
     "template <class _T> using __remove_const = typename __cpplet_no_const<_T>::type;\n"},
    {"__remove_volatile",
     "template <class _T> struct __cpplet_no_volatile : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_volatile<volatile _T> : __cpplet_type<_T> {};\n"
     "template <class _T> using __remove_volatile = typename __cpplet_no_volatile<_T>::type;\n"},
    {"__remove_restrict", "template <class _T> using __remove_restrict = typename __cpplet_type<_T>::type;\n"},
    {"__remove_cv", "template <class _T> using __remove_cv = __remove_const<__remove_volatile<_T>>;\n"},
    {"__remove_reference",
     "template <class _T> struct __cpplet_no_reference : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_reference<_T&> : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_reference<_T&&> : __cpplet_type<_T> {};\n"
     "template <class _T> using __remove_reference = typename __cpplet_no_reference<_T>::type;\n"},
    // `__typeof__(int*)`; that of an expression is `__remove_reference<decltype((e))>`.
    {"__typeof__", "template <class _T> using __typeof__ = typename __cpplet_type<_T>::type;\n"},
    {"__remove_reference_t", "template <class _T> using __remove_reference_t = __remove_reference<_T>;\n"},
    {"__remove_cvref", "template <class _T> using __remove_cvref = __remove_cv<__remove_reference<_T>>;\n"},
    {"__remove_pointer",
     "template <class _T> struct __cpplet_no_pointer : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_pointer<_T*> : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_pointer<_T* const> : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_pointer<_T* volatile> : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_pointer<_T* const volatile> : __cpplet_type<_T> {};\n"
     "template <class _T> using __remove_pointer = typename __cpplet_no_pointer<_T>::type;\n"},
    // `void() const` has no pointer and no reference.
    {"__add_pointer",
     "template <class _T> struct __cpplet_to_pointer : __cpplet_type<_T> {};\n"
     "template <class _T> requires requires { typename __cpplet_type<__remove_reference<_T>*>; }\n"
     "struct __cpplet_to_pointer<_T> : __cpplet_type<__remove_reference<_T>*> {};\n"
     "template <class _T> using __add_pointer = typename __cpplet_to_pointer<_T>::type;\n"},
    {"__add_lvalue_reference",
     "template <class _T> struct __cpplet_to_lvalue_reference : __cpplet_type<_T> {};\n"
     "template <class _T> requires requires { typename __cpplet_type<_T&>; }\n"
     "struct __cpplet_to_lvalue_reference<_T> : __cpplet_type<_T&> {};\n"
     "template <class _T> using __add_lvalue_reference = typename __cpplet_to_lvalue_reference<_T>::type;\n"},
    {"__add_rvalue_reference",
     "template <class _T> struct __cpplet_to_rvalue_reference : __cpplet_type<_T> {};\n"
     "template <class _T> requires requires { typename __cpplet_type<_T&&>; }\n"
     "struct __cpplet_to_rvalue_reference<_T> : __cpplet_type<_T&&> {};\n"
     "template <class _T> using __add_rvalue_reference = typename __cpplet_to_rvalue_reference<_T>::type;\n"},
    {"__remove_extent",
     "template <class _T> struct __cpplet_no_extent : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_extent<_T[]> : __cpplet_type<_T> {};\n"
     "template <class _T, decltype(sizeof 0) _N> struct __cpplet_no_extent<_T[_N]> : __cpplet_type<_T> {};\n"
     "template <class _T> using __remove_extent = typename __cpplet_no_extent<_T>::type;\n"},
    {"__remove_all_extents",
     "template <class _T> struct __cpplet_no_extents : __cpplet_type<_T> {};\n"
     "template <class _T> struct __cpplet_no_extents<_T[]> : __cpplet_no_extents<_T> {};\n"
     "template <class _T, decltype(sizeof 0) _N> struct __cpplet_no_extents<_T[_N]> : __cpplet_no_extents<_T> {};\n"
     "template <class _T> using __remove_all_extents = typename __cpplet_no_extents<_T>::type;\n"},
    {"__decay",
     "template <class _T, bool = __is_array(_T), bool = __is_function(_T)> struct __cpplet_decayed"
     " : __cpplet_type<__remove_cv<_T>> {};\n"
     "template <class _T> struct __cpplet_decayed<_T, true, false> : __cpplet_type<__remove_extent<_T>*> {};\n"
     "template <class _T> struct __cpplet_decayed<_T, false, true> : __cpplet_type<__add_pointer<_T>> {};\n"
     "template <class _T> using __decay = typename __cpplet_decayed<__remove_reference<_T>>::type;\n"},
    {"__cpplet_int_of_size",
     "template <decltype(sizeof 0) _N, int = _N == 1 ? 0 : _N == sizeof(short) ? 1 : _N == sizeof(int) ? 2 :"
     " _N == sizeof(long) ? 3 : _N == sizeof(long long) ? 4 : 5> struct __cpplet_int_of_size;\n"
     "template <decltype(sizeof 0) _N> struct __cpplet_int_of_size<_N, 0>"
     " { using is_signed = signed char; using is_unsigned = unsigned char; };\n"
     "template <decltype(sizeof 0) _N> struct __cpplet_int_of_size<_N, 1>"
     " { using is_signed = short; using is_unsigned = unsigned short; };\n"
     "template <decltype(sizeof 0) _N> struct __cpplet_int_of_size<_N, 2>"
     " { using is_signed = int; using is_unsigned = unsigned int; };\n"
     "template <decltype(sizeof 0) _N> struct __cpplet_int_of_size<_N, 3>"
     " { using is_signed = long; using is_unsigned = unsigned long; };\n"
     "template <decltype(sizeof 0) _N> struct __cpplet_int_of_size<_N, 4>"
     " { using is_signed = long long; using is_unsigned = unsigned long long; };\n"
     "#ifdef __SIZEOF_INT128__\n"
     "template <decltype(sizeof 0) _N> struct __cpplet_int_of_size<_N, 5>"
     " { using is_signed = __int128; using is_unsigned = unsigned __int128; };\n"
     "#endif\n"},
    MAKE_SIGN("__make_signed", "is_signed", signed),
    MAKE_SIGN("__make_unsigned", "is_unsigned", unsigned),
    // `__real__ x` and `__imag__ x` of what is no complex number (there is none here): `x` itself, and 0. The parser makes
    // a call of them.
    {"__cpplet_real",
     "template <class _T> requires (__is_arithmetic(_T) || (__is_enum(_T) && !__is_scoped_enum(_T)))\n"
     "constexpr _T& __cpplet_real(_T& __x) noexcept { return __x; }\n"
     "template <class _T> requires (__is_arithmetic(_T) || (__is_enum(_T) && !__is_scoped_enum(_T)))\n"
     "constexpr _T __cpplet_real(_T&& __x) noexcept { return __x; }\n"},
    {"__cpplet_imag",
     "template <class _T> requires (__is_arithmetic(_T) || (__is_enum(_T) && !__is_scoped_enum(_T)))\n"
     "constexpr _T __cpplet_imag(const _T&) noexcept { return _T(); }\n"},
    {"__real__", "using __cpplet_real_type = decltype(__cpplet_real(0));\n"},
    {"__real", "using __cpplet_real_type = decltype(__cpplet_real(0));\n"},
    {"__imag__", "using __cpplet_imag_type = decltype(__cpplet_imag(0));\n"},
    {"__imag", "using __cpplet_imag_type = decltype(__cpplet_imag(0));\n"},
    {"__builtin_launder", "template <class _T> constexpr _T* __builtin_launder(_T* __p) noexcept { return __p; }\n"},
    // The size of a named array; of anything else it is not known.
    {"__builtin_object_size",
     "constexpr decltype(sizeof 0) __builtin_object_size(const void*, int __type) noexcept"
     " { return __type & 2 ? 0 : ~decltype(sizeof 0)(0); }\n"
     "template <class _T, decltype(sizeof 0) _N>\n"
     "constexpr decltype(sizeof 0) __builtin_object_size(_T (&__a)[_N], int) noexcept { return sizeof(__a); }\n"},
    {"__builtin_dynamic_object_size",
     "constexpr decltype(sizeof 0) __builtin_dynamic_object_size(const void*, int __type) noexcept"
     " { return __type & 2 ? 0 : ~decltype(sizeof 0)(0); }\n"
     "template <class _T, decltype(sizeof 0) _N>\n"
     "constexpr decltype(sizeof 0) __builtin_dynamic_object_size(_T (&__a)[_N], int) noexcept { return sizeof(__a); }\n"},
    // No instruction beyond the ones of the architecture is ever chosen.
    {"__builtin_cpu_init", "inline int __builtin_cpu_init() noexcept { return 0; }\n", Family::One, is_x86},
    {"__builtin_cpu_supports", "inline int __builtin_cpu_supports(const char*) noexcept { return 0; }\n", Family::One, is_x86},
    {"__builtin_ia32_pause", "inline void __builtin_ia32_pause() noexcept {}\n", Family::One, is_x86},

    // --- arithmetic with a check: the exact result as a sign and a magnitude
    {"__cpplet_magnitude",
     "template <bool _Wide> struct __cpplet_magnitude { using type = unsigned long long; };\n"
     "#ifdef __SIZEOF_INT128__\n"
     "template <> struct __cpplet_magnitude<true> { using type = unsigned __int128; };\n"
     "#endif\n"},
    // Stores what `_R` can hold of the result. True if it is another value.
    {"__cpplet_store_exact",
     "template <class _U, class _R>\n"
     "constexpr bool __cpplet_store_exact(_R* __r, bool __negative, _U __m, bool __lost) noexcept {\n"
     "    *__r = static_cast<_R>(__negative ? _U(0) - __m : __m);\n"
     "    constexpr bool __is_signed = static_cast<_R>(-1) < static_cast<_R>(0);\n"
     "    constexpr _U __max = _U(~_U(0)) >> (8 * (sizeof(_U) - sizeof(_R)) + (__is_signed ? 1 : 0));\n"
     "    return __lost || __m > (__negative ? __is_signed ? __max + 1 : _U(0) : __max);\n"
     "}\n"},
    {"__builtin_add_overflow",
     "template <class _A, class _B, class _R>\n"
     "constexpr bool __builtin_add_overflow(_A __a, _B __b, _R* __r) noexcept {\n"
     "    using _U = typename __cpplet_magnitude<(sizeof(_A) > 8 || sizeof(_B) > 8 || sizeof(_R) > 8)>::type;\n"
     "    const bool __s = __a < 0, __t = __b < 0;\n"
     "    const _U __x = __s ? _U(0) - _U(__a) : _U(__a), __y = __t ? _U(0) - _U(__b) : _U(__b);\n"
     "    if (__s == __t) return __cpplet_store_exact(__r, __s, _U(__x + __y), _U(__x + __y) < __x);\n"
     "    return __x < __y ? __cpplet_store_exact(__r, __t, _U(__y - __x), false)\n"
     "                     : __cpplet_store_exact(__r, __s, _U(__x - __y), false);\n"
     "}\n"},
    {"__builtin_sub_overflow",
     "template <class _A, class _B, class _R>\n"
     "constexpr bool __builtin_sub_overflow(_A __a, _B __b, _R* __r) noexcept {\n"
     "    using _U = typename __cpplet_magnitude<(sizeof(_A) > 8 || sizeof(_B) > 8 || sizeof(_R) > 8)>::type;\n"
     "    const bool __s = __a < 0, __t = !(__b < 0);\n"
     "    const _U __x = __s ? _U(0) - _U(__a) : _U(__a), __y = __t ? _U(__b) : _U(0) - _U(__b);\n"
     "    if (__s == __t) return __cpplet_store_exact(__r, __s, _U(__x + __y), _U(__x + __y) < __x);\n"
     "    return __x < __y ? __cpplet_store_exact(__r, __t, _U(__y - __x), false)\n"
     "                     : __cpplet_store_exact(__r, __s, _U(__x - __y), false);\n"
     "}\n"},
    {"__builtin_mul_overflow",
     "template <class _A, class _B, class _R>\n"
     "constexpr bool __builtin_mul_overflow(_A __a, _B __b, _R* __r) noexcept {\n"
     "    using _U = typename __cpplet_magnitude<(sizeof(_A) > 8 || sizeof(_B) > 8 || sizeof(_R) > 8)>::type;\n"
     "    const bool __s = __a < 0, __t = __b < 0;\n"
     "    const _U __x = __s ? _U(0) - _U(__a) : _U(__a), __y = __t ? _U(0) - _U(__b) : _U(__b);\n"
     "    const _U __m = __x * __y;\n"
     "    return __cpplet_store_exact(__r, __s != __t, __m, __x != 0 && __m / __x != __y);\n"
     "}\n"},
    OVERFLOW_TYPED("add"),
    OVERFLOW_TYPED("sub"),
    OVERFLOW_TYPED("mul"),

    // --- memory and strings (#2562), with the signatures of C: `strchr` takes
    // `const char*` and returns `char*`
    {"__builtin_memcpy",
     "constexpr void* __builtin_memcpy(void* __d, const void* __s, decltype(sizeof 0) __n) noexcept"
     " { __cpplet_memcpy(__d, __s, __n); return __d; }\n"},
    {"__builtin_mempcpy",
     "constexpr void* __builtin_mempcpy(void* __d, const void* __s, decltype(sizeof 0) __n) noexcept"
     " { __cpplet_memcpy(__d, __s, __n); return (char*)__d + __n; }\n"},
    {"__builtin_memmove",
     "constexpr void* __builtin_memmove(void* __d, const void* __s, decltype(sizeof 0) __n) noexcept"
     " { __cpplet_memmove(__d, __s, __n); return __d; }\n"},
    {"__builtin_bcopy",
     "constexpr void __builtin_bcopy(const void* __s, void* __d, decltype(sizeof 0) __n) noexcept"
     " { __cpplet_memmove(__d, __s, __n); }\n"},
    {"__builtin_memset",
     "constexpr void* __builtin_memset(void* __d, int __c, decltype(sizeof 0) __n) noexcept"
     " { __cpplet_memset(__d, __c, __n); return __d; }\n"},
    {"__builtin_bzero",
     "constexpr void __builtin_bzero(void* __d, decltype(sizeof 0) __n) noexcept { __cpplet_memset(__d, 0, __n); }\n"},
    {"__builtin_memcmp",
     "constexpr int __builtin_memcmp(const void* __a, const void* __b, decltype(sizeof 0) __n) noexcept {\n"
     "    const unsigned char* __p = (const unsigned char*)__a;\n"
     "    const unsigned char* __q = (const unsigned char*)__b;\n"
     "    for (decltype(sizeof 0) __i = 0; __i < __n; ++__i)\n"
     "        if (__p[__i] != __q[__i]) return __p[__i] < __q[__i] ? -1 : 1;\n"
     "    return 0;\n"
     "}\n"},
    {"__builtin_bcmp",
     "constexpr int __builtin_bcmp(const void* __a, const void* __b, decltype(sizeof 0) __n) noexcept"
     " { return __builtin_memcmp(__a, __b, __n); }\n"},
    {"__builtin_memchr",
     "constexpr void* __builtin_memchr(const void* __s, int __c, decltype(sizeof 0) __n) noexcept {\n"
     "    const unsigned char* __p = (const unsigned char*)__s;\n"
     "    for (decltype(sizeof 0) __i = 0; __i < __n; ++__i)\n"
     "        if (__p[__i] == (unsigned char)__c) return (void*)(__p + __i);\n"
     "    return nullptr;\n"
     "}\n"},
    {"__builtin_strlen",
     "constexpr decltype(sizeof 0) __builtin_strlen(const char* __s) noexcept"
     " { decltype(sizeof 0) __n = 0; while (__s[__n] != '\\0') ++__n; return __n; }\n"},
    {"__builtin_strncmp",
     "constexpr int __builtin_strncmp(const char* __a, const char* __b, decltype(sizeof 0) __n) noexcept {\n"
     "    for (decltype(sizeof 0) __i = 0; __i < __n; ++__i) {\n"
     "        const unsigned char __x = (unsigned char)__a[__i], __y = (unsigned char)__b[__i];\n"
     "        if (__x != __y) return __x < __y ? -1 : 1;\n"
     "        if (__x == 0) return 0;\n"
     "    }\n"
     "    return 0;\n"
     "}\n"},
    {"__builtin_strcmp",
     "constexpr int __builtin_strcmp(const char* __a, const char* __b) noexcept"
     " { return __builtin_strncmp(__a, __b, ~decltype(sizeof 0)(0)); }\n"},
    {"__builtin_strncasecmp",
     "inline int __builtin_strncasecmp(const char* __a, const char* __b, decltype(sizeof 0) __n) noexcept {\n"
     "    for (decltype(sizeof 0) __i = 0; __i < __n; ++__i) {\n"
     "        int __x = (unsigned char)__a[__i], __y = (unsigned char)__b[__i];\n"
     "        if (__x >= 'A' && __x <= 'Z') __x += 'a' - 'A';\n"
     "        if (__y >= 'A' && __y <= 'Z') __y += 'a' - 'A';\n"
     "        if (__x != __y || __x == 0) return __x - __y;\n"
     "    }\n"
     "    return 0;\n"
     "}\n"},
    {"__builtin_strcasecmp",
     "inline int __builtin_strcasecmp(const char* __a, const char* __b) noexcept"
     " { return __builtin_strncasecmp(__a, __b, ~decltype(sizeof 0)(0)); }\n"},
    {"__builtin_strchr",
     "constexpr char* __builtin_strchr(const char* __s, int __c) noexcept {\n"
     "    for (;; ++__s) {\n"
     "        if (*__s == (char)__c) return (char*)__s;\n"
     "        if (*__s == '\\0') return nullptr;\n"
     "    }\n"
     "}\n"},
    {"__builtin_index",
     "constexpr char* __builtin_index(const char* __s, int __c) noexcept { return __builtin_strchr(__s, __c); }\n"},
    {"__builtin_strrchr",
     "constexpr char* __builtin_strrchr(const char* __s, int __c) noexcept {\n"
     "    const char* __r = nullptr;\n"
     "    for (;; ++__s) {\n"
     "        if (*__s == (char)__c) __r = __s;\n"
     "        if (*__s == '\\0') return (char*)__r;\n"
     "    }\n"
     "}\n"},
    {"__builtin_rindex",
     "constexpr char* __builtin_rindex(const char* __s, int __c) noexcept { return __builtin_strrchr(__s, __c); }\n"},
    {"__builtin_strstr",
     "constexpr char* __builtin_strstr(const char* __s, const char* __t) noexcept {\n"
     "    const decltype(sizeof 0) __n = __builtin_strlen(__t);\n"
     "    for (;; ++__s) {\n"
     "        if (__builtin_strncmp(__s, __t, __n) == 0) return (char*)__s;\n"
     "        if (*__s == '\\0') return nullptr;\n"
     "    }\n"
     "}\n"},
    {"__builtin_strspn",
     "constexpr decltype(sizeof 0) __builtin_strspn(const char* __s, const char* __set) noexcept {\n"
     "    decltype(sizeof 0) __n = 0;\n"
     "    while (__s[__n] != '\\0' && __builtin_strchr(__set, __s[__n])) ++__n;\n"
     "    return __n;\n"
     "}\n"},
    {"__builtin_strcspn",
     "constexpr decltype(sizeof 0) __builtin_strcspn(const char* __s, const char* __set) noexcept {\n"
     "    decltype(sizeof 0) __n = 0;\n"
     "    while (!__builtin_strchr(__set, __s[__n])) ++__n;\n"
     "    return __n;\n"
     "}\n"},
    {"__builtin_strpbrk",
     "constexpr char* __builtin_strpbrk(const char* __s, const char* __set) noexcept {\n"
     "    __s += __builtin_strcspn(__s, __set);\n"
     "    return *__s == '\\0' ? nullptr : (char*)__s;\n"
     "}\n"},
    {"__builtin_stpcpy",
     "constexpr char* __builtin_stpcpy(char* __d, const char* __s) noexcept"
     " { while ((*__d = *__s) != '\\0') { ++__d; ++__s; } return __d; }\n"},
    {"__builtin_strcpy",
     "constexpr char* __builtin_strcpy(char* __d, const char* __s) noexcept { __builtin_stpcpy(__d, __s); return __d; }\n"},
    {"__builtin_stpncpy",
     "constexpr char* __builtin_stpncpy(char* __d, const char* __s, decltype(sizeof 0) __n) noexcept {\n"
     "    decltype(sizeof 0) __i = 0;\n"
     "    for (; __i < __n && __s[__i] != '\\0'; ++__i) __d[__i] = __s[__i];\n"
     "    char* const __end = __d + __i;\n"
     "    for (; __i < __n; ++__i) __d[__i] = '\\0';\n"
     "    return __end;\n"
     "}\n"},
    {"__builtin_strncpy",
     "constexpr char* __builtin_strncpy(char* __d, const char* __s, decltype(sizeof 0) __n) noexcept"
     " { __builtin_stpncpy(__d, __s, __n); return __d; }\n"},
    {"__builtin_strcat",
     "constexpr char* __builtin_strcat(char* __d, const char* __s) noexcept"
     " { __builtin_stpcpy(__d + __builtin_strlen(__d), __s); return __d; }\n"},
    {"__builtin_strncat",
     "constexpr char* __builtin_strncat(char* __d, const char* __s, decltype(sizeof 0) __n) noexcept {\n"
     "    char* __e = __d + __builtin_strlen(__d);\n"
     "    for (; __n != 0 && *__s != '\\0'; --__n) *__e++ = *__s++;\n"
     "    *__e = '\\0';\n"
     "    return __d;\n"
     "}\n"},
    {"__builtin_malloc",
     "inline void* __builtin_malloc(decltype(sizeof 0) __n) noexcept { return __cpplet_malloc(__n, 0); }\n"},
    {"__builtin_calloc",
     "inline void* __builtin_calloc(decltype(sizeof 0) __k, decltype(sizeof 0) __n) noexcept {\n"
     "    if (__n != 0 && __k > ~decltype(sizeof 0)(0) / __n) return nullptr;\n"
     "    void* const __p = __cpplet_malloc(__k * __n, 0);\n"
     "    if (__p) __cpplet_memset(__p, 0, __k * __n);\n"
     "    return __p;\n"
     "}\n"},
    {"__builtin_realloc",
     "inline void* __builtin_realloc(void* __p, decltype(sizeof 0) __n) noexcept { return __cpplet_realloc(__p, __n); }\n"},
    {"__builtin_free", "inline void __builtin_free(void* __p) noexcept { __cpplet_free(__p); }\n"},
    {"__builtin_strndup",
     "inline char* __builtin_strndup(const char* __s, decltype(sizeof 0) __n) noexcept {\n"
     "    decltype(sizeof 0) __k = 0;\n"
     "    while (__k < __n && __s[__k] != '\\0') ++__k;\n"
     "    char* const __d = (char*)__cpplet_malloc(__k + 1, 0);\n"
     "    if (__d) { __cpplet_memcpy(__d, __s, __k); __d[__k] = '\\0'; }\n"
     "    return __d;\n"
     "}\n"},
    {"__builtin_strdup",
     "inline char* __builtin_strdup(const char* __s) noexcept { return __builtin_strndup(__s, __builtin_strlen(__s)); }\n"},
    {"__builtin_abort", "[[noreturn]] inline void __builtin_abort() noexcept { __cpplet_exit(0, 2); }\n"},

    // --- numbers
    {"__builtin_abs", "constexpr int __builtin_abs(int __x) noexcept { return __x < 0 ? -__x : __x; }\n"},
    {"__builtin_labs", "constexpr long __builtin_labs(long __x) noexcept { return __x < 0 ? -__x : __x; }\n"},
    {"__builtin_llabs", "constexpr long long __builtin_llabs(long long __x) noexcept { return __x < 0 ? -__x : __x; }\n"},
    MATH1("floor", 1), MATH1("ceil", 2), MATH1("trunc", 3), MATH1("round", 4), MATH1("rint", 5),
    MATH1("nearbyint", 5), MATH1("roundeven", 5), MATH1("logb", 8), MATH1("sqrt", 12), MATH1("fabs", 18),
    MATH1("exp", 50), MATH1("exp2", 51), MATH1("expm1", 52), MATH1("log", 53), MATH1("log10", 54),
    MATH1("log2", 55), MATH1("log1p", 56), MATH1("cbrt", 58), MATH1("sin", 61), MATH1("cos", 62),
    MATH1("tan", 63), MATH1("asin", 64), MATH1("acos", 65), MATH1("atan", 66), MATH1("sinh", 68),
    MATH1("cosh", 69), MATH1("tanh", 70), MATH1("asinh", 71), MATH1("acosh", 72), MATH1("atanh", 73),
    MATH1("erf", 74), MATH1("erfc", 75), MATH1("tgamma", 76), MATH1("lgamma", 77),
    MATH2("nextafter", 11), MATH2("fmod", 14), MATH2("remainder", 15), MATH2("copysign", 17), MATH2("fmin", 19),
    MATH2("fmax", 20), MATH2("fdim", 21), MATH2("pow", 57), MATH2("hypot", 59), MATH2("atan2", 67),
    MATH_SCALE("ldexp", "int"), MATH_SCALE("scalbn", "int"), MATH_SCALE("scalbln", "long"),
    MATH_INT("ilogb", "int", 9), MATH_INT("lrint", "long", 24), MATH_INT("lround", "long", 25),
    {"__builtin_llrint{s}",
     "constexpr long long __builtin_llrint{s}({F} __x) noexcept { return {M}_i(24, __x, 0, 64); }\n", Family::Format},
    {"__builtin_llround{s}",
     "constexpr long long __builtin_llround{s}({F} __x) noexcept { return {M}_i(25, __x, 0, 64); }\n", Family::Format},
    {"__builtin_fma{s}",
     "constexpr {F} __builtin_fma{s}({F} __x, {F} __y, {F} __z) noexcept { return {M}(13, __x, __y, __z, 0); }\n",
     Family::Format},
    {"__builtin_frexp{s}",
     "constexpr {F} __builtin_frexp{s}({F} __x, int* __e) noexcept"
     " { *__e = int({M}_i(7, __x, 0, 0)); return {M}(7, __x, 0, 0, 0); }\n", Family::Format},
    {"__builtin_modf{s}",
     "constexpr {F} __builtin_modf{s}({F} __x, {F}* __i) noexcept"
     " { *__i = {M}(3, __x, 0, 0, 0); return {M}(10, __x, 0, 0, 0); }\n", Family::Format},
    {"__builtin_remquo{s}",
     "constexpr {F} __builtin_remquo{s}({F} __x, {F} __y, int* __q) noexcept"
     " { *__q = int({M}_i(16, __x, __y, 0)); return {M}(16, __x, __y, 0, 0); }\n", Family::Format},
    // The products of libgcc's `__powidf2`, whose roundings are the result's.
    {"__builtin_powi{s}",
     "constexpr {F} __builtin_powi{s}({F} __x, int __m) noexcept {\n"
     "    unsigned __n = __m < 0 ? 0u - (unsigned)__m : (unsigned)__m;\n"
     "    {F} __y = __n % 2 ? __x : 1;\n"
     "    while (__n >>= 1) { __x = __x * __x; if (__n % 2) __y *= __x; }\n"
     "    return __m < 0 ? 1 / __y : __y;\n"
     "}\n", Family::Format},
    {"__builtin_fabsf128",
     "constexpr _Float128 __builtin_fabsf128(_Float128 __x) noexcept { return __cpplet_f128math(18, __x, 0, 0, 0); }\n",
     Family::One, has_float128},
    // `__builtin_nan(p)` where `p` is no literal: the `nan` of the C library, whose payload is
    // `strtoull(p, 0)` when all of `p` is that number ([std/cmath] `nan_payload`), else 0.
    {"__builtin_nan{s}",
     "inline {F} __builtin_nan{s}(const char* __s) noexcept {\n"
     "    unsigned __b = 10;\n"
     "    if (*__s == '0') { __b = 8; ++__s; if (*__s == 'x' || *__s == 'X') { __b = 16; ++__s; } }\n"
     "    unsigned long long __v = 0; bool __sat = false;\n"
     "    for (; *__s; ++__s) {\n"
     "        const char __c = *__s; unsigned __d = 99;\n"
     "        if (__c >= '0' && __c <= '9') __d = __c - '0';\n"
     "        else if (__c >= 'a' && __c <= 'f') __d = __c - 'a' + 10;\n"
     "        else if (__c >= 'A' && __c <= 'F') __d = __c - 'A' + 10;\n"
     "        if (__d >= __b) { __v = 0; __sat = false; break; }\n"
     "        __sat = __sat || __v > (~0ull - __d) / __b; __v = __v * __b + __d;\n"
     "    }\n"
     "    return {M}(36, 0, 0, 0, (long long)(__sat ? ~0ull : __v));\n"
     "}\n", Family::Format},

    // --- classes of floating values, for every floating type
    {"__cpplet_fclass",
     "constexpr int __cpplet_fclass(int __op, double __x) noexcept { return int(__cpplet_dmath_i(__op, __x, 0, 0)); }\n"
     "constexpr int __cpplet_fclass(int __op, float __x) noexcept { return int(__cpplet_fmath_i(__op, __x, 0, 0)); }\n"
     "constexpr int __cpplet_fclass(int __op, long double __x) noexcept { return int(__cpplet_ldmath_i(__op, __x, 0, 0)); }\n"
     "#ifdef __STDCPP_FLOAT32_T__\n"
     "constexpr int __cpplet_fclass(int __op, _Float32 __x) noexcept { return __cpplet_fclass(__op, float(__x)); }\n"
     "#endif\n"
     "#ifdef __STDCPP_FLOAT64_T__\n"
     "constexpr int __cpplet_fclass(int __op, _Float64 __x) noexcept { return __cpplet_fclass(__op, double(__x)); }\n"
     "#endif\n"
     "#ifdef __STDCPP_FLOAT128_T__\n"
     "extern \"C\" constexpr long long __cpplet_f128math_i(int, _Float128, _Float128, long long);\n"
     "constexpr int __cpplet_fclass(int __op, _Float128 __x) noexcept { return int(__cpplet_f128math_i(__op, __x, 0, 0)); }\n"
     "#endif\n"},
    {"__builtin_fpclassify",
     "template <class _F>\n"
     "constexpr int __builtin_fpclassify(int __nan, int __inf, int __normal, int __subnormal, int __zero, _F __x) noexcept {\n"
     "    const int __c = __cpplet_fclass(22, __x);\n"
     "    return __c == 0 ? __nan : __c == 1 ? __inf : __c == 2 ? __zero : __c == 3 ? __subnormal : __normal;\n"
     "}\n"},
    CLASSIFY("isnan", "__x != __x"),
    CLASSIFY("isinf", "__cpplet_fclass(22, __x) == 1"),
    CLASSIFY("isinf_sign", "__cpplet_fclass(22, __x) != 1 ? 0 : __x < 0 ? -1 : 1"),
    CLASSIFY("isfinite", "__cpplet_fclass(22, __x) > 1"),
    CLASSIFY("isnormal", "__cpplet_fclass(22, __x) == 4"),
    CLASSIFY("signbit", "__cpplet_fclass(23, __x) != 0"),
    {"__builtin_signbitf", "constexpr int __builtin_signbitf(float __x) noexcept { return __cpplet_fclass(23, __x) != 0; }\n"},
    {"__builtin_signbitl",
     "constexpr int __builtin_signbitl(long double __x) noexcept { return __cpplet_fclass(23, __x) != 0; }\n"},
    COMPARE("isgreater", "__x > __y"),
    COMPARE("isgreaterequal", "__x >= __y"),
    COMPARE("isless", "__x < __y"),
    COMPARE("islessequal", "__x <= __y"),
    COMPARE("islessgreater", "__x < __y || __x > __y"),
    COMPARE("isunordered", "__x != __x || __y != __y"),

    // --- atomics. An order is the number of a `std::memory_order`.
    {"__cpplet_atomic_value", "template <class _T> struct __cpplet_atomic_value { using type = _T; };\n"},
    {"__cpplet_atomic_operand",
     "template <class _T, bool _Pointer> struct __cpplet_atomic_operand {\n"
     "    using type = _T;\n"
     "    template <class _V> static _T of(_V __v) noexcept { return (_T)__v; }\n"
     "};\n"
     "template <class _T> struct __cpplet_atomic_operand<_T, true> {\n"
     "    using type = char*;\n"
     "    template <class _V> static __PTRDIFF_TYPE__ of(_V __v) noexcept { return (__PTRDIFF_TYPE__)__v; }\n"
     "};\n"},
    {"__atomic_load_n",
     "template <class _T> inline _T __atomic_load_n(const volatile _T* __p, int __o) noexcept"
     " { _T __v; __cpplet_atomic_load(__p, &__v, sizeof(_T), __o); return __v; }\n"},
    {"__atomic_load",
     "template <class _T> inline void __atomic_load(const volatile _T* __p, _T* __v, int __o) noexcept"
     " { __cpplet_atomic_load(__p, __v, sizeof(_T), __o); }\n"},
    {"__atomic_store_n",
     "template <class _T> inline void __atomic_store_n(volatile _T* __p, typename __cpplet_atomic_value<_T>::type __v,"
     " int __o) noexcept { __cpplet_atomic_store(__p, &__v, sizeof(_T), __o); }\n"},
    {"__atomic_store",
     "template <class _T> inline void __atomic_store(volatile _T* __p, const typename __cpplet_atomic_value<_T>::type* __v,"
     " int __o) noexcept { __cpplet_atomic_store(__p, __v, sizeof(_T), __o); }\n"},
    {"__atomic_exchange_n",
     "template <class _T> inline _T __atomic_exchange_n(volatile _T* __p, typename __cpplet_atomic_value<_T>::type __v,"
     " int __o) noexcept { _T __old; __cpplet_atomic_exchange(__p, &__v, &__old, sizeof(_T), __o); return __old; }\n"},
    {"__atomic_exchange",
     "template <class _T> inline void __atomic_exchange(volatile _T* __p, const typename __cpplet_atomic_value<_T>::type* __v,"
     " _T* __old, int __o) noexcept { __cpplet_atomic_exchange(__p, __v, __old, sizeof(_T), __o); }\n"},
    {"__atomic_compare_exchange_n",
     "template <class _T> inline bool __atomic_compare_exchange_n(volatile _T* __p, _T* __e,"
     " typename __cpplet_atomic_value<_T>::type __v, bool, int __s, int __f) noexcept"
     " { return __cpplet_atomic_compare_exchange(__p, __e, &__v, sizeof(_T), __s, __f) != 0; }\n"},
    {"__atomic_compare_exchange",
     "template <class _T> inline bool __atomic_compare_exchange(volatile _T* __p, _T* __e,"
     " const typename __cpplet_atomic_value<_T>::type* __v, bool, int __s, int __f) noexcept"
     " { return __cpplet_atomic_compare_exchange(__p, __e, __v, sizeof(_T), __s, __f) != 0; }\n"},
    ATOMIC_FETCH("add", 0, "__a + __b"),
    ATOMIC_FETCH("sub", 1, "__a - __b"),
    ATOMIC_FETCH("and", 2, "__a & __b"),
    ATOMIC_FETCH("or", 3, "__a | __b"),
    ATOMIC_FETCH("xor", 4, "__a ^ __b"),
    ATOMIC_FETCH("nand", -1, "~(__a & __b)"),
    {"__atomic_test_and_set",
     "inline bool __atomic_test_and_set(volatile void* __p, int __o) noexcept"
     " { return __atomic_exchange_n((volatile unsigned char*)__p, 1, __o) != 0; }\n"},
    {"__atomic_clear",
     "inline void __atomic_clear(volatile void* __p, int __o) noexcept"
     " { __atomic_store_n((volatile unsigned char*)__p, 0, __o); }\n"},
    {"__atomic_thread_fence", "inline void __atomic_thread_fence(int __o) noexcept { __cpplet_atomic_fence(__o); }\n"},
    {"__atomic_signal_fence", "inline void __atomic_signal_fence(int) noexcept {}\n"},
    {"__atomic_always_lock_free",
     "constexpr bool __atomic_always_lock_free(decltype(sizeof 0) __n, const volatile void*) noexcept"
     " { return __n == 1 || __n == 2 || __n == 4 || __n == 8; }\n"},
    {"__atomic_is_lock_free",
     "constexpr bool __atomic_is_lock_free(decltype(sizeof 0) __n, const volatile void* __p) noexcept"
     " { return __atomic_always_lock_free(__n, __p); }\n"},
    {"__sync_synchronize", "inline void __sync_synchronize() noexcept { __cpplet_atomic_fence(5); }\n"},
    {"__sync_bool_compare_and_swap",
     "template <class _T> inline bool __sync_bool_compare_and_swap(volatile _T* __p,"
     " typename __cpplet_atomic_value<_T>::type __e, typename __cpplet_atomic_value<_T>::type __v) noexcept"
     " { return __cpplet_atomic_compare_exchange(__p, &__e, &__v, sizeof(_T), 5, 5) != 0; }\n"},
    {"__sync_val_compare_and_swap",
     "template <class _T> inline _T __sync_val_compare_and_swap(volatile _T* __p,"
     " typename __cpplet_atomic_value<_T>::type __e, typename __cpplet_atomic_value<_T>::type __v) noexcept"
     " { __cpplet_atomic_compare_exchange(__p, &__e, &__v, sizeof(_T), 5, 5); return __e; }\n"},
    {"__sync_lock_test_and_set",
     "template <class _T> inline _T __sync_lock_test_and_set(volatile _T* __p, typename __cpplet_atomic_value<_T>::type __v)"
     " noexcept { return __atomic_exchange_n(__p, __v, 2); }\n"},
    {"__sync_lock_release",
     "template <class _T> inline void __sync_lock_release(volatile _T* __p) noexcept { __atomic_store_n(__p, 0, 3); }\n"},
};

#undef MAKE_SIGN
#undef MATH1
#undef MATH2
#undef MATH_SCALE
#undef MATH_INT
#undef COMPARE
#undef CLASSIFY
#undef OVERFLOW_TYPED
#undef ATOMIC_FETCH

// What the compiler itself does with a call (semantics/intrinsics.cpp,
// scope_builder.cpp `inject_compiler_builtins`).
constexpr std::string_view kOwn[] = {
    "__builtin_FILE", "__builtin_FUNCTION", "__builtin_LINE", "__builtin_addressof", "__builtin_bit_cast",
    "__builtin_offsetof", "__builtin_trap", "__builtin_unreachable",
    "__has_unique_object_representations", "__has_virtual_destructor",
    "__is_abstract", "__is_aggregate", "__is_arithmetic", "__is_array", "__is_assignable", "__is_base_of", "__is_class",
    "__is_const", "__is_constructible", "__is_convertible", "__is_convertible_to", "__is_destructible", "__is_empty",
    "__is_enum", "__is_final", "__is_floating_point", "__is_function", "__is_integral", "__is_invocable",
    "__is_invocable_r", "__is_layout_compatible", "__is_lvalue_reference", "__is_member_function_pointer",
    "__is_member_object_pointer", "__is_member_pointer", "__is_nothrow_assignable", "__is_nothrow_constructible",
    "__is_nothrow_convertible", "__is_nothrow_destructible", "__is_nothrow_invocable", "__is_nothrow_invocable_r",
    "__is_pointer", "__is_pointer_interconvertible_base_of", "__is_polymorphic", "__is_reference",
    "__is_rvalue_reference", "__is_same", "__is_scalar", "__is_scoped_enum", "__is_signed", "__is_standard_layout",
    "__is_trivial", "__is_trivially_assignable", "__is_trivially_constructible", "__is_trivially_copyable",
    "__is_trivially_destructible", "__is_union", "__is_unsigned", "__is_void", "__is_volatile",
    "__make_integer_seq", "__reference_constructs_from_temporary", "__reference_converts_from_temporary",
    "__type_pack_element", "__underlying_type",
};

struct Variants {
    const Variant* first;
    std::size_t count;
};
Variants variants_of(Family family) {
    switch (family) {
        case Family::Width: return {kWidths, std::size(kWidths)};
        case Family::Format: return {kFormats, std::size(kFormats)};
        case Family::One: break;
    }
    return {kOne, 1};
}

// Is `name` the pattern with `suffix` for its `{s}`?
bool spells(std::string_view pattern, std::string_view suffix, std::string_view name) {
    const std::size_t hole = pattern.find("{s}");
    if (hole == std::string_view::npos) return pattern == name;
    return name.size() == pattern.size() - 3 + suffix.size() && name.substr(0, hole) == pattern.substr(0, hole)
        && name.substr(hole, suffix.size()) == suffix && name.substr(hole + suffix.size()) == pattern.substr(hole + 3);
}

struct Found {
    const Row* row = nullptr;
    const Variant* variant = nullptr;
};
Found find_row(std::string_view name) {
    for (const Row& row : kRows) {
        const Variants all = variants_of(row.family);
        for (std::size_t i = 0; i < all.count; ++i)
            if (spells(row.name, all.first[i].suffix, name)) return {&row, &all.first[i]};
    }
    return {};
}

std::string definition_of(const Found& f) {
    std::string out;
    const std::string_view text = f.row->definition;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '{' && i + 2 < text.size() && text[i + 2] == '}') {
            const char* const with = text[i + 1] == 's' ? f.variant->suffix
                : text[i + 1] == 'U' || text[i + 1] == 'F' ? f.variant->type
                : text[i + 1] == 'S' || text[i + 1] == 'M' ? f.variant->second : nullptr;
            if (with) {
                out += with;
                i += 3;
                continue;
            }
        }
        out += text[i++];
    }
    return out;
}

// `__real__ x`, `__imag__ x`: operators, no functions.
bool is_part_of_complex(std::string_view name) {
    return name == "__real__" || name == "__real" || name == "__imag__" || name == "__imag";
}

// The builtins that make a type from a type.
bool is_type_builtin(std::string_view name) {
    constexpr std::string_view kTypes[] = {
        "__remove_cv", "__remove_const", "__remove_volatile", "__remove_restrict", "__remove_reference",
        "__remove_reference_t", "__remove_cvref", "__remove_pointer", "__remove_extent", "__remove_all_extents",
        "__add_pointer", "__add_lvalue_reference", "__add_rvalue_reference", "__decay", "__make_signed", "__make_unsigned",
        "__typeof__"};
    return name.size() > 6 && name.substr(0, 2) == "__" && std::find(std::begin(kTypes), std::end(kTypes), name) != std::end(kTypes);
}

bool may_have_row(std::string_view name) {
    return name.substr(0, 10) == "__builtin_" || name.substr(0, 9) == "__atomic_" || name.substr(0, 7) == "__sync_"
        || name.substr(0, 9) == "__cpplet_" || is_type_builtin(name) || is_part_of_complex(name);
}

class Prelude {
public:
    explicit Prelude(const target::TargetInfo& ti) : ti_(ti) {}

    // The definition of `name` behind those of what it uses.
    void add(std::string_view name) {
        if (!may_have_row(name)) return;
        for (const std::string& s : seen_)
            if (s == name) return;
        seen_.emplace_back(name);
        const Found f = find_row(name);
        if (!f.row || (f.row->present && !f.row->present(ti_))) return;
        const std::string definition = definition_of(f);
        const std::string_view text = definition;
        for (std::size_t i = 0; i < text.size();) {
            const auto in_name = [&](std::size_t k) {
                return k < text.size() && (text[k] == '_' || (text[k] >= '0' && text[k] <= '9')
                                           || (text[k] >= 'a' && text[k] <= 'z') || (text[k] >= 'A' && text[k] <= 'Z'));
            };
            std::size_t end = i;
            while (in_name(end)) ++end;
            if (end != i) add(text.substr(i, end - i));
            i = end + 1;
        }
        text_ += definition;
    }
    std::string text_;

private:
    const target::TargetInfo& ti_;
    std::vector<std::string> seen_;
};

// #2469 — [basic.stc.dynamic.general]/2: the replaceable global
// allocation and deallocation functions are implicitly declared in global
// scope in every translation unit, `<new>` or not. Declared here (the forms
// without `std::align_val_t`, which a TU without `<new>` cannot name) for a
// TU that spells an `operator new` / `operator delete` (a call, a
// replacement, a class's own that forwards to `::operator new`) and does
// not include std/new, which declares all of them itself (`nothrow_t` is
// its mark). A call of one the program does not define is served by the
// executor (`callable_select::is_executor_served_allocation_fn`).
constexpr const char* kImplicitAllocationFunctions =
    "void* operator new(decltype(sizeof 0));\n"
    "void* operator new[](decltype(sizeof 0));\n"
    "void operator delete(void*) noexcept;\n"
    "void operator delete[](void*) noexcept;\n"
    "void operator delete(void*, decltype(sizeof 0)) noexcept;\n"
    "void operator delete[](void*, decltype(sizeof 0)) noexcept;\n";

}  // namespace

namespace {

bool is_punct(const Token& t, PunctuatorId id) {
    const auto* const p = std::get_if<PunctuatorId>(&t.payload);
    return p && *p == id;
}

bool is_keyword(const Token& t, std::initializer_list<KeywordId> ids) {
    const auto* const k = std::get_if<KeywordId>(&t.payload);
    return k && std::find(ids.begin(), ids.end(), *k) != ids.end();
}

bool is_name(const Token& t) { return t.kind == TokenKind::Identifier; }

bool is_builtin_type_word(const Token& t) {
    return is_keyword(t, {KeywordId::Void, KeywordId::Bool, KeywordId::Char, KeywordId::Char8T, KeywordId::Char16T,
                          KeywordId::Char32T, KeywordId::WCharT, KeywordId::Short, KeywordId::Int, KeywordId::Long,
                          KeywordId::Signed, KeywordId::Unsigned, KeywordId::Float, KeywordId::Double, KeywordId::Float16,
                          KeywordId::Float32, KeywordId::Float64, KeywordId::Float128, KeywordId::BFloat16,
                          KeywordId::GnuFloat128, KeywordId::Int128});
}

// The index behind the bracket that closes the one at `k`, or the size.
std::size_t behind_group(const std::vector<Token>& tokens, std::size_t k, PunctuatorId open, PunctuatorId close) {
    std::size_t depth = 0;
    for (; k < tokens.size(); ++k) {
        if (is_punct(tokens[k], open)) ++depth;
        else if (is_punct(tokens[k], close) && --depth == 0) return k + 1;
    }
    return tokens.size();
}

// The names that the translation unit declares as types.
std::vector<std::string_view> names_of_types(const std::vector<Token>& tokens) {
    std::vector<std::string_view> names;
    const auto add = [&](std::size_t k) {
        if (k < tokens.size() && is_name(tokens[k])) names.push_back(std::get<std::string_view>(tokens[k].payload));
    };
    for (std::size_t k = 0; k + 1 < tokens.size(); ++k) {
        if (is_keyword(tokens[k], {KeywordId::Struct, KeywordId::Class, KeywordId::Union, KeywordId::Enum, KeywordId::Typename})) {
            add(k + 1);
        } else if (is_keyword(tokens[k], {KeywordId::Using}) && k + 2 < tokens.size() && is_punct(tokens[k + 2], PunctuatorId::Assign)) {
            add(k + 1);
        } else if (is_keyword(tokens[k], {KeywordId::Typedef})) {
            std::size_t end = k;
            while (end < tokens.size() && !is_punct(tokens[end], PunctuatorId::Semicolon))
                end = is_punct(tokens[end], PunctuatorId::LeftBrace)
                    ? behind_group(tokens, end, PunctuatorId::LeftBrace, PunctuatorId::RightBrace) : end + 1;
            add(end - 1);
        }
    }
    return names;
}

// Is the operand `[from, to)` of `__typeof__` a type-id? A name alone is one when the program declares a type of that name.
bool is_type_operand(const std::vector<Token>& tokens, std::size_t from, std::size_t to,
                     std::vector<std::string_view>& types, bool& types_known) {
    std::size_t k = from;
    bool words = false;
    while (k < to && (is_builtin_type_word(tokens[k]) || is_keyword(tokens[k], {KeywordId::Const, KeywordId::Volatile}))) {
        words = true;
        ++k;
    }
    if (words) {   // `int(3)`, `int{3}` are expressions; `int(*)(int)`, `int(int)`, `int()` are types
        if (k == to || is_name(tokens[k])) return true;
        if (is_punct(tokens[k], PunctuatorId::LeftBrace)) return false;
        if (!is_punct(tokens[k], PunctuatorId::LeftParen) || k + 1 == to) return true;
        const Token& inner = tokens[k + 1];
        return is_punct(inner, PunctuatorId::Star) || is_punct(inner, PunctuatorId::Amp) || is_punct(inner, PunctuatorId::LogicalAnd)
            || is_builtin_type_word(inner) || is_keyword(inner, {KeywordId::Const, KeywordId::Volatile});
    }
    if (from == to) return false;
    if (is_keyword(tokens[from], {KeywordId::Struct, KeywordId::Class, KeywordId::Union, KeywordId::Enum, KeywordId::Typename})) return true;
    const Token& last = tokens[to - 1];
    if (is_punct(last, PunctuatorId::Star) || is_punct(last, PunctuatorId::Amp) || is_punct(last, PunctuatorId::LogicalAnd)
        || is_keyword(last, {KeywordId::Const, KeywordId::Volatile})) return true;
    std::size_t name = to;
    for (k = from; k < to;) {
        if (is_punct(tokens[k], PunctuatorId::ScopeResolution)) ++k;
        if (k == to || !is_name(tokens[k])) return false;
        name = k++;
        if (k < to && is_punct(tokens[k], PunctuatorId::Less)) k = behind_group(tokens, k, PunctuatorId::Less, PunctuatorId::Greater);
        if (k < to && !is_punct(tokens[k], PunctuatorId::ScopeResolution)) return false;
    }
    if (k != to) return false;
    if (!types_known) types = names_of_types(tokens);
    types_known = true;
    return std::find(types.begin(), types.end(), std::get<std::string_view>(tokens[name].payload)) != types.end();
}

// `__typeof__(e)` of GNU C becomes `__remove_reference<decltype((e))>`: the type of the expression, which is never a
// reference. `__typeof__(int)` keeps its form and is one of the type builtins.
void write_typeof(std::vector<Token>& tokens) {
    std::vector<std::string_view> types;
    bool types_known = false;
    for (std::size_t k = 0; k + 2 < tokens.size(); ++k) {
        const auto* const name = is_name(tokens[k]) ? std::get_if<std::string_view>(&tokens[k].payload) : nullptr;
        if (!name || (*name != "__typeof__" && *name != "__typeof") || !is_punct(tokens[k + 1], PunctuatorId::LeftParen)) continue;
        const std::size_t end = behind_group(tokens, k + 1, PunctuatorId::LeftParen, PunctuatorId::RightParen);
        if (!is_punct(tokens[end - 1], PunctuatorId::RightParen)) return;
        if (is_type_operand(tokens, k + 2, end - 1, types, types_known)) {
            tokens[k].payload = std::string_view("__typeof__");
            continue;
        }
        // `name ( e )` -> `name ( decltype ( ( e ) ) )`, whose outer parentheses the caller turns into `<` and `>`
        tokens[k].payload = std::string_view("__remove_reference");
        const Token open = tokens[k + 1], close = tokens[end - 1];
        tokens.insert(tokens.begin() + static_cast<std::ptrdiff_t>(end), 2, close);
        Token word = open;
        word.kind = TokenKind::Keyword;
        word.payload = KeywordId::Decltype;
        const Token words[] = {word, open, open};
        tokens.insert(tokens.begin() + static_cast<std::ptrdiff_t>(k) + 2, std::begin(words), std::end(words));
    }
}

}  // namespace

void write_type_builtins_as_templates(std::vector<Token>& tokens) {
    write_typeof(tokens);
    const auto is = [&](std::size_t k, PunctuatorId id) {
        const auto* const p = k < tokens.size() ? std::get_if<PunctuatorId>(&tokens[k].payload) : nullptr;
        return p && *p == id;
    };
    for (std::size_t k = 0; k + 2 < tokens.size(); ++k) {
        const auto* const name = tokens[k].kind == TokenKind::Identifier
            ? std::get_if<std::string_view>(&tokens[k].payload) : nullptr;
        if (!name || !is(k + 1, PunctuatorId::LeftParen) || !is_type_builtin(*name)) continue;
        std::size_t depth = 0, end = k + 1;
        for (; end < tokens.size(); ++end) {
            if (is(end, PunctuatorId::LeftParen)) ++depth;
            else if (is(end, PunctuatorId::RightParen) && --depth == 0) break;
        }
        if (end == tokens.size()) return;
        tokens[k + 1].payload = PunctuatorId::Less;
        tokens[end].payload = PunctuatorId::Greater;
    }
}

std::string library_builtin_prelude(const std::vector<Token>& tokens, const target::TargetInfo& ti) {
    Prelude prelude(ti);
    bool names_alloc_fn = false, has_std_new = false;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        const Token& t = tokens[k];
        if (t.kind == TokenKind::Keyword && k + 1 < tokens.size()
            && tokens[k + 1].kind == TokenKind::Keyword) {
            const auto* a = std::get_if<KeywordId>(&t.payload);
            const auto* b = std::get_if<KeywordId>(&tokens[k + 1].payload);
            if (a && b && *a == KeywordId::Operator
                && (*b == KeywordId::New || *b == KeywordId::Delete))
                names_alloc_fn = true;
            continue;
        }
        if (t.kind != TokenKind::Identifier) continue;
        const auto* id = std::get_if<std::string_view>(&t.payload);
        if (!id) continue;
        if (*id == "nothrow_t") {
            has_std_new = true;
            continue;
        }
        if (id->substr(0, 2) != "__" || id->substr(0, 9) == "__cpplet_") continue;
        // `__builtin_nan("5")` is a constant (intrinsics.cpp), in `<limits>` and `<cmath>` as well.
        if (id->substr(0, 13) == "__builtin_nan" && k + 2 < tokens.size() && tokens[k + 2].kind == TokenKind::StringLiteral)
            continue;
        prelude.add(*id);
    }
    return names_alloc_fn && !has_std_new ? kImplicitAllocationFunctions + prelude.text_ : prelude.text_;
}

bool has_builtin(std::string_view name, const target::TargetInfo& ti) {
    for (const std::string_view own : kOwn)
        if (own == name) return true;
    if (const auto special = semantics::builtin_float_special(name)) return ti.has_float(special->kind);
    if (!may_have_row(name) || name.substr(0, 9) == "__cpplet_" || is_part_of_complex(name)) return false;
    const Found f = find_row(name);
    return f.row && (!f.row->present || f.row->present(ti));
}
