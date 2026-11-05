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

    // A fresh block of `size` bytes, every byte uninitialised.
    GuestAddr allocate(std::uint64_t size, std::uint64_t align,
                       mem::BlockKind kind, TypePtr alloc_type);

    // Load / store a scalar of type `t` at `at` (bounds, liveness,
    // alignment checked; a load also requires initialised bytes and a
    // valid `bool`). `fail` throws.
    Value load(TypePtr t, GuestAddr at, const FailFn& fail);
    void store(TypePtr t, GuestAddr at, const Value& v, const FailFn& fail);
    // Value-initialisation's zero of an object of type `t` (scalars and
    // arrays of them) at `at`.
    void zero(TypePtr t, GuestAddr at, const FailFn& fail);
    // memcpy / memmove semantics: `n` bytes, init bits and provenance
    // copied with them; overlap handled as memmove.
    void copy(GuestAddr dst, GuestAddr src, std::uint64_t n,
              const FailFn& fail);
    // memset: `n` bytes of value `byte`, initialised, provenance cleared.
    void fill(GuestAddr dst, std::uint8_t byte, std::uint64_t n,
              const FailFn& fail);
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

    // ---- the T7a cell proxies (deleted with the cell path, T7e) -------
    // A pointer to a host cell stored into bytes: its bytes are the host
    // address (what `(uintptr_t)p` has always answered for a cell) and
    // its provenance record names this entry, which restores the whole
    // pointer — cell, #452 provenance, #645 anchor — on a load. Only the
    // record does: bytes copied without it (a character loop) or an
    // integer converted back name no allocation and trap (the cell may be
    // long dead; a host address alone cannot say — T7b gives locals
    // addresses).
    std::uint64_t cell_proxy(const Value& cell_ptr);
    const Value* cell_proxy_value(std::uint64_t rec) const;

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
    std::uint64_t proxies() const { return proxy_values_.size(); }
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
    std::unordered_map<const Function*, std::uint64_t> code_of_;
    std::unordered_map<std::uint64_t, const Function*> fn_at_;
    void retire_overlays(mem::Block& b, std::uint64_t off, std::uint64_t len);
    friend class OverlayAccess;

    std::vector<Value> proxy_values_;
    std::unordered_map<std::uint64_t, std::uint64_t> proxy_index_;   // key hash -> entry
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
