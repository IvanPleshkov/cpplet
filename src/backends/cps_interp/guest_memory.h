#pragma once

// #2300 T7a — guest objects as BYTES in target layout (docs/design/
// interp-byte-heap.md §2): the codec between the executor's register
// values (`ir::Value`) and the bytes of the virtual address space
// (backends/address_space.h), plus the two tables an address needs to
// mean something beyond data: the CODE region (one allocation per
// function, so a function pointer is an address whose provenance is the
// function) and, for the migration only, the CELL-PROXY table (a pointer
// to an object still held as a host cell, stored into bytes).
//
// Every width, size, alignment, byte order and encoding comes from the
// module's target (decision 2: the executor has no ABI of its own):
// `TargetInfo::int_rep` / `float_rep` / `float_format` / `pointer_rep`
// and `type_byte_size` / `type_byte_align` (the C++ ABI's layout).
//
// The undefined behaviour the byte model traps (decision 2 of the T7
// plan, Miri-like, no TBAA): out-of-bounds, use-after-free, a read of
// uninitialised bytes, a misaligned access, an invalid `bool`, a forged
// function pointer. Reading through another type reinterprets the bytes
// (-fno-strict-aliasing).

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backends/address_space.h"
#include "backends/interp_ops.h"
#include "ir/ir.h"

namespace target {
class Target;
struct TargetInfo;
}

namespace ir {

class GuestMemory {
public:
    explicit GuestMemory(const ::target::Target& tg);
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    mem::VirtualAddressSpace& space() { return space_; }
    const ::target::Target& target() const { return tg_; }

    // T7a — does an object of type `t` live in bytes? The scalar types
    // (arithmetic, enumeration, `bool`, data and function pointers) and
    // arrays of them; NOT a class, a reference, a pointer to member
    // (its encoding is the C++ ABI's, T7c) or a type with no layout.
    // The predicate only widens over the T7 sub-steps.
    static bool byte_repr(const ::target::Target& tg, TypePtr t);
    // Is `t` a scalar the codec encodes directly?
    static bool scalar_repr(TypePtr t);
    // ...or a reference member (#2300 T7c-2c): the codec's scalars.
    static bool codec_scalar(TypePtr t);
    // #2300 T7c-1 — does an object of class `c` live in bytes? A complete,
    // trivially copyable class with no vptr or virtual base whose bases
    // and members are all byte-representable (no reference, no pointer to
    // member) — docs/design/interp-byte-heap.md §3 T7c. Cached on the
    // class (`Class::byte_repr_verdict`).
    static bool class_repr(const ::target::Target& tg, const Class* c);
    static bool class_trivially_copyable(const Class* c);
    // #2300 T7c-2d — [class.dtor]/8 (the array cookie's question).
    static bool class_trivially_destructible(const Class* c);

    // ---- #2300 T7c — class objects in bytes ----------------------------
    // A whole object of byte-representable type `t` (a class, or an array)
    // as an IMAGE (`ObjectImage`: its object representation, padding and
    // indeterminate bytes uninitialised, provenance and host-cell pointers
    // carried). `read_image` reads its `sizeof` bytes; the bytes past the
    // class's data size (`class_data_size`: tail padding a derived member
    // may occupy) are marked uninitialised in the image.
    void read_image(TypePtr t, GuestAddr at, ObjectImage& img,
                    const FailFn& fail);
    // Store an image of an object of type `t` at `at`: its first `len`
    // bytes (the data size of a class written as a base or a
    // `[[no_unique_address]]` member; `sizeof` otherwise).
    void write_image(TypePtr t, GuestAddr at, const ObjectImage& img,
                     std::uint64_t len, const FailFn& fail);
    // The same from a scratch block holding the object's representation
    // at offset 0 (an encoded cell value).
    void write_block(TypePtr t, GuestAddr at, const mem::Block& sb,
                     std::uint64_t len, const FailFn& fail);
    // #2300 T7c — value-initialisation's zero step: each of the `n` bytes
    // at `at` that is not initialised (wholly) becomes an initialised zero;
    // initialised bytes keep their values. A partly initialised byte (a
    // bit-field's) keeps its initialised bits and zeroes the rest.
    void zero_uninit(GuestAddr at, std::uint64_t n, const FailFn& fail);
    // The same on a scratch block's bytes [off, off + n).
    void zero_uninit_block(mem::Block& b, std::uint64_t off, std::uint64_t n);
    // #2300 T7c review r1 — the zero of an AGGREGATE initialised from a
    // braced list: every scalar member (and bit-field), array element and
    // the first member of a union becomes an initialised zero; PADDING
    // keeps its state, uninitialised ([dcl.init.aggr]/5 value-initialises
    // the members the list does not reach; nothing zero-initialises the
    // padding — only zero-initialisation, [dcl.init]/6, does that).
    // (#2300 T7d-3 — `as_base`: a base subobject's virtual-base slots are
    // the complete object's, skipped; every base slot is walked as one.)
    void zero_members(GuestAddr at, TypePtr t, const FailFn& fail, bool as_base = false);
    // The data size of an object of type `t`: a class's `dsize`, any other
    // type's `sizeof`.
    std::uint64_t data_size(TypePtr t) const;
    // An image of `sizeof(t)` uninitialised bytes.
    ObjectImage blank_image(TypePtr t) const;
    // The scratch block an image's contents become (its cell pointers get
    // proxy entries the block owns: `drop_scratch` it when done), and back.
    mem::Block image_to_block(const ObjectImage& img);
    void block_to_image(const mem::Block& b, std::uint64_t off, std::uint64_t n,
                        ObjectImage& img) const;
    // The mixed period (until T7e): a CELL value of byte-representable
    // type `t` — a class's `ValueList` of its fields (a member of a class
    // still held as cells), an array's of its elements, a scalar —
    // encoded into `b` at `off` through the target layout, every leaf at
    // its offset: a union's active member (the representative slot's
    // value, read in its own type), a bit-field into its bit range, an
    // indeterminate leaf left uninitialised. An image value is copied.
    void encode_cells(mem::Block& b, std::uint64_t off, TypePtr t,
                      const Value& v, const FailFn& fail);
    // ...and back: the cell value of an object of type `t` whose bytes are
    // `b` at `off`. A leaf whose value bytes are not all initialised is an
    // indeterminate cell. A union decodes into its representative slot as
    // the member whose value bytes cover every initialised byte of the
    // union (a union no single member covers traps: its cell form cannot
    // hold it).
    Value decode_cells(const mem::Block& b, std::uint64_t off, TypePtr t,
                       const FailFn& fail);
    // #2300 T7c-2b — [bit.cast]/2: the result of a bit cast whose bytes
    // are `b` at `off`, read as a `t`, may hold an indeterminate bit only
    // in a subobject of unsigned ordinary character type (or std::byte);
    // any other smallest object containing one is undefined. Returns
    // the first such object's type (nullptr: none). A union is
    // tolerated when one of its members is.
    TypePtr bit_cast_intolerant_leaf(const mem::Block& b, std::uint64_t off,
                                     TypePtr t) const;
    // A bit-field of `width` bits starting `shift` bits into the byte at
    // `at` (the SysV allocation: little-endian bit order), as a value of
    // the field's type `t` — a load requires the bytes holding its bits
    // initialised; a store rewrites only its bits (the bytes holding them
    // become initialised).
    Value load_bits(TypePtr t, GuestAddr at, unsigned shift, unsigned width,
                    const FailFn& fail);
    void store_bits(TypePtr t, GuestAddr at, unsigned shift, unsigned width,
                    const Value& v, const FailFn& fail);
    Value decode_bits(const mem::Block& b, std::uint64_t off, TypePtr t,
                      unsigned shift, unsigned width, const FailFn& fail);
    void encode_bits(mem::Block& b, std::uint64_t off, TypePtr t, unsigned shift,
                     unsigned width, const Value& v);

    // A fresh block of `size` bytes, every byte uninitialised.
    GuestAddr allocate(std::uint64_t size, std::uint64_t align,
                       mem::BlockKind kind, TypePtr alloc_type);

    // Load / store a scalar of type `t` at `at` (bounds, liveness,
    // alignment checked; a load also requires initialised bytes and a
    // valid `bool`). `fail` throws.
    Value load(TypePtr t, GuestAddr at, const FailFn& fail);
    // The hot path of `load` / `store` for an integer or `bool` (a valid,
    // initialised, overlay-free access through provenance; `store_*`
    // takes a value already of type `t`). False: take the general path,
    // which checks and diagnoses everything.
    bool load_scalar_fast(TypePtr t, GuestAddr at, Value& out);
    bool store_scalar_fast(TypePtr t, GuestAddr at, const Value& v);
    void store(TypePtr t, GuestAddr at, const Value& v, const FailFn& fail);
    // Value-initialisation's zero of an object of type `t` (scalars and
    // arrays of them) at `at`.
    void zero(TypePtr t, GuestAddr at, const FailFn& fail);
    // #2300 T7c-2a — zero-initialisation gives a pointer to member its NULL
    // value ([dcl.init.general]/6.1), which is not zero bytes in every ABI
    // (Itanium's null data member pointer is −1): after the bytes of an
    // object of type `t` were zeroed, write the ABI's null into each of its
    // pointer-to-member subobjects whose null is not zero (a union's first
    // member only, /6.3). `only_uninit`: only into those not wholly
    // initialised yet — call it BEFORE `zero_uninit` of the object.
    // `has_nonzero_null`: does `t` hold one (cached per class)?
    bool has_nonzero_null(TypePtr t);
    // #2300 T7d-3 — `as_base`: the object is a BASE subobject, whose
    // virtual bases (its first `virtual_subobjects.size()` slots, placed at
    // the complete-object offsets of its own class) are the complete
    // object's to visit, not its own: skipped. A base slot is always walked
    // as a base.
    void null_member_ptrs(mem::Block& b, std::uint64_t off, TypePtr t,
                          bool only_uninit, const FailFn& fail, bool as_base = false);
    void null_member_ptrs(GuestAddr at, TypePtr t, bool only_uninit,
                          const FailFn& fail, bool as_base = false);
    // memcpy / memmove semantics: `n` bytes, init bits and provenance
    // copied with them; overlap handled as memmove.
    void copy(GuestAddr dst, GuestAddr src, std::uint64_t n,
              const FailFn& fail);
    // memset: `n` bytes of value `byte`, initialised, provenance cleared.
    void fill(GuestAddr dst, std::uint8_t byte, std::uint64_t n,
              const FailFn& fail);
    // #2300 T7b — `n` bytes at `at` start a new object with an
    // indeterminate value (an automatic variable's declaration reached
    // again): uninitialised, no provenance, no class object placed there.
    void uninit(GuestAddr at, std::uint64_t n, const FailFn& fail);
    // Were all `n` bytes at `at` written (bounds and liveness checked)?
    bool initialised(GuestAddr at, std::uint64_t n, const FailFn& fail);
    // Make a static block read-only (a string literal, a typeinfo name)
    // once its contents are written.
    void seal(GuestAddr base);
    // Is a write of `len` bytes aligned to `align` at `at` valid (bounds,
    // liveness, alignment)? Fails when not; writes nothing.
    void check_access(GuestAddr at, std::uint64_t len, std::uint64_t align,
                      const FailFn& fail);
    // The byte at `at` as an unsigned value (bounds + init checked).
    std::uint8_t read_byte(GuestAddr at, const FailFn& fail);
    void write_byte(GuestAddr at, std::uint8_t b, const FailFn& fail);

    // The block a pointer designates (by provenance, else by address);
    // null when it designates none (a stale or forged address).
    mem::Block* block_for(GuestAddr at) const;
    // `p ± k` elements of `elem` bytes leaves the allocation
    // ([expr.add]/4; one past the end is allowed)? Fails when it does; a
    // pointer with no block is not checked (it cannot be dereferenced
    // either).
    void check_arith(GuestAddr at, std::int64_t k, std::int64_t elem,
                     const char* what, const FailFn& fail) const;

    // ---- the code region ---------------------------------------------
    // The address of function `f` (allocated on first use; deterministic
    // per run, as the program's order of first use is).
    std::uint64_t code_address(const Function* f);
    // The function whose address is exactly `a`; null otherwise (a
    // forged or mangled function pointer).
    const Function* function_at(std::uint64_t a) const;
    // #2300 T7d-1 — the value of `&C::f` (`f` non-null): the Virtual form
    // `(vtable offset << 1) | 1` for a virtual `f` (the slot offset of its
    // class's primary vtable, `virtual_member_offset`), else its code
    // address; no `this` adjustment. False: a virtual `f` whose class has
    // no vtable layout (an internal error the caller reports).
    bool member_function_ptr(const Function* f, MemberPtr& out);
    // ---- vtables (#2300 T7d-2b; docs/design/interp-byte-heap.md Q1 a) --
    // A class's vtable GROUP (`Class::abi_vtables`) is one allocation in
    // the code region, of the group's ABI size, made on first need; its
    // bytes are not data. Each vtable's ADDRESS POINT (the value a vptr
    // holds) has a host record: which complete class the group is of,
    // which subobject the vtable serves, and each entry's code address —
    // the overrider's own, or a THUNK's, a code allocation of its own whose
    // record carries the adjustments.
    //
    // #2300 T7d-3 — a record also carries the vtable's vcall- and
    // vbase-offset components (`offsets`, the ABI's order: the k-th sits
    // `k + 3` entries below the address point) and the classes whose
    // subobject at that address the vtable SERVES (its primary chain, a
    // virtual primary base placed there included). A CONSTRUCTION group
    // (Itanium 2.6.2, B-in-C) has the base under construction as its
    // `complete` class (offsets to top are from it, [class.cdtor]) and the
    // complete object's class and the subobject's offset in it as
    // `true_complete` / `true_offset`.
    struct VTableRecord {
        const Class* complete = nullptr;
        const Class* subobject = nullptr;
        std::size_t index = 0;
        // The subobject's offset in the complete object (offset-to-top is
        // its negation).
        std::int64_t offset = 0;
        // The function entries, in slot order: code addresses, 0 for a
        // slot with no unique final overrider.
        std::vector<std::uint64_t> entries;
        std::vector<std::int64_t> offsets;
        std::vector<const Class*> serves;
        const Class* true_complete = nullptr;
        std::int64_t true_offset = 0;
        // The group's layout and address points (the record's own group).
        const ::target::VTableLayout* layout = nullptr;
        const std::vector<std::uint64_t>* group = nullptr;
        bool serves_class(const Class* c) const {
            for (const Class* s : serves)
                if (s == c) return true;
            return false;
        }
    };
    // #2300 T7d-3 — a virtual `this` thunk adds `this_adjustment`, then the
    // vcall offset at `vcall_offset` (bytes from the address point) of the
    // vtable of the virtual base `this_vbase` it then points to; a virtual
    // return adjustment converts the returned pointer from `return_from`
    // to `return_to` (the executor's `upcast`).
    struct ThunkRecord {
        const Function* fn = nullptr;
        ::target::VTableEntry::Kind kind = ::target::VTableEntry::Kind::Function;
        std::int64_t this_adjustment = 0;
        bool this_virtual = false;
        const Class* this_vbase = nullptr;
        std::int64_t vcall_offset = 0;
        std::int64_t return_adjustment = 0;
        bool return_virtual = false;
        const Class* return_from = nullptr;
        const Class* return_to = nullptr;
    };
    // The address point of each vtable of `c`'s group, in the group's
    // order (allocated and recorded on first need); empty when `c` has no
    // valid vtable layout.
    const std::vector<std::uint64_t>& vtable_group(const Class* c);
    // #2300 T7d-3 — the construction group of the `base` subobject at
    // `offset` in a complete `c` (`CXXABI::construction_vtable_layout`),
    // made on first need; empty when there is none.
    const std::vector<std::uint64_t>& construction_group(const Class* c, const Class* base,
                                                         std::int64_t offset);
    // The record of the vtable whose address point is exactly `a`; null
    // otherwise (raw storage, a forged or stale vptr).
    const VTableRecord* vtable_at(std::uint64_t a) const;
    // The thunk whose code address is exactly `a`; null otherwise.
    const ThunkRecord* thunk_at(std::uint64_t a) const;

    // #2300 T7b — a fresh address for one host object the guest holds
    // (an open file, a directory walk): a block of its own in the code
    // region, never released, never data — so a handle value is an
    // address no integer the program makes up can name by accident.
    std::uint64_t host_handle_address();

    // ---- the cell proxies (deleted with the cell path, T7e) -----------
    // A pointer to a host cell — since T7b only a class object or one of
    // its members: every scalar object is bytes — stored into bytes: its
    // bytes are the host address (what `(uintptr_t)p` has always answered
    // for a cell) and its provenance record names a proxy entry, which
    // restores the whole pointer — cell, #452 provenance, #645 anchor — on
    // a load. The entry is OWNED by the pointer slot that holds it: a new
    // one per store, copied with the slot by memcpy, freed when the slot is
    // overwritten (`drop_prov`) or its block released, so the table holds
    // exactly the cell pointers live bytes hold (a frame's `Node* p` dies
    // with the frame). Only the record restores a pointer: bytes copied
    // without it (a character loop) or an integer converted back name no
    // allocation and trap (a host address alone cannot say whether the
    // cell is alive).
    std::uint64_t cell_proxy(const Value& cell_ptr);
    const Value* cell_proxy_value(std::uint64_t rec) const;
    // Clear the provenance of `[off, off + len)` of `b`, freeing the
    // proxy entries it owned. Every provenance overwrite goes through it.
    void drop_prov(mem::Block& b, std::uint64_t off, std::uint64_t len) {
        if (!b.prov.empty() && len != 0) drop_prov_slow(b, off, len);
    }
    void drop_prov_slow(mem::Block& b, std::uint64_t off, std::uint64_t len);
    // A scratch block is done with: its proxy entries are freed.
    void drop_scratch(mem::Block& b) { drop_prov(b, 0, b.size); }
    // ---- byte images of host-cell objects ------------------------------
    // The scalar leaves of a cell object at their target-layout offsets
    // (arrays, and classes with no virtual function, virtual base, union
    // or reference member, and no bit-field: a bit-field's byte form is
    // T7c's). `trivially_copyable`: also refuse a class
    // with a user-provided destructor, copy / move constructor or
    // assignment ([class.prop]/1) — what a byte write into a LIVE object
    // requires.
    struct CellLeaf {
        Value* cell;
        TypePtr type;
        std::int64_t off;
    };
    bool flatten(Value* cell, TypePtr t, std::int64_t off,
                 std::vector<CellLeaf>& out, bool trivially_copyable) const;
    // The VALUE bytes of a scalar of type `t`: its size, except a floating
    // format's padding (x87's 10 bytes of a 16- or 12-byte object).
    std::uint64_t value_bytes(TypePtr t) const;
    // #2300 T7c-2a — a pointer to member (`Type::member_of`) through the
    // target's C++ ABI: the register's `MemberPtr` <-> its bytes.
    void encode_member_ptr(mem::Block& b, std::uint64_t off, TypePtr t,
                           const Value& v, const FailFn& fail);
    Value decode_member_ptr(const mem::Block& b, std::uint64_t off, TypePtr t,
                            const FailFn& fail);
    // A host-side scratch block (not in the address space) of `size`
    // bytes, every byte uninitialised: the byte image of a cell object.
    mem::Block scratch(std::uint64_t size) const;
    // The codec on a block at an offset (no address checks: the caller
    // owns the range). `decode` requires initialised value bytes and a
    // valid bool, as a load does.
    Value decode(const mem::Block& b, std::uint64_t off, TypePtr t,
                 const FailFn& fail);
    void encode(mem::Block& b, std::uint64_t off, TypePtr t, const Value& v,
                const FailFn& fail);
    // memmove of `n` bytes, init bits and provenance between two blocks.
    void copy_blocks(mem::Block& db, std::uint64_t doff, const mem::Block& sb,
                     std::uint64_t soff, std::uint64_t n);
    // memmove of `n` bytes from a (scratch) block into guest memory, with
    // the destination's checks (bounds, overlays) applied.
    void copy_in(GuestAddr dst, const mem::Block& sb, std::uint64_t soff,
                 std::uint64_t n, const FailFn& fail);
    // memmove of `n` bytes from guest memory into a (scratch) block, with
    // the source's checks (bounds, overlays) applied.
    void copy_out(mem::Block& db, std::uint64_t doff, GuestAddr src,
                  std::uint64_t n, const FailFn& fail);
    // A guest range as (block, offset) for a whole-range access.
    mem::Resolved range(GuestAddr at, std::uint64_t len, mem::Access acc,
                        const FailFn& fail);

    // Release a heap block at its base (its overlays are retired, never
    // freed: a stale cell pointer into one stays a guest-level bug).
    void release(GuestAddr base);

    // ---- the T7a overlays (deleted with the cell path, T7c/T7e) -------
    // A CLASS object placed into byte storage (`new (buf) T`, or an
    // implicit-lifetime object a cast names, [intro.object]/10) is still
    // a host cell until classes are bytes: it lives here, keyed by its
    // address, and the bytes it covers trap when accessed as bytes.
    Value* overlay_find(GuestAddr at, const FailFn& fail);
    // #2300 T7d-1 review r5 — the class object whose storage CONTAINS
    // `at` (a base subobject's address inside it), with `at`'s offset in
    // it (`inner`); null when no overlay covers `at`.
    Value* overlay_containing(GuestAddr at, std::uint64_t& inner);
    // The class object at `at` / held in `cell` ends its lifetime: its
    // destructor starts ([basic.life]/1.4), however `this` arrived (a
    // byte address, or already the overlay cell's pointer: `p->~T()`,
    // destroy_at, a virtual destructor). Its bytes then read as
    // uninitialised and the next write over them retires it.
    void end_overlay(GuestAddr at);
    void end_overlay_cell(const Value* cell);
    // Storage reuse ([basic.life]/1.5): every class object overlapping
    // [at, at + len) ends and is retired — a placement new over it.
    void retire_overlays_at(GuestAddr at, std::uint64_t len, const FailFn& fail);
    Value* overlay_install(GuestAddr at, TypePtr t, Value v,
                           const FailFn& fail);

    // Census.
    std::uint64_t proxies() const { return proxy_values_.size() - proxy_free_.size(); }
    std::uint64_t overlay_count() const { return overlays_.size(); }

private:
    std::uint64_t ptr_size(TypePtr t) const;
    void write_uint(mem::Block& b, std::uint64_t off, std::uint64_t size,
                    std::uint64_t lo, std::uint64_t hi);
    void read_uint(const mem::Block& b, std::uint64_t off, std::uint64_t size,
                   std::uint64_t& lo, std::uint64_t& hi) const;
    mem::Resolved resolve(GuestAddr at, std::uint64_t len, std::uint64_t align,
                          mem::Access acc, const FailFn& fail);

    const ::target::Target& tg_;
    mem::VirtualAddressSpace space_;
    // #2300 T7b — the codec's per-type facts (size, alignment, value
    // bytes), asked of the target once per type and cached by address in
    // a small direct-mapped table: every load and store needs them.
    struct ScalarDesc {
        const Type* t = nullptr;
        std::uint64_t size = 0, align = 0, vbytes = 0;
        IntShape shape;   // an integer kind's width and signedness
    };
    static constexpr std::size_t kDescCache = 256;
    ScalarDesc desc_cache_[kDescCache];
    const ScalarDesc& desc(TypePtr t);
    bool host_little_ = true;
    std::unordered_map<const Type*, bool> nonzero_null_;
    std::unordered_map<const Function*, std::uint64_t> code_of_;
    std::unordered_map<std::uint64_t, const Function*> fn_at_;
    // #2300 T7d-2b — the vtable groups and thunks (above).
    std::unordered_map<const Class*, std::vector<std::uint64_t>> vtable_groups_;
    // #2300 T7d-3 — construction groups by (complete class, base, offset),
    // with the layouts they were made from.
    std::map<std::tuple<const Class*, const Class*, std::int64_t>,
             std::pair<std::unique_ptr<::target::VTableLayout>, std::vector<std::uint64_t>>>
        construction_groups_;
    void make_group(const Class* complete, const ::target::VTableLayout& vt,
                    const Class* true_complete, std::int64_t base_offset,
                    std::vector<std::uint64_t>& aps);
    std::unordered_map<std::uint64_t, VTableRecord> vtable_at_;
    std::unordered_map<std::uint64_t, ThunkRecord> thunk_at_;
    void retire_overlays(mem::Block& b, std::uint64_t off, std::uint64_t len);
    friend class OverlayAccess;

    std::vector<Value> proxy_values_;
    std::vector<std::uint64_t> proxy_free_;   // freed entries, reused first
    struct Overlay {
        std::uint64_t size = 0;
        bool ended = false;   // its destructor has started
        std::unique_ptr<Value> cell;
    };
    // overlay cell -> its key, to end an overlay from its `this`.
    std::unordered_map<const Value*, std::pair<std::uint64_t, std::uint64_t>> overlay_of_cell_;
    // (block id, offset) -> the cell placed there.
    std::map<std::pair<std::uint64_t, std::uint64_t>, Overlay> overlays_;
    std::vector<std::unique_ptr<Value>> overlay_graveyard_;
};

}  // namespace ir
