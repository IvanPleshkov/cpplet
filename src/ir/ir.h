#pragma once

#include "lexer/source_location.h"
#include "ir/intrinsics.h"
#include "ir/softfloat.h"
#include "ir/wide.h"
#include "target/cxx_abi.h"
#include "hoist_child.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// Parser AST forward decl. IR nodes carry an optional back-pointer
// for diagnostics; we never deref it from inside the IR layer itself.
struct Node;
// Semantic scope forward decl (semantics/scope.h). `Function` carries
// one as an OPAQUE identity token for "which namespace does this free
// function's name live in" (#1411); the IR layer never dereferences it.
struct Scope;
// The target description (src/target/target.h, #2300). `Module` holds
// one; the IR layer reads it through that pointer and owns none.
namespace target {
class Target;
struct TargetInfo;
enum class IntKind : std::uint8_t;
enum class FloatKind : std::uint8_t;
enum class FloatFormat : std::uint8_t;
}

namespace ir {

// =============================================================================
// Forward declarations
// =============================================================================

class TypeArena;
struct Type;
struct Module;
struct Function;
struct Class;
struct GlobalVar;
struct Variable;
struct Field;
struct IrNode;
struct Value;

using IrNodePtr = std::unique_ptr<IrNode>;
// Canonical Type pointer. Owned by `TypeArena`; pointer equality
// implies type equality. Always non-null in well-formed IR.
using TypePtr = const Type*;

// =============================================================================
// Type system
// =============================================================================

enum class TypeKind {
    Void,
    Bool,
    Int,        // an integer type, identified by its `target::IntKind`
    Float,      // a floating type, identified by its `target::FloatKind`
    Pointer,
    Reference,  // C++ reference — same payload as Pointer, distinct kind
    Array,      // T[N]
    Struct,     // user-defined class / struct (refs a Class)
    Function,   // function signature; used for function-pointer types
};

// Which of the two C++ reference forms a `TypeKind::Reference`
// spells. Kept as a payload bit rather than a second TypeKind on
// purpose: the ~156 `kind == TypeKind::Reference` tests across the
// lowerer and the interpreter are all still RIGHT for both forms —
// both carry an address, and the backend treats them identically —
// so a separate kind would have silently stopped matching at every
// one of them with no compiler help (there is no `-Werror`, and most
// of those tests are `if` chains rather than switches).
enum class RefKind { LValue, RValue };

// #1983 — `Type::fn_quals` bits for a member function type.
inline constexpr std::uint8_t kFnQualConst = 1;
inline constexpr std::uint8_t kFnQualLRef = 2;
inline constexpr std::uint8_t kFnQualRRef = 4;
inline constexpr std::uint8_t kFnQualNoexcept = 8;

// `Type::exc_cv` — the pointee cv of an exception object's or a
// handler's pointer type could not be read: no cv check.
inline constexpr std::uint32_t kExcCvUnknown = 0xFFFFFFFFu;

// Single canonical Type record. Built and owned by `TypeArena`.
// Per-kind payload lives in the union plus the two trailing vectors
// (used by Function only).
// #2300 T7e — 32-byte aligned on every host: the five low bits of a
// `TypePtr` are zero, and `Value::type` keeps its payload's discriminant
// and indeterminate flag there (so a register value is 24 bytes).
struct alignas(32) Type {
    TypeKind kind = TypeKind::Void;

    // Meaningful only when `kind == TypeKind::Reference`: false spells
    // `T&`, true spells `T&&`. Part of the CANONICAL IDENTITY — the
    // arena hands out different `TypePtr`s for `int&` and `int&&`, so
    // ordinary `TypePtr` equality answers "same reference form?" the
    // way it already answers every other type question.
    //
    // Before this existed the IR collapsed both forms, and three
    // separate mechanisms re-derived the answer by reaching back into
    // the parser AST at lowering time (`Variable::is_rvalue_ref_param`
    // for synthesized params, `param_is_rvalue_ref` and
    // `first_param_ref_kind` for the rest). All three are gone; the
    // type is the single source of truth.
    bool ref_is_rvalue = false;

    // #2511 — true on exactly ONE record, `TypeArena::exception_nullptr_t`:
    // `std::nullptr_t` as the type of an EXCEPTION OBJECT. Every other
    // position that spells `std::nullptr_t` lowers to the `Pointer(Void)`
    // carrier (#1314, lower_type.cpp), which a value of the type and the
    // `nullptr` literal share. A handler, though, matches by the type of
    // the object thrown, and the two differ there: [except.handle]/3.4
    // lets ANY pointer or pointer-to-member handler catch a thrown
    // `nullptr`, while a thrown `void*` reaches only a `void*` handler
    // (/3.3). The record's kind, pointee and size are the carrier's, so
    // the object is stored as a null `void*`; only its identity differs.
    bool is_nullptr_t = false;

    // wave-d10 residue — [except.handle]/3.3: a pointer handler matches a
    // thrown pointer only through a pointer conversion, a function
    // pointer conversion or a QUALIFICATION conversion, and none of them
    // drops a cv-qualifier: `catch (P*)` does not catch a thrown
    // `const P*`. The IR carries no cv-qualification, so a pointer as the
    // type of an EXCEPTION OBJECT or of a HANDLER whose pointee levels are
    // cv-qualified is a record of its own
    // (`TypeArena::exception_cv_pointer`): its kind, pointee and size are
    // its carrier's (`exc_cv_of`), and `exc_cv` holds two bits per pointee
    // level — bit 2k const, bit 2k+1 volatile, level 0 the outermost
    // pointee — or `kExcCvUnknown` when lowering could not read them
    // (matched as before, without the cv check). Every other position
    // spells the carrier; the exception object is stored as one.
    TypePtr exc_cv_of = nullptr;
    std::uint32_t exc_cv = 0;

    // #2300 T3 (docs/design/target-abi.md §5) — an integer or floating
    // type is identified by its KIND, never by a width: `long` and `long
    // long`, `int` and `wchar_t`, `char` / `signed char` / `unsigned
    // char`, `char16_t` and `unsigned short` are distinct `TypePtr`s on
    // every target. Width, signedness, size, alignment and format are
    // facts of the MODULE's target (`Module::target`), asked through
    // `int_value_bits` / `int_value_signed` / `float_format_of` below.
    // IR identity is target-independent; IR contents (folded sizes,
    // layouts) belong to the module's target.
    //
    // Two decorations of an integer kind, each part of the identity and
    // each a SOURCE fact, not a target one:
    //   * `field_bits` — [class.bit]: the type of a bit-field member of
    //     `kind` declared narrower than `kind` itself (`unsigned x : 3`),
    //     0 for every other integer. A store truncates to it, a read
    //     extracts exactly those bits, and [conv.prom]/5 promotes by it
    //     (`semantics::promoted_bit_field_kind`).
    //   * `enum_promotion` — [conv.prom]/3: an unscoped enumeration
    //     WITHOUT a fixed underlying type is stored in `kind` (the
    //     target ABI's choice, `semantics::unfixed_enum_underlying_kind`)
    //     but promotes by its VALUE RANGE
    //     (`semantics::unfixed_enum_promoted_kind`) — `enum { a = 1 }`
    //     is stored in `unsigned int` and promotes to `int` (#2314).
    //     Stamped (`has_enum_promotion`) only when the two kinds differ.
    //   An enumeration's own identity is a third decoration, outside this
    //   payload: `Type::enum_of` (#2548).
    struct IntPayload {
        ::target::IntKind kind;
        std::uint8_t field_bits;
        bool has_enum_promotion;
        ::target::IntKind enum_promotion;
    };
    struct FloatPayload { ::target::FloatKind kind; };
    struct ArrayPayload { TypePtr elem; std::uint32_t size; };
    union {
        IntPayload   int_;          // Int
        FloatPayload float_;        // Float
        TypePtr      pointee;       // Pointer, Reference
        ArrayPayload array;         // Array
        Class*       class_def;     // Struct
    };

    // Function-only. Kept outside the union so we don't need
    // placement-new dance — Function types are rare relative to
    // the others and the wasted bytes don't matter for the count
    // we'll have.
    TypePtr return_type = nullptr;
    std::vector<TypePtr> param_types;
    // #1983 — a MEMBER function type's cv- / ref-qualifier
    // ([dcl.fct]/1): `int (M::*)() const` and `int (M::*)()` are two
    // types, so two interned `Function` types. `kFnQual*` bits; 0 for
    // throwing non-member function types; noexcept is retained too (#2278).
    // `volatile` is not modelled
    // (cpplet has no volatile semantics — ast.h `is_volatile_method`).
    std::uint8_t fn_quals = 0;

    // #2291 (#2300 T4) — a POINTER TO MEMBER is a type of its own
    // ([basic.compound]/1.8), never its carrier. Its carrier KIND is a
    // `Pointer` to the member's `Function` type for a pointer to member
    // FUNCTION (`this` first, as an ordinary function pointer's) and an
    // `Int` of the target's `ptrdiff_t` kind for a pointer to DATA member;
    // its VALUE is a `MemberPtr` (#2300 T7c-2a: the decoded ABI value —
    // a byte offset, a function and a `this` adjustment) and its bytes
    // the C++ ABI's encoding (`CXXABI::encode_member_pointer`). The decoration — `member_of`, the class, and for a data
    // member `member_type`, the member's type — is part of the IDENTITY
    // (`int C::*` is not `long`, `void (C::*)()` is not `void (*)(C*)`,
    // `int C::*` is not `char C::*`), and the type's size and alignment
    // are the C++ ABI's (`CXXABI::member_pointer_rep`), never the
    // carrier's. Built only by `TypeArena::member_function_pointer_to` /
    // `data_member_pointer_t`; null on every other type.
    const Class* member_of = nullptr;
    TypePtr member_type = nullptr;

    // #2548 — an ENUMERATION is a type of its own ([basic.fundamental]/
    // [dcl.enum]: "each enumeration defines a type that is different from
    // all other types"), never its underlying type. Its representation is
    // its storage kind (`int_.kind`, with the [conv.prom]/3 decoration of
    // an unfixed enumeration), so every width / signedness / size reader
    // answers as for the underlying type; `enum_of` — the enumeration's
    // EnumDecl node, the one `Lowerer::enum_ir_type` reads, as an opaque
    // tag (a header's enumeration shared by several TUs is one node after
    // the program merge) — makes it a distinct interned record (for an
    // enumeration over `bool`, a tagged `Bool` record), so `E` and
    // `unsigned` are two `TypePtr`s. Read by [dcl.init.ref]'s
    // reference-relatedness (`Lowerer::arithmetic_lvalue_needs_temporary`):
    // `const unsigned& r = e;` binds a converted temporary. Built only by
    // `TypeArena::enum_t` (`Lowerer::enum_ir_type`); null on every other
    // type.
    const void* enum_of = nullptr;
    // #2430 — true on the record of `std::byte` ([cstddef.syn]) alone:
    // the one enumeration [basic.indet]/2 lets copy an indeterminate value
    // (`interp_ops.cpp` `indeterminate_copyable`). A fact of the tag, set
    // when its record is interned.
    bool enum_is_std_byte = false;

    // Default ctor: a Void type. TypeArena uses this as a starting
    // point then patches the kind / payload.
    Type() : int_{} {}
};

// Canonical type pool. Each accessor returns the canonical pointer
// for the requested shape, building it on first request. Dedup keys
// are simple enough that we inline them in the implementation.
//
// Lifetime: TypeArena owns every Type* it returns. Callers store
// borrowed pointers and never delete.
class TypeArena {
public:
    TypePtr void_t();
    TypePtr bool_t();
    // #2300 T3 — the integer / floating type of a KIND. `int_t(Bool)` is
    // the IR's own `Bool` type, so every `target::IntKind` has an answer
    // and a caller never special-cases `bool`. There is no width-keyed
    // constructor: a width is a target fact, never an identity.
    TypePtr int_t(::target::IntKind k);
    TypePtr float_t(::target::FloatKind k);
    // [class.bit] — the type of a bit-field of `bits` bits declared with
    // integer kind `k` (`IntPayload::field_bits`); `bits` must be
    // non-zero and narrower than the kind on the module's target (the
    // caller asks — `Lowerer::narrow_to_bit_field`).
    TypePtr bit_field_t(::target::IntKind k, std::uint8_t bits);
    // The same for a bit-field of ENUMERATION type: [conv.prom]/5 last
    // sentence — it promotes as its enumeration does (`promoted`, the
    // enumeration's own promotion), not by its width. A value read from it is
    // one of the enumeration `tag` (`Type::enum_of`).
    TypePtr enum_bit_field_t(::target::IntKind k, std::uint8_t bits,
                             ::target::IntKind promoted, const void* tag);
    // [conv.prom]/3 — an unscoped enumeration without a fixed type stored
    // in `storage` that promotes to `promoted` (`IntPayload::
    // enum_promotion`). `storage == promoted` is just `int_t(storage)`.
    TypePtr unfixed_enum_t(::target::IntKind storage,
                           ::target::IntKind promoted);
    // #2548 — the enumeration `tag` (`Type::enum_of`) stored in `storage`;
    // `has_promo` / `promoted` as `unfixed_enum_t`'s decoration. A record
    // of its own per tag, never `int_t(storage)`.
    TypePtr enum_t(::target::IntKind storage, bool has_promo,
                   ::target::IntKind promoted, const void* tag,
                   bool std_byte = false);
    TypePtr pointer_to(TypePtr pointee);
    // `rk` is deliberately NOT defaulted: every site that builds a
    // reference type must state which form it means. That is the only
    // enforcement available here — a defaulted lvalue would let a new
    // site drop the distinction exactly the way the old single-form
    // API did, and silently.
    //
    // Applies [dcl.ref]/6 reference collapsing when `pointee` is
    // itself a reference: the result is an lvalue reference unless
    // BOTH are rvalue references.
    TypePtr reference_to(TypePtr pointee, RefKind rk);
    TypePtr array_of(TypePtr elem, std::uint32_t size);
    TypePtr struct_of(Class* cls);
    TypePtr function_of(TypePtr ret, std::vector<TypePtr> params,
                        std::uint8_t fn_quals = 0);
    // #2291 — the pointer-to-member types (`Type::member_of`). `fn` is the
    // member function's `Function` type with `this` first; `carrier` the
    // integer kind a data member pointer is computed in (the target's
    // `ptrdiff_t`, the executor's slot-index carrier — not its size, which
    // is the ABI's).
    TypePtr member_function_pointer_to(TypePtr fn, const Class* cls);
    TypePtr data_member_pointer_t(::target::IntKind carrier, const Class* cls,
                                  TypePtr member);
    // #2511 — `std::nullptr_t` as the type of an exception object and of
    // the handler that names it (`Type::is_nullptr_t`): a `Pointer(Void)`
    // record of its own, never the one `pointer_to(void_t())` returns.
    TypePtr exception_nullptr_t();
    // The pointer `carrier` as the type of an exception object or a
    // handler whose pointee levels carry the cv bits `cv`
    // (`Type::exc_cv`): a record of its own per (carrier, cv), never the
    // carrier. `cv == 0` answers the carrier itself.
    TypePtr exception_cv_pointer(TypePtr carrier, std::uint32_t cv);

    // C2 census (docs/design/consolidation/untyped.md): how many
    // REQUESTS for a HALF-type — a Pointer / Reference / Array whose
    // inner type is null — this arena answered (per request, because
    // interning would otherwise count each distinct half-type once). `lower_type`'s own arms no longer
    // mint any; every count here is another caller still handing a
    // null inner in, printed by `CPPLET_DBG_UNTYPED=1` so the residue
    // is measured, not guessed. Measurement only until the callers
    // are retired; then these become assertions.
    std::size_t half_pointer_minted = 0;
    std::size_t half_reference_minted = 0;
    std::size_t half_array_minted = 0;

private:
    // Phase 0: linear-search storage. Phase 1 swaps in dedup maps.
    std::vector<std::unique_ptr<Type>> owned_;
    // time6 — the dedup maps for the three kinds `lower_to_ir` asks for
    // most (each a linear scan over `owned_` before: 2.8 % + 1.8 % self
    // of a src/compiler.cpp run). A Type is immutable once interned and
    // only these methods create one of its kind, so each key has at most
    // one Type and the map answers exactly what the scan found first.
    std::unordered_map<TypePtr, TypePtr> pointer_index_;
    std::unordered_map<TypePtr, TypePtr> lref_index_;
    std::unordered_map<TypePtr, TypePtr> rref_index_;
    std::unordered_map<const Class*, TypePtr> struct_index_;
};

// =============================================================================
// Values — runtime representation used by backends at `evaluate()`
// boundaries. Shared across backends so constexpr-eval clients don't
// care which backend produced the value.
// =============================================================================

struct Value;
struct Function;

// #2300 T7c — a class PRVALUE of a class whose objects live in bytes
// (docs/design/interp-byte-heap.md §1.7 "Class prvalues"): the object
// representation itself — `sizeof` bytes in the target's layout, one init
// bit per byte (padding and indeterminate members are uninitialised), the
// provenance of every pointer stored in it — never a decoded copy of its
// members, so a union, a bit-field, padding a program wrote and a partly
// initialised member all survive a copy. Held behind a pointer (a copy is
// a deep copy, a move steals), so `sizeof(Value)` does not grow. Self-contained: it names no
// executor state, so a value that outlives its run stays an inert image.
struct ObjectImage;
class ImageBox {
public:
    explicit ImageBox(ObjectImage* p) : p_(p) {}
    ImageBox(const ImageBox& o);
    ImageBox(ImageBox&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ImageBox& operator=(const ImageBox& o);
    ImageBox& operator=(ImageBox&& o) noexcept;
    ~ImageBox();
    ObjectImage& get();
    const ObjectImage& get() const;

private:
    ObjectImage* p_ = nullptr;
};

// #2300 T5 — the scalar alternatives are the executor's REGISTER values
// (docs/design/target-abi.md §6): an integer is a `Wide` (ir/wide.h — up
// to 128 bits, holding its kind's value under the representation
// invariant documented there), and a floating value is `{FloatFormat,
// bits}` with the FORMAT spelled by the alternative itself: `float` is
// IEEE binary32 and `double` IEEE binary64, each held in the host type
// of that exact format (asserted `is_iec559` in interp_ops.cpp); x87
// double-extended, binary16 and bfloat16 are a `SoftFloat` (ir/
// softfloat.h: the format's own encoding plus its FloatFormat, computed in
// pure integer arithmetic). A format with no implementation (binary128,
// double-double) has no value at all: the executor refuses it loudly
// ("floating format not implemented") instead of carrying it as some
// other format.
// #2300 T7a — a pointer INTO GUEST MEMORY (docs/design/target-abi.md §6
// "Memory"): `addr` is the target address — an unsigned integer of the
// target's pointer width in the executor's virtual address space
// (backends/address_space.h) — and `prov` the allocation it was derived
// from (0: none, the "exposed" provenance of an integer cast to a
// pointer). Provenance is side metadata: it never takes address bits, so
// a 4-byte pointer carries exactly what an 8-byte one does. Every object
// is bytes since #2300 T7e: the null data pointer is the GuestAddr at
// address 0 (no allocation contains it), `GuestAddr::is_null`.
struct GuestAddr {
    std::uint64_t addr = 0;
    std::uint64_t prov = 0;
    bool is_null() const { return addr == 0; }
};
inline bool operator==(const GuestAddr& a, const GuestAddr& b) {
    return a.addr == b.addr && a.prov == b.prov;
}

// #2300 T7c-2a — a POINTER TO MEMBER in a register: the decoded value
// (`target::MemberPointer`, cxx_abi.h; docs/design/interp-byte-heap.md §3
// T7c-2a), never its bytes, which only the ABI's codec writes and reads.
// Which kind it is comes from the static type (`Type::member_of` with a
// `member_type`: data; a `Pointer` to a `Function`: member function).
//   - `word == 0`: the null member pointer of either kind;
//   - data: `word == kData`, `delta` the member's byte offset in the class
//     the type names ([conv.mem]/2 moves it by a base's offset);
//   - member function: `delta` the `this` adjustment in bytes, and the
//     FORM explicit in `word`'s top bit (`kVirtual`) — never inferred
//     from a bit any ABI also uses (#2300 T6 S5 review B3: the ARM form's
//     code address may be odd, and `{ptr 1, adj 0}` read as "virtual"
//     called slot 0):
//       non-virtual: `word` the function's address in the code space
//         (never 0 — what `GuestMemory::code_address` answers, so the
//         value of bytes naming no function survives until a call traps
//         on it; an address no code space reaches, >= 2^63, is
//         `kNoCode`);
//       virtual: `kVirtual | vtable offset` (`virtual_member_offset`,
//         #2300 T7d-1; an offset is a non-negative `ptrdiff_t`).
// 16 bytes: `sizeof(Value)` does not grow.
struct MemberPtr {
    static constexpr std::uint64_t kData = 1;
    static constexpr std::uint64_t kVirtual = std::uint64_t{1} << 63;
    // a non-virtual pointer whose bytes name an address outside every
    // code space (above 2^62; no layout reaches it): a call traps
    static constexpr std::uint64_t kNoCode = std::uint64_t{1} << 62;
    std::int64_t delta = 0;
    std::uint64_t word = 0;
    bool is_null() const { return word == 0; }
    bool is_virtual() const { return (word & kVirtual) != 0; }
    std::uint64_t vtable_offset() const { return word & ~kVirtual; }
    std::uint64_t code() const { return word; }
    static MemberPtr virtual_slot(std::int64_t delta, std::uint64_t offset) {
        return MemberPtr{delta, kVirtual | (offset & ~kVirtual)};
    }
    static MemberPtr function(std::int64_t delta, std::uint64_t code) {
        return MemberPtr{delta, (code & kVirtual) ? kNoCode : code};
    }
};
inline bool operator==(const MemberPtr& a, const MemberPtr& b) {
    return a.delta == b.delta && a.word == b.word;
}

// #2300 T7e — the payload of a register value: ONE of these alternatives
// (the order is the `index()`; 0 is "no value": void, or a value not set
// yet), in 16 bytes of storage. Its discriminant is not stored here but in
// the alignment bits of the owning `Value`'s type word (`Value::type`), so
// a `Payload` exists only as `Value::payload` — it reaches its owner by
// its fixed offset. The interface is `std::variant`'s, as the executor
// used it: `ir::get_if<T>(&v.payload)`, `ir::get<T>(v.payload)`,
// `ir::holds_alternative<T>(v.payload)`, `v.payload = x`,
// `v.payload.index()`.
struct NoValue {};
template <class T> struct payload_index;
template <> struct payload_index<NoValue> { static constexpr unsigned value = 0; };
template <> struct payload_index<std::monostate> { static constexpr unsigned value = 0; };
template <> struct payload_index<Wide> { static constexpr unsigned value = 1; };
template <> struct payload_index<double> { static constexpr unsigned value = 2; };
template <> struct payload_index<bool> { static constexpr unsigned value = 3; };
template <> struct payload_index<Function*> { static constexpr unsigned value = 4; };
template <> struct payload_index<float> { static constexpr unsigned value = 5; };
template <> struct payload_index<SoftReg> { static constexpr unsigned value = 6; };
template <> struct payload_index<GuestAddr> { static constexpr unsigned value = 7; };
template <> struct payload_index<ImageBox> { static constexpr unsigned value = 8; };
template <> struct payload_index<MemberPtr> { static constexpr unsigned value = 9; };
template <> struct payload_index<SoftBinary128> { static constexpr unsigned value = 10; };
inline constexpr unsigned kPayloadAlternatives = 11;
static_assert(kPayloadAlternatives <= 16, "the discriminant is 4 bits of the type word");

class Payload {
public:
    Payload() = default;
    Payload(const Payload&) = delete;   // lives in a Value only
    Payload& operator=(const Payload& o);
    Payload& operator=(Payload&& o) noexcept;
    // One assignment per alternative, and nothing converts: an arithmetic
    // value of another type (an `int`) is ambiguous among `double` / `float`
    // / `bool`, and an object pointer (a `const Function*`, which would
    // become a `bool`) picks the deleted `const void*` overload — a pointer
    // conversion beats a boolean one ([over.ics.rank]/4.1). Plain overloads,
    // not a constrained template: the executor assigns a payload at hundreds
    // of sites, and cpplet's own compilation (the self-interp rungs)
    // materialises a member template per call site.
    Payload& operator=(std::monostate) { reset(); return *this; }
    Payload& operator=(const Wide& x) { return put(x); }
    Payload& operator=(double x) { return put(x); }
    Payload& operator=(bool x) { return put(x); }
    Payload& operator=(Function* x) { return put(x); }
    Payload& operator=(float x) { return put(x); }
    Payload& operator=(const SoftReg& x) { return put(x); }
    Payload& operator=(const SoftBinary128& x) { return put(x); }
    // A soft value enters a register as its format's 16-byte form
    // (ir/softfloat.h): binary128 its encoding, a format of at most 64
    // digits a SoftReg; any other format has none and refuses (soft_reg).
    Payload& operator=(const SoftFloat& x) {
        if (x.fmt == ::target::FloatFormat::IEEEQuad) return put(soft_binary128(x));
        return put(soft_reg(x));
    }
    Payload& operator=(const GuestAddr& x) { return put(x); }
    Payload& operator=(const ImageBox& x) { return put(x); }
    Payload& operator=(ImageBox&& x) { return put(std::move(x)); }
    Payload& operator=(const MemberPtr& x) { return put(x); }
    Payload& operator=(const void*) = delete;
    std::size_t index() const;
    template <class T> T* get_if_() {
        return index() == payload_index<T>::value
                   ? std::launder(reinterpret_cast<T*>(raw_)) : nullptr;
    }
    template <class T> const T* get_if_() const {
        return index() == payload_index<T>::value
                   ? std::launder(reinterpret_cast<const T*>(raw_)) : nullptr;
    }

private:
    friend struct Value;
    template <class T> Payload& put(T&& x) {
        using D = std::decay_t<T>;
        // Every alternative lives in `raw_` itself: 16 bytes, 8-aligned.
        // An alternative that outgrew it would be constructed past the
        // storage (or misaligned) — refused here, at its one entry point.
        static_assert(sizeof(D) <= sizeof(raw_) && alignof(D) <= 8,
                      "ir::Payload alternative does not fit the 16-byte, "
                      "8-aligned payload storage (#2300 T7e)");
        // `copy_from` / `move_from` copy every alternative but the image
        // box with `memcpy`, and `reset` destroys only the image box.
        static_assert(std::is_same<D, ImageBox>::value
                          || (std::is_trivially_copyable<D>::value
                              && std::is_trivially_destructible<D>::value),
                      "ir::Payload: only ImageBox may have a non-trivial "
                      "copy or destructor (copy_from / move_from / reset)");
        reset();
        new (raw_) D(std::forward<T>(x));
        set_index(payload_index<D>::value);
        return *this;
    }
    void reset();
    void destroy_image();               // the one non-trivial alternative
    void set_index(unsigned i);
    void copy_from(const Payload& o);   // `*this` empty
    void move_from(Payload& o);         // `*this` empty
    Value& owner();
    const Value& owner() const;
    alignas(8) unsigned char raw_[16] = {};
};
template <class T> T* get_if(Payload* p) { return p ? p->template get_if_<T>() : nullptr; }
template <class T> const T* get_if(const Payload* p) {
    return p ? p->template get_if_<T>() : nullptr;
}
template <class T> bool holds_alternative(const Payload& p) {
    return p.index() == payload_index<T>::value;
}
[[noreturn]] void bad_payload_access(std::size_t held, unsigned wanted);
template <class T> T& get(Payload& p) {
    if (T* x = p.template get_if_<T>()) return *x;
    bad_payload_access(p.index(), payload_index<T>::value);
}
template <class T> const T& get(const Payload& p) {
    if (const T* x = p.template get_if_<T>()) return *x;
    bad_payload_access(p.index(), payload_index<T>::value);
}

// #2300 T6 S4 — the soft value a register holds, whichever soft
// alternative (SoftReg: a format of at most 64 digits, its format stored;
// SoftBinary128: binary128 by its discriminant). THE reader: an executor
// site that wants "a soft float" asks here, so a new soft alternative is
// one more arm in this function, not a hunt through the executor.
inline bool holds_soft(const Payload& p) {
    return holds_alternative<SoftReg>(p) || holds_alternative<SoftBinary128>(p);
}
inline bool payload_soft(const Payload& p, SoftFloat& out) {
    if (const SoftReg* r = get_if<SoftReg>(&p)) { out = soft_of_reg(*r); return true; }
    if (const SoftBinary128* q = get_if<SoftBinary128>(&p)) { out = soft_of_binary128(*q); return true; }
    return false;
}

// #2300 T7c-2a review r2 — THE truth value of a register value
// ([conv.bool]): an arithmetic zero, a null pointer (data, function or
// member) and `false` are false; everything else is true. One rule for the
// executor (`interp_ops` `to_bool`) and the static_assert evaluator
// (constexpr_eval.cpp), which kept a copy that knew only the arithmetic
// payloads — so `static_assert(&C::a)` / `static_assert(&g)` failed.
bool value_truth(const Value& v);

struct Value {
    // The static type the value has, in a word whose low bits (free because
    // every `Type` is 32-byte aligned, `Type`'s `alignas`) hold the
    // payload's discriminant (bits 0..3) and the indeterminate flag
    // (bit 4). It reads and assigns as a `TypePtr`; assigning a type keeps
    // the payload's bits.
    class TypeField {
    public:
        static constexpr std::uintptr_t kIndexMask = 0xf;
        static constexpr std::uintptr_t kIndetBit = 0x10;
        static constexpr std::uintptr_t kBits = 0x1f;
        TypeField() = default;
        TypeField(const TypeField&) = default;
        TypeField& operator=(const TypeField& o) { return *this = o.get(); }
        TypeField& operator=(TypePtr t) {
            const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(t);
            if (a & kBits) misaligned_type();
            w_ = (w_ & kBits) | a;
            return *this;
        }
        TypePtr get() const { return reinterpret_cast<TypePtr>(w_ & ~kBits); }
        operator TypePtr() const { return get(); }
        TypePtr operator->() const { return get(); }

    private:
        friend struct Value;
        friend class Payload;
        [[noreturn]] static void misaligned_type();
        std::uintptr_t w_ = 0;
    };

    TypeField type;
    // C10 / P2795 — `is_indeterminate()` is set on the value of an object
    // whose bytes were not initialised (a `[[indeterminate]]` local read
    // before a store, an indeterminate `unsigned char` copied; [basic.indet]
    // / T7c-2b): a use of it traps, a copy keeps the flag.
    Payload payload;

    Value() = default;
    Value(const Value& o) : type(o.type) { payload.copy_from(o.payload); }
    Value(Value&& o) noexcept : type(o.type) { payload.move_from(o.payload); }
    Value& operator=(const Value& o) {
        if (this != &o) {
            payload.reset();
            type.w_ = o.type.w_ & ~TypeField::kIndexMask;
            payload.copy_from(o.payload);
        }
        return *this;
    }
    Value& operator=(Value&& o) noexcept {
        if (this != &o) {
            payload.reset();
            type.w_ = o.type.w_ & ~TypeField::kIndexMask;
            payload.move_from(o.payload);
        }
        return *this;
    }
    ~Value() { payload.reset(); }

    bool is_indeterminate() const { return (type.w_ & TypeField::kIndetBit) != 0; }
    void set_indeterminate(bool b) {
        type.w_ = b ? (type.w_ | TypeField::kIndetBit) : (type.w_ & ~TypeField::kIndetBit);
    }
    // A register about to receive a scalar loaded from bytes: not
    // indeterminate (the payload is set by the caller).
    void clear_meta() { set_indeterminate(false); }
};

// #2300 T7e — the payload reaches its discriminant through its owner.
inline Value& Payload::owner() {
    return *reinterpret_cast<Value*>(reinterpret_cast<unsigned char*>(this)
                                     - offsetof(Value, payload));
}
inline const Value& Payload::owner() const {
    return *reinterpret_cast<const Value*>(reinterpret_cast<const unsigned char*>(this)
                                           - offsetof(Value, payload));
}
inline std::size_t Payload::index() const {
    return owner().type.w_ & Value::TypeField::kIndexMask;
}
inline void Payload::set_index(unsigned i) {
    Value::TypeField& f = owner().type;
    f.w_ = (f.w_ & ~Value::TypeField::kIndexMask) | i;
}
// Every alternative but `ImageBox` is trivially destructible, and no
// reader looks at the storage without the discriminant naming what is in
// it, so ending the held alternative is clearing the index (the bytes stay:
// this is the register's hot path, called by every `Value` destructor).
inline void Payload::reset() {
    if (index() == payload_index<ImageBox>::value) destroy_image();
    set_index(0);
}
inline void Payload::copy_from(const Payload& o) {
    const std::size_t i = o.index();
    if (i == payload_index<ImageBox>::value)
        new (raw_) ImageBox(*std::launder(reinterpret_cast<const ImageBox*>(o.raw_)));
    else
        std::memcpy(raw_, o.raw_, sizeof raw_);   // every other one is trivial
    set_index(static_cast<unsigned>(i));
}
inline void Payload::move_from(Payload& o) {
    const std::size_t i = o.index();
    if (i == payload_index<ImageBox>::value)
        new (raw_) ImageBox(std::move(*std::launder(reinterpret_cast<ImageBox*>(o.raw_))));
    else
        std::memcpy(raw_, o.raw_, sizeof raw_);
    set_index(static_cast<unsigned>(i));
}
inline Payload& Payload::operator=(const Payload& o) {
    if (this != &o) {
        reset();
        copy_from(o);
    }
    return *this;
}
inline Payload& Payload::operator=(Payload&& o) noexcept {
    if (this != &o) {
        reset();
        move_from(o);
    }
    return *this;
}

// #2300 T7c — the image's storage (see `ImageBox`). `bytes` is the
// object's `sizeof`; `init` one bit per byte; `prov` the provenance of the
// pointer stored at each offset (allocation ids).
struct ObjectImage {
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint64_t> init;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> prov;
    // The bytes a bit-field store initialised only partly: offset -> the
    // initialised bits (`mem::Block::partial`).
    std::vector<std::pair<std::uint64_t, std::uint8_t>> partial;
    // #2300 T7c-2c — the image was READ FROM the object at `built_at`, which
    // a producer built as some consumer's result object (the w61 read of a
    // funnel slot, the #1941 return object): that consumer's object must BE
    // it (a lent destination). The executor traps when such an image of a
    // class that must stay in place reaches any other object
    // (`check_in_place`, review r1 F2 — there is no relocation).
    std::uint64_t built_at = 0;
};
inline ImageBox::ImageBox(const ImageBox& o)
    : p_(new ObjectImage(o.get())) {}
inline ImageBox& ImageBox::operator=(const ImageBox& o) {
    if (this != &o) get() = o.get();
    return *this;
}
inline ImageBox& ImageBox::operator=(ImageBox&& o) noexcept {
    if (this != &o) {
        ObjectImage* taken = o.p_;
        o.p_ = nullptr;
        delete p_;
        p_ = taken;
    }
    return *this;
}
inline ImageBox::~ImageBox() { delete p_; }
inline ObjectImage& ImageBox::get() {
    if (!p_) p_ = new ObjectImage();
    return *p_;
}
inline const ObjectImage& ImageBox::get() const {
    static const ObjectImage empty;
    return p_ ? *p_ : empty;
}
inline bool holds_image(const Payload& p) {
    return holds_alternative<ImageBox>(p);
}
inline ObjectImage* get_image_if(Payload* p) {
    ImageBox* b = get_if<ImageBox>(p);
    return b ? &b->get() : nullptr;
}
inline const ObjectImage* get_image_if(const Payload* p) {
    const ImageBox* b = get_if<ImageBox>(p);
    return b ? &b->get() : nullptr;
}

// #2300 T7e — the layout of a register value: one word (the type, with
// the payload's discriminant and the indeterminate flag in its alignment
// bits) and 16 bytes of payload — the widest alternatives are 16 bytes by
// their nature, not by any ABI: a 128-bit integer (`Wide`), a guest
// address with its provenance (`GuestAddr`), a member pointer's two words.
// So 24 bytes whatever the host's pointer width (4 + 4 alignment padding +
// 16 on an ILP32 host). Was 40 (#2048, #2300 T5) while a `Value*` cell
// pointer, a register list and the #452 / #645 pointer metadata lived here.
static_assert(sizeof(Value) <= 24,
              "ir::Value grew past 24 bytes: one type word + a 16-byte payload "
              "(#2300 T7e)");
static_assert(alignof(Type) >= 32,
              "ir::Type must stay 32-byte aligned: Value::type keeps five bits "
              "in its alignment (#2300 T7e)");
static_assert(std::is_standard_layout<Value>::value,
              "ir::Value must stay standard-layout: its payload reaches its "
              "discriminant by offset (#2300 T7e)");
static_assert(std::is_nothrow_move_constructible<Value>::value,
              "ir::Value must stay nothrow-movable");

// THE layout model (#785, Itanium-style for the 64-bit host): byte
// size and alignment of an IR type, and the byte offset of
// `Class::fields[i]` inside its class. -1 when the layout isn't
// computable (incomplete struct, function type, void). Fields sit at
// offsets rounded up to their alignment, a class's size is rounded up
// to its alignment, and these are the same numbers `sizeof` /
// `alignof` fold to, which is the point: member address arithmetic,
// pointer stepping and `sizeof` must agree (#645). Every consumer —
// the lowerer's folds and the interpreter's byte anchors — asks these
// three functions and nothing else.
//
// #2300 T3 — every scalar and pointer size / alignment is the MODULE's
// target's (`TargetInfo::int_rep` / `float_rep` / `pointer_rep`), never
// spelled here. T4 — a class's layout is the target's C++ ABI's
// (`CXXABI::layout`, the ONE engine: lower_type.cpp only builds the
// class's `target::RecordShape` from its IR types), and so is a pointer
// to member's size (`CXXABI::member_pointer_rep`, #2291). A class's
// cached layout belongs to the target of the module that owns the class.
std::int64_t type_byte_size(const ::target::Target& tg, TypePtr t);
std::int64_t type_byte_align(const ::target::Target& tg, TypePtr t);
std::int64_t field_byte_offset(const ::target::Target& tg,
                               const Class* cls, std::size_t index);
// #2300 T7c — a bit-field's first bit, counted from the byte
// `field_byte_offset` names (0..7; the layout engine's
// `field_bit_offsets` minus 8 × that byte). 0 for every other field, -1
// when the layout is unknown.
std::int64_t field_bit_shift(const ::target::Target& tg,
                             const Class* cls, std::size_t index);
// #2300 T7c (#2065) — the byte offset of the base subobject `to` inside
// an object of class `from`: the sum of the base slots' offsets along the
// unique path. False when `to` is no base of `from`, is ambiguous, or is
// reached through a virtual base (a dynamic offset). THE one answer the
// lowering's explicit adjustment (base_adjust.cpp) and the executor's
// check of an unadjusted relabel both ask.
bool base_subobject_offset(const ::target::Target& tg, const Class* from,
                           const Class* to, std::int64_t& out);
// #2300 T7d-1 review r3 — is `to` ONE base subobject of a `from` object,
// reached through a virtual base (its offset dynamic)? base_adjust stamps
// such a conversion `Convert` 6.
bool virtual_base_conversion(const Class* from, const Class* to);
// #2300 T7c — the class's DATA size (Itanium 2.4 `dsize`): the bytes an
// object of it occupies as a potentially-overlapping subobject (a base,
// a `[[no_unique_address]]` member) — its `sizeof` less the tail padding a
// derived class may reuse. A store of a whole object writes only these.
// -1 when the layout is unknown.
std::int64_t class_data_size(const ::target::Target& tg, const Class* cls);
// #2300 T7d-1 — the IR function a vtable entry's `VirtualFunctionRef`
// names (its set's class's `abi_virtual_fns`); null for a null ref.
Function* abi_virtual_function(const ::target::VirtualFunctionRef& r);
// #2300 T7d-1 — the offset, in bytes from the address point of its
// class's primary vtable, of the slot virtual member function `f` NAMES
// (the ABI's answer, `VTableLayout::method_offsets`): what the Itanium
// Virtual form of `&C::f` carries. -1 when `f` has none (not virtual, or
// its class has no vtable layout).
std::int64_t virtual_member_offset(const Function* f);
// Compute (and cache on the Class) every class's layout up front, so
// the interpreter — which may run guest threads — only ever READS the
// cache. Called once at the end of lowering.
void precompute_class_layouts(const ::target::Target& tg,
                              const std::vector<std::unique_ptr<Class>>& classes);

// #2300 T3 — the target facts of an IR scalar type, asked by KIND of the
// module's target (`Module::target.info`). The only readers of a width,
// signedness or format anywhere in the IR and the executor.
//
// `int_value_bits`: the VALUE bits of an `Int` type — the bit-field's
// own width when it is one, else the kind's `width_bits`. `int_value_
// signed`: the kind's signedness (plain `char` and `wchar_t` are the
// target's). Both answer 1 / false for `Bool`, and 0 / false for every
// non-integer type.
unsigned int_value_bits(const ::target::TargetInfo& ti, TypePtr t);
bool int_value_signed(const ::target::TargetInfo& ti, TypePtr t);
// Do two integer (or `Bool`) types have the same REPRESENTATION — the
// same value bits and signedness? A representation question (does a
// conversion between them change the bits?), never an identity one:
// `long` and `long long` have one representation on LP64 and are two
// types everywhere.
bool same_int_rep(const ::target::TargetInfo& ti, TypePtr a, TypePtr b);
// The format of a `Float` type's kind on the target.
::target::FloatFormat float_format_of(const ::target::TargetInfo& ti,
                                      TypePtr t);
// Is `t` a `Float` type whose target format is IEEE single precision?
// The executor carries every floating value as a host `double` until T5
// (design §6) and rounds to single precision exactly where such a type
// is the destination (#1834).
bool is_single_precision(const ::target::TargetInfo& ti, TypePtr t);
// Kind IDENTITY of two integer types, ignoring the bit-field width: the
// type of an expression that reads a bit-field `unsigned x : 3` is
// `unsigned int` ([class.bit]/1 — the width is not part of the C++
// type), so overload ranking and destination identity compare this.
// An unfixed enumeration's promotion decoration IS compared: an
// enumeration is not its storage type.
bool same_int_kind_identity(TypePtr a, TypePtr b);
// The C++ spelling of a scalar type's kind (`unsigned long`, `long
// double`) — `target::spelling` / `target::float_spelling`; "bool" for
// `Bool`; nullptr for every other type. Diagnostics and `typeid` spell
// the kind, so two distinct types never print alike.
const char* scalar_kind_spelling(TypePtr t);

// =============================================================================
// IR nodes — tree of expressions / statements inside a Function body
// =============================================================================

// `IrKind::Catch`'s `int_value` marking a landing-pad cleanup (see there).
inline constexpr long long kUnwindCleanupCatch = 1;

enum class IrKind {
    // ----- Expression nodes -----
    IntConst,        // payload: int_value
    MemberOffsetConst, // #2300 T7c-2a — `&C::m` for a data member: the
                     // member's byte offset in its declaring class
                     // (`int_value`), `type` the data member pointer
                     // type. A kind of its own so that no other
                     // constant can be read as a member pointer (an
                     // `IntConst` of a member pointer type is a
                     // lowering bug the executor refuses: a zero is a
                     // `NullPtrConst`).
    FloatConst,      // payload: float_value
    BoolConst,       // payload: bool_value
    IsConstantEvaluated,
                     // C++23 P1938 `if consteval` (and the same
                     // predicate `std::is_constant_evaluated()` asks).
                     // No children; `type` = bool. Evaluates to true
                     // exactly when the interpreter is running a
                     // COMPILE-TIME evaluation (`ConstantEvaluator::evaluate_expr`
                     // — static_assert conditions, NTTP folding,
                     // manifestly-constant-evaluated initializers) and
                     // false during the `--execute` run.
    NullPtrConst,    // `nullptr` / `0` pointer literal. `type` carries
                     // the destination pointer type (filled by the
                     // surrounding context — var-decl, return, …).
                     // Evaluates to the null `GuestAddr` (a data
                     // pointer) or a null `Function*`.
    StringConst,     // string literal — `text` holds the decoded bytes.
                     // `type` = `Pointer(QualifiedType(const, char))`.
                     // First evaluation materialises the bytes (+ null
                     // terminator) in the read-only literal region and
                     // returns a pointer to element 0; subsequent evals
                     // of the same node return the cached pointer.
                     // #1696 — a literal is an LVALUE of array type
                     // ([lex.string]/10); where that array object is
                     // the operand (a reference to array bound to it,
                     // `bind_ref`) the node is typed `Array(char, N)`
                     // and evaluates only as a PLACE: the static array
                     // object holding the same cells, so `s[i]`,
                     // `sizeof`, range-for and a decay through the
                     // reference all see an array.
    VarRef,          // payload: var_ref (lvalue)
    GlobalRef,       // payload: global_ref (lvalue)
    FieldAccess,     // children: [object], payload: field_index (lvalue)
    Subscript,       // children: [base, index]; lvalue. `base` is
                     // either an Array lvalue (indexed in place) or a
                     // Pointer rvalue (then we index `*(base + idx)`
                     // in the allocation the pointer points into). Element type lives in
                     // `type`. The base is evaluated first ([expr.sub]/1),
                     // the index when `bool_value`: it is written `i[p]`.
    MemberPtrAccess, // `obj .* mp` / `ptr ->* mp` for a POINTER-TO-DATA
                     // -MEMBER (#611). children: [object, member
                     // pointer]; payload: `class_ref` (the member
                     // pointer's class); lvalue. Since #2300 T7c-2a the
                     // member pointer's value is the member's BYTE
                     // OFFSET in the class its own type names (a
                     // `MemberPtr`): an object in bytes is entered at
                     // `object + offset` (the object converted to that
                     // class first), a cell object at the member
                     // the layout puts at that offset (the shared
                     // `FieldAccess` walk). `type` is the member's
                     // type.
    Call,            // children: [args...], payload: callee.
                     // Indirect-call form: `callee == nullptr` and
                     // `children[0]` is an expression producing a
                     // `Function*` value (function pointer or member-
                     // pointer decay); `children[1..N]` are the args.
                     // `int_value == 1` on that form marks a call
                     // through a POINTER TO MEMBER FUNCTION (#611):
                     // `children[1]` is the `this` argument the call
                     // site supplies explicitly, so the interpreter
                     // must NOT seed an empty one of its own.
    FuncAddr,        // payload: `callee` (Function*). Produces an
                     // rvalue function pointer of type
                     // `Pointer(Function(ret, params))`. Emitted by
                     // function-to-pointer decay (`NameRef of fn`) and
                     // by explicit `&fn`.
    VirtualCall,     // children: [this_ptr, args...], payload: callee
                     // (used only for static return-type + method
                     // name; the actual function comes from the
                     // receiver's dynamic class at evaluation time).
                     // `field_index` doubles as the vtable slot
                     // computed at lowering time from the static
                     // class — runtime indexes dyn->vtable[slot].
    Construct,       // children: [args...], payload: class_ref
    New,             // `type` = Pointer(T); int_value selects the mode:
                     // 0: scalar, or array with child[0] = count
                     //    (mode 0 of one object and mode 4 without a
                     //    callee, new_array_init_count != 0: storage
                     //    alone, stores that follow build the object);
                     // 2: scalar init (child[0]); 3: ctor (args);
                     // 4: placement (address, ctor args);
                     // 5: implicit class copy (child[0]);
                     // 6: placement array (count, address);
                     // 7: the storage of an exception object of type T,
                     //    for the `Throw` that has it built already.
                     // Array modes share the per-element callee and
                     // new_array_init_count; mode 6 reuses storage. A
                     // callee with parameters has its whole call, the
                     // default arguments included, in the statement
                     // `new_array_element_ctor` finds (#3354).
    Delete,          // children: [ptr]; `int_value == 1` marks the
                     // array form (`delete[]`), 2 the storage of a `New`
                     // of mode 7 given up, `field_index == 1` the
                     // global one (`::delete`: no class-scope `operator
                     // delete` takes the storage). Runs the dtor of the
                     // pointee's dynamic class (with most-derived vbase
                     // tail). Array form runs that sequence on each
                     // element from base..base+N, where N comes from
                     // the heap-pool side table populated by array
                     // `new`.
    Convert,         // children: [expr]; `type` = target type.
                     // `int_value`: 0 a conversion (base_adjust stamps
                     // a class pointer's base offset into it), 1
                     // `__builtin_bit_cast`, 2 / 3 add / subtract
                     // `field_index` bytes (derived <-> base), 5 an
                     // address-preserving pointer cast
                     // (`reinterpret_cast` / `const_cast`: a relabel)
    DynCast,         // `dynamic_cast` with a RUNTIME check (#624).
                     // children: [ptr-rvalue]; `class_ref` = the
                     // TARGET class (null = `dynamic_cast<void*>`,
                     // which always succeeds to the most-derived
                     // object); `type` = result type. `int_value == 1`
                     // marks the REFERENCE form, which has no null to
                     // return: failure THROWS std::bad_cast
                     // ([expr.dynamic.cast]/9). That throw is carried
                     // structurally as an optional SECOND child (#808)
                     // — a `Throw` node whose `type` is the interned
                     // Struct(std::bad_cast) and whose `class_ref` is
                     // that class. `bad_cast` is empty with a trivial
                     // ctor, so the type fully describes the thrown
                     // object and no operand child is needed. The
                     // child is ABSENT when <typeinfo> was not
                     // included (no such class exists to throw); a
                     // backend then has no catchable failure to raise
                     // and must abort. Runtime rule: null in → null
                     // out; else read the pointee's DYNAMIC class
                     // (Value::type->class_def — the same identity
                     // virtual dispatch uses) and succeed iff the
                     // target IS that class or a public base of it
                     // ([expr.dynamic.cast]/5). No address adjustment:
                     // in the tagged-value model a base-subobject
                     // pointer already points at the whole object.
    TypeId,          // `typeid(...)` (#626). Yields a reference to
                     // the INTERNED per-type `std::type_info` cell —
                     // pointer identity is what operator== compares.
                     // Static form (no children): `text` holds the
                     // type's identity spelling, computed at lowering.
                     // Runtime form (`int_value == 1`, one child = a
                     // pointer to a polymorphic glvalue): the identity
                     // is the pointee's DYNAMIC class name, read the
                     // same way virtual dispatch reads it. `class_ref`
                     // = the lowered std::type_info Class (null when
                     // <typeinfo> wasn't included — comparisons then
                     // degrade to builtin pointer equality, which is
                     // still identity-correct); `type` = Reference(
                     // Struct type_info) when the class is known.
    Materialize,     // children: [rvalue]; payload: `var_ref` (a
                     // synthetic Variable in the enclosing function's
                     // locals). Evaluates the rvalue and stashes it
                     // in the temp's env slot, then yields an lvalue
                     // pointing at that slot. Used when a prvalue
                     // needs an addressable identity — binding `T&&`
                     // or `const T&` to a prvalue, or member access /
                     // method call on a class-typed call result.
                     // The temp is registered with `block_locals_`
                     // for the usual scope-exit dtor sequence.
    LValueToRValue,  // children: [lvalue]; `type` = decayed value type
    BinaryOp,        // children: [lhs, rhs], payload: bin_op
    UnaryOp,         // children: [operand], payload: un_op
    Assign,          // children: [lvalue, rvalue]
    Ternary,         // children: [cond, then, else]. Evaluates `cond`
                     // first; runs exactly one of the two arms and
                     // yields its value. Used for the conditional
                     // operator `a ? b : c` — at IR time both arms
                     // are already lowered as full expressions, so
                     // the interpreter just selects which child to
                     // evaluate.
    ExprBlock,       // children: [stmts..., final_expr]. Statement
                     // sequence followed by a trailing expression
                     // whose value is the node's result. Emitted by
                     // lowering when an expression context requires
                     // multi-statement setup (call-site brace-init
                     // of `std::initializer_list<E>` — see CB-47).
                     // The trailing child is evaluated as an rvalue
                     // (or lvalue, when accessed through the lvalue
                     // path) after all preceding stmts run.

    // ----- Statement nodes -----
    Block,           // children: [stmts...]
    If,              // children: [cond, then, (else?)]
    While,           // children: [cond, body]
    DoWhile,         // children: [cond, body] — same slot layout as
                     // `While` (so the interpreter's loop_cond /
                     // loop_body helpers are shared); the only
                     // difference is that the body runs once before
                     // the first condition test. `continue` re-tests
                     // the condition, matching `do … while (c);`.
    For,             // children: [init, cond, step, body]
    Return,          // children: [(expr?)]
    Break,           // children: [] — propagates `Broken` flow up to
                     // the nearest enclosing loop, which catches it.
                     // Any RAII cleanup for locals between the break
                     // site and the loop body is inlined before the
                     // Break node by the lowerer.
    Continue,        // children: [] — same shape as Break, propagates
                     // `Continued` flow to the loop, which resumes at
                     // the loop-step / re-test.
    Goto,            // children: []; payload: `label_name`. Returns
                     // `FlowStatus::Goto` carrying the target label.
                     // Each enclosing Block scans its children for a
                     // matching `Label`; on miss the status propagates
                     // up — every Block on the way out runs its own
                     // `cleanup` so RAII unwinding is uniform with
                     // return/break/continue.
    Label,           // children: [body_stmt?]; payload: `label_name`.
                     // A marker the Block evaluator targets when
                     // dispatching a Goto. Executing the node simply
                     // runs the wrapped statement (the parser wraps
                     // the statement following `Label:` into the
                     // LabelStmt's second child).
    // ---- Exception handling: the backend contract ----------------
    // EVERY exception semantic is representable HERE, in structural
    // Try / Catch / Throw nodes plus the explicit per-scope `cleanup`
    // vectors. A backend is required to implement unwinding from
    // these nodes alone; nothing about matching, slicing, or
    // constructor mem-init placement lives in backend-private state.
    // The CPS interpreter's `Unwind` register and its FTry frames are
    // one backend's implementation detail and must stay that way — a
    // planned IR→C99 transpiler has no such register and has to be
    // able to emit setjmp/longjmp (or a return-code discipline) from
    // exactly this tree. Concretely, what the IR already carries:
    //   - handler ORDER is child order under Try;
    //   - handler MATCHING is `Catch::type` + `Catch::class_ref`
    //     (null type = `catch(...)`), with base matching restricted
    //     to public edges via `Class::base_is_public`;
    //   - by-value handler SLICING is derivable from the class layout
    //     (`Class::field_origin` subobject paths);
    //   - RAII during unwinding is the `cleanup` vector every Block
    //     already carries for return/break/continue;
    //   - a constructor function-try-block's mem-inits are spliced
    //     INTO the try body ([except.ctor]/1) and its implicit
    //     rethrow is a real operand-less Throw appended to each
    //     handler ([except.handle]/15) — not a flag the backend has
    //     to know about.
    // Adding an EH feature that only the interpreter can express is
    // the one change to reject here.
    Throw,           // children: [(operand?)] — operand's type is
                     // the static exception type (post-decay);
                     // `int_value == 1`: the operand is the address of
                     // the exception object, built already in the
                     // storage of a `New` of mode 7. Bare
                     // `throw;` (no operand) is a RETHROW of the
                     // exception whose handler is currently active;
                     // it is also how the ctor-function-try-block's
                     // implicit rethrow is spelled. In expression
                     // position the same node has type void
                     // ([expr.throw]/1) and simply never completes
                     // normally.
    Try,             // children: [body_block, handler_1, handler_2, …].
                     // Each handler is an IrKind::Catch. On a throw
                     // out of the body, handlers are tried in child
                     // order and the first whose type matches runs;
                     // no match means the unwind continues outward,
                     // running each enclosing scope's `cleanup`.
    Catch,           // children: [body_block]. Payload:
                     //   - `type` — declared catch-type (post-decay,
                     //     ref/cv unwrapped to the bare type used for
                     //     matching). Null for `catch(...)` wildcard.
                     //   - `class_ref` — resolved Class* when the
                     //     catch-type is a struct (or Pointer-to-
                     //     struct); used for is-public-base-of checks.
                     //     Note it is the class BEHIND the type, with
                     //     any pointer peeled, so a matcher must read
                     //     `type->kind` to know which form it has.
                     //   - `var_ref` — handler's bound Variable when
                     //     the catch declares a name (`catch(T e)`).
                     //     Null for unnamed handlers and wildcards.
                     //   - `callee` — the function that copies the
                     //     exception object into `var_ref`, when the
                     //     class's copy constructor takes more than the
                     //     source (`handler_copy_constructor`).
                     //   - `bool_value` — the handler is an lvalue
                     //     reference to a NON-const pointer (`B*& e`):
                     //     [except.handle]/3.3 admits a pointer
                     //     conversion only for `cv T` / `const T&`, so
                     //     it matches its exact pointer type only.
                     //   - `int_value` == kUnwindCleanupCatch — not a
                     //     handler of the program but a landing-pad
                     //     cleanup the lowering built (#3207): the body
                     //     destroys the subobjects built so far while
                     //     the exception unwinds ([except.ctor]/3). No
                     //     exception is caught or currently handled; it
                     //     goes on when the body ends, and one leaving
                     //     the body calls std::terminate
                     //     ([except.terminate]/(1.4)).
    ExprStmt,        // children: [expr]
    VarDecl,         // children: [(init?)], payload: var_ref
    // C++26 / P2900 — contract check. Children = [cond]. Payload:
    //   `text` carries the source spelling of the cond for the
    //   diagnostic comment; `int_value` carries the assertion-kind
    //   tag (0 = pre, 1 = post, 2 = assert). When the backend
    //   evaluates the cond and finds it false, it invokes the
    //   contract-violation handler with the carried metadata and
    //   terminates the current frame (v1 ships single-mode `enforce`).
    ContractCheck,
    // #787 — apply ONE default member initializer (NSDMI) to the
    // object under construction, at its [class.base.init]/13.4
    // position inside a constructor's prologue. Payload:
    //   `class_ref`   — the class owning the field,
    //   `field_index` — the slot,
    //   `var_ref`     — the ctor's `this` parameter (a Pointer-typed
    //                   Variable whose value locates the object).
    // No children: the initializer itself lives in
    // `Class::field_init_ir[field_index]` and is evaluated by the
    // backend with `Class::field_init_this` bound to the object, the
    // same way the default-value path does. Emitted only for a field
    // the mem-initializer list does NOT name ([class.base.init]/9),
    // and only for a class whose `nsdmi_ctor_owned` is set — that
    // flag is what tells a backend's storage build to stop applying
    // the same initializer eagerly. `bool_value`: the object is built
    // member by member with no storage build at all (an aggregate taken
    // apart at a suspension), so the node applies it for any class.
    NsdmiInit,
    // #2300 T7c — the zero-initialisation step of VALUE-initialisation
    // ([dcl.init.general]/9: zero-initialise, then default-initialise) of
    // an object whose storage the backend has already built — a base or
    // member named by `: B()` / `: m{}`, the whole object of a delegating
    // `: D()` — ahead of the constructor call (if any) that default-
    // initialises it. children: [the object's place]. A backend zeroes the
    // object's bytes that NOTHING has initialised yet: the storage build
    // left the object uninitialised except for the default member
    // initialisers it already evaluated, so those keep their values and
    // no initialiser runs a second time (the constructor applies its own,
    // #787). A host-cell object (the cell model) is zero already: no-op.
    ZeroFill,
    // (#2300 T7d-3 — `int_value`: 0 the object is complete; 1 it is a base
    // subobject, whose zero-initialisation reaches its non-virtual part
    // only ([dcl.init]/6.2: "if the object is not a base class subobject,
    // each virtual base class subobject"); 2 a delegating constructor's
    // `*this`, a base subobject unless the constructor runs most-derived.)
    // #2300 T7d-2b — the vptr stores of [class.cdtor]/4: `class_ref` C,
    // children: [`this`]. Inserted by `Lowerer::insert_vptr_stores` in
    // every constructor of a class with a vptr after its base subobjects
    // are initialised and before its members are, and at every destructor's
    // entry. The backend writes, at the vptr of each of C's dynamic
    // subobjects in the object `this` points to, the address point of that
    // subobject's vtable in C's group — so a virtual call while C's
    // constructor or destructor runs dispatches to C's overriders. The ONLY
    // writer of a vptr besides memcpy / memmove (Q8 a). A host-cell object
    // carries its dynamic type elsewhere (`Value::type`): no-op.
    InitVPtrs,

    // ----- Fallback -----
    // Carries an AST back-pointer + reason. Lowering pass emits this
    // for anything it can't yet translate. Backends emit an error and
    // halt the current evaluation when they reach one.
    Placeholder,     // `placeholder_reason` = why; `int_value == 1`
                     // marks a HARD one (#1106: the site proved the
                     // program ill-formed), which the initializer
                     // routes that zero-fill on a Placeholder must
                     // keep — see `Lowerer::hard_placeholder`.
};

enum class BinOp {
    Add, Sub, Mul, Div, Mod,
    Lt, Le, Gt, Ge, Eq, Ne,
    LogicalAnd, LogicalOr,
    BitAnd, BitOr, BitXor, BitShl, BitShr,
};

enum class UnOp {
    Neg, BitNot, LogicalNot,
    AddrOf, Deref,
    PreInc, PreDec, PostInc, PostDec,
};

// #477: every field an IrNode copy must carry, split out of `IrNode`
// into its own base (the #472 NodePayload pattern, IR edition) so
// that copying the payload is one implicit assignment — complete for
// every field BY CONSTRUCTION. Adding a field here updates every
// copier at once; a field in `IrNode` proper stays out of copies,
// also by construction. Every member must stay cheaply
// copy-assignable; anything owning children-like structure belongs
// in `IrNode`. Copier: `copy_ir_payload` (below); the one current
// call site is `Lowerer::clone_lvalue_ir`, which re-stamps
// `start_loc`/`ast_back` to the CLONE's source context after the
// blanket copy.
// Sentinel for `IrNodePayload::ctor_inits_slot` (#764): the statement
// is a DELEGATING constructor call, so per [class.base.init]/6 it
// initialises the complete object — every subobject is constructed
// once it returns, and none of them before.
inline constexpr int kCtorInitsAllSlots = -2;

struct IrNodePayload {
    // (Field order is packing: every IR node pays for the padding.)
    IrKind kind = IrKind::Placeholder;
    UnOp          un_op = UnOp::Neg;      // UnaryOp
    // Every value-producing node carries its type. Statement nodes
    // leave it null.
    TypePtr type = nullptr;
    SourceLocation start_loc{};
    // #951 — which translation unit `start_loc` counts lines in,
    // 1-based in argv order, copied from `NodePayload::tu_index` by
    // `make_node`. A `SourceLocation` restarts at line 1 in every TU,
    // so under `--program` a bare `line:col` names as many candidate
    // positions as there are inputs and locating a trap meant grepping
    // all of them by hand. ZERO means "single-TU run, or a node
    // synthesised after lowering" — the same convention the AST field
    // uses — and is what keeps every existing single-TU golden
    // byte-identical: `format_ir_loc` prints a file only for a
    // NON-zero index. It lives in the payload because a coordinate
    // must survive every copy that keeps `start_loc`; the one copier
    // that RE-stamps the location (`clone_lvalue_ir`) re-stamps this
    // with it, since a line number and the file it counts in are one
    // fact, not two.
    std::uint32_t tu_index = 0;
    // Optional back-pointer to the source AST. Always set for
    // `Placeholder`; best-effort elsewhere.
    const ::Node* ast_back = nullptr;
    // ----- Per-kind payloads -----
    std::int64_t  int_value = 0;          // IntConst
    double        float_value = 0.0;      // FloatConst
    Variable*     var_ref = nullptr;      // VarRef, VarDecl
    GlobalVar*    global_ref = nullptr;   // GlobalRef
    Function*     callee = nullptr;       // Call
    Class*        class_ref = nullptr;    // Construct, FieldAccess.owner
    std::uint32_t field_index = 0;        // FieldAccess
    // FuncAddr, Placeholder: the name of several functions, taken where no
    // target type was known yet. 1 + the index of the set in the lowering's
    // list; the edge that converts the value selects one ([over.over]).
    std::uint32_t overload_set = 0;
    BinOp         bin_op = BinOp::Add;    // BinaryOp
    std::string_view placeholder_reason;  // Placeholder
    std::string_view label_name;          // Goto, Label
    std::string_view text;                // StringConst — decoded bytes
    // Call to a ctor whose `most_derived_local` we want to bind to
    // `false`: the call is initialising a base subobject as part of
    // a derived ctor's prologue, NOT a complete-object construction.
    // Default `false` means most-derived; the prologue sets it
    // `true` on the base-ctor calls it emits.
    bool ctor_subobject_call = false;
    // #2300 T7d-3 (#2268 item 3) — the call of a DELEGATING constructor's
    // target ([class.base.init]/6): it builds the same object the
    // delegating constructor was entered for, so it inherits that
    // activation's most-derivedness (a base subobject's target must not
    // initialise the virtual bases again) and its construction context.
    bool ctor_delegating_call = false;
    // `Construct` children fill the POSITIONAL ELEMENT LIST of an
    // aggregate — its direct base subobjects in declaration order
    // first, then its own non-static data members ([dcl.init.aggr]/2)
    // — instead of the default own-members-only mapping. Set by
    // `lower_class_construct_with_bases` for a prvalue aggregate whose
    // class has base slots carrying state (#667); the interpreter's
    // `assemble_construct` reads it to place the children.
    bool construct_covers_bases = false;
    // #2431 — on a CHILD of an aggregate `Construct` whose element is a
    // union group (one element however many members, #675): the field
    // index of the member it initialises, recorded where the lowering
    // knows it — a designator naming a member other than the group's
    // first (`U{.d = 2.5}`). -1 (every other node): the slot's own field,
    // i.e. the group's FIRST member ([dcl.init.aggr]/16), the value
    // converted to its type on the store. The executor stores through it
    // (`assemble_construct`); it never infers the member from the value.
    std::int32_t union_member = -1;
    // #1050 — on an `Assign` whose LHS is a class object: the ownership
    // funnel's assignment leg (`Lowerer::own_assign_trivial`,
    // lower_byval.cpp) decided that the class's selected copy / move
    // assignment operator is TRIVIAL ([class.copy.assign]/9), so the
    // bitwise store IS the assignment ([class.copy.assign]/12 copies
    // the object representation). 1 = selected for an lvalue RHS (the
    // copy operator), 2 = for an rvalue RHS (move, falling back to
    // copy). 3 = a CONSTRUCTING `Assign` — placement `::new (p) T(x)`,
    // whose object is built by a store into `*p` — for a class whose
    // copy / move CONSTRUCTOR is trivial (a dtor-only class, the D5 row
    // of docs/design/by-value-param-ownership.md: `own_new_init`
    // declines and the store IS the trivial copy construction) — and
    // (#2300 T7a) the store of a SCALAR placement new, which reuses the
    // storage in the executor's byte heap (ending a class object that
    // lived there, [basic.life]/1.5). 4 = an
    // assignment whose selected operator is DELETED, kept because the
    // refusal is DEFERRED (#493: an eagerly materialised member body a
    // conforming compiler never instantiates; the flushed error rejects
    // the program if the body is called). 5 = an assignment to a class
    // object the leg could NOT route (its operator is not trivial, yet
    // the store is bitwise) — the census counts it bad whatever the
    // RHS's shape. 0 =
    // neither; every other constructing `Assign` (aggregate element,
    // mem-init, array element, a coroutine-frame store desugared from an
    // initialization — ast.h `is_init_assign`) stays 0. Read by the
    // `CPPLET_DBG_OWNERSHIP` census, which re-asks the SAME predicate
    // before it exempts the node, and (#2070) by the interpreter's
    // `is_assignment_store` (cps_interp.cpp): 1 / 2 / 4 / 5 mark an
    // ASSIGNMENT to a live object, stored in place so pointers into the
    // object stay valid; 0 a CONSTRUCTING store, which adopts its source
    // object (w61); 3 the placement-new store, which constructs INTO the
    // storage (#2097: [basic.life]/8).
    std::uint8_t trivial_bitwise = 0;
    // #1047 — on an array `New` carrying a braced initializer
    // (`new T[3]{x}`): how many LEADING elements the brace list
    // initialises. The lowerer emits an explicit store per covered
    // element (lower_call.cpp), so the interpreter's per-element
    // default-constructor loop (#426, `KNewArrayCtor`) must start
    // AFTER them: [expr.new]/24 copy-initialises a covered element
    // from its initializer and value-initialises only the tail, and
    // running the default ctor first meant two constructions and one
    // destruction per covered element — for an owning class, the
    // default ctor's resource leaked under the store. Zero means "no
    // brace list", the pre-#1047 behaviour (every element gets the
    // ctor). It is a COUNT, not an index, and it is clamped against
    // the runtime element count by the consumer.
    std::uint32_t new_array_init_count = 0;
    // #2300 T7c-2c review r3 (S1) — on an `ExprBlock`: the braced
    // `new T[n]{…}` sequence (the allocation into `var_ref`, then one store
    // per covered element), which the executor guards so an exception out
    // of a store destroys the elements built and frees the storage
    // ([expr.new]/26).
    bool new_array_init_block = false;
    // On a `VarDecl` with no initializer: the storage of an object the next
    // statement builds whole (the arms of a conditional,
    // `Lowerer::yield_conditional_slot`): nothing is initialised here.
    bool bare_storage = false;
    // On a `Call` / `VirtualCall` of two operands: an overloaded assignment
    // operator written as an operator, `a = b`, `a += b`. The right operand is
    // sequenced before the left one ([over.match.oper]/2, [expr.ass]/1).
    bool right_operand_first = false;
    // [except.ctor]/2 (#696) — construction-progress tracking for
    // block-scope objects. A constructor-call STATEMENT carries
    // `(ctor_progress_var, ctor_progress_index)` with
    // `ctor_progress_guard == false`: reaching the end of that
    // statement marks the slot constructed in the current activation.
    // The matching scope-exit destructor statement carries the SAME
    // pair with `ctor_progress_guard == true` and is skipped unless
    // the slot is marked — so an object whose constructor threw, and
    // every array slot the aborted sequence never reached, is not
    // destroyed. `ctor_progress_index` is the flat element index for
    // an array local, 0 for a single object; a null
    // `ctor_progress_var` means "untracked" (always destroy), which is
    // what every initialisation route that emits no ctor call leaves
    // behind.
    Variable* ctor_progress_var = nullptr;
    int       ctor_progress_index = -1;
    bool      ctor_progress_guard = false;
    // N on the statement that completes the last of the N elements of a list's
    // array, which ends at two places among the temporaries of its elements'
    // initializers: before them when it is complete, behind them when an
    // element threw. The slots 0..N-1 pass to N..2N-1 here
    // (`Lowerer::emit_frame_temp_dtors`).
    int       ctor_progress_whole = 0;
    // [except.ctor]/3 (#764) — this constructor-prologue STATEMENT
    // completes the construction of the owning class's subobject at
    // flattened slot `ctor_inits_slot` of `Class::fields` (base
    // subobjects and own members share that one index space, laid out
    // in [class.base.init]/13 construction order). -1 means "this
    // statement finishes no subobject"; `kCtorInitsAllSlots` marks a
    // DELEGATING constructor call, which finishes the complete object
    // in one step. Read only by
    // `Lowerer::wrap_ctors_for_subobject_unwind`, which turns the
    // stamps into the nested try/cleanup ladder that destroys what was
    // already built when a later step throws.
    int       ctor_inits_slot = -1;
    // #704 — this `VarDecl` materialises bare storage for an object
    // that a constructor call (or the aggregate-init assign sequence)
    // emitted in the SAME block initialises next. A backend's default
    // construction must then skip the slots marked in
    // `Class::field_init_sibling` — the follow-up re-evaluates those
    // initializers in place, and evaluating twice duplicates their
    // side effects.
    bool ctor_init_storage = false;
    // The whole local constinit declaration, including class construction.
    bool requires_constant_init = false;
    // #810 — produced by lowering a cast EXPRESSION. A cast to a reference
    // to another class (`reinterpret_cast<B&>(a)`) lowers to its operand,
    // whose type is still the operand's own: `type` is no proof of what the
    // source expression is.
    bool from_cast = false;
    bool bool_value = false;  // BoolConst; on a New: value-initialise;
                              // on a Call: it is constant-evaluated
                              // (mark_constant_evaluated);
                              // on an If: `if constexpr`;
                              // on a Delete: the storage goes, its object
                              // has ended (a coroutine frame), or its
                              // elements have (the array form);
                              // on an aggregate Construct: `T()`,
                              // zero-initialised (padding too);
                              // on a Materialize: a copy of another
                              // temporary (`copies_other_temporary`);
                              // on a VarDecl: members zeroed
                              // (an array new with an initializer,
                              // #2300 T7a); on a VarDecl with no
                              // initializer child: value-initialise
                              // the storage before the element
                              // stores that follow (an array's
                              // brace list, #2300 T7b)
};

struct IrNode : IrNodePayload {
    // Structural fields a copy must NOT blanket-carry — each copier
    // owns its recursion (#477; the [E3]-style exclusion from #472).
    std::vector<IrNodePtr> children;

    // Scope-exit destructor calls for a `Block` (and for the synthetic
    // wrap-Block that `lower_for` builds around for-init). Populated by
    // the lowerer in reverse-construction order: index 0 fires first.
    // The interpreter runs `cleanup` on *every* exit from the Block —
    // normal completion, Return, Break, Continue, (and Throw / Goto
    // once those land) — so RAII unwinding is uniform across all flow
    // statuses. Empty for Block-like IR that owns no class-typed
    // locals.
    std::vector<IrNodePtr> cleanup;
};

// #1184 — THE predicate for "this `Construct` CALLS a constructor into
// its own slot", shared by the lowerer (which stamps the node's
// `ctor_progress_*` so the temporary's dtor can be guarded) and by the
// interpreter's `construct_enter` (which takes the ctor-call path and
// arms that slot when the ctor returns). The two MUST agree: a node the
// lowerer guards but the interpreter does not arm would leak, and one
// armed but unguarded would simply not benefit. Keep it one function.
inline bool construct_calls_ctor(const IrNode& n) {
    return n.kind == IrKind::Construct
           && n.class_ref != nullptr
           && n.callee != nullptr
           && n.var_ref != nullptr;
}

// #2300 T7e review r1 — THE predicate for "child `i` of `n` is a
// DISCARDED-VALUE operand" ([expr]/11, [expr.context]/2): an expression
// statement's expression, or the operand of a cast to `void`. Shared by
// the untyped-operand census (lower_byval.cpp: such an operand's own type
// decides nothing, `Exempt::Discarded`) and the executor, which must agree
// with it: a discarded operand that is a bare id-expression
// (`discarded_id_expression`) applies no lvalue-to-rvalue conversion — no
// volatile is modelled — so evaluating it has no effect at all, whatever
// the variable is (an untyped one included: the census lets it through,
// and nothing may trap on it).
inline bool discarded_value_operand(const IrNode& n, std::size_t i) {
    if (i != 0) return false;
    if (n.kind == IrKind::ExprStmt) return true;
    return n.kind == IrKind::Convert && n.type && n.type->kind == TypeKind::Void;
}
inline bool discarded_id_expression(const IrNode& e) {
    return e.kind == IrKind::VarRef || e.kind == IrKind::GlobalRef;
}
// #3121 — the other glvalues [expr.context]/2 names beside the
// id-expression: a class member access, a pointer-to-member access, a
// subscript and an indirection. A discarded one applies no lvalue-to-rvalue
// conversion either, so the executor evaluates its PLACE — every operand's
// side effects (`a[i++]`, `f()->v`) — and reads nothing: `p->v;` and
// `(void)a[1]` on an indeterminate `int` are not a use ([basic.indet]/2).
// (A value-context evaluation of these kinds reads THROUGH their place —
// `KReadPlace` / `KDeref` — which is what the discarded operand skips.) A
// function lvalue `*fp` / `**fp` / `*rf` takes the place path too: its
// place is the function (`KDerefPlace`), and the VALUE dereference has no
// arm for a function pointer at all — [expr.context]/2 applies no
// function-to-pointer conversion to a discarded operand either.
//
// #3130 — and a GLVALUE conditional or comma: `b ? x : y;`,
// `(void)(b ? x : y)`, `(void)(0, x)`. The lowering leaves both arms of
// a glvalue conditional ([expr.cond]/4-5: same-category lvalue arms) as
// the glvalues themselves — a prvalue conditional's arms carry their
// conversion (`LValueToRValue`, `Convert`, a constant) — and a comma's
// `ExprBlock` ends in its right operand. Its place (`KTernaryPlace`, the
// block's tail place) evaluates the condition and the left operand and
// reads nothing.
inline bool discarded_place_expression(const IrNode& e) {
    const auto glvalue_operand = [](const IrNode* c) {
        return c && (discarded_id_expression(*c)
                     || discarded_place_expression(*c));
    };
    switch (e.kind) {
        case IrKind::FieldAccess:
        case IrKind::MemberPtrAccess:
        case IrKind::Subscript:
            return true;
        case IrKind::UnaryOp:
            return e.un_op == UnOp::Deref;
        case IrKind::Ternary:
            return e.children.size() == 3 && e.children[0]
                && glvalue_operand(e.children[1].get())
                && glvalue_operand(e.children[2].get());
        case IrKind::ExprBlock:
            return !e.children.empty()
                && glvalue_operand(e.children.back().get());
        default:
            return false;
    }
}

// #477 — THE IrNode payload copy: every scalar field, by one implicit
// base assignment, so a new payload field can never be silently
// dropped by a copier. Callers that clone into a NEW source context
// (clone_lvalue_ir) re-stamp `start_loc` / `ast_back` afterwards.
inline void copy_ir_payload(IrNode& dst, const IrNode& src) {
    static_cast<IrNodePayload&>(dst) = static_cast<const IrNodePayload&>(src);
}

// =============================================================================
// Variables, fields, classes, functions, globals
// =============================================================================

// A named storage cell — function parameter or local. Owned by the
// Function it belongs to. Referenced from IR via `VarRef::var_ref`.
struct Variable {
    std::string_view name;
    TypePtr type = nullptr;
    SourceLocation start_loc{};
    const ::Node* ast_back = nullptr;
    // Materialized full-expression temporary (`__tmp_N`, see
    // make_materialize). Statement lowering separates these from
    // declared locals so they can be destroyed at end-of-statement
    // instead of block exit (#460 follow-up).
    bool is_temp = false;
    // C10 / P2795 — `[[indeterminate]] T x;` opts out of the
    // erroneous-behavior-makes-it-defined default for uninitialized
    // locals. Tree-interp leaves the env slot absent when this is
    // set and no initializer is present, so subsequent reads trip
    // the "access to uninitialised variable" runtime diagnostic.
    bool is_indeterminate = false;
    // `static T x;` inside a function body — storage persists across
    // calls (one cell per Variable, never per call-frame) and the
    // initializer runs exactly once on first reach. Routed to a
    // backend-side persistent map keyed by Variable*, independent of
    // the call-frame env. Required for the canonical per-T tag
    // idiom (`template<class T> const void* tag(){ static char x;
    // return &x; }`) to yield a stable address.
    bool is_static = false;
    // `thread_local T x;` — one cell PER THREAD. Like `static` for
    // address stability across calls within a thread, but the cell
    // lives on the Machine instead of Shared, and each thread
    // initialises its own copy on first reach. Set in tandem with
    // (or independent of) `is_static` — the standard treats
    // `static thread_local` and bare `thread_local` identically at
    // file-scope; at function-scope, plain `thread_local` is
    // implicitly static-storage too.
    bool is_thread_local = false;
    // The strictest `alignas(…)` of the declaration ([dcl.align]), 0 when
    // it has none: the storage is aligned to at least this, whatever the
    // type asks for. Read by the backend's frame record and static blocks.
    std::int64_t align_req = 0;
    // `constexpr T x = init;` at block scope. [expr.const]/20 makes
    // the initializer MANIFESTLY CONSTANT-EVALUATED, which is
    // observable through `if consteval` / `is_constant_evaluated()`
    // (#691): the interpreter runs such an initializer in a
    // constant-evaluation sub-Machine instead of the ordinary
    // runtime descent. Also set for a `const` integer whose initializer
    // is a constant expression ([expr.const]/4).
    bool is_constexpr = false;
    // The program wrote it: then the initializer has to be one ([dcl.constexpr]/6).
    bool declared_constexpr = false;
    // #1050 B2 — this slot's ownership was decided by the ownership
    // funnel (`Lowerer::own_into`): either minted by it for a copy /
    // move, or adopted from a prvalue it elided. Purely a MEASUREMENT
    // bit — nothing in the lowerer or the interpreter branches on it;
    // `verify_by_value_args` (CPPLET_DBG_OWNERSHIP=1) uses it to state
    // the invariant the census could not before, "every class-typed
    // slot of a kind the funnel serves is a funnel-issued slot".
    bool owned_by_funnel = false;
    // w61 — the funnel built this UNREGISTERED slot (`SlotPolicy::
    // ConsumerOwns`) only to hand its object to one consumer — an
    // aggregate element, a field, an array element — through the ONE
    // read `OwnedValue::as_value` emits right after the construction.
    // No destructor runs on the slot and nothing else reads it, so that
    // read is the object's RELOCATION into the consumer
    // ([dcl.init.aggr]/4.2: the element IS copy-initialised from the
    // initializer — there is one object, not a copy of a copy): the
    // interpreter MOVES the slot's value out instead of imaging it, so
    // a pointer the class keeps into its own storage
    // (`self = &buf`) still names the element's cells.
    bool relocated_by_read = false;
    // #1050 B7 (#1002) — a temporary that OUTLIVES its full-expression
    // because a DECLARED object of the same statement refers into it: the
    // backing array of a declared `initializer_list<E> il = {…}`
    // ([dcl.init.list]/6). Still `is_temp` (it is not the declared
    // object — `declared_object_of`, #929, keys on that), but the frame
    // hands it to the enclosing scope like a declared object, and the
    // static / thread_local promotion carries it along with the object
    // instead of destroying it at the end of the initializer.
    bool lives_with_declaration = false;
    // Bound to a reference member (or the array of a list member) by an
    // aggregate initialised from a PARENTHESISED list, `A(S(1), S(2))`: no
    // declaration extends it ([class.temporary]/6.10).
    bool bound_in_parens = false;
    // A temporary materialised in a DISCARDED operand of a built-in comma
    // (`int& r = (S(), x);`): the reference cannot be bound to it, so it
    // is never one [class.temporary]/6 extends — a reference
    // declaration's frame, which otherwise keeps every temporary of its
    // initialiser alive with the reference, still destroys this one at
    // the end of the full-expression ([class.temporary]/4).
    bool discarded_operand_temp = false;
    // #2300 T7b — the executor's frame slot (docs/design/interp-byte-heap.md
    // §1.6): the byte offset of this automatic object in the frame block
    // of an activation of `frame_owner` (`Function::frame`). -1: not in a
    // frame (a static or thread_local, a variable of no function, an
    // untyped one). Computed by the backend
    // from the module's target on the owner's first activation, like
    // `Class::layout`.
    mutable std::int64_t frame_offset = -1;
    mutable const Function* frame_owner = nullptr;
    // #2300 T7e — what the frame slot's bytes ARE: the variable's own type
    // for an object, and for a BINDING — a reference, or a by-value
    // parameter of a class passed by address (D2': the caller's `&temp`) —
    // the address it holds, encoded as the reference type (`T&` for the
    // parameter). Every variable of an activation has a slot since T7e;
    // `frame_binding` marks the parameter form (a reference is one by its
    // type).
    mutable TypePtr frame_type = nullptr;
    mutable bool frame_binding = false;
    // A parameter of its frame record: bound for the whole activation.
    // Also set on a function's hidden `__most_derived` local (#2689),
    // which call_function stores at entry like a parameter.
    mutable bool frame_param = false;
    // NOTE: there is deliberately no `is_rvalue_ref_param` here any
    // more (it existed for #466). A parameter's `T&` vs `T&&` form
    // lives in its TYPE — `Type::ref_is_rvalue` — which synthesized
    // params carry as naturally as parsed ones. Ask
    // `callable_select::param_is_rvalue_ref(pv)`.
};

// Data member of a Class. Order in `Class::fields` is the field
// index used by `FieldAccess::field_index`.
struct Field {
    std::string_view name;
    TypePtr type = nullptr;
    SourceLocation start_loc{};
    // #2095 — a coroutine frame's member for a spilled local: the local's
    // own declaration constructs it, in place (`lower_init_store`), so the
    // frame's implicit default constructor leaves it alone (ast.h
    // `is_init_assign` on the member's VarDecl).
    bool constructed_by_owner = false;
    // #1129 — the member's declared `const`, the ONE cv datum IR types
    // do not carry (`TypePtr` is cv-free by construction). [expr.ref]/6
    // needs it: `E1.E2` where E2 is a const member is a CONST xvalue
    // when E1 is an rvalue, and [dcl.init.ref]/5 lets a const rvalue
    // bind only to `const T&` — so `static_cast<W&&>(w).cm` COPIES,
    // and moving it steals from a live object's const member. Read by
    // `Lowerer::member_proof_of` (lower_class_init.cpp), which answers
    // `MemberProof::Unknown` for such a field so both halves of the
    // shared value-category classifier keep their historical
    // lvalue/copy answer.
    //
    // `mutable` is NOT const ([dcl.stc]/9: a mutable member of a const
    // object is modifiable), so the collector clears the bit for one.
    // Base-subobject and virtual-base slots leave it false: a base of a
    // non-const object is not const.
    //
    // A plain member of `Class`, not of `IrNode` — so the #477
    // `IrNodePayload` / `IrNode` copy split does not apply and
    // `copy_ir_payload` needs no change. The flatten step copies
    // `Field` BY VALUE (`fields.push_back(nv_fields[k])`), so the bit
    // propagates into the flattened layout by construction, and
    // `dump.cpp` reads only `name`, so no golden moves.
    bool is_const = false;
    // #1887 — declared `mutable` ([dcl.stc]/9): a const object's mutable
    // member is NOT a const receiver. Read by `ast_receiver_is_const`.
    bool is_mutable = false;
    // #1887 — the member's declared type node (null for base / vbase
    // slots): a pointer member's POINTEE cv lives only there.
    const ::Node* type_ast = nullptr;
    // #785 — layout data, read only by the layout model (lower_type.cpp
    // `class_layout`). `bit_width` >= 0 marks a bit-field ([class.bit])
    // of that many bits (0 = the zero-width unit break); `bit_unit` is
    // its DECLARED type, whose size/alignment is the allocation unit —
    // `type` itself is narrowed to the width (#625). `bit_unnamed`: an
    // unnamed bit-field pads but does not raise the class's alignment.
    // `packed`: GNU's, on the member itself.
    bool packed = false;
    // `align_req`: the member's `alignas(N)` (0 = none). Copied BY VALUE
    // with the Field through flattening, like `is_const`.
    // `no_unique_address`: `[[no_unique_address]]` on the member — an
    // EMPTY class member then occupies no storage ([intro.object]/8,
    // the empty-base rule applied to a member).
    std::int32_t bit_width = -1;
    bool bit_unnamed = false;
    TypePtr bit_unit = nullptr;
    std::int64_t align_req = 0;
    bool no_unique_address = false;
    // #2300 T4 — the innermost ANONYMOUS struct / union member
    // ([class.union.anon], the GNU anonymous struct) this member was
    // flattened out of, null for a member declared directly in its class.
    // The layout describes each one as a member record of its own
    // (`Class::anon_records`), so `union { int i; struct { char a, b; };
    // }` puts `a` and `b` at 0 and 1 — the slot model keeps one Value per
    // member either way (#685). Copied BY VALUE with the Field.
    const ::Node* anon_anchor = nullptr;
};

struct Class {
    // #2300 T4 review N-e — the class has no definition in this program (a
    // forward declaration only, `struct Inc;`): an incomplete type, which
    // has NO layout ([basic.types.general]/5) — `alignas(Inc)`, `sizeof`
    // and a member of it are refused, never laid out as an empty class.
    // Stamped by `flatten_class_fields`.
    bool incomplete = false;
    // #2300 T4 re-review N1 — `flatten_class_fields` has built this
    // class's `fields` (bases, members, `align_req`, `incomplete`). Until
    // then the class has NO layout (`class_layout`), never the layout of
    // an empty class: an unflattened class's empty `fields` is not "no
    // members". A layout question asked while classes are being flattened
    // (an `alignas(Q<int>)` operand, a `sizeof` in a member's array bound)
    // flattens the class it names first (`Lowerer::flatten_for_layout`).
    bool flattened = false;
    // docs/design/on-use-units.md — an instance class (its ClassDecl lies
    // in an InstanceRegistry tree, a per-instance closure included): its
    // NSDMIs and its lambdas' bodies are instantiated only on use.
    // Stamped by `Lowerer::stamp_on_use_origin`.
    bool on_use = false;
    // `Lowerer::origin_unproven`, stamped with it: instance code, or code
    // whose origin the lowering cannot decide. No error in it is reported
    // without a proof of use (`UntypedSite::needs_use_proof`).
    bool origin_unproven = false;
    // The class's TYPE IDENTITY: the registry key
    // `Lowerer::qualify_class_names` spells through the one shared
    // prefix helper `canonical::spell_owner_class_prefix` (#1037 /
    // A6 of #1049) — `ns::W::Ctx`, `$tu2::Tok`, and for a template
    // instance the key the InstanceRegistry filed (`vector<int,
    // allocator<int>>`, `B::X<int>`), which is left exactly as the
    // instantiator wrote it. Two classes with the same identity are
    // the same class; `::Ctx` and `ns::W::Ctx` are not.
    //
    // USE THIS for: dumps and diagnostics, `type_info::name`
    // (`spell_runtime_type` spells a Struct as this and nothing
    // else), and any comparison against another registry key.
    std::string_view name;
    // #1037 — the name the ClassDecl actually SPELLED, before the
    // owner prefix was applied: `Ctx` for `ns::W::Ctx`, and the
    // untouched `B::X<int>` for an instance (whose registered key is
    // its own identity). It is a plain copy of the AST text, never
    // re-derived by string surgery, so a consumer that had this
    // string before A6 gets a byte-identical one after.
    //
    // USE THIS for: any comparison against a name the SOURCE wrote —
    // a mem-initializer naming a base, a `B::f()` qualifier, a
    // `using X::f;` qualifier, a parameter type's NameRef text — and
    // for the synthetic ctor/dtor `Function` names, which are spelled
    // per the class as the source names it (`~Ctx`, not
    // `~ns::W::Ctx`; the dump prefixes the owning class itself).
    // Prefer an outright `Class*` identity comparison over either
    // string wherever the AST hands you the declaration.
    std::string_view leaf;
    // #882 — the semantics aggregate predicate's verdict for this
    // class, stamped by `Lowerer::stamp_aggregate_verdicts` right
    // after class collection. Values are
    // `semantics::AggregateVerdict` as a raw int8 (ir.h stays
    // semantics-free): 0 = never stamped (no Declaration reached this
    // Class — synth closures, unresolved shapes), 1 = aggregate,
    // 2..6 = the [dcl.init.aggr]/1 leg that disqualified it. The
    // lowerer's brace-init gates currently only TRACE this bit
    // (`CPPLET_DBG_AGGR=1`); routing decisions stay on
    // `class_needs_ctor_call` until the #882 measurement lands.
    signed char aggregate_verdict = 0;
    bool is_aggregate() const { return aggregate_verdict == 1; }
    // Prevent implicit construction when every matching user ctor was pruned.
    bool has_unsatisfied_constructor = false;
    // Flattened fields in C++ layout order: each direct base's
    // flattened fields (in BaseSpec declaration order) come first,
    // then this class's own fields. Diamond inheritance (two paths to
    // the same ancestor) deliberately produces two copies — matches
    // C++ non-virtual-inheritance semantics.
    std::vector<Field> fields;
    // Parallel to `fields`. For each entry, the Class* whose own
    // member list contributed it. Used to (a) detect diamond
    // ambiguity at member-access lookup time, (b) annotate dumps.
    std::vector<Class*> field_origin;
    // Parallel to `fields`. AST pointer to the default member
    // initializer (`int x = 5;` / `int z{42};` in the class body)
    // captured at flatten time; most entries are null. Carried
    // across class-flattening passes (which copy `Field` values)
    // so the lowering pass that follows can produce IR.
    std::vector<const ::Node*> field_init_ast;
    // Parallel to `fields`. Lowered IR for the init when present.
    // Populated by `lower_member_initializers` after function
    // bodies; the interpreter's default-value path evaluates this
    // to give `S s;` the declared defaults instead of zero-init.
    std::vector<IrNodePtr> field_init_ir;
    // Parallel to `fields`; true when slot i has a default member
    // initializer and it is an EMPTY one (`T w{};`), which has no
    // `field_init_ir`: value-initialisation. `stamp_module_facts`.
    std::vector<bool> field_init_empty;
    // Parallel to `fields` (shorter when no entry is set) — the
    // destructor calls of the temporaries `field_init_ir[i]`'s
    // full-expression creates ([class.temporary]/4: a default member
    // initializer is a full-expression, [intro.execution]/5.4), a
    // `Block` the backend runs right after it in the SAME evaluation.
    // Null when none has a destructor to run.
    std::vector<IrNodePtr> field_init_cleanup;
    // #704 — parallel to `fields`; true when slot i's default member
    // initializer is the sibling-reading SCALAR shape (`int b = a *
    // 2;`) that every constructor prologue re-evaluates in place
    // (`emit_sibling_reading_member_init`), as does the aggregate
    // assign route (`emit_unsupplied_sibling_nsdmi`). A backend
    // building storage a constructor is about to run over must skip
    // the eager `field_init_ir` evaluation of these slots, or the
    // initializer's side effects run twice. Same Struct/Array/
    // Reference carve-outs as those two emitters.
    std::vector<bool> field_init_sibling;
    // #680 — receiver for a default member initializer that names a
    // SIBLING member (`struct S { int a = 3; int b = a * 2; };`).
    // Those expressions are lowered outside any function body, so
    // there is no real `this` parameter to hang the implicit member
    // access on; the lowerer synthesizes this pointer-typed Variable
    // (owned by `Module::init_temps`) and every `field_init_ir` entry
    // of this class spells a sibling read as `Deref(VarRef(here))`.
    // A backend evaluating `field_init_ir[i]` must therefore bind it
    // to the object under construction — whose slots 0..i-1 are
    // already initialised, which is exactly the set [class.base.
    // init]/13.4 lets an initializer read. Null when no initializer
    // of this class needed it.
    Variable* field_init_this = nullptr;
    // #2300 T7d-4 review r1 B1 — memo of `result_lend::default_init_
    // needs_place` (-1 not asked yet, 0 no, 1 yes); a cache, never input.
    mutable std::int8_t default_init_needs_place_memo = -1;
    mutable std::int8_t member_initialisers_memo = -1;   // `runs_member_initialisers`
    // #787 — TRUE when every constructor of this class that a run can
    // reach initialises the class's own default member initializers
    // itself: a user-written ctor through the `IrKind::NsdmiInit`
    // nodes its prologue emits ([class.base.init]/13.4 position, and
    // suppressed for any member the mem-initializer list names, /9),
    // a synthesized default ctor through the same nodes in its
    // memberwise body, a copy/move ctor through the whole-object
    // assign it starts with. A backend's storage build must then NOT
    // evaluate `field_init_ir` eagerly for this class when a ctor
    // follows — that eager pass is what used to run the initializer
    // ahead of the base ctors and a second time on top of a
    // mem-initializer. False keeps the pre-#787 eager behaviour, and
    // is deliberately the answer for every class that can be created
    // without running one of those ctors (no ctor at all, an
    // aggregate, a ctor whose body the lowerer never filled).
    bool nsdmi_ctor_owned = false;
    // #3173 — `member_ctor_owns_nsdmi`'s verdict, decided ONCE by
    // `mark_nsdmi_ctor_owned` (after constructor synthesis, before body
    // lowering): body lowering runs while user constructor bodies are
    // still pending, the interpreter after all of them exist, and the two
    // must read the same answer.
    bool member_nsdmi_ctor_owned = false;
    // Neither an aggregate nor default-constructible: whatever holds an object
    // of the class has an initializer for it, which runs a constructor. Stamped
    // by the same pass; false where a constructor template may be the default one.
    bool needs_initializer = false;
    // #1392 — [class.copy.assign]/2: "If the class definition declares
    // a move constructor or move assignment operator, the implicitly
    // declared copy assignment operator is defined as deleted." That
    // deletion leaves NO trace in `methods`: the synthesis pass's copy
    // assignment arm is gated on `!has_move`, so no Function is built
    // at all, and an enclosing class asking "is my member's copy
    // assignment deleted?" (`deleting_subobject`, lower_collect.cpp)
    // found nothing and concluded "trivial". Stamped by that same pass
    // from the class's DECLARED special members, right after it scans
    // them and BEFORE any enclosing class asks (member classes are
    // `ensure`d first), so the datum exists exactly where a Function
    // cannot. False for a class the pass never reaches (no `ast_back`,
    // a union) — one-sided like every other rule here.
    bool implicit_copy_assign_deleted = false;
    // #2964 — the implicitly-declared MOVE constructor is defined as
    // deleted ([class.copy.ctor]/10: a subobject's selected move is
    // deleted or inaccessible). Overload resolution ignores it
    // ([over.match.funcs]/8), so the synthesis keeps no Function and an
    // rvalue source falls to the copy constructor — or to a constructor
    // template that binds it better, which a reader of the DECLARED
    // members alone (`class_has_implicit_move_ctor`) would otherwise
    // take for a tie with an implicit move that is not there.
    bool implicit_move_ctor_deleted = false;
    // #2906 — a USER-DECLARED copy / move assignment operator of this
    // class-template instance whose requires-clause is not satisfied.
    // The collector keeps no Function for it (a candidate that is never
    // viable, [over.match.viable]/3), but it is still declared: it
    // suppresses the implicit copy and move assignment operators
    // ([class.copy.assign]/2, /4) and the special members those rules
    // tie to it, and an assignment that would have selected it has NO
    // viable operator — never the member-wise copy of an implicit one.
    bool copy_assign_constrained_out = false;
    bool move_assign_constrained_out = false;
    // #1012 — the constructors of this class construct the elements of its own
    // member `i`, an array of class objects, one call per element; otherwise
    // the storage build initialises them (`object_init::member_default`). The
    // one predicate is `Lowerer::array_field_lowerable`; an emitter that still
    // could not emit the calls vetoes the member below. A question per member:
    // `struct { Point p[2]; std::string s[2]; }` has one of each kind.
    std::vector<bool> array_field_ctor_owned;
    std::vector<bool> array_field_ctor_declined;
    bool array_field_owned_by_ctor(std::size_t i) const {
        return i < array_field_ctor_owned.size() && array_field_ctor_owned[i];
    }
    bool array_field_declined(std::size_t i) const {
        return i < array_field_ctor_declined.size() && array_field_ctor_declined[i];
    }
    // By-value parameter convention for this class
    // (docs/design/by-value-param-ownership.md, D2). -1 = never asked;
    // 0 = a by-value parameter of this class is a plain `Value` copy
    // (trivial copy/move and trivial destructor — the copy IS the
    // semantics); 1 = "non-trivial for the purposes of calls": the
    // CALLER constructs the parameter object as a temporary of the
    // full-expression and passes its ADDRESS, the callee's parameter
    // slot holds that address, and the caller destroys the object at
    // the end of the full-expression. Stamped once by
    // `Lowerer::class_passed_by_address` — the only writer, asked by
    // every argument site the lowerer emits, so the call side and the
    // callee's own reads agree by construction. The interpreter only
    // READS it (the two `VarRef` arms): a Struct-typed slot whose
    // payload is an address is dereferenced exactly like a reference. It decides nothing about who constructs or destroys.
    signed char passed_by_address = -1;
    // #2300 T7c — the executor's verdict "does an object of this class
    // live in bytes?" (`GuestMemory::class_repr`), computed once per run's
    // target on first ask: -1 never asked, 0 a host cell, 1 bytes. A
    // module has one target, so the cache is the class's.
    mutable signed char byte_repr_verdict = -1;
    // Parallel to `fields`. [class.union]/1: all members of a union
    // share ONE storage, so every member of the same union maps to a
    // single slot — the index of the first member of that union (its
    // "representative"). -1 for an ordinary member with storage of
    // its own. Covers both a named union class (every own member maps
    // to the first) and an anonymous union member of a class, whose
    // members are flattened into the enclosing layout ([class.union.
    // anon], #585) and so form a run inside `fields`. Members of an
    // anonymous STRUCT nested in an anonymous union keep -1: they sit
    // at distinct offsets inside the union's storage, which the
    // one-Value-per-slot model cannot express. #685.
    std::vector<int> field_union_rep;
    // #2300 T4 — every anonymous struct / union member of this class's
    // own body (`Field::anon_anchor`): its ClassDecl, the anonymous
    // member it is nested in (null: the class itself), and whether it is
    // a union. Read only by the layout (lower_type.cpp `class_layout`).
    struct AnonRecord {
        const ::Node* anchor = nullptr;
        const ::Node* parent = nullptr;
        bool is_union = false;
    };
    std::vector<AnonRecord> anon_records;
    // [dcl.init.aggr]/2 — a union is ONE element of the aggregate
    // that contains it, however many members it declares, and an
    // anonymous union's members are flattened into this layout
    // (#585) rather than nested. So exactly one slot per union group
    // — its representative — may consume a positional initializer;
    // every other member of the group is a "shadow" slot that must
    // be skipped when elements are mapped to slots. Skipping it in
    // the lowerer alone is not enough: the interpreter walks the
    // same layout to place `Construct` children, so both sides must
    // ask this question the same way (#675).
    bool is_union_shadow_slot(std::size_t i) const {
        return i < field_union_rep.size() && field_union_rep[i] >= 0
               && static_cast<std::size_t>(field_union_rep[i]) != i;
    }
    // #2431 — a layout slot that is NOT an aggregate element of its own:
    // a union's shadow member (above), or an unnamed bit-field, which is
    // not a member at all ([class.bit]/2) and so takes no initializer
    // ([dcl.init.aggr]/1). Every child -> element mapping skips it.
    bool is_element_gap(std::size_t i) const {
        return is_union_shadow_slot(i) || (i < fields.size() && fields[i].bit_unnamed);
    }
    // Non-owning back-pointers into Module::functions. Includes
    // inherited methods (each appears once per inheritance path).
    // A method is just a Function whose first parameter is `this`.
    std::vector<Function*> methods;
    // Direct base classes, in BaseSpec declaration order. Resolved
    // during class-collection phase; null entries indicate an
    // unresolvable base (forward-decl, dependent type, …).
    std::vector<Class*> bases;
    // Parallel to `bases`. True when the base was declared with the
    // `virtual` keyword. Used during field flattening / vtable
    // construction to dedupe a virtual base that is reached through
    // multiple paths so its members appear exactly once in the most-
    // derived layout.
    std::vector<bool> base_is_virtual;
    // Parallel to `bases`. True when the base-specifier was DEPENDENT
    // in the class template's pattern (`B<T>` in `template<class T>
    // struct D : B<T>`), recorded by the instantiator
    // (`SymbolTable::base_spec_was_dependent`). [temp.dep]/3: such a
    // base's scope is not examined by UNQUALIFIED lookup inside the
    // class's own member definitions — `fn` there never names
    // `B<int>::fn`; only `this->fn` / `B<T>::fn` reach it. #1940 r2.
    std::vector<bool> base_is_dependent;
    // Parallel to `bases`. True when the base is PUBLIC — either
    // spelled `public`, or unspecified in a `struct`. Only exception
    // handling consults it: [except.handle]/3 matches a handler
    // against a base of the thrown type only when that base is
    // public, so `catch (const B&)` must NOT catch a `D : private B`.
    // Every other consumer of `bases` (member lookup, layout, vtable
    // construction) walks all edges regardless of access. #568.
    std::vector<bool> base_is_public;
    // Transitive set of virtual base subobjects, in deterministic
    // (declaration-order DFS) order. Each Class* appears at most once;
    // its `nv_fields` get inlined at the front of `fields` so the
    // most-derived layout carries one shared copy regardless of how
    // many paths reach it. Empty for classes with no virtual bases
    // anywhere in their ancestry.
    std::vector<Class*> virtual_subobjects;
    // "Non-virtual portion" of this class — what gets embedded when
    // this class appears as a non-virtual base of some derived. Equals
    // (for each direct non-virtual base B: B's nv_fields), followed by
    // this class's own fields. For classes without virtual ancestors
    // anywhere, `nv_fields` == `fields`.
    std::vector<Field> nv_fields;
    std::vector<Class*> nv_field_origin;
    std::vector<const ::Node*> nv_field_init_ast;
    // Parallel to `nv_fields`; same meaning as `field_union_rep`, in
    // `nv_fields` coordinates (step 3 rebases it onto `fields`).
    std::vector<int> nv_field_union_rep;
    // Virtual-method dispatch table. Built by `build_vtables` after
    // `flatten_class_methods`. Indexed by slot; each entry holds the
    // most-derived override visible to this class. Single-inheritance
    // chains preserve slot positions base ↔ derived, so backends can
    // index by slot directly. Empty for classes without virtuals.
    std::vector<Function*> vtable;
    // The class is dynamic ([class.virtual]/1) by its declarations: set for
    // a class whose layout is asked for while classes are still flattened
    // (`alignas(T)`), before its `vtable` is built.
    bool declared_dynamic = false;
    // #2300 T7d-1 — the class's virtual functions as the C++ ABI reads
    // them (`target::VirtualSet`: the ones it declares, in declaration
    // order, each with every base function it overrides) and its vtable
    // GROUP (`CXXABI::vtable_layout`), built once by
    // `Lowerer::build_abi_vtables` at the end of lowering for every
    // dynamic class with a layout. `abi_virtual_fns` is parallel to
    // `abi_virtuals.functions`. `vtable` above stays cpplet's overrider
    // table; every SLOT number the target sees — the Virtual form of a
    // member function pointer — is this layout's.
    ::target::VirtualSet abi_virtuals;
    std::vector<Function*> abi_virtual_fns;
    ::target::VTableLayout abi_vtables;
    bool abi_virtuals_built = false;
    // ---- Stamped by `stamp_module_facts`, as on `Function`.
    //
    // Default-initialising an object of the class calls no usable
    // constructor (`callable_select::class_lacks_default_ctor`).
    bool lacks_default_ctor = false;
    // A coroutine frame class: the function that runs the coroutine from
    // its `state` (null when it has no body), and the promise's
    // `unhandled_exception` (null when there is none to call).
    const Function* coro_resume = nullptr;
    const Function* coro_unhandled_exception = nullptr;
    // ----
    SourceLocation start_loc{};
    const ::Node* ast_back = nullptr;
    // #785 — the class's own `alignas(N)` (0 = none), stamped by
    // `flatten_class_fields`.
    std::int64_t align_req = 0;
    // #2300 T4 (review B1) — the facts of the class's declaration that the
    // C++ ABI's "POD for the purpose of layout" rule reads
    // (`semantics::class_decl_facts`, stamped next to `aggregate_verdict`;
    // never stamped for a synthesised closure, whose defaults describe a
    // plain aggregate). The rule is the ABI's (`itanium_pod_for_layout`); only a
    // NON-POD base or potentially-overlapping member lends its tail padding.
    ::target::ClassDeclFacts decl_facts;
    // #785 — the layout cache `class_layout` (lower_type.cpp) fills.
    // Keyed on what can still change after it was first asked (the
    // field count, and whether the class has a vptr — the vtable is
    // built after flattening), so an early ask is recomputed rather
    // than served stale. `precompute_class_layouts` fills every entry
    // before the interpreter runs, which then only reads it.
    //
    // #2300 T4 — the numbers are the target C++ ABI's
    // (`CXXABI::layout`): `shape` is this class as the engine sees it
    // (its direct bases, its own members; each anonymous struct / union
    // member is a member record of its own, `groups`, built from
    // `anon_records`),
    // `record` the engine's answer, and `offsets` that answer mapped
    // back onto `fields` (a virtual-base slot, a base slot, a member).
    // `shape` and `record` are stable (the Class is), so another class's
    // shape names this one by their addresses.
    struct AnonLayout {
        ::target::RecordShape shape;
        ::target::RecordLayout layout;
    };
    struct Layout {
        bool valid = false;
        bool computing = false;
        std::size_t nfields = 0;
        bool dynamic = false;
        bool flattened = false;     // the class's, when computed
        ::target::RecordShape shape;
        ::target::RecordLayout record;
        std::vector<std::unique_ptr<AnonLayout>> groups;
        std::vector<std::int64_t> offsets;  // parallel to `fields`
        // #2300 T7c — parallel to `fields`: a bit-field's first bit past
        // its `offsets` byte (0 for every other slot).
        std::vector<std::int64_t> bit_shifts;
    };
    mutable Layout layout;
};

struct GlobalVar {
    std::string_view name;
    TypePtr type = nullptr;
    IrNodePtr init;   // optional initializer expression
    // [class.temporary]/4 — the destructor calls of the temporaries the
    // initializer's full-expression creates (a `Block` of them, last
    // created first), run by the backend right after `init` in the SAME
    // evaluation, whose activation owns their `Module::init_temps`
    // storage. Null when no temporary has a destructor to run. A
    // temporary bound to a reference global lives as long as the
    // reference ([class.temporary]/6) and is never listed.
    IrNodePtr init_cleanup;
    SourceLocation start_loc{};
    const ::Node* ast_back = nullptr;
    // `thread_local T g;` at namespace scope — each thread gets its
    // own cell, lazily initialised on first access from that thread.
    // The cell lives on the per-Machine map, not on Shared, so
    // worker threads don't see main's value (or each other's).
    bool is_thread_local = false;
    // `Variable::align_req` of a namespace-scope variable or a static data
    // member.
    std::int64_t align_req = 0;
    // Made by the lowering for the initialiser that names it (the array
    // behind an `initializer_list`): initialised when that one is.
    bool part_of_initializer = false;
    // The program only DECLARES it (`extern const T g;`): no object is
    // initialised by the declaration.
    bool declared_only = false;
    // `constexpr T g = init;` — same [expr.const]/20 rule as
    // `Variable::is_constexpr` (#691): the initializer is manifestly
    // constant-evaluated, so the sub-Machine that computes it runs in
    // constant-evaluation mode.
    bool is_constexpr = false;
    // A static data member (`is_constexpr` stays false for one) that is declared `constexpr`, or that
    // a definition outside a class template may make so: `template <class T> constexpr P C<T>::p = …;`.
    bool maybe_constexpr = false;
    // constinit requires constant initialization without making the object const.
    bool is_constinit = false;
    // No constant expression reads or changes it (`semantics::is_run_time_variable`). Not for a
    // variable of std/. `Lowerer::stamp_run_time_functions`.
    bool never_constant = false;
    // [basic.start.dynamic]/2 — a non-inline, non-templated namespace-
    // scope definition (`Lowerer::collect_globals_inner`): its dynamic
    // initialisation, if any, is ORDERED by definition position.
    bool init_ordered = false;
    // An implicitly instantiated static member definition is needed only
    // when reached code names its storage. Source definitions remain roots.
    bool definition_on_use = false;
    // Its definition is needed ([temp.inst]/4): instantiated code names it, so it
    // is initialised at startup like any other, evaluated there or not
    // (`(void)W<int>::registered;`).
    bool definition_needed = false;
    bool initialised_at_startup() const { return !definition_on_use || definition_needed; }
    // …and its initialiser is provably NOT a constant expression
    // (`Lowerer::stamp_ordered_dynamic_init`): the variable is
    // zero-initialised first and initialised at its own turn, so an
    // earlier global's initialiser reading it sees zero. The backend's
    // startup loop (`init_globals_eagerly`) is the one reader.
    bool ordered_dynamic_init = false;
};

struct Function {
    std::string_view name;
    TypePtr return_type = nullptr;
    // docs/design/on-use-units.md — this body is INSTANCE code (its
    // declaration lies in an InstanceRegistry tree, or it is a synthesised
    // member of such a class): C++ instantiates it only on use
    // ([temp.inst]/3). Stamped by `Lowerer::stamp_on_use_origin`; read by
    // the deferred-diagnostic flush and `drop_unreferenced_instance_bodies`.
    bool on_use = false;
    // As `Class::origin_unproven`: such a body is never a root of the walk
    // that proves a use (`ReachWalker::instantiated_only`).
    bool origin_unproven = false;
    // The body of a lambda that is not generic: instantiated with its
    // lambda-expression, so reached wherever a closure object is created.
    bool plain_lambda_body = false;
    // The function this one, a member of a class within it, is instantiated
    // with, called or not (CWG1484).
    const Function* instantiated_with = nullptr;
    // #1283 C2 (b) — the AST node the declared return type was lowered
    // FROM. `return_type` alone can no longer answer "is the return a
    // reference?": since C2 a reference whose pointee did not lower is
    // an honest null rather than a `(Reference ?)` half-type, and the
    // return route read the bind-vs-copy bit off exactly that. Null for
    // every synthesised function (constructors, destructors, the
    // implicit closure members) — those have no declared return type
    // node and never declare a reference return.
    const ::Node* ret_type_ast = nullptr;
    std::vector<std::unique_ptr<Variable>> params;
    // All locals, including those declared mid-body. Allocated up-
    // front so `VarRef` can point at them stably. `VarDecl` IR nodes
    // mark "initialise this var now" and reference the entry.
    std::vector<std::unique_ptr<Variable>> locals;
    // #2300 T7b — the executor's frame record: every byte-representable
    // parameter and local (temporaries included) at its target-layout
    // offset (`Variable::frame_offset`), laid out once by the backend on
    // the first activation. One block of `size` bytes per activation,
    // released when the activation ends; no block when `size` is 0.
    struct FrameLayout {
        bool valid = false;
        std::uint64_t size = 0;
        std::uint64_t align = 1;
    };
    mutable FrameLayout frame;
    IrNodePtr body;   // null = declaration only (extern)
    Class*    owning_class = nullptr;  // non-null for methods
    bool is_constexpr = false;
    bool is_consteval = false;
    bool is_inline = false;
    // Written by the program without `constexpr` and `consteval`: a call of it is
    // no constant expression ([expr.const]/5.2). False when that is not proven:
    // for an implicit or defaulted function, the call operator of a lambda, and for
    // the functions of std/, where `constexpr` may be missing.
    // `Lowerer::stamp_run_time_functions`.
    bool never_constant = false;
    // A bodyless stub `Lowerer::register_cpplet_intrinsic_stubs` synthesised
    // for a compiler-builtin function declaration (`__cpplet_*`,
    // `__builtin_unreachable`, `__builtin_trap`): `--dump-tree-ir` hides it
    // as scaffolding. What the function DOES is `intrinsic` below.
    bool is_intrinsic_stub = false;
    // ---- Stamped by `stamp_module_facts` at the end of lowering, for the
    // consumers of the finished module. During lowering they are unset:
    // ask `callable_select` there.
    //
    // The operation the implementation provides for a call of this function
    // (`None`: its body, if it has one).
    Intrinsic intrinsic = Intrinsic::None;
    // Defined as deleted, by the program or implicitly.
    bool is_deleted = false;
    // `= default`, on the first declaration or outside the class.
    bool is_explicitly_defaulted = false;
    // The compiler provides the definition: implicitly declared, or
    // explicitly defaulted.
    bool is_compiler_defined = false;
    // Non-empty for a constructor that is declared and has no definition
    // here: the trap's text.
    std::string undefined_ctor_reason;
    // ----
    // C++ `virtual` modifier on the method's declaration. Carried to
    // backends so member-call sites can route through dynamic dispatch
    // instead of a static `Call`. Derived overrides retain the slot
    // — virtual-call lookup walks the receiver's actual class.
    bool is_virtual = false;
    // True when this Function represents a destructor (`~T`). Naming
    // a destructor differs from naming an ordinary method (the name
    // tracks the owning class, so `~A` and `~B` never collide), so
    // override matching uses the flag instead of the name. No runtime
    // semantics are attached yet — destructors aren't invoked on
    // scope exit / `delete` until Phase 5+ wires RAII.
    bool is_destructor = false;
    // #928 — a DEFINITION for this Function has been found and its
    // body lowering is queued in `pending_bodies_`, but that queue
    // has not reached it yet. Only ever set for an OUT-OF-LINE
    // definition, because that is the one case the ast_back shape
    // cannot express: `ast_back` stays the in-class `CtorDecl`, so
    // every "will this be callable at runtime" predicate in the
    // lowerer — they all spell some variant of `ast_back is a
    // CtorDef, or a body is already there` — read it as
    // declared-only and silently refused the call. Whether the
    // predicate is asked BEFORE or AFTER the body lands is pure
    // collection order, which is why the same program compiled
    // correctly with the definition above `main` and silently wrong
    // with it below. #2075 — out-of-line METHOD definitions set it too
    // (an in-class `FuncDecl` + a queued body): the memberwise
    // assignment synthesis' `find_own_assign` asks before the queue
    // runs, and read `Box& Box::operator=(const Box&)` as uncallable.
    bool has_pending_definition = false;
    // Defaults may be added on an out-of-line member definition.
    const ::Node* out_of_line_definition = nullptr;
    // #1053 — an OUT-OF-LINE `A::A() = default;` / `A::~A() = default;`
    // / `T& A::operator=(const A&) = default;` was found for this
    // Function. `ast_back` stays the in-class DECLARATION, which
    // carries no `is_defaulted` (the `= default` is on the definition,
    // a different node), so the memberwise synthesis in
    // `synthesize_implicit_constructors` / `_destructors` — keyed on
    // `ast_back->is_defaulted && !body` — never fired and the class got
    // an EMPTY body instead of the member walk. This flag is the
    // out-of-line half of that key; read it through
    // `callable_select::is_explicitly_defaulted`, never on its own, so
    // the in-class and out-of-line forms stay ONE synthesis. Set by
    // `collect_out_of_line_constructor` and the out-of-line branch of
    // `collect_one_function` (copy/move ctor, `operator=`); NOT by
    // `collect_out_of_line_destructor` — a defaulted out-of-line dtor
    // still queues its empty Block, which is correct because member
    // destruction is patched into every dtor body afterwards (#1053
    // review finding 1).
    bool defaulted_out_of_line = false;
    // #1337 — [class.copy.ctor]/10, [class.copy.assign]/7: this
    // special member is DEFINED AS DELETED because a base or
    // non-static data member's corresponding special member is
    // deleted (or has no callable definition). A user `= delete`
    // carries that fact on its own AST node (`Node::is_deleted`); an
    // IMPLICITLY declared member has no AST node of its own — its
    // `ast_back` is the CLASS anchor, shared with every sibling — and
    // an explicitly `= default`ed one has a node that says
    // `is_defaulted`, not `is_deleted`. So the deletion lives here,
    // and every consumer asks `callable_select::is_deleted_function`,
    // which reads BOTH spellings. Before this the synthesis simply
    // DISCARDED the function ("no subobject needs a call, so the
    // class copies bitwise") and the class ended up with no copy
    // member at all: `struct Q { unique_ptr<int> u; }; Q b = a;`
    // silently moved and `b = a;` silently bit-copied, giving two
    // owners of one cell where clang rejects the program.
    bool implicitly_deleted = false;
    // Why (`member 'u' of 'unique_ptr<int>' …`) — the subobject that
    // deleted it, for the diagnostic at the USE site.
    std::string implicit_deleted_reason;
    // #2075 — this Function is an IMPLICITLY-declared special member
    // the synthesis minted (`synthesize_implicit_constructors`'
    // `new_ctor_fn` / `new_assign_fn`), never one the program
    // declared. [class.copy.assign]/2 asks about USER-declared move
    // members only, and the synthesis is re-run for late-seen classes
    // (#1127): a second scan of `c->methods` then meets the implicit
    // move ctor the FIRST run built. Read through
    // `is_user_declared_special` (lower_collect.cpp) only.
    bool implicitly_declared = false;
    // #2927 — an INHERITED constructor (`using B::B;`, the forwarder
    // `synthesize_implicit_constructors` mints): the base constructor it
    // names. Its `ast_back` is the derived class's anchor, and its access
    // is that base constructor's ([namespace.udecl]/19), not the
    // using-declaration's — `Lowerer::report_inaccessible_ctor_pick`
    // reads it.
    const Function* inherited_from = nullptr;
    // #3334 — on an inherited constructor: another one the class inherits
    // with the same parameter types and no rule of [over.match.best] orders
    // the two (`using A::A; using B::B;` over `A(int)` and `B(int)`).
    // Declaring both is fine; an initialisation that selects this one is
    // ambiguous (`Lowerer::report_ambiguous_inherited_ctor_pick`).
    const Function* ambiguous_with = nullptr;
    // Set on Functions synthesised from `CtorDef` / `CtorDecl`. The
    // ctor has a hidden `this` first param and returns void.
    // `lower_var_decl` reads this when picking which Function to
    // dispatch to for `A a{args}` / `A a(args)` brace / paren-init.
    bool is_constructor = false;
    // #656 — `explicit` on the declaration. Threaded from the
    // DeclModifierList by `collect_mods`. Consumed today only by the
    // #619 built-in-operand picker, which must not reach an explicit
    // conversion function ([over.match.conv]/1: explicit conversion
    // functions are candidates only for direct-initialisation and
    // contextual conversions). #1062 added the constructor side:
    // `pick_constructor_by_types(…, allow_explicit=false)` drops
    // explicit ctors from the candidate set of a COPY-initialisation
    // ([over.match.copy]/1), which is what `convert_arg_via_ctor` asks
    // for at every argument / element / base-slot site. What still
    // ignores it is `apply_user_conversion`'s CONVERSION-OPERATOR arm
    // at those same sites — silence there is not validity, it is an
    // unclosed accepts-invalid hole.
    bool is_explicit = false;
    // CB-155 — set on Functions that were synthesised via
    // member-template ctor instantiation
    // (`try_instantiate_ctor_template`). Distinguishes a per-T
    // instance from a user-declared concrete ctor so the picker
    // doesn't accidentally reuse the int instance to construct
    // from a double arg (silently baking `sizeof(int)` into the
    // double-typed object). When set, `pick_constructor` requires
    // exact param-type match for each arg or falls through to
    // re-instantiate.
    bool is_template_instance = false;
    // #569 — trailing requires-clause on a (non-template) member of
    // a class template. Members whose NON-dependent clause evaluated
    // FALSE are dropped at collection time and never appear in the
    // method list; the two flags describe the survivors:
    //   constraint_satisfied — non-dependent clause evaluated TRUE
    //     (an instance member). Beats an unconstrained same-name
    //     sibling in `find_method` — the more-constrained overload
    //     wins ([over.match.best]).
    //   constraint_dependent — the clause still names dependent
    //     template params (the PRIMARY's speculative lowering, e.g.
    //     ranges::repeat_view's constrained `end`). Undecidable
    //     here; `find_method` prefers an unconstrained sibling
    //     instead of reporting an ambiguous member. Instances lower
    //     their own substituted copies, so the primary's pick is
    //     never what runs for a concrete object.
    bool constraint_satisfied = false;
    bool constraint_dependent = false;
    // Synthetic local that carries the `__most_derived` flag for a
    // ctor's frame (Itanium-style "complete vs sub-object" ctor
    // discrimination, per [class.base.init]/13 — virtual bases are
    // initialised only by the most-derived class). Populated for
    // every ctor whose owning_class has direct bases OR transitive
    // virtual subobjects; null otherwise. The prologue's virtual-
    // base init block reads it via `VarRef(most_derived_local)` and
    // skips when false. The IR backend (tree-interp) binds it at
    // frame setup from the Call's `ctor_subobject_call` flag.
    Variable* most_derived_local = nullptr;
    // #787 — this ctor's body is the memberwise one
    // `synthesize_implicit_constructors` builds for a default (kind 0)
    // construction, so it carries the `IrKind::NsdmiInit` nodes that
    // apply the class's own default member initialisers. Read by
    // `mark_nsdmi_ctor_owned` when deciding whether EVERY reachable
    // ctor of the class initialises them itself.
    bool synth_default_ctor_body = false;
    // B5: non-throwing exception specification (`noexcept`,
    // `noexcept(true)`, legacy `throw()`). Threaded from
    // `Declaration::is_noexcept` by lowering. The interpreter's
    // `run_function` checks this on a `PendingException` escape and
    // converts it to terminate per [except.spec]/9.
    bool is_noexcept = false;
    // #2633 — a destructor with no noexcept-specifier (implicitly
    // declared, or declared / defaulted without one): its exception
    // specification is not written but decided by its subobjects'
    // destructors ([except.spec]/8), once every class has its
    // destructor (`decide_implicit_destructor_exception_specs`).
    bool noexcept_unwritten = false;
    // Trailing `const` qualifier on a non-static member function — the
    // FuncDef's `keyword_id == Const` after the parameter list.
    // Distinguishes the `T begin()` / `T begin() const` overload pair
    // at the IR member-lookup site, where the receiver's const-ness
    // selects one or the other.
    bool is_const_method = false;
    // Ref-qualifier on a member function ([dcl.fct]/1), mirrored from
    // the FuncDef's `punct_id`. Selects among the `optional` /
    // `expected` 4-way monadic-op overload set by the receiver's value
    // category: an lvalue binds `&` (and `const&`), an rvalue binds
    // `&&` (and `const&&`). CB-162.
    enum class RefQualifier { None, Lvalue, Rvalue };
    RefQualifier ref_qualifier = RefQualifier::None;
    // `static` member function — no implicit `this` param, calls
    // through `Cls::name(args)` skip the receiver-binding step.
    // Set in tandem with `owning_class` for methods declared
    // `static` inside a class body.
    bool is_static = false;
    // C++26 / P2900 (C2) — `pre` / `post` clauses lifted from
    // the source FuncDef's `ContractClause` children. Pointers
    // borrow from the AST owned by the parser and stay valid for
    // the SymbolTable's lifetime. IR-lowering reads them at body
    // entry (pre) and at every return site (post).
    std::vector<const ::Node*> contract_clauses;
    // C++26 / P2900 — synthetic Variable* binding for the result
    // name of a `post(r: cond)` clause. Null unless at least one
    // post clause uses the result-name form. Populated lazily by
    // lower_return when it first needs to evaluate a post cond
    // against the return value.
    Variable* contract_result_local = nullptr;
    // Slot in `owning_class->vtable`. -1 when the method is not in
    // any vtable (non-virtual, or pre-`build_vtables`). For an
    // overriding method, `vtable_slot` equals the base method's slot
    // (same position in the inherited vtable). Backends index
    // `dyn_class->vtable[slot]` for O(1) virtual dispatch.
    int vtable_slot = -1;
    // #1411 — the NAMESPACE (or global) scope this FREE function's name
    // lives in, as an opaque identity token. `Function::name` is the
    // bare identifier: `a::g` and `b::g` both dump as `Function g` and
    // both answer `same_signature`, so every "are these two Functions
    // the SAME entity" question — `prefer_definition_over_declaration`
    // (CB-167), the [over.over] ambiguity guard, the
    // declaration/definition collapse in `lower_name_ref` — used to
    // read two unrelated namespaces' functions as one, silently linking
    // a call to `a::g()` to `b::g`'s body. A `Scope*` is the right
    // token because scope identity survives what a string cannot: a
    // namespace REOPENED in another block (or, under `--program`, in
    // another TU) is ONE `Scope`, an unnamed namespace is one
    // `anon_namespace_scope`, and an inline namespace is its own scope
    // exactly as [namespace.def]/8 says.
    //
    // Null means "not known" and every consumer then falls back to the
    // pre-#1411 name+signature identity, so nothing that never gets a
    // scope (a synthesised function, a template instance collected
    // outside the namespace walk) changes behaviour. Members leave it
    // null on purpose: `owning_class` already discriminates them.
    ::Scope* home_scope = nullptr;
    // #1734 — [dcl.link]/6: a free function with external C language
    // linkage is identified by its NAME alone — `namespace a { extern
    // "C" int f(); }` and `namespace b { extern "C" int f() {…} }`
    // declare ONE function — so two such Functions skip the
    // `home_scope` comparison above. Stamped at collection from the
    // semantics predicate `external_c_function` (overload.h).
    bool c_language_linkage = false;
    SourceLocation start_loc{};
    const ::Node* ast_back = nullptr;
};

// Does `f` take the hidden object parameter, as its first? (No parameter of
// a program can be called `this`.)
inline bool takes_this(const Function& f) {
    return !f.params.empty() && f.params[0] && f.params[0]->name == "this";
}

// #1983 — the function type `&fn` names (ret, params incl. `this`,
// and a non-static member's cv- / ref-qualifier bits). ir.cpp.
// Function-pointer conversion may drop noexcept, never cv/ref qualifiers.
bool function_pointer_type_compatible(TypePtr from, TypePtr to);
// #2514 — do pointers to functions of these two types have a composite
// pointer type ([expr.type]/4), so that a relational comparison of them is
// well-formed ([expr.rel]/2)? The noexcept bit is ignored: a function
// pointer conversion reaches the composite type.
bool function_pointers_ordered(TypePtr a, TypePtr b);
TypePtr function_type_of(TypeArena& a, const Function& fn);

// A single `static_assert(cond, "msg")` at top-level or inside a
// namespace. The condition is fully lowered IR; the constexpr pass
// hands it to ConstantEvaluator::evaluate_expr() to materialise its value.
struct StaticAssert {
    IrNodePtr        cond;
    // Fast-path: literal `static_assert(cond, "text")` — message slot was
    // a `StringLit` and the text comes straight off the AST.
    std::string_view message;        // empty when the source omitted it
    // C14 / P2741 — `static_assert(cond, expr)` where `expr` is any
    // constexpr-formattable expression (typically `std::format(...)`).
    // Lowered to IR; `evaluate_static_asserts` runs it through the
    // backend on failure and decodes the resulting `std::string`-shaped
    // Value into a diagnostic. Null when the message was a StringLit
    // or omitted.
    IrNodePtr        message_expr;
    SourceLocation   loc{};
    const ::Node*    ast_back = nullptr;
    const ::Node*    instance = nullptr;   // the class template's instance it is written in
};

// The functions of a module by class (null: none) and `Function::name`, each
// list in module order. Lowering appends functions while it asks, so an
// answer first reads what was added; neither key changes once a function is
// in the module.
class FunctionsByName {
public:
    const std::vector<Function*>& find(const std::vector<std::unique_ptr<Function>>& all,
                                       const Class* of, std::string_view name);
    // `all` is about to lose its last function.
    void drop_last(const std::vector<std::unique_ptr<Function>>& all);

private:
    using Key = std::pair<const Class*, std::string_view>;
    struct Hash {
        std::size_t operator()(const Key& k) const {
            return std::hash<std::string_view>()(k.second) * 31 + std::hash<const Class*>()(k.first);
        }
    };
    std::unordered_map<Key, std::vector<Function*>, Hash> lists_;
    std::size_t read_ = 0;
    const Function* last_ = nullptr;   // the last one read: gone when functions were taken out
};

struct Module;
// Has a class of the module members without padding between them (GNU's `packed`)?
bool has_packed_class(const Module& module);

struct Module {
    std::vector<std::unique_ptr<Function>>  functions;
    const std::vector<Function*>& functions_named(const Class* of, std::string_view name) const {
        return by_name_.find(functions, of, name);
    }
    void drop_last_function() {
        by_name_.drop_last(functions);
        functions.pop_back();
    }
    std::vector<std::unique_ptr<Class>>     classes;
    std::vector<std::unique_ptr<GlobalVar>> globals;
    // Temp `Variable`s that belong to no function — the receiver
    // slots of the ctor-running `Construct` nodes a namespace-scope
    // initializer lowers to. A `Construct` that runs a ctor needs a
    // `var_ref` the interpreter can key the receiver by, and a
    // global's init is lowered outside any function body, so the
    // Module owns these instead of `Function::locals`.
    std::vector<std::unique_ptr<Variable>> init_temps;
    // #2300 T7b — the executor's frame record of the byte-representable
    // `init_temps` (their `frame_offset`, `frame_owner` null): one block
    // per evaluation of a namespace-scope initialiser, laid out once.
    mutable Function::FrameLayout init_temps_frame;
    // Compile-time assertions to be checked by the constexpr pass.
    // Populated by lowering; consumed by `evaluate_static_asserts`.
    std::vector<StaticAssert>               static_asserts;
    // [basic.start.term]/1 (#640) — destruction of function-local
    // `static`s with a non-trivial destructor. One entry per such
    // object; `stmt` destroys it given nothing but the object's
    // static cell (no call frame). Order here is LOWERING order and
    // carries no meaning: a backend must destroy in reverse order of
    // the CONSTRUCTIONS it actually observed at run time, matching
    // each observed object against `object`. An object whose
    // declaration was never reached is never destroyed.
    //
    // `guard` is the once-flag the lowerer wrapped the declaration in
    // ([stmt.dcl]/4, #651). Reaching the declaration is NOT the same
    // as constructing the object: an initializer that exits by
    // throwing leaves the flag false and the object unconstructed, so
    // a backend must destroy only when the flag reads true. Null when
    // the declaration needed no explicit guard (a bare `VarDecl` the
    // backend already gates on its own first-reach check).
    //
    // #2385 — a namespace-scope variable (a static data member's
    // definition included) with a non-trivial destructor files its entry
    // here too, with `global` set and `object` / `guard` null: the same
    // exit-time sequence, one reverse order of completed construction
    // across both kinds ([basic.start.term]/3). A backend records a
    // global once its initialisation completes; one never initialised
    // is never destroyed.
    //
    // #3206 — a `thread_local` object (block-scope or namespace-scope) files
    // its entry here too: each thread destroys the ones IT constructed when
    // it ends, main's before any static ([basic.start.term]/1, /2).
    struct StaticLocalDtor {
        Variable* object = nullptr;
        IrNodePtr stmt;
        Variable* guard = nullptr;
        GlobalVar* global = nullptr;
    };
    std::vector<StaticLocalDtor> static_local_dtors;
    // [temp.inst]/3 (#1398) — the bodies `drop_unreferenced_instance_
    // bodies` took OUT of `functions`: members of a class-template
    // instance (and function-template instances) that cpplet
    // materialised eagerly and that nothing in the program can reach.
    // A conforming compiler never instantiates them, so they are not
    // part of the module: no backend sees them, no dump prints them,
    // and the Placeholders inside them are not debt.
    //
    // They are MOVED here rather than destroyed because `Class::
    // methods` / `Class::vtable` still hold raw `Function*`s into
    // them (the drop runs after every pass that builds those lists,
    // and rebuilding them would be a second, much larger contract).
    // Nothing may read this vector except a debugger.
    std::vector<std::unique_ptr<Function>> dropped_functions;
    // AST nodes the LOWERER synthesized (`Lowerer::own_synth_node`):
    // the body-less `is_deleted` declaration a special member deleted
    // per [class.copy.ctor]/10 or [expr.prim.lambda.closure]/13 is
    // hung on one of these (#1337 / #1147), and so are the empty
    // init-list and the rewritten call expressions of lower_call /
    // lower_class_init. They MUST outlive lowering: `Function::
    // ast_back` points into this vector and
    // `callable_select::is_deleted_function` — the dump's ` deleted`
    // token, the interpreter's refusals — dereferences it long after
    // `lower_to_ir` returned. They used to be owned by the `Lowerer`,
    // a LOCAL of `lower_to_ir`, so every such `ast_back` dangled the
    // moment lowering finished and the flag read recycled heap: the
    // copy assignment of a capturing closure printed ` deleted` or
    // not depending on the allocation pattern of whatever ran next
    // (#1398 (B) found it — a new vector on `Module` flipped one).
    std::vector<std::unique_ptr<::Node>> synth_ast_nodes;
    // Out of line: `::Node` is incomplete here and the vector above
    // needs it complete to destroy (ir.cpp includes parser/ast.h).
    ~Module();
    // #2300 — a Module is always FOR a target: there is no default.
    // Out of line for the same reason as the destructor (a member
    // initialiser must be able to destroy the members before it), and
    // in lower.cpp — the one TU that constructs a Module — so a
    // single-TU self-interp of lowering sees its definition.
    explicit Module(const ::target::Target& t);
    // Resolved `main`, if present. Backends use this as the entry
    // point for `--execute` mode.
    Function* entry = nullptr;
    // The hooks of std/ the implementation calls (`stamp_module_facts`);
    // null when the program does not include their header.
    // `__cpp_contracts_invoke` (std/contracts), and the pointer
    // `std::set_terminate` sets (std/exception).
    Function* contract_violation_handler = nullptr;
    GlobalVar* terminate_handler = nullptr;
    // C++26 / P2900 (C2) — TU-level contract evaluation semantic.
    //   0 = ignore        — skip the predicate entirely.
    //   1 = observe       — eval; on failure, call the handler; continue.
    //   2 = enforce       — eval; on failure, call the handler; terminate.
    //   3 = quick_enforce — eval; on failure, terminate (no handler call).
    // Compiler driver wires this through `set_contracts_semantic`;
    // default `enforce` mirrors P2900's recommended default.
    int contracts_semantic = 2;
    // Source file path for diagnostic locations (contract violation
    // `location()`, future debug-info hooks). Set by the compiler
    // driver from the CLI input path.
    std::string source_file_path;
    // CPPLET_UNTYPED_STRICT=1 (the C6 arming knob, lower_byval.cpp
    // `verify_typed_operands`): the census's NON-EXEMPT sites of THIS
    // lowering. Carried on the Module, not pushed into Diagnostics by
    // the lowerer, because a fold wave may RE-lower (compiler.cpp
    // `lower_to_ir#2`) and only the module that runs may decide the
    // verdict — the driver reports the FINAL module's list. Always
    // empty with the knob unset.
    struct UntypedSite {
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        std::string text;
        // #951 — the site's TU under `--program` (0: single-TU / unknown);
        // filled by the class-into-scalar check, read by `--diag-paths`.
        std::uint32_t tu_index = 0;
        // The body the site is in (the class-into-scalar check): the
        // driver reports it only if that body survives
        // `drop_unreferenced_instance_bodies` — [temp.inst]/3.
        const Function* fn = nullptr;
        // Report only when the program provably instantiates `fn`
        // (`ReachWalker::instantiated_only`); surviving the drop is no proof,
        // it keeps every body the executor might enter.
        bool needs_use_proof = false;
        // Not where another error is reported for the line: it says more.
        bool unless_reported = false;
    };
    std::vector<UntypedSite> strict_untyped_sites;
    // #2300 T7d-2a review r2 — the one-sided internal check
    // (`Lowerer::verify_class_into_scalar_stores`, lower_byval.cpp): an
    // `Assign` that stores a CLASS object into a non-class slot (a
    // scalar, a pointer, or a reference to one). No C++ initialisation
    // or assignment has that shape — a conversion always yields the
    // slot's own type first — so each site is a lowering bug, and the
    // driver reports every one as an error before anything runs.
    // Always on; empty on a healthy lowering.
    std::vector<UntypedSite> class_into_scalar_sites;
    // #2300 T7d-2b review r1 B2 — a program error the lowering finds in
    // a body ([temp.inst]: only a body the program USES is instantiated,
    // so the driver reports a site only if its body survives
    // `drop_unreferenced_instance_bodies`, like the check above). Today:
    // `new T[n]` of a class with no default constructor.
    std::vector<UntypedSite> deferred_error_sites;
    // The bounds of arrays, widths of bit-fields, operands of `alignas` and values of enumerators that the lowering could
    // not compute. The driver asks the backend for them, and lowers again (`semantics::fold_unread_constants_with_backend`).
    struct UnreadConstant {
        const ::Node* written;   // an address alone: the node can be gone
        IrNodePtr value;
    };
    std::vector<UnreadConstant> unread_constants;
    // #951 — every input path in argv order, so a non-zero
    // `IrNode::tu_index` can be turned back into a file name. Index
    // `i` is TU `i + 1`, matching `stamp_tu_index`'s 1-based stamp.
    // Set by the compiler driver right after each lowering; EMPTY when
    // the driver did not supply it (a single-TU run, or any embedder
    // that builds a Module directly), which every consumer must
    // tolerate by falling back to a bare `line:col`.
    std::vector<std::string> tu_paths;
    // #2300 — the target this module was lowered FOR (docs/design/
    // target-abi.md §2, §5): IR identity is target-independent, IR
    // contents (folded sizes, layouts) belong to this target. Bound at
    // construction (`lower_to_ir` takes it), so never absent; registry
    // storage, never owned. Since T3 every width, signedness, format,
    // size and alignment of an IR scalar type is asked of it (the IR
    // type is a KIND); the executor reads it the same way.
    const ::target::Target& target;
    TypeArena types;

private:
    mutable FunctionsByName by_name_;
};


// #951 — the ONE spelling of an IR coordinate: `file:line:col` when
// the node knows its TU and the module knows that TU's path, plain
// `line:col` otherwise. Both consumers go through this — the
// `--dump-tree-ir` printer and the interpreter's trap messages — so a
// position reads the same wherever it is reported, and a single-TU run
// (`tu_index == 0`) keeps the exact bytes the goldens already pin.
inline std::string format_ir_loc(const IrNode& n, const Module* m) {
    std::string out;
    if (m != nullptr && n.tu_index != 0
        && n.tu_index <= m->tu_paths.size()) {
        out += m->tu_paths[n.tu_index - 1];
        out += ':';
    }
    out += std::to_string(n.start_loc.line);
    out += ':';
    out += std::to_string(n.start_loc.column);
    return out;
}

// The report of a contract violation when the program has no handler
// (std/contracts is not included).
inline std::string contract_violation_text(const IrNode& check, const Module* m) {
    return std::string("contract violation: ")
         + (check.int_value == 0 ? "pre" : check.int_value == 1 ? "post" : "contract_assert")
         + " ([P2900], C++26) (at " + format_ir_loc(check, m) + ")";
}

// The value `__cpp_contracts_invoke` receives for the evaluation semantic
// (std/contracts: 1 ignore, 2 observe, 3 enforce, 4 quick_enforce).
inline int contract_semantic_tag(int semantic) { return semantic + 1; }

// Why a program's `__cpp_contracts_invoke` cannot be called; empty: it can.
inline std::string contract_handler_refusal(const ::target::Target& target, const Function& f) {
    const std::string proto =
        "the contract-violation handler protocol of std/contracts is"
        " `void __cpp_contracts_invoke(int, int, int, const char*, const char*, int)` (refused)";
    if (f.params.size() != 6)
        return "`__cpp_contracts_invoke` takes " + std::to_string(f.params.size()) + " parameters: " + proto;
    for (const std::size_t i : {std::size_t{3}, std::size_t{4}}) {
        const Type* t = f.params[i] ? f.params[i]->type : nullptr;
        const Type* c = t && t->kind == TypeKind::Pointer ? t->pointee : nullptr;
        if (!c || c->kind != TypeKind::Int || type_byte_size(target, c) != 1)
            return "`__cpp_contracts_invoke`'s parameter " + std::to_string(i + 1) + " is no `const char*`: " + proto;
    }
    return {};
}

// #787 / #3173 — the storage build's rule for a MEMBER of class `k` of an
// object whose constructor owns its initialisation (`NsdmiMode::
// CtorOwned`): `k`'s default member initialisers are left to a
// constructor of `k` exactly when the enclosing constructor's prologue
// runs one that applies them — its default constructor (a member it
// default-initialises), or a non-copy, non-move constructor of its own
// that a mem-initializer names (`Q() : p(1) {}` with `P(int)`). A class
// with neither keeps them in the storage build: no constructor of it
// runs, or only a copy that overwrites them. One predicate, read by the
// interpreter (`member_nsdmi_mode`) and by the aggregate lowering that
// must apply the initialisers a brace list leaves out where the storage
// build skipped them (`Lowerer::member_storage_ctor_owned`), and by the
// constructor prologue that value- or default-initialises such a member
// with no constructor to run (`apply_member_nsdmi_without_ctor`). The
// verdict is `Class::member_nsdmi_ctor_owned`, which
// `Lowerer::mark_nsdmi_ctor_owned` computes.
inline bool member_ctor_owns_nsdmi(const Class* k) {
    return k && k->member_nsdmi_ctor_owned;
}

// The class in whose scope the allocation and deallocation functions of an
// object of class `cls` are looked up: `cls`, and for the frame of a
// coroutine the promise class ([dcl.fct.def.coroutine]/9, /12).
inline const Class* allocation_scope(const Class* cls) {
    if (!cls || cls->leaf.substr(0, 12) != "__CoroFrame_") return cls;
    for (const Field& f : cls->fields)
        if (f.name == "promise" && f.type && f.type->kind == TypeKind::Struct) return f.type->class_def;
    return cls;
}

// The class-scope allocation function named `want` ("operator new" /
// "operator delete") that `cls` sees, or null when neither `cls` nor
// any of its bases defines one. #689 / #709.
//
// `Class::methods` carries inherited methods too (flattened to the
// FRONT of the vector), so a plain scan of it answers the wrong
// question: a derived override HIDES the base's allocation function
// ([class.free]/2, [expr.new]/9 both look the name up with ordinary
// class-member lookup), and the base's copy comes first. Hence the
// own-then-bases walk here — the same shape `run_complete_destruction`
// uses to pick a destructor.
inline Function* find_class_alloc_fn(const Class* cls,
                                     std::string_view want) {
    cls = allocation_scope(cls);
    if (!cls) return nullptr;
    for (Function* m : cls->methods) {
        if (m && m->body && m->name == want && m->owning_class == cls)
            return m;
    }
    for (Class* base : cls->bases) {
        if (Function* f = find_class_alloc_fn(base, want)) return f;
    }
    return nullptr;
}

// #2300 T7d-2b review r1 B2 — which optional parameters a (de)allocation
// function declares past its first: a size (`std::size_t`, an integer), an
// alignment (`std::align_val_t`, an enumeration the IR holds as its
// `size_t` underlying type, so it is told apart by its declared name), a
// `const std::nothrow_t&` (a reference), or `other` — anything else (a
// placement parameter, `std::destroying_delete_t`).
struct AllocFnForm { bool size = false, align = false, nothrow = false, other = false; };
AllocFnForm alloc_fn_form(const Function& fn);

// #2512 — every class-scope allocation / deallocation function named `want`
// that ordinary class-member lookup finds from `cls`: its own declarations
// of the name, else the first base declaring it (the name hides the bases'
// and the global ones). Bodiless declarations included.
void class_alloc_overloads(const Class* cls, std::string_view want,
                           std::vector<const Function*>& out);

// #2512 / #2478 / #2618 / #2978 — the USUAL deallocation function named
// `want` ("operator delete" / "operator delete[]") class-member lookup finds
// from `cls`, as a delete-expression selects it, or null when `cls` declares
// none with a body. [expr.delete]/10.2: for a type with new-extended
// alignment (`extended_align`) the forms with a `std::align_val_t` parameter
// are preferred, otherwise those without; then /10.4: of class-scope ones
// the one WITHOUT a `std::size_t` parameter. `sized` / `aligned`: the one
// selected takes the size / the alignment (in that order, after the
// pointer).
const Function* find_usual_class_dealloc_fn(const Class* cls, std::string_view want,
                                            bool* sized = nullptr,
                                            bool extended_align = false,
                                            bool* aligned = nullptr);

// #2978 — the usual (non-placement) allocation function named `want`
// ("operator new" / "operator new[]") a new-expression of class `cls` (or an
// array of it) selects from the class scope ([expr.new]/19): for a type with
// new-extended alignment the `(std::size_t, std::align_val_t)` form when the
// class declares one with a body, else the `(std::size_t)` one; null when
// there is neither. `aligned`: the one selected takes the alignment.
const Function* find_usual_class_alloc_fn(const Class* cls, std::string_view want,
                                          bool extended_align, bool* aligned);

// #2419 — the replaceable global allocation / deallocation functions the
// PROGRAM defines ([replacement.functions], [new.delete.single],
// [new.delete.array]): one slot per usual form, null where the program does
// not replace it — the implicit declaration is then served by the executor
// (`callable_select::is_executor_served_allocation_fn`). A new- /
// delete-expression whose lookup reaches the global scope ([expr.new]/12,
// [expr.delete]/9) calls the slot's function when it is set.
struct ReplacedAllocFns {
    // [array][aligned]: `operator new(std::size_t[, std::align_val_t])`.
    const Function* alloc[2][2] = {{nullptr, nullptr}, {nullptr, nullptr}};
    // [array][aligned][sized]:
    // `operator delete(void*[, std::size_t][, std::align_val_t])`.
    const Function* dealloc[2][2][2] = {{{nullptr, nullptr}, {nullptr, nullptr}},
                                        {{nullptr, nullptr}, {nullptr, nullptr}}};
    bool any = false;
    // The allocation function a new-expression of a type with
    // (`extended_align`) or without new-extended alignment selects in the
    // global scope ([expr.new]/19), resolved to the program's function that
    // runs: its replacement, else — [new.delete.array]: the default
    // `operator new[]` returns `operator new(size[, alignment])` — the
    // replacement of the single-object form. Null: the executor allocates.
    const Function* select_alloc(bool array, bool extended_align) const {
        if (const Function* f = alloc[array][extended_align]) return f;
        return array ? alloc[0][extended_align] : nullptr;
    }
    // The deallocation function a delete-expression selects in the global
    // scope, resolved the same way. [expr.delete]/10.2: the
    // `std::align_val_t` forms for a type with new-extended alignment, the
    // others otherwise; /10.5: of those, the one with a `std::size_t`
    // parameter when the type is complete (`size_known`: always for a single
    // object; for an array, an array of a class with a non-trivial
    // destructor — the one the array cookie records the count of), /10.6:
    // otherwise the unsized one here, as g++ and clang choose. Then the
    // defaults ([new.delete.single], [new.delete.array]): a sized form
    // forwards to the unsized one, `operator delete[](void*[, alignment])`
    // to `operator delete(void*[, alignment])`. `sized`: the function
    // returned takes the size. Null: the executor releases the storage.
    const Function* select_dealloc(bool array, bool extended_align, bool size_known,
                                   bool* sized) const {
        *sized = false;
        if (size_known && dealloc[array][extended_align][1]) {
            *sized = true;
            return dealloc[array][extended_align][1];
        }
        if (const Function* f = dealloc[array][extended_align][0]) return f;
        return array ? dealloc[0][extended_align][0] : nullptr;
    }
};
ReplacedAllocFns find_replaced_global_alloc_fns(const Module& m);

}  // namespace ir
