#pragma once

// #2300 T7a — the executor's guest memory (docs/design/target-abi.md §6
// "Memory", docs/design/interp-byte-heap.md §2).
//
// A guest pointer IS an address of the target: an unsigned integer of the
// target's pointer width in a virtual address space the executor owns.
// Provenance is side metadata — the allocation a pointer was derived
// from — never bits of the address, so a 4-byte pointer (ILP32) carries
// exactly what an 8-byte one does.
//
// `AddressSpace` is the interface; `VirtualAddressSpace` the only
// implementation (a host-mapped one is reserved for FFI, §6 "Host
// boundary", and has no code). It owns allocation and translation:
//
//   * allocation is deterministic FIRST-FIT (the lowest address that
//     fits) inside a region, with a guard gap after every block so a
//     one-past-the-end address never belongs to the next allocation;
//     null is 0 and the first page is never allocated;
//   * an interval map from address to block (`block_containing`);
//   * every block carries its bytes, ONE init bit per byte (a byte no
//     store has written reads as uninitialised and traps) and a
//     provenance side map: for each pointer stored in the block, the
//     allocation it points into, at the offset it was stored;
//   * a freed block keeps its id dead forever (ids are never reused:
//     slot index + generation), so a pointer whose provenance names it
//     traps as a use-after-free whatever the address now holds; the
//     freed range sits in a quarantine before first-fit may reuse it.
//
// Plain C++17, self-hostable (cpplet compiles and runs this file).

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ir {
struct Type;
namespace mem {

using Address = std::uint64_t;
// An allocation's identity: (generation << 32) | (slot + 1). 0 = none.
using ProvId = std::uint64_t;

// What an allocation is for. `Heap` / `HeapArray` are the two forms of
// a new-expression (a delete of the other form is undefined behaviour,
// [expr.delete]/2); `Literal` a string literal, a typeinfo name or a
// guest argv block (static storage, never released); `Code` a
// function's address in the code region. #2300 T7b: `Frame` one
// activation's automatic objects (released when the activation ends —
// a pointer to a local that outlives it is a use after free), `Static`
// the namespace-scope variables of a module or one function-local
// `static`, `ThreadLocal` one `thread_local` variable of one thread, `HostHandle`
// the address of one host object the guest holds (an open file, a
// directory walk: opaque, in the code region, never data).
enum class BlockKind : std::uint8_t {
    Heap, HeapArray, Literal, Code, Frame, Static, ThreadLocal, HostHandle,
    Exception,  // #2300 T7c-2c review r1 F2 — a thrown object of a byte class
    // #2300 T7d-2b review r1 B2 — raw storage a call of the replaceable
    // global `operator new` / `operator new[]` returned ([new.delete]):
    // no object, no type; released only by the matching `operator delete`.
    OperatorNew, OperatorNewArray,
    Malloc      // what `std::malloc` and its family returned
};
// Does a block of this kind hold data (bytes a load or store may reach)?
inline bool holds_data(BlockKind k) {
    return k != BlockKind::Code && k != BlockKind::HostHandle;
}
const char* block_kind_name(BlockKind k);
// "a 4-byte" / "an 8-byte": an allocation's size in a message.
std::string sized(std::uint64_t n);

struct Block {
    Address base = 0;
    std::uint64_t size = 0;
    std::uint64_t align = 1;
    std::uint64_t reserved = 0;   // the range taken, guard gap included
    ProvId id = 0;
    BlockKind kind = BlockKind::Heap;
    bool live = true;
    const Type* alloc_type = nullptr;   // diagnostics only
    // A string literal's or a typeinfo name's storage: writing it is
    // undefined ([lex.string]/9 — "the effect of attempting to modify a
    // string literal object is undefined") and traps.
    bool read_only = false;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint64_t> init;    // bit i: byte i was written
    // Provenance of the pointer stored at offset `k * prov_stride` (a
    // pointer is stored aligned — a misaligned access traps — so one
    // slot per pointer-aligned offset is exact). Empty until the first
    // pointer store; 0 = no provenance there.
    std::vector<std::uint64_t> prov;
    std::uint32_t prov_stride = 1;   // the data pointer's alignment
    // #2300 T7c — init BITS of the bytes a bit-field store initialised
    // only partly (Miri tracks init per byte; a bit-field is narrower, and
    // an unwritten bit-field sharing a byte with a written one must still
    // read as uninitialised): offset -> the initialised bits of that byte.
    // A byte here has its init bit CLEAR; a whole-byte init change
    // (`set_init`) supersedes its entry; all eight bits make it a plain
    // initialised byte.
    std::map<std::uint64_t, std::uint8_t> partial;
    void drop_partial(std::uint64_t off, std::uint64_t len) {
        if (partial.empty() || len == 0) return;
        // One element at a time: cpplet's own std/map (which runs this file
        // under self-interpretation) has no range `erase(first, last)` yet.
        for (auto it = partial.lower_bound(off);
             it != partial.end() && it->first < off + len;)
            it = partial.erase(it);
    }
    // The initialised bits of byte `off` (0xFF: the whole byte).
    std::uint8_t init_bits(std::uint64_t off) const {
        if (byte_init(off)) return 0xFF;
        if (partial.empty()) return 0;
        auto it = partial.find(off);
        return it == partial.end() ? 0 : it->second;
    }

    bool byte_init(std::uint64_t off) const {
        return (init[off >> 6] >> (off & 63)) & 1u;
    }
    // A range inside one 64-bit word of init bits (every scalar's) is
    // one mask test; longer ones take the out-of-line walk.
    bool range_init(std::uint64_t off, std::uint64_t len) const {
        if (len != 0 && len < 64 && (off >> 6) == ((off + len - 1) >> 6)) {
            const std::uint64_t m = ((std::uint64_t{1} << len) - 1) << (off & 63);
            return (init[off >> 6] & m) == m;
        }
        return range_init_slow(off, len);
    }
    void set_init(std::uint64_t off, std::uint64_t len, bool on) {
        if (!partial.empty()) drop_partial(off, len);
        if (len != 0 && len < 64 && (off >> 6) == ((off + len - 1) >> 6)) {
            const std::uint64_t m = ((std::uint64_t{1} << len) - 1) << (off & 63);
            if (on) init[off >> 6] |= m;
            else init[off >> 6] &= ~m;
            return;
        }
        set_init_slow(off, len, on);
    }
    bool range_init_slow(std::uint64_t off, std::uint64_t len) const;
    void set_init_slow(std::uint64_t off, std::uint64_t len, bool on);
    // Forget every pointer whose stored bytes overlap [off, off + len).
    void clear_prov(std::uint64_t off, std::uint64_t len);
    void set_prov(std::uint64_t off, std::uint64_t p);
    std::uint64_t prov_at(std::uint64_t off) const;
};

// What `resolve` checks an access for.
enum class Access : std::uint8_t { Read, Write };

// A failed check. `what` is the full message; the interpreter adds the
// source location.
struct MemoryFault {
    std::string what;
};

struct Resolved {
    Block* block = nullptr;
    std::uint64_t off = 0;
};

class AddressSpace {
public:
    virtual ~AddressSpace() = default;
    virtual Address allocate(std::uint64_t size, std::uint64_t align,
                             BlockKind kind) = 0;
    virtual void release(Address base) = 0;
    // Translate an access of `len` bytes at `a` made through a pointer of
    // provenance `prov` (0: none — resolved by address, the permissive
    // "exposed" rule of an integer -> pointer cast). Throws MemoryFault
    // on a null, dangling, out-of-bounds or misaligned access.
    virtual Resolved resolve(Address a, ProvId prov, std::uint64_t len,
                             std::uint64_t align, Access acc) = 0;
};

class VirtualAddressSpace : public AddressSpace {
public:
    // Every number is the target's, asked by kind by the caller
    // (GuestMemory): the code and data regions of its process image, the
    // minimum alignment of a block (`__STDCPP_DEFAULT_NEW_ALIGNMENT__`)
    // and the alignment of a data pointer (the provenance map's grain).
    struct Params {
        Address code_base = 0, code_limit = 0, data_base = 0, data_limit = 0;
        std::uint64_t min_align = 1;
        std::uint32_t pointer_align = 1;
    };
    explicit VirtualAddressSpace(const Params& p);
    ~VirtualAddressSpace() override;

    Address allocate(std::uint64_t size, std::uint64_t align,
                     BlockKind kind) override;
    // `allocate`, answering the new block itself (what `block_at` of the
    // returned address would answer) — no second lookup by address.
    Block* allocate_block(std::uint64_t size, std::uint64_t align,
                          BlockKind kind);
    void release(Address base) override;
    // `release(base)`, with the provenance the caller holds for it as a
    // hint: when it names the live FRAME block at `base`, that block is
    // released without a lookup by address (#2857). Any other case is
    // `release(base)` itself.
    void release(Address base, ProvId hint);
    Resolved resolve(Address a, ProvId prov, std::uint64_t len,
                     std::uint64_t align, Access acc) override;


    // The live block with id `p`, or null (dead / never issued).
    Block* block_of(ProvId p) const;
    // `block_of` inline, for the access fast path.
    Block* live_block_of(ProvId p) const {
        if (p == 0) return nullptr;
        const std::uint64_t slot = (p & 0xffffffffull) - 1;
        if (slot >= slots_.size()) return nullptr;
        Block* b = slots_[slot].get();
        return (b && b->id == p && b->live) ? b : nullptr;
    }
    // The block whose [base, base + size] holds `a` (the one-past-the-
    // end address included), live or quarantined; null if none.
    Block* block_containing(Address a) const;
    // The block at `base` exactly (live), or null.
    Block* block_at(Address base) const;
    // Was `p` ever issued (so a null `block_of` means "freed")?
    bool issued(ProvId p) const;

    // Census (CPPLET_HEAP_STATS).
    std::uint64_t live_blocks() const { return live_blocks_; }
    std::uint64_t live_bytes() const { return live_bytes_; }
    std::uint64_t peak_bytes() const { return peak_bytes_; }
    std::uint64_t total_allocations() const { return total_allocs_; }

private:
    struct Region {
        Address lo = 0, hi = 0;           // [lo, hi)
        std::map<Address, std::uint64_t> free;      // start -> length
        std::vector<std::set<Address>> by_class;    // log2(length) -> starts
        std::uint64_t nonempty = 0;                 // bit k: by_class[k] non-empty
    };
    static unsigned size_class(std::uint64_t len);
    void region_insert(Region& r, Address start, std::uint64_t len);
    void region_erase(Region& r, Address start, std::uint64_t len);
    void region_free(Region& r, Address start, std::uint64_t len);
    bool region_take(Region& r, std::uint64_t len, std::uint64_t align,
                     Address& out);
    Region& region_for(BlockKind k) { return holds_data(k) ? data_ : code_; }
    void retire_quarantine(std::uint64_t keep_bytes);

    Params params_;
    Region code_, data_;
    std::vector<std::unique_ptr<Block>> slots_;
    std::vector<std::uint32_t> generation_;
    std::vector<std::uint32_t> free_slots_;
    // Live + quarantined blocks, by base — and (#2857) the range of every
    // frame waiting in the frame cache, mapped to `kCachedFrame`: a
    // released frame's entry is not erased but parked, and the next frame
    // taking that range from the cache reuses the entry in place (no node
    // allocation, no rebalancing per call). Such an entry stands for NO
    // block: every reader treats it as absent (`block_containing`,
    // `block_at`, `release`), which answers what the map without it
    // would — its range is the cache's alone, so no block overlaps it.
    using ByBase = std::map<Address, std::uint32_t>;
    static constexpr std::uint32_t kCachedFrame = 0xffffffffu;
    ByBase by_base_;
    // The `by_base_` entry of the live frame in each slot (valid only
    // while that slot holds a live `Frame` block).
    std::vector<ByBase::iterator> frame_entry_;
    void release_frame(std::uint32_t slot, Block* b, ByBase::iterator it);
    struct Quarantined { std::uint32_t slot; };
    std::vector<Quarantined> quarantine_;        // FIFO (head index below)
    std::size_t quarantine_head_ = 0;
    std::uint64_t quarantine_bytes_ = 0;
    std::uint64_t live_blocks_ = 0, live_bytes_ = 0, peak_bytes_ = 0;
    std::uint64_t total_allocs_ = 0;
    // #2300 T7b — frames (`BlockKind::Frame`) come and go with every
    // activation, last in first out, as a hardware stack's do: a released
    // frame's range is not quarantined but kept here, by its reserved
    // length, and the next frame of that length takes the most recently
    // released one (deterministic: it depends only on the program's own
    // call order). Its id is dead at once (the slot's generation moves
    // on), so a pointer to a local of a returned activation still traps
    // through its provenance; one without provenance (an integer cast
    // back) may name a later frame at the same address, as on hardware.
    // The block records themselves are pooled, keeping their buffers.
    // #2857 — each cached range is held as its parked `by_base_` entry
    // (the address is its key), and the per-length stacks are indexed by
    // `body / min_align` (body = reserved - guard) for the usual frame
    // sizes, by a map above that: the same stacks, no tree walk per call.
    using FrameStack = std::vector<ByBase::iterator>;
    static constexpr std::uint64_t kFrameCacheDirect = 1024;
    std::vector<FrameStack> frame_cache_small_;
    std::map<std::uint64_t, FrameStack> frame_cache_big_;
    // The stack for frames of `reserved` length; null if none was made.
    FrameStack* frame_stack(std::uint64_t reserved, bool create);
    std::vector<std::unique_ptr<Block>> block_pool_;
    Block* take_block(std::uint32_t slot);
};

}  // namespace mem
}  // namespace ir
