#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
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
// "64"). `Target` is the object a compilation selects; `CXXABI` joins it
// in T4, `predefine_macros` in T1 — no interface lands ahead of its first
// caller (§4, last paragraph).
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

enum class FloatKind : std::uint8_t {
    Float, Double, LongDouble, Float16, BFloat16, Float128,
};
constexpr std::size_t kFloatKindCount = 6;
static_assert(kFloatKindCount == static_cast<std::size_t>(FloatKind::Float128) + 1,
              "the FloatKind tables are sized by kFloatKindCount");

enum class FloatFormat : std::uint8_t {
    IEEEHalf, BFloat16, IEEESingle, IEEEDouble,
    X87DoubleExtended, IEEEQuad, PPCDoubleDouble,
};
// The value bits of a format (80 for x87: sign, 15 exponent bits, a 64-bit
// significand with its explicit integer bit). The ONE source of a floating
// kind's `width_bits`: the registry derives it, so a description cannot
// claim a width its format does not have.
std::uint16_t format_width_bits(FloatFormat f);
enum class Endian : std::uint8_t { Little, Big };
// Function pointers may live in a different space than data pointers.
enum class AddressSpace : std::uint8_t { Data, Code };
constexpr std::size_t kAddressSpaceCount = 2;
static_assert(kAddressSpaceCount == static_cast<std::size_t>(AddressSpace::Code) + 1,
              "the AddressSpace table is sized by kAddressSpaceCount");
enum class BitFieldPolicy : std::uint8_t { SysV, Microsoft };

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
    std::uint8_t char_bit = 8;  // 8 for every description; asserted by the heap
    Endian endian = Endian::Little;

    ScalarRep int_rep(IntKind k) const { return int_reps[index(k)]; }
    // Char and WChar are the target-dependent ones; the rest are fixed by
    // the language but answered here too, so a consumer never special-
    // cases a kind.
    bool is_signed(IntKind k) const { return int_signed[index(k)]; }
    FloatFormat float_format(FloatKind k) const { return float_formats[index(k)]; }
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
    IntKind int_least[4] = {};
    IntKind int_fast[4] = {};
    IntKind int_exact[4] = {};

    std::uint16_t max_align = 0;          // alignof(max_align_t)
    std::uint16_t default_new_align = 0;  // __STDCPP_DEFAULT_NEW_ALIGNMENT__
    // In BITS, as clang's MaxAtomicInlineWidth: the widest object an
    // atomic operation handles without a lock (`__atomic_always_lock_free`).
    std::uint16_t max_atomic_inline_width = 0;

    // The alignment of a (non-bit-field) member of this kind inside a
    // record. Equal to `align` on both T0 descriptions — C++ `alignof` of
    // an i386 `double` is already the member alignment 4 — but kept apart
    // because it is the question the layout engine (T4) asks, and the
    // targets where it differs (AIX power alignment) answer it here.
    std::uint16_t record_field_align(IntKind k) const { return int_field_align[index(k)]; }
    std::uint16_t record_field_align(FloatKind k) const { return float_field_align[index(k)]; }
    BitFieldPolicy bitfield_policy = BitFieldPolicy::SysV;

    // ---- the tables behind the queries (filled by the registry) ----------
    ScalarRep int_reps[kIntKindCount] = {};
    bool int_signed[kIntKindCount] = {};
    std::uint16_t int_field_align[kIntKindCount] = {};
    FloatFormat float_formats[kFloatKindCount] = {};
    ScalarRep float_reps[kFloatKindCount] = {};
    std::uint16_t float_field_align[kFloatKindCount] = {};
    ScalarRep pointer_reps[kAddressSpaceCount] = {};

    static std::size_t index(IntKind k) { return static_cast<std::size_t>(k); }
    static std::size_t index(FloatKind k) { return static_cast<std::size_t>(k); }
    static std::size_t index(AddressSpace s) { return static_cast<std::size_t>(s); }
};

// What a compilation selects. Holds the `TargetInfo`; the C++ layer
// (`CXXABI`, T4) joins it here.
struct Target {
    TargetInfo info;
};

// The registry. Accepted spellings — kept small on purpose:
//
//   x86_64-unknown-linux-gnu   (canonical; the default, §0 decision 3)
//   x86_64-pc-linux-gnu, x86_64-linux-gnu
//   i386-unknown-linux-gnu     (canonical; the ILP32 leak detector, §7)
//   i386-pc-linux-gnu, i386-linux-gnu, and the same three with i686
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

// `--dump-target`: the description AS C++ — a self-contained file of
// `static_assert`s over every fact, which `clang++ --target=<triple>` and
// g++ check (tools/target-oracle.sh). Each assertion line ends in a
// `// fact:<id>` tag, so the oracle script can name the fact that failed
// and excuse a documented per-oracle divergence by id. Includes only the
// freestanding C headers `<stddef.h>` / `<stdint.h>` (the typedef
// identities); everything else is spelled with no header.
void print_target_as_cpp(const Target& t, std::ostream& out);

}  // namespace target
