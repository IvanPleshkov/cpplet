#include "backends/address_space.h"

namespace ir {
namespace mem {

namespace {

// The gap left free after every block: a one-past-the-end address is
// never the first byte of another allocation, and an access that strays
// a few bytes past its block lands in no block at all.
constexpr std::uint64_t kGuard = 16;
// A freed range is not handed out again until this many bytes of later
// frees (or this many blocks) have passed through the quarantine, so a
// stale pointer WITHOUT provenance (an integer cast back to a pointer)
// still meets the dead block, not a new one, for a while.
constexpr std::uint64_t kQuarantineBytes = std::uint64_t{1} << 20;
constexpr std::size_t kQuarantineBlocks = 1024;

std::uint64_t align_up(std::uint64_t v, std::uint64_t a) {
    if (a <= 1) return v;
    const std::uint64_t r = v % a;
    return r == 0 ? v : v + (a - r);
}

}  // namespace

// "a" or "an" before a number spelled in decimal ("an 8-byte", "an 11-byte").
std::string sized(std::uint64_t n) {
    const std::string d = std::to_string(n);
    const bool an = d[0] == '8'
        || ((d.size() % 3) == 2 && (d.compare(0, 2, "11") == 0 || d.compare(0, 2, "18") == 0));
    return (an ? "an " : "a ") + d + "-byte";
}

const char* block_kind_name(BlockKind k) {
    switch (k) {
        case BlockKind::Heap: return "new";
        case BlockKind::HeapArray: return "new[]";
        case BlockKind::Literal: return "static";
        case BlockKind::Code: return "code";
        case BlockKind::Frame: return "frame";
        case BlockKind::Static: return "static";
        case BlockKind::ThreadLocal: return "thread_local";
        case BlockKind::HostHandle: return "host handle";
        case BlockKind::Exception: return "exception object";
        case BlockKind::OperatorNew: return "operator new";
        case BlockKind::OperatorNewArray: return "operator new[]";
        case BlockKind::Malloc: return "malloc";
    }
    return "?";
}

bool Block::range_init_slow(std::uint64_t off, std::uint64_t len) const {
    for (std::uint64_t i = 0; i < len; ++i) {
        const std::uint64_t b = off + i;
        if ((b & 63) == 0 && len - i >= 64) {
            if (init[b >> 6] != ~std::uint64_t{0}) return false;
            i += 63;
            continue;
        }
        if (!byte_init(b)) return false;
    }
    return true;
}

void Block::set_init_slow(std::uint64_t off, std::uint64_t len, bool on) {
    for (std::uint64_t i = 0; i < len; ++i) {
        const std::uint64_t b = off + i;
        if ((b & 63) == 0 && len - i >= 64) {
            init[b >> 6] = on ? ~std::uint64_t{0} : 0;
            i += 63;
            continue;
        }
        const std::uint64_t bit = std::uint64_t{1} << (b & 63);
        if (on) init[b >> 6] |= bit;
        else init[b >> 6] &= ~bit;
    }
}

void Block::clear_prov(std::uint64_t off, std::uint64_t len) {
    if (prov.empty() || len == 0) return;
    const std::uint64_t first = off / prov_stride;
    std::uint64_t last = (off + len - 1) / prov_stride;
    if (last >= prov.size()) last = prov.size() - 1;
    for (std::uint64_t k = first; k <= last && k < prov.size(); ++k) prov[k] = 0;
}

void Block::set_prov(std::uint64_t off, std::uint64_t p) {
    if (p == 0 && prov.empty()) return;
    if (prov.empty()) prov.assign((size + prov_stride - 1) / prov_stride, 0);
    const std::uint64_t k = off / prov_stride;
    // A misaligned pointer, a member of a packed class, has no place here: its address says what it points into.
    if (k * prov_stride == off && k < prov.size()) prov[k] = p;
}

std::uint64_t Block::prov_at(std::uint64_t off) const {
    if (prov.empty() || off % prov_stride != 0) return 0;
    const std::uint64_t k = off / prov_stride;
    return k < prov.size() ? prov[k] : 0;
}

VirtualAddressSpace::VirtualAddressSpace(const Params& p) : params_(p) {
    code_.lo = p.code_base;
    code_.hi = p.code_limit;
    data_.lo = p.data_base;
    data_.hi = p.data_limit;
    code_.by_class.resize(64);
    data_.by_class.resize(64);
    region_insert(code_, code_.lo, code_.hi - code_.lo);
    region_insert(data_, data_.lo, data_.hi - data_.lo);
}

VirtualAddressSpace::~VirtualAddressSpace() = default;

unsigned VirtualAddressSpace::size_class(std::uint64_t len) {
    unsigned k = 0;
    while (k < 63 && (len >> (k + 1)) != 0) ++k;
    return k;
}

void VirtualAddressSpace::region_insert(Region& r, Address start,
                                        std::uint64_t len) {
    r.free[start] = len;
    const unsigned k = size_class(len);
    r.by_class[k].insert(start);
    r.nonempty |= std::uint64_t{1} << k;
}

void VirtualAddressSpace::region_erase(Region& r, Address start,
                                       std::uint64_t len) {
    r.free.erase(start);
    const unsigned k = size_class(len);
    r.by_class[k].erase(start);
    if (r.by_class[k].empty()) r.nonempty &= ~(std::uint64_t{1} << k);
}

void VirtualAddressSpace::region_free(Region& r, Address start,
                                      std::uint64_t len) {
    // Coalesce with the free neighbours on both sides.
    auto next = r.free.lower_bound(start);
    if (next != r.free.end() && next->first == start + len) {
        const Address ns = next->first;
        const std::uint64_t nl = next->second;
        region_erase(r, ns, nl);
        len += nl;
    }
    auto it = r.free.lower_bound(start);
    if (it != r.free.begin()) {
        --it;
        if (it->first + it->second == start) {
            const Address ps = it->first;
            const std::uint64_t pl = it->second;
            region_erase(r, ps, pl);
            start = ps;
            len += pl;
        }
    }
    region_insert(r, start, len);
}

// First fit: the LOWEST address of any free range that holds `len` bytes
// aligned to `align`. Ranges are bucketed by size class; every range in a
// class above `len`'s fits by size, so per class only its lowest fitting
// range is a candidate and the answer is the least of them — exact first
// fit without walking every hole.
bool VirtualAddressSpace::region_take(Region& r, std::uint64_t len,
                                      std::uint64_t align, Address& out) {
    const unsigned c0 = size_class(len);
    bool found = false;
    Address best = 0;
    std::uint64_t best_len = 0;
    for (unsigned k = c0; k < 64; ++k) {
        if (!((r.nonempty >> k) & 1u)) continue;
        for (Address s : r.by_class[k]) {
            if (found && s >= best) break;
            const std::uint64_t l = r.free[s];
            const Address a = align_up(s, align);
            if (a >= s && a - s <= l && l - (a - s) >= len) {
                found = true;
                best = s;
                best_len = l;
                break;
            }
        }
    }
    if (!found) return false;
    const Address a = align_up(best, align);
    region_erase(r, best, best_len);
    if (a > best) region_insert(r, best, a - best);
    const Address end = a + len;
    if (end < best + best_len) region_insert(r, end, best + best_len - end);
    out = a;
    return true;
}

Block* VirtualAddressSpace::take_block(std::uint32_t slot) {
    std::unique_ptr<Block> b;
    if (!block_pool_.empty()) {
        b = std::move(block_pool_.back());
        block_pool_.pop_back();
        b->live = true;
        b->alloc_type = nullptr;
        b->read_only = false;
        b->prov.clear();
        b->partial.clear();
    } else {
        b.reset(new Block());
    }
    slots_[slot] = std::move(b);
    return slots_[slot].get();
}

VirtualAddressSpace::FrameStack*
VirtualAddressSpace::frame_stack(std::uint64_t reserved, bool create) {
    const std::uint64_t grain = params_.min_align > 1 ? params_.min_align : 1;
    const std::uint64_t k = (reserved - kGuard) / grain;
    if (k < kFrameCacheDirect) {
        if (k >= frame_cache_small_.size()) {
            if (!create) return nullptr;
            frame_cache_small_.resize(k + 1);
        }
        return &frame_cache_small_[k];
    }
    if (!create) {
        auto it = frame_cache_big_.find(reserved);
        return it == frame_cache_big_.end() ? nullptr : &it->second;
    }
    return &frame_cache_big_[reserved];
}

Address VirtualAddressSpace::allocate(std::uint64_t size, std::uint64_t align,
                                      BlockKind kind) {
    return allocate_block(size, align, kind)->base;
}

Block* VirtualAddressSpace::allocate_block(std::uint64_t size,
                                           std::uint64_t align,
                                           BlockKind kind) {
    // Every block starts on at least the target's
    // `__STDCPP_DEFAULT_NEW_ALIGNMENT__`; a stricter request is honoured.
    if (align < params_.min_align) align = params_.min_align;
    const std::uint64_t body = align_up(size == 0 ? 1 : size, params_.min_align);
    const std::uint64_t reserved = body + kGuard;
    if (body < size) throw MemoryFault{"allocation size overflows the address space"};
    Region& r = region_for(kind);
    Address a = 0;
    // The parked `by_base_` entry of the range the frame cache hands out.
    ByBase::iterator cached_entry;
    bool cached = false;
    if (kind == BlockKind::Frame) {
        FrameStack* fc = frame_stack(reserved, false);
        if (fc && !fc->empty() && fc->back()->first % align == 0) {
            cached_entry = fc->back();
            a = cached_entry->first;
            fc->pop_back();
            cached = true;
        }
    }
    if (!cached && !region_take(r, reserved, align, a)) {
        retire_quarantine(0);
        if (!region_take(r, reserved, align, a))
            throw MemoryFault{"out of guest address space (an allocation of "
                              + std::to_string(size) + " bytes)"};
    }
    std::uint32_t slot;
    if (!free_slots_.empty()) {
        slot = free_slots_.back();
        free_slots_.pop_back();
    } else {
        slot = static_cast<std::uint32_t>(slots_.size());
        slots_.push_back(nullptr);
        generation_.push_back(0);
        frame_entry_.push_back(ByBase::iterator());
    }
    Block* b = take_block(slot);
    b->base = a;
    b->size = size;
    b->align = align;
    b->reserved = reserved;
    b->kind = kind;
    b->id = (static_cast<std::uint64_t>(generation_[slot]) << 32)
            | (static_cast<std::uint64_t>(slot) + 1);
    b->prov_stride = params_.pointer_align;
    if (holds_data(kind)) {
        b->bytes.assign(size, 0);
        b->init.assign((size + 63) / 64, 0);
    }
    if (cached) {
        // The range's parked entry, reused in place.
        cached_entry->second = slot;
        frame_entry_[slot] = cached_entry;
    } else if (kind == BlockKind::Frame) {
        // A range fresh from the region: no entry has its base (it was
        // free), so this inserts exactly what `by_base_[a] = slot` would.
        auto ins = by_base_.emplace(a, slot);
        ins.first->second = slot;
        frame_entry_[slot] = ins.first;
    } else {
        by_base_[a] = slot;
    }
    ++live_blocks_;
    ++total_allocs_;
    live_bytes_ += size;
    if (live_bytes_ > peak_bytes_) peak_bytes_ = live_bytes_;
    return b;
}

// A stack frame: its id dies now (the generation moves on, so `issued`
// still answers for it and `block_of` never again), its range waits in
// the frame cache (its `by_base_` entry parked), its record in the pool.
void VirtualAddressSpace::release_frame(std::uint32_t slot, Block* b,
                                        ByBase::iterator it) {
    b->live = false;
    --live_blocks_;
    live_bytes_ -= b->size;
    it->second = kCachedFrame;
    frame_stack(b->reserved, true)->push_back(it);
    block_pool_.push_back(std::move(slots_[slot]));
    ++generation_[slot];
    free_slots_.push_back(slot);
}

void VirtualAddressSpace::release(Address base, ProvId hint) {
    if (hint != 0) {
        const std::uint64_t s = (hint & 0xffffffffull) - 1;
        if (s < slots_.size()) {
            Block* b = slots_[s].get();
            // The live frame block at `base`: `by_base_` maps `base` to
            // this very slot (one entry per base), so this is the block
            // the lookup by address would find.
            if (b && b->id == hint && b->live && b->base == base
                && b->kind == BlockKind::Frame) {
                const std::uint32_t slot = static_cast<std::uint32_t>(s);
                release_frame(slot, b, frame_entry_[slot]);
                return;
            }
        }
    }
    release(base);
}

void VirtualAddressSpace::release(Address base) {
    auto it = by_base_.find(base);
    if (it == by_base_.end() || it->second == kCachedFrame) return;
    const std::uint32_t slot = it->second;
    Block* b = slots_[slot].get();
    if (!b || !b->live) return;
    if (b->kind == BlockKind::Frame) {
        release_frame(slot, b, it);
        return;
    }
    b->live = false;
    --live_blocks_;
    live_bytes_ -= b->size;
    // The bytes go back to the host now; the record stays (dead) so a
    // stale pointer is diagnosed as what it is.
    std::vector<std::uint8_t>().swap(b->bytes);
    std::vector<std::uint64_t>().swap(b->init);
    std::vector<std::uint64_t>().swap(b->prov);
    quarantine_.push_back(Quarantined{slot});
    quarantine_bytes_ += b->reserved;
    retire_quarantine(kQuarantineBytes);
}

void VirtualAddressSpace::retire_quarantine(std::uint64_t keep_bytes) {
    while (quarantine_head_ < quarantine_.size()
           && (quarantine_bytes_ > keep_bytes
               || quarantine_.size() - quarantine_head_ > kQuarantineBlocks)) {
        const std::uint32_t slot = quarantine_[quarantine_head_++].slot;
        Block* b = slots_[slot].get();
        if (b) {
            quarantine_bytes_ -= b->reserved;
            by_base_.erase(b->base);
            region_free(region_for(b->kind), b->base, b->reserved);
            slots_[slot].reset();
        }
        ++generation_[slot];
        free_slots_.push_back(slot);
    }
    if (quarantine_head_ > 4096 && quarantine_head_ * 2 > quarantine_.size()) {
        quarantine_.erase(quarantine_.begin(),
                          quarantine_.begin()
                              + static_cast<std::ptrdiff_t>(quarantine_head_));
        quarantine_head_ = 0;
    }
}

Block* VirtualAddressSpace::block_of(ProvId p) const {
    if (p == 0) return nullptr;
    const std::uint64_t slot = (p & 0xffffffffull) - 1;
    if (slot >= slots_.size()) return nullptr;
    Block* b = slots_[slot].get();
    if (!b || b->id != p || !b->live) return nullptr;
    return b;
}

bool VirtualAddressSpace::issued(ProvId p) const {
    if (p == 0) return false;
    const std::uint64_t slot = (p & 0xffffffffull) - 1;
    if (slot >= generation_.size()) return false;
    return (p >> 32) <= generation_[slot];
}

Block* VirtualAddressSpace::block_containing(Address a) const {
    auto it = by_base_.upper_bound(a);
    if (it == by_base_.begin()) return nullptr;
    --it;
    // A parked frame-cache range holds no block, and the map without its
    // entry answers null here too: the block below it ends, guard gap
    // included, before the range begins, so `a` is past that block's end.
    if (it->second == kCachedFrame) return nullptr;
    Block* b = slots_[it->second].get();
    if (!b) return nullptr;
    if (a > b->base + b->size) return nullptr;
    return b;
}

Block* VirtualAddressSpace::block_at(Address base) const {
    auto it = by_base_.find(base);
    if (it == by_base_.end() || it->second == kCachedFrame) return nullptr;
    Block* b = slots_[it->second].get();
    return (b && b->live) ? b : nullptr;
}

namespace {
std::string hex(std::uint64_t v) {
    static const char* d = "0123456789abcdef";
    std::string s;
    do {
        s.insert(s.begin(), d[v & 15]);
        v >>= 4;
    } while (v != 0);
    return "0x" + s;
}
}  // namespace

Resolved VirtualAddressSpace::resolve(Address a, ProvId prov,
                                      std::uint64_t len, std::uint64_t align,
                                      Access acc) {
    const char* verb = acc == Access::Read ? "read" : "write";
    if (a == 0)
        throw MemoryFault{std::string(verb) + " through a null pointer"};
    Block* b = nullptr;
    if (prov != 0) {
        b = block_of(prov);
        if (!b) {
            if (issued(prov))
                throw MemoryFault{std::string(verb)
                                  + " of a released allocation (use after free)"};
            throw MemoryFault{std::string(verb) + " through an invalid pointer"};
        }
    } else {
        b = block_containing(a);
        if (!b)
            throw MemoryFault{std::string(verb) + " at " + hex(a)
                              + ", an address no allocation contains"};
        if (!b->live)
            throw MemoryFault{std::string(verb)
                              + " of a released allocation (use after free)"};
    }
    if (b->kind == BlockKind::Code)
        throw MemoryFault{std::string(verb)
                          + " of a function's code (a function pointer is not data)"};
    if (b->kind == BlockKind::HostHandle)
        throw MemoryFault{std::string(verb)
                          + " through a host handle (a FILE / directory handle "
                            "is opaque, not data)"};
    if (acc == Access::Write && b->read_only)
        throw MemoryFault{"write to a string literal ([lex.string]/9: modifying "
                          "a string literal object is undefined)"};
    if (a < b->base || a - b->base > b->size || len > b->size - (a - b->base))
        throw MemoryFault{std::string("out-of-bounds ") + verb + " of "
                          + std::to_string(len) + " byte"
                          + (len == 1 ? "" : "s") + " at offset "
                          + std::to_string(static_cast<std::int64_t>(a - b->base))
                          + " of " + sized(b->size) + " "
                          + block_kind_name(b->kind) + " allocation"};
    if (align > 1 && a % align != 0)
        throw MemoryFault{std::string("misaligned ") + verb + " at offset "
                          + std::to_string(a - b->base) + " of "
                          + sized(b->size) + " " + block_kind_name(b->kind)
                          + " allocation: the type requires alignment "
                          + std::to_string(align)};
    Resolved r;
    r.block = b;
    r.off = a - b->base;
    return r;
}

}  // namespace mem
}  // namespace ir
