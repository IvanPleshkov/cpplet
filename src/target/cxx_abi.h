#pragma once

#include <cstdint>
#include <vector>

#include "target/target.h"

// The C++ ABI layer (#2300 T4; design: docs/design/target-abi.md §4).
//
// `TargetInfo` is DATA (scalars, the data model, the C library's
// choices); `CXXABI` is BEHAVIOUR — the C++ ABI families differ in
// algorithms, not in table entries, so it is an interface with one
// implementation per family. A `Target` owns its `CXXABI`
// (`Target::cxx_abi()`); both x86 descriptions use `ItaniumCXXABI`. A
// documented variant of a family (the ARM member-function-pointer
// encoding, the AArch64 array cookie) is a PARAMETER of that family's
// implementation, never a subclass per triple.
//
// Only the questions that have a caller exist here (§4, last paragraph):
// the record layout, the member-pointer representation and (#2300
// T7c-2a, the executor's member pointers) the member-pointer encoding,
// the array cookie (T7c-2d) and the vtable layout (T7d-1, whose first
// consumer is the Virtual form of a member function pointer). Class
// passing and the type_info model are designed in §4 and declared with
// their first consumer — no unimplemented virtual lands ahead of it.
//
// Like the rest of src/target/, nothing here includes anything else from
// src/ and nothing here uses what cpplet cannot itself compile.
namespace target {

struct RecordShape;
struct RecordLayout;

// A pointer to member names a data member or a member function; the two
// have nothing in common in any ABI ([basic.compound]/1.8).
enum class MemberKind : std::uint8_t { Data, Function };

// #2300 T7c-2a — the VALUE of a pointer to member, decoded: what it names,
// in terms no ABI owns (docs/design/interp-byte-heap.md §3 T7c-2a; the
// design's `MemberPtrValue`, target-abi.md §4). An ABI turns it into the
// bytes of `member_pointer_rep(kind).size` and back
// (`CXXABI::encode_member_pointer` / `decode_member_pointer`); nobody
// else knows those bytes.
//
// - `Null`: the null member pointer of either kind ([conv.mem]/1).
// - `Data`: a pointer to data member; `offset` is the member's byte
//   offset in the class the pointer's type names ([conv.mem]/2 moves it
//   by a base subobject's offset).
// - `Function`: a pointer to a non-virtual member function; `code` is
//   the function's address in the code space (never 0), `adjustment` the
//   bytes added to the object's address to form `this`.
// - `Virtual`: a pointer to a VIRTUAL member function: `vtable_offset`
//   is the byte offset of its slot from the address point of the vtable
//   of its class (`vtable_layout`, #2300 T7d-1), and `adjustment` as
//   above.
struct MemberPointer {
    enum class Form : std::uint8_t { Null, Data, Function, Virtual };
    Form form = Form::Null;
    std::int64_t offset = 0;
    std::uint64_t code = 0;
    std::int64_t vtable_offset = 0;
    std::int64_t adjustment = 0;
};

// The neutral description of a member's type, as far as layout needs it.
// Built by BOTH callers — the AST (constant evaluation: constraint.cpp's
// `requires` / concept atoms, `__builtin_offsetof`) and the IR (lowering)
// — so one engine answers both.
//
// A record is named by its `RecordShape` (whose ADDRESS is its identity
// for [intro.object]/9: two subobjects of the same type never share an
// address) together with that record's already computed `RecordLayout`:
// the engine never lays out a nested record itself, so a caller lays its
// records out bottom-up and caches the pair where it caches classes. A
// null layout is an incomplete (or self-containing) record: no layout.
//
// An ARRAY is its element with `array_count` elements; a multidimensional
// array is laid out exactly as the flat array of its innermost elements
// (`int[2][3]` is `int` × 6), so the count is the product of the bounds.
struct TypeShape {
    enum class Kind : std::uint8_t {
        Unknown,        // the caller could not describe it: no layout
        Int,            // `int_kind` (bool is IntKind::Bool)
        Float,          // `float_kind`
        Pointer,        // an object pointer, a reference, a function pointer
        MemberPointer,  // `member_kind`
        Record,         // `record` / `record_layout`
    };
    Kind kind = Kind::Unknown;
    IntKind int_kind = IntKind::Int;
    FloatKind float_kind = FloatKind::Double;
    // A reference member occupies a data pointer; a function pointer lives
    // in the code address space.
    AddressSpace space = AddressSpace::Data;
    MemberKind member_kind = MemberKind::Data;
    // `std::nullptr_t`: laid out as a pointer, its bits mean nothing.
    bool is_nullptr = false;
    const RecordShape* record = nullptr;
    const RecordLayout* record_layout = nullptr;
    bool is_array = false;
    std::uint64_t array_count = 0;
};

// One non-static data member, in declaration order.
struct FieldShape {
    // For a bit-field, its DECLARED type (the allocation unit; an
    // enumeration's underlying kind).
    TypeShape type;
    // >= 0: a bit-field of that many bits ([class.bit]; 0 is the
    // zero-width unit break).
    std::int32_t bit_width = -1;
    // An unnamed bit-field: under the SysV policy it pads but does not
    // raise the record's alignment (`BitFieldPolicy`).
    bool unnamed_bit_field = false;
    // `[[no_unique_address]]` ([dcl.attr.nouniqueaddr]): a potentially-
    // overlapping subobject — an EMPTY record member takes no storage, a
    // non-empty one occupies max(dsize, nvsize) of its type.
    bool no_unique_address = false;
    // The member's own `alignas(N)` (0: none).
    std::uint64_t align_req = 0;
    // GNU `packed` on the member itself: no alignment but `align_req`.
    bool packed = false;
};

// One direct base, in declaration order.
struct BaseShape {
    const RecordShape* record = nullptr;
    const RecordLayout* layout = nullptr;
    bool is_virtual = false;
};

// The facts of a class's own DECLARATION that an ABI's layout policy
// reads — C++ language facts the CALLER states (both callers through one
// semantics function, `semantics::class_decl_facts`). Which of them make a
// class "non-POD for the purpose of layout" is the ABI's rule, not the
// caller's (`ItaniumCXXABI` applies the rule the Linux compilers
// implement; arm64 Darwin's C++11-POD variant would read the same facts
// differently). Facts the engine sees in
// the shape itself — bases, a vptr, members of non-POD record type, a
// `[[no_unique_address]]` member — are not repeated here. The defaults
// describe a plain aggregate (an anonymous struct / union member).
struct ClassDeclFacts {
    // Any constructor the class declares, defaulted / deleted / a template
    // included (`S() = default;` declares one).
    bool user_declared_ctor = false;
    // A copy-assignment operator the class declares and does not default or
    // delete on its first declaration (a move assignment, an `operator=`
    // template or `operator=(int)` is not a copy assignment).
    bool user_provided_copy_assign = false;
    // A destructor the class declares and does not default or delete.
    bool user_provided_dtor = false;
    // A private or protected non-static data member (an anonymous member
    // declared in a private / protected section counts).
    bool nonpublic_data_member = false;
    // A non-static data member of reference type.
    bool reference_member = false;
    // A default member initializer.
    bool default_member_initializer = false;
};

struct RecordShape {
    bool is_union = false;
    // Has a vptr: a virtual function or a virtual base anywhere in the
    // class or its bases ([class.virtual], Itanium 2.4 "dynamic class").
    bool is_dynamic = false;
    // What the ABI's "POD for the purpose of layout" rule reads (a POD base
    // or potentially-overlapping member keeps its tail padding; only a
    // non-POD one lends it to what follows, `dsize`).
    ClassDeclFacts decl;
    // The class's own `alignas(N)` (0: none).
    std::uint64_t align_req = 0;
    // GNU `packed`: its members and its vptr have no alignment of their own.
    // A member of a class that is no POD for the purpose of layout keeps
    // its alignment, and so does a base (g++ and clang++).
    bool packed = false;
    std::vector<BaseShape> bases;
    std::vector<FieldShape> fields;
};

// A virtual base subobject of a complete object of the laid-out class.
struct VirtualBaseOffset {
    const RecordShape* record = nullptr;
    const RecordLayout* layout = nullptr;
    std::int64_t offset = -1;
};

// The answer. Every byte quantity is -1 when `valid` is false.
//
// Itanium C++ ABI 2.4 names the three sizes: `size` is sizeof (rounded
// up to `align`); `nvsize` / `nvalign` the class as a BASE subobject (no
// virtual bases); `dsize` its data size — what a potentially-overlapping
// subobject of this type occupies (the full size for a POD).
struct RecordLayout {
    bool valid = false;
    std::int64_t size = -1;
    std::int64_t align = -1;
    std::int64_t nvsize = -1;
    std::int64_t nvalign = -1;
    std::int64_t dsize = -1;
    // Itanium 2.4 "empty class": no data, no vptr, only empty bases —
    // eligible for the empty-base optimisation.
    bool empty = false;
    // The class's alignment comes from a USER request: its own `alignas`,
    // a member's, or a base's / member type's that is itself so (g++'s
    // TYPE_USER_ALIGN). g++ lets an EMPTY base or `[[no_unique_address]]`
    // member raise the enclosing record's alignment only then: invisible
    // under SysV, where an empty class is 1-aligned unless asked, but under
    // AAPCS64 `union { int : 0; }` is 4-aligned and `struct { [[no_unique_
    // address]] U u; char d; }` still 1-aligned (aarch64 g++; clang says
    // 4 — a documented divergence, #2300 T6 S5).
    bool user_aligned = false;
    // The ABI's "POD for the purpose of layout" verdict
    // (`itanium_pod_for_layout`) — read by an enclosing record (a member of non-POD type makes it
    // non-POD).
    bool pod_for_layout = false;
    // Parallel to `RecordShape::bases`: a non-virtual base's offset in the
    // class, a VIRTUAL base's offset in a complete object of the class.
    std::vector<std::int64_t> base_offsets;
    // Parallel to `RecordShape::fields`: the byte holding the field's
    // first bit, and that bit's offset from the start of the record.
    std::vector<std::int64_t> field_offsets;
    std::vector<std::int64_t> field_bit_offsets;
    // Every virtual base subobject of a complete object, direct or
    // indirect, in the order the ABI places them (a primary virtual base
    // sits at the offset of the subobject whose primary it is).
    std::vector<VirtualBaseOffset> vbases;
    // The vptr of a dynamic class sits at this offset (-1: not dynamic);
    // `own_vptr` when the class allocates it (no primary base shares one).
    std::int64_t vptr_offset = -1;
    bool own_vptr = false;
    // Itanium 2.4 II.3: the primary base — the base subobject at offset 0
    // whose vptr the class shares (null: none). A non-virtual primary is
    // a direct base; a virtual one is the first nearly empty virtual base
    // (direct or indirect) that no other base already claims.
    const RecordShape* primary = nullptr;
    bool primary_is_virtual = false;
    // #785 — the largest offset of an EMPTY-record subobject (this record
    // itself when empty, and every one reachable through bases, members,
    // union members and array elements), -1 when there is none:
    // `max_empty_nv` as a base subobject, `max_empty` as a complete
    // object. The [intro.object]/9 conflict walk is windowed by these
    // bounds (the subobjects themselves are enumerated on demand, never
    // stored — an array of N empty-holding elements has N of them).
    std::int64_t max_empty_nv = -1;
    std::int64_t max_empty = -1;
};

// #2300 T7d-1 — the virtual functions of a DYNAMIC class, as a vtable
// layout reads them (docs/design/interp-byte-heap.md §3 T7d-1). Like
// `RecordShape`, a neutral description the caller builds once per class
// and keeps at a stable address: a function is named by the set of the
// class that DECLARES it and its index there (`VirtualFunctionRef`), so
// the ABI names nothing of the caller's.
struct VirtualSet;
struct VirtualFunctionRef {
    const VirtualSet* set = nullptr;
    std::uint32_t index = 0;
};
inline bool operator==(const VirtualFunctionRef& a, const VirtualFunctionRef& b) {
    return a.set == b.set && a.index == b.index;
}
struct VirtualFunctionShape {
    bool is_destructor = false;
    // #2300 T7d-3 — the function's SIGNATURE, as an id the caller assigns:
    // equal for two functions with the same name, parameter-type-list and
    // qualifiers ([class.virtual]/2 without the return type), and one id
    // for every destructor. Itanium 2.5.2 gives a virtual base's vtable
    // ONE vcall offset per signature (clang's `MethodsCanShareVCallOffset`:
    // two functions of one virtual base may share it with no override
    // between them).
    std::uint32_t signature = 0;
    // Every virtual function of a (direct or indirect) BASE class this one
    // overrides ([class.virtual]/2 — the caller lists them all, the ABI
    // closes nothing), each with whether the override's return type
    // differs from that function's by a conversion that moves the pointer
    // (a covariant return to a base at a non-zero or virtual offset).
    struct Overridden {
        VirtualFunctionRef function;
        bool return_adjustment = false;
        // #2300 T7d-2b — the adjustment itself, when `return_adjustment`:
        // the offset of the overridden function's return class within the
        // override's (the caller's layout answers it), or `return_virtual`
        // when the path crosses a virtual base (a vbase offset read from
        // the returned object at run time — the caller converts it, T7d-3).
        std::int64_t return_offset = 0;
        bool return_virtual = false;
    };
    std::vector<Overridden> overrides;
};
struct VirtualSet {
    // Parallel to `RecordShape::bases`: each direct base's own set (null
    // for a base that is not dynamic).
    std::vector<const VirtualSet*> bases;
    // The virtual functions the class DECLARES, in declaration order (an
    // implicitly declared destructor last).
    std::vector<VirtualFunctionShape> functions;
    // The caller's identity of the class; never read by the ABI.
    const void* tag = nullptr;
};

// One function entry of a vtable. `slot` is the function that introduced
// the entry (the class whose layout it follows declares it, or a base of
// it); `overrider` the final overrider of `slot` for the vtable's
// subobject in the laid-out class ([class.virtual]/2; `set` null: none is
// unique — an ill-formed class nobody may call through this entry).
//
// #2300 T7d-2b — the THUNK an entry stands for when it is not the
// overrider itself (Itanium 2.5.3): `this_adjustment` bytes added to the
// vtable's subobject address to reach the overrider's class subobject, and
// `return_adjustment` bytes added to a covariant pointer / reference the
// overrider returns, to reach the slot's return class (zero: none).
//
// #2300 T7d-3 — a `this` adjustment that crosses a virtual base
// (`this_adjustment_virtual`) is Itanium's virtual thunk: first the
// NON-VIRTUAL `this_adjustment` (to the virtual base `this_vbase`, the
// last one on the path from the overrider to the vtable's subobject), then
// the vcall offset read from that virtual base's vtable at
// `this_vcall_offset` bytes from its address point. A return adjustment
// that crosses one (`return_adjustment_virtual`) is a derived-to-base
// conversion of the returned pointer the caller runs (a vbase offset read
// from the returned object); `return_adjustment` is then unused.
struct VTableEntry {
    enum class Kind : std::uint8_t { Function, CompleteDtor, DeletingDtor };
    Kind kind = Kind::Function;
    VirtualFunctionRef slot;
    VirtualFunctionRef overrider;
    std::int64_t this_adjustment = 0;
    bool this_adjustment_virtual = false;
    const RecordShape* this_vbase = nullptr;
    std::int64_t this_vcall_offset = 0;
    std::int64_t return_adjustment = 0;
    bool return_adjustment_virtual = false;
};
// One vtable of a group: the vtable of the subobject of class `record` at
// `offset` in the complete object (offset-to-top is `-offset`), laid out
// as `record`'s primary vtable. `address_point`: where a vptr points, in
// bytes from the start of the group; function entry k sits at
// `address_point + k * entry_size`.
//
// #2300 T7d-3 — `offsets`: the vcall- and vbase-offset components
// (Itanium 2.5.2), the k-th at `address_point - (k + 3) * entry_size`
// (below offset-to-top and the RTTI pointer), in the ABI's order: the
// primary base's nearest the address point. A vbase offset is the virtual
// base's offset from this vtable's subobject; a vcall offset (only in the
// vtable of a virtual base or of what shares one) the offset from that
// virtual base to the final overrider's subobject. In a CONSTRUCTION
// group (`construction_vtable_layout`) `offset` is from the base under
// construction, and the components are the complete class's.
struct VTable {
    const RecordShape* record = nullptr;
    std::int64_t offset = 0;
    bool in_virtual_base = false;
    std::int64_t address_point = 0;
    std::vector<VTableEntry> functions;
    std::vector<std::int64_t> offsets;
};
// #2300 T7d-3 — where the vbase offset of one virtual base sits, in bytes
// from the address point of any vtable that serves the class (the same in
// all of them: a base's components keep their places in its derived
// classes' vtables).
struct VBaseOffsetPosition {
    const RecordShape* vbase = nullptr;
    std::int64_t position = 0;
};
// The vtable GROUP of a class (Itanium 2.5): the primary vtable first,
// then the secondary vtables. `entry_size` is the size of a function
// entry; `size` the group's bytes, the vcall- and vbase-offset components
// included (T7d-3).
struct TypeInfoModel {
    bool valid = false;
    std::int64_t size = -1;
    std::int64_t align = -1;
    std::int64_t vptr_offset = -1;
    std::int64_t name_offset = -1;
};

struct VTableLayout {
    bool valid = false;
    std::int64_t size = -1;
    std::int64_t entry_size = -1;
    std::vector<VTable> vtables;
    // Parallel to the class's `VirtualSet::functions`: the byte offset, from
    // the primary vtable's address point, of the slot a pointer to that
    // member function names (Itanium: the slot of the function it overrides
    // in the nearest class of the primary chain, when no return adjustment
    // is needed, else its own new slot — clang's `getMethodVTableIndex`).
    std::vector<std::int64_t> method_offsets;
    // #2300 T7d-3 — the class's every virtual base (direct or indirect)
    // with the position of its vbase offset.
    std::vector<VBaseOffsetPosition> vbase_offsets;
};

class CXXABI {
public:
    virtual ~CXXABI() = default;

    // The layout of a record: Itanium C++ ABI 2.4 (bases, the primary
    // base and the vptr, the empty-base optimisation and [intro.object]/9,
    // `[[no_unique_address]]`, bit-field allocation units, tail padding /
    // dsize / nvsize, virtual bases) over the target's scalars — THE
    // layout engine; no caller computes an offset of its own.
    virtual RecordLayout layout(const RecordShape& shape) const = 0;

    // The size and alignment of a pointer to member (`width_bits` is its
    // storage bits). Itanium: a data member pointer is a `ptrdiff_t`, a
    // member function pointer `{ptr, adj}` — two `ptrdiff_t`.
    //
    // The class is not a parameter: no ABI described here needs it, and a
    // member pointer is sized where its class may still be incomplete
    // (`struct S { void (S::*p)(); };`). The Microsoft ABI, whose member
    // pointers depend on the class's inheritance model, adds it with its
    // description (design §4).
    virtual ScalarRep member_pointer_rep(MemberKind kind) const = 0;

    // #2300 T7c-2a — the object representation of a pointer to member:
    // `encode_member_pointer` writes exactly `member_pointer_rep(kind).
    // size` bytes at `out` in the target's byte order; false when this ABI
    // cannot encode the value yet (the Itanium Virtual form before T7d) or
    // the form does not fit the kind (nothing is written then).
    // `decode_member_pointer` reads them back; false when the bytes are no
    // value of that kind. A data member pointer never decodes as a
    // function and vice versa: the kind is the caller's static type.
    virtual bool encode_member_pointer(MemberKind kind, const MemberPointer& v,
                                       std::uint8_t* out) const = 0;
    virtual bool decode_member_pointer(MemberKind kind, const std::uint8_t* in,
                                       MemberPointer& out) const = 0;
    // Whether the null member pointer of `kind` is all-zero bytes, i.e.
    // whether zero-initialisation ([dcl.init.general]/6.1: a member pointer
    // is initialised to its null value) may write zeros. Itanium: false for
    // a data member pointer (null is −1), true for a function's.
    virtual bool member_pointer_null_is_zero(MemberKind kind) const = 0;

    // #2300 T7c-2d — the ARRAY COOKIE a `new T[n]` reserves in front of
    // the elements ([expr.new]/16 lets an implementation ask for more than
    // `n * sizeof(T)`; `delete[]` reads the count back). The caller states
    // the facts of the element type the ABI reads (`ArrayCookieFacts`); the
    // answer is the cookie's size (0: no cookie) and where in it the
    // element count is stored, as a `size_t` of the target. Itanium: a
    // cookie only when the element type needs a destructor call or the
    // usual deallocation function is the sized `operator delete[]`; then
    // `max(sizeof(size_t), alignof(T))` bytes, the count in the LAST
    // `sizeof(size_t)` of them (immediately before the first element).
    // The 32-bit ARM / AArch64 variant (two words: element size and count)
    // is a parameter of `ItaniumCXXABI` to be declared with its first
    // description, never a subclass.
    struct ArrayCookieFacts {
        std::uint64_t elem_align = 1;
        bool needs_dtor = false;
        bool sized_dealloc = false;
    };
    struct ArrayCookie {
        std::uint64_t size = 0;
        std::uint64_t count_offset = 0;
    };
    virtual ArrayCookie array_cookie(const ArrayCookieFacts& facts) const = 0;

    // #2300 T7d-1 — the vtable group of a dynamic class whose layout is
    // `layout` (this ABI's answer for `shape`) and whose virtual functions
    // are `virtuals` (`VirtualSet::bases` parallel to `shape.bases`, a base
    // set's own bases likewise). Itanium 2.5.2: a primary vtable holds its
    // primary base's entries, then new ones for each function the class
    // declares unless it overrides, with no return adjustment, a function
    // of the nearest class of the primary base chain that declares one —
    // two for a destructor (complete, deleting); then the secondary vtables, of the non-virtual bases in
    // preorder (a primary base shares its derived class's vtable), then of
    // the virtual bases. Not valid when a layout or a base set is missing.
    virtual VTableLayout vtable_layout(const RecordShape& shape,
                                       const RecordLayout& layout,
                                       const VirtualSet& virtuals) const = 0;

    // #2300 T7d-3 — the CONSTRUCTION vtable group of the base subobject of
    // class `base` at `base_offset` in a complete object of the class
    // `shape` / `layout` / `virtuals` describe (Itanium 2.6.2, "B-in-C"):
    // what the vptrs of that base's subobjects hold while its constructor
    // or destructor runs ([class.cdtor]/4) — the base's own final
    // overriders, offsets to top from the base, and the vbase and vcall
    // offsets of the complete class's layout. The vtables are the base's
    // group's, in its order. Not valid when no dynamic subobject of class
    // `base` sits at `base_offset`.
    virtual VTableLayout construction_vtable_layout(const RecordShape& shape,
                                                    const RecordLayout& layout,
                                                    const VirtualSet& virtuals,
                                                    const RecordShape* base,
                                                    std::int64_t base_offset) const = 0;

    // #2300 T7d-2b — the layout of a `std::type_info` object, the RTTI
    // object `typeid` yields (docs/design/interp-byte-heap.md Q5 a): the
    // ABI's, which the standard library's declaration must match (the
    // executor checks std/typeinfo's class against it). Itanium 2.9.4: a
    // vptr, then `const char* __name`, each one pointer of the target.
    virtual TypeInfoModel type_info_model() const = 0;
};

// The Itanium C++ ABI (itanium-cxx-abi.github.io/cxx-abi/abi.html), the
// ABI of every description so far. Its documented variants (the 32-bit
// ARM member-function-pointer encoding, the AArch64 array cookie, arm64
// Darwin's C++11-POD tail-padding rule) become PARAMETERS of this class —
// never subclasses — each with its first consumer: no variant read today
// differs between the two x86 descriptions, so there is none yet.
class ItaniumCXXABI final : public CXXABI {
public:
    // `info` must outlive the ABI (the owning `Target` holds both).
    ItaniumCXXABI(const TargetInfo& info, ItaniumVariant variant)
        : info_(info), variant_(variant) {}

    RecordLayout layout(const RecordShape& shape) const override;
    ScalarRep member_pointer_rep(MemberKind kind) const override;
    bool encode_member_pointer(MemberKind kind, const MemberPointer& v,
                               std::uint8_t* out) const override;
    bool decode_member_pointer(MemberKind kind, const std::uint8_t* in,
                               MemberPointer& out) const override;
    bool member_pointer_null_is_zero(MemberKind kind) const override;
    ArrayCookie array_cookie(const ArrayCookieFacts& facts) const override;
    VTableLayout vtable_layout(const RecordShape& shape, const RecordLayout& layout,
                               const VirtualSet& virtuals) const override;
    VTableLayout construction_vtable_layout(const RecordShape& shape,
                                            const RecordLayout& layout,
                                            const VirtualSet& virtuals,
                                            const RecordShape* base,
                                            std::int64_t base_offset) const override;
    TypeInfoModel type_info_model() const override;

private:
    const TargetInfo& info_;
    const ItaniumVariant variant_;
};

}  // namespace target
