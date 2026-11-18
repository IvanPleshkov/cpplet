#include "backends/cps_interp/guest_memory.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

#include "ir/callable_select.h"
#include "ir/softfloat.h"
#include "target/target.h"

namespace ir {

namespace {

// A pointer to function, never a pointer to member FUNCTION (whose carrier
// type is a pointer to a function too, but whose bytes are the ABI's).
// #2300 T7d-4 — a reference to function too: its bytes are the function's
// code address, exactly as a pointer to it.
bool is_fn_pointer(TypePtr t) {
    return t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference)
           && !t->member_of && t->pointee
           && t->pointee->kind == TypeKind::Function;
}

std::string type_text(TypePtr t) {
    if (!t) return "?";
    switch (t->kind) {
        case TypeKind::Bool: return "bool";
        case TypeKind::Int: return ::target::spelling(t->int_.kind);
        case TypeKind::Float: return ::target::float_spelling(t->float_.kind);
        case TypeKind::Pointer: return type_text(t->pointee) + "*";
        default: return "object";
    }
}

}  // namespace

// The address space of a run on `ti`: its process image, its
// `__STDCPP_DEFAULT_NEW_ALIGNMENT__`, its data pointer's alignment — every
// number asked of the target by kind.
static mem::VirtualAddressSpace::Params space_params(const ::target::TargetInfo& ti) {
    mem::VirtualAddressSpace::Params p;
    p.code_base = ti.address_layout.code_base;
    p.code_limit = ti.address_layout.code_limit;
    p.data_base = ti.address_layout.data_base;
    p.data_limit = ti.address_layout.data_limit;
    p.min_align = ti.default_new_align;
    p.pointer_align = ti.pointer_rep(::target::AddressSpace::Data).align;
    return p;
}

GuestMemory::GuestMemory(const ::target::Target& tg)
    : tg_(tg),
      space_(space_params(tg.info)) {
    // The byte model addresses octets (TargetInfo::char_bit is asserted
    // 8 here, as its declaration promises).
    if (tg.info.char_bit != 8)
        throw std::runtime_error("cps-interp: guest memory needs CHAR_BIT 8");
    // A host word copied whole is the target's little-endian word only on
    // a little-endian host (the shift loops answer every other pair).
    const std::uint16_t probe = 1;
    std::uint8_t first = 0;
    std::memcpy(&first, &probe, 1);
    host_little_ = first == 1;
}

GuestMemory::~GuestMemory() = default;

// #2300 T7c-2c — a REFERENCE member is bytes too (a data pointer to its
// referent, Itanium's layout): the codec encodes it as a pointer. A
// reference variable is still no object (`scalar_repr` / `byte_repr` say
// no): only a class's reference member is ever stored.
bool GuestMemory::codec_scalar(TypePtr t) {
    return scalar_repr(t) || (t && t->kind == TypeKind::Reference);
}

bool GuestMemory::scalar_repr(TypePtr t) {
    if (!t) return false;
    switch (t->kind) {
        case TypeKind::Bool:
        case TypeKind::Float:
            return true;
        case TypeKind::Int:
        case TypeKind::Pointer:
            // #2300 T7c-2a — a pointer to member too: its bytes are the C++
            // ABI's encoding (`encode_member_ptr`).
            return true;
        default:
            return false;
    }
}

namespace {
::target::MemberKind member_kind_of(TypePtr t) {
    return t->kind == TypeKind::Pointer ? ::target::MemberKind::Function
                                        : ::target::MemberKind::Data;
}
}  // namespace

// #2300 T7c-2a — a pointer to member's object representation is the
// target's C++ ABI's (`CXXABI::encode_member_pointer`); the register holds
// the decoded value (`MemberPtr`, ir.h). The two forms meet only here.
void GuestMemory::encode_member_ptr(mem::Block& b, std::uint64_t off, TypePtr t,
                                    const Value& v, const FailFn& fail) {
    const ::target::MemberKind kind = member_kind_of(t);
    MemberPtr m;
    if (const MemberPtr* pm = std::get_if<MemberPtr>(&v.payload)) {
        m = *pm;
    } else if (Function* const* f = std::get_if<Function*>(&v.payload);
               f && kind == ::target::MemberKind::Function) {
        if (*f && !member_function_ptr(*f, m))
            fail("internal: virtual member function `" + std::string((*f)->name)
                 + "` has no slot in its class's vtable layout (#2300 T7d-1)");
    } else if (const GuestAddr* g = std::get_if<GuestAddr>(&v.payload);
               g && kind == ::target::MemberKind::Function) {
        m = MemberPtr{0, g->addr};
    } else if (std::holds_alternative<std::monostate>(v.payload)
               || (std::holds_alternative<Value*>(v.payload)
                   && !std::get<Value*>(v.payload))) {
        // the null pointer constant
    } else {
        fail("internal: a store of pointer-to-member type holds no member "
             "pointer (#2300 T7c-2a)");
    }
    ::target::MemberPointer mp;
    using F = ::target::MemberPointer::Form;
    if (m.is_null()) {
        mp.form = F::Null;
    } else if (kind == ::target::MemberKind::Data) {
        mp.form = F::Data;
        mp.offset = m.delta;
    } else if (m.word & 1) {
        mp.form = F::Virtual;
        mp.vtable_offset = static_cast<std::int64_t>(m.word >> 1);
        mp.adjustment = m.delta;
    } else {
        mp.form = F::Function;
        mp.code = m.word;
        mp.adjustment = m.delta;
    }
    const std::uint64_t size = desc(t).size;
    std::uint8_t buf[64] = {};
    if (size > sizeof buf
        || !tg_.cxx_abi().encode_member_pointer(kind, mp, buf))
        fail("a pointer to member the target's C++ ABI cannot encode");
    for (std::uint64_t i = 0; i < size; ++i) b.bytes[off + i] = buf[i];
    b.set_init(off, size, true);
}

Value GuestMemory::decode_member_ptr(const mem::Block& b, std::uint64_t off,
                                     TypePtr t, const FailFn& fail) {
    const ::target::MemberKind kind = member_kind_of(t);
    const std::uint64_t size = desc(t).size;
    std::uint8_t buf[64] = {};
    if (size > sizeof buf) fail("a pointer to member wider than 64 bytes");
    for (std::uint64_t i = 0; i < size; ++i) buf[i] = b.bytes[off + i];
    ::target::MemberPointer mp;
    if (!tg_.cxx_abi().decode_member_pointer(kind, buf, mp))
        fail("invalid pointer-to-member bytes at offset " + std::to_string(off)
             + " of " + mem::sized(b.size) + " " + mem::block_kind_name(b.kind)
             + " allocation"
             + (kind == ::target::MemberKind::Function
                    ? std::string(" (the Virtual form of a vtable offset above the "
                                  "target's largest `ptrdiff_t`: no vtable has that slot)")
                    : std::string()));
    using F = ::target::MemberPointer::Form;
    MemberPtr m;
    switch (mp.form) {
        case F::Null: break;
        case F::Data: m = MemberPtr{mp.offset, MemberPtr::kData}; break;
        case F::Function: m = MemberPtr{mp.adjustment, mp.code}; break;
        case F::Virtual:
            m = MemberPtr{mp.adjustment,
                          (static_cast<std::uint64_t>(mp.vtable_offset) << 1) | 1};
            break;
    }
    Value v;
    v.type = t;
    v.payload = m;
    return v;
}

bool GuestMemory::byte_repr(const ::target::Target& tg, TypePtr t) {
    while (t && t->kind == TypeKind::Array) {
        if (t->array.size == 0) return false;
        t = t->array.elem;
    }
    // #2300 T7c-1 — a class object of a byte-representable class.
    if (t && t->kind == TypeKind::Struct) return class_repr(tg, t->class_def);
    if (!scalar_repr(t)) return false;
    // A floating format the executor does not implement has no bytes to
    // speak of; it stays a loud refusal on the cell path.
    if (t->kind == TypeKind::Float
        && float_carrier(tg.info.float_format(t->float_.kind))
               == FloatCarrier::None)
        return false;
    return type_byte_size(tg, t) > 0;
}

GuestAddr GuestMemory::allocate(std::uint64_t size, std::uint64_t align,
                                mem::BlockKind kind, TypePtr alloc_type) {
    mem::Address a = 0;
    try {
        a = space_.allocate(size, align, kind);
    } catch (const mem::MemoryFault& f) {
        throw std::runtime_error("cps-interp: " + f.what);
    }
    mem::Block* b = space_.block_at(a);
    b->alloc_type = alloc_type;
    GuestAddr g;
    g.addr = a;
    g.prov = b->id;
    return g;
}

mem::Resolved GuestMemory::resolve(GuestAddr at, std::uint64_t len,
                                   std::uint64_t align, mem::Access acc,
                                   const FailFn& fail) {
    // The common case — a live block named by provenance, an in-bounds,
    // aligned data access (alignments are powers of two) — answered
    // inline; anything else takes the full check and its diagnostic.
    if (at.prov != 0) {
        mem::Block* b = space_.live_block_of(at.prov);
        if (b && mem::holds_data(b->kind)
            && !(acc == mem::Access::Write && b->read_only)
            && at.addr >= b->base && at.addr - b->base <= b->size
            && len <= b->size - (at.addr - b->base)
            && (align <= 1 || (at.addr & (align - 1)) == 0)) {
            mem::Resolved r;
            r.block = b;
            r.off = at.addr - b->base;
            return r;
        }
    }
    try {
        return space_.resolve(at.addr, at.prov, len, align, acc);
    } catch (const mem::MemoryFault& f) {
        fail(f.what);
    }
    return mem::Resolved{};
}

// #2300 T7a review round 2 — an access to bytes some class objects
// (overlays: host cells until T7c) occupy. For the duration of the access
// every LIVE overlay in the range is SPILLED: its leaves are encoded into
// the block's bytes through the target layout, so the access sees (and a
// write changes) the object's real representation; at the end a WRITE is
// decoded back into the cell (memcpy / memset / a char store into a live
// trivially copyable object are valid C++ and change its members), and the
// range is uninitialised again (the cell stays the authority). An ENDED
// overlay (its destructor started) is no object: its bytes read as
// uninitialised, and a write reuses the storage and retires it. A live
// object that is not trivially copyable has no byte form the program may
// rely on: the access traps.
class OverlayAccess {
public:
    OverlayAccess(GuestMemory& gm, mem::Block& b, std::uint64_t off,
                  std::uint64_t len, bool write, const FailFn& fail)
        : gm_(gm), b_(b), write_(write) {
        if (!b.overlays) return;
        if (write) {
            // Ended objects first: their storage is simply reused.
            std::vector<std::uint64_t> ended;
            auto it = gm.overlays_.lower_bound(std::make_pair(b.id, std::uint64_t{0}));
            for (; it != gm.overlays_.end() && it->first.first == b.id; ++it) {
                const std::uint64_t o = it->first.second;
                if (it->second.ended && o < off + len && off < o + it->second.size)
                    ended.push_back(o);
            }
            for (std::uint64_t o : ended) gm.retire_overlays(b, o, 1);
        }
        auto it = gm.overlays_.lower_bound(std::make_pair(b.id, std::uint64_t{0}));
        for (; it != gm.overlays_.end() && it->first.first == b.id; ++it) {
            const std::uint64_t o = it->first.second;
            GuestMemory::Overlay& ov = it->second;
            if (ov.ended || !(o < off + len && off < o + ov.size)) continue;
            Spill sp;
            sp.off = o;
            sp.size = ov.size;
            if (!gm.flatten(ov.cell.get(), ov.cell->type, 0, sp.leaves, true)) {
                undo();
                fail("the bytes of a class object placed in byte storage are "
                     "not observable: the executor holds it as a host cell (a "
                     "class with no valid byte layout, which #2300 T7d-4 "
                     "refuses where it is created)");
            }
            for (const GuestMemory::CellLeaf& l : sp.leaves) {
                const std::uint64_t lo = o + static_cast<std::uint64_t>(l.off);
                // Invariant: between accesses the object's member bytes
                // hold neither a value nor a pointer's provenance (the
                // install cleared both, every undo() clears both again).
                if (l.type->kind == TypeKind::Pointer && b.prov_at(lo) != 0)
                    fail("internal: stale provenance under a live placed "
                         "object's pointer member (an access did not undo "
                         "its spill)");
                if (l.cell->is_indeterminate()) continue;
                gm.encode(b, lo, l.type, *l.cell, fail);
            }
            spills_.push_back(sp);
        }
    }
    // The access is done: undo the spill (the cells stay the authority).
    ~OverlayAccess() { undo(); }
    // A WRITE completed: decode every spilled object's leaves back into
    // its cells. A leaf without all its VALUE bytes initialised becomes
    // indeterminate (copied from uninitialised bytes); any other decode
    // failure — an invalid `bool` representation — is the program's error
    // and is reported as such.
    void commit(const FailFn& fail) {
        if (!write_) return;
        for (const Spill& sp : spills_) {
            for (const GuestMemory::CellLeaf& l : sp.leaves) {
                const std::uint64_t lo = sp.off + static_cast<std::uint64_t>(l.off);
                if (b_.range_init(lo, gm_.value_bytes(l.type))) {
                    Value v = gm_.decode(b_, lo, l.type, fail);
                    v.type = l.type;
                    *l.cell = std::move(v);
                } else {
                    l.cell->set_indeterminate(true);
                }
            }
        }
    }

private:
    struct Spill {
        std::uint64_t off = 0, size = 0;
        std::vector<GuestMemory::CellLeaf> leaves;
    };
    // Only the LEAVES' value bytes go back to uninitialised: padding the
    // program wrote while the object lived keeps its bytes, as memory does
    // (a padding byte is no part of the value, [basic.types.general]/4).
    void undo() {
        for (const Spill& sp : spills_) {
            for (const GuestMemory::CellLeaf& l : sp.leaves) {
                const std::uint64_t lo = sp.off + static_cast<std::uint64_t>(l.off);
                const std::uint64_t vb = gm_.value_bytes(l.type);
                b_.set_init(lo, vb, false);
                gm_.drop_prov(b_, lo, vb);
            }
        }
        spills_.clear();
    }
    GuestMemory& gm_;
    mem::Block& b_;
    bool write_;
    std::vector<Spill> spills_;
};

std::uint64_t GuestMemory::ptr_size(TypePtr t) const {
    return tg_.info.pointer_rep(is_fn_pointer(t) ? ::target::AddressSpace::Code
                                                 : ::target::AddressSpace::Data)
        .size;
}

// An unsigned integer of `size` bytes (<= 16) in the target's byte order.
void GuestMemory::write_uint(mem::Block& b, std::uint64_t off,
                             std::uint64_t size, std::uint64_t lo,
                             std::uint64_t hi) {
    const bool big = tg_.info.endian == ::target::Endian::Big;
    if (!big && size <= 8 && host_little_) {
        std::memcpy(&b.bytes[off], &lo, size);
        return;
    }
    for (std::uint64_t i = 0; i < size; ++i) {
        const std::uint64_t word = i < 8 ? lo : hi;
        const std::uint8_t byte =
            static_cast<std::uint8_t>(word >> (8 * (i & 7)));
        b.bytes[off + (big ? size - 1 - i : i)] = byte;
    }
}

void GuestMemory::read_uint(const mem::Block& b, std::uint64_t off,
                            std::uint64_t size, std::uint64_t& lo,
                            std::uint64_t& hi) const {
    const bool big = tg_.info.endian == ::target::Endian::Big;
    lo = 0;
    hi = 0;
    if (!big && size <= 8 && host_little_) {
        std::memcpy(&lo, &b.bytes[off], size);
        return;
    }
    for (std::uint64_t i = 0; i < size; ++i) {
        const std::uint64_t byte = b.bytes[off + (big ? size - 1 - i : i)];
        if (i < 8) lo |= byte << (8 * i);
        else hi |= byte << (8 * (i - 8));
    }
}

const GuestMemory::ScalarDesc& GuestMemory::desc(TypePtr t) {
    ScalarDesc& d = desc_cache_[(reinterpret_cast<std::uintptr_t>(t) >> 4)
                                & (kDescCache - 1)];
    if (d.t != t) {
        d.t = t;
        d.size = static_cast<std::uint64_t>(type_byte_size(tg_, t));
        d.align = static_cast<std::uint64_t>(type_byte_align(tg_, t));
        d.vbytes = d.size;
        if (t && t->kind == TypeKind::Float)
            d.vbytes = ::target::format_width_bits(
                           tg_.info.float_format(t->float_.kind)) / 8;
        d.shape = (t && t->kind == TypeKind::Int && !t->member_of)
                      ? int_shape(tg_.info, t) : IntShape{};
    }
    return d;
}

// #2300 T7b — the hot path of every integer / bool variable: a valid,
// initialised access through provenance to a block with no placed class
// object. Anything else (a fault to diagnose, an overlay to spill, an
// invalid bool) answers false and takes the general path.
bool GuestMemory::load_scalar_fast(TypePtr t, GuestAddr at, Value& out) {
    if (!t || (t->kind != TypeKind::Int && t->kind != TypeKind::Bool
               && t->kind != TypeKind::Pointer)
        || t->member_of || is_fn_pointer(t))
        return false;
    const ScalarDesc& d = desc(t);
    mem::Block* b = space_.live_block_of(at.prov);
    if (!b || b->overlays || !mem::holds_data(b->kind)
        || at.addr < b->base || at.addr - b->base > b->size
        || d.size > b->size - (at.addr - b->base)
        || (d.align > 1 && (at.addr & (d.align - 1)) != 0))
        return false;
    const std::uint64_t off = at.addr - b->base;
    if (!b->range_init(off, d.size)) return false;
    std::uint64_t lo = 0, hi = 0;
    read_uint(*b, off, d.size, lo, hi);
    if (t->kind == TypeKind::Bool) {
        if (lo > 1 || hi != 0) return false;
        out.type = t;
        out.clear_meta();
        out.payload = lo != 0;
        return true;
    }
    if (t->kind == TypeKind::Pointer) {
        // A data pointer: its address and the provenance stored with it
        // (a cell proxy's restore is the general path's).
        const std::uint64_t rec = b->prov_at(off);
        if (rec & mem::kCellProxyTag) return false;
        out.type = t;
        out.clear_meta();
        if (lo == 0) {
            out.payload = static_cast<Value*>(nullptr);
        } else {
            GuestAddr g;
            g.addr = lo;
            g.prov = rec;
            out.payload = g;
        }
        return true;
    }
    // `make_int_value` with the shape the cache already holds.
    out.type = t;
    out.clear_meta();
    out.payload = wide_wrap(Wide::from_words(lo, hi), d.shape.bits, d.shape.sgn);
    return true;
}

bool GuestMemory::store_scalar_fast(TypePtr t, GuestAddr at, const Value& v) {
    if (!t || v.is_indeterminate() || (t->kind != TypeKind::Int && t->kind != TypeKind::Bool
               && t->kind != TypeKind::Pointer)
        || t->member_of || is_fn_pointer(t))
        return false;
    // A data pointer: a byte address or null only (a cell pointer needs
    // its proxy, an integer payload its wrap — the general path's).
    const GuestAddr* pg = nullptr;
    if (t->kind == TypeKind::Pointer) {
        pg = std::get_if<GuestAddr>(&v.payload);
        if (!pg) {
            Value* const* cp = std::get_if<Value*>(&v.payload);
            if (!cp || *cp) return false;
        }
    }
    const ScalarDesc& d = desc(t);
    mem::Block* b = space_.live_block_of(at.prov);
    if (!b || b->overlays || b->read_only || !mem::holds_data(b->kind)
        || at.addr < b->base || at.addr - b->base > b->size
        || d.size > b->size - (at.addr - b->base)
        || (d.align > 1 && (at.addr & (d.align - 1)) != 0))
        return false;
    std::uint64_t lo = 0, hi = 0;
    if (t->kind == TypeKind::Bool) {
        lo = to_bool(v) ? 1 : 0;
    } else if (t->kind == TypeKind::Pointer) {
        lo = pg ? pg->addr : 0;
    } else {
        const Wide* w = std::get_if<Wide>(&v.payload);
        if (!w) return false;
        lo = w->lo;
        hi = w->hi;
    }
    const std::uint64_t off = at.addr - b->base;
    drop_prov(*b, off, d.size);
    write_uint(*b, off, d.size, lo, hi);
    b->set_init(off, d.size, true);
    if (pg && pg->prov != 0) b->set_prov(off, pg->prov);
    return true;
}

Value GuestMemory::load(TypePtr t, GuestAddr at, const FailFn& fail) {
    if (!codec_scalar(t)) fail("byte load of a non-scalar type");
    const ScalarDesc& d = desc(t);
    const mem::Resolved r = resolve(at, d.size, d.align, mem::Access::Read, fail);
    if (!r.block->overlays) return decode(*r.block, r.off, t, fail);
    OverlayAccess oa(*this, *r.block, r.off, d.size, false, fail);
    return decode(*r.block, r.off, t, fail);
}

Value GuestMemory::decode(const mem::Block& b, std::uint64_t off, TypePtr t,
                          const FailFn& fail) {
    const ::target::TargetInfo& ti = tg_.info;
    if (!codec_scalar(t)) fail("byte load of a non-scalar type");
    // The VALUE bytes of the type: all of them, except a floating
    // format's padding (x87's 80 bits in a 12- or 16-byte object).
    const ScalarDesc& d = desc(t);
    const std::uint64_t size = d.size;
    const std::uint64_t vbytes = d.vbytes;
    if (!b.range_init(off, vbytes))
        fail("read of uninitialised memory: the `" + type_text(t)
             + "` at offset " + std::to_string(off) + " of "
             + mem::sized(b.size) + " " + mem::block_kind_name(b.kind)
             + " allocation was never written");
    if (t->member_of) return decode_member_ptr(b, off, t, fail);
    std::uint64_t lo = 0, hi = 0;
    Value v;
    v.type = t;
    switch (t->kind) {
        case TypeKind::Bool: {
            read_uint(b, off, size, lo, hi);
            if (lo > 1 || hi != 0)
                fail("invalid `bool` value " + std::to_string(lo)
                     + " at offset " + std::to_string(off) + " of "
                     + mem::sized(b.size) + " " + mem::block_kind_name(b.kind)
                     + " allocation (a bool's object representation is 0 or 1)");
            v.payload = lo != 0;
            return v;
        }
        case TypeKind::Int: {
            read_uint(b, off, size, lo, hi);
            return make_int_value(ti, t, Wide::from_words(lo, hi));
        }
        case TypeKind::Float: {
            const ::target::FloatFormat f = ti.float_format(t->float_.kind);
            switch (f) {
                case ::target::FloatFormat::IEEESingle: {
                    read_uint(b, off, vbytes, lo, hi);
                    const std::uint32_t bits = static_cast<std::uint32_t>(lo);
                    float x = 0;
                    std::memcpy(&x, &bits, sizeof x);
                    v.payload = x;
                    return v;
                }
                case ::target::FloatFormat::IEEEDouble: {
                    read_uint(b, off, vbytes, lo, hi);
                    double x = 0;
                    std::memcpy(&x, &lo, sizeof x);
                    v.payload = x;
                    return v;
                }
                case ::target::FloatFormat::X87DoubleExtended: {
                    read_uint(b, off, vbytes, lo, hi);
                    SoftFloat x;
                    x.fmt = f;
                    x.sig = lo;
                    x.se = static_cast<std::uint16_t>(hi & 0xffff);
                    v.payload = x;
                    return v;
                }
                case ::target::FloatFormat::IEEEHalf:
                case ::target::FloatFormat::BFloat16: {
                    read_uint(b, off, vbytes, lo, hi);
                    v.payload = soft_from_ieee_bits(f, soft_params(f), lo);
                    return v;
                }
                default:
                    refuse_float_format(ti, t, fail);
            }
        }
        case TypeKind::Reference:   // #2300 T7c-2c — a reference member
        case TypeKind::Pointer: {
            read_uint(b, off, size, lo, hi);
            const std::uint64_t rec = b.prov_at(off);
            if (is_fn_pointer(t)) {
                if (lo == 0) {
                    v.payload = static_cast<Function*>(nullptr);
                    return v;
                }
                const Function* f = function_at(lo);
                if (f) {
                    v.payload = const_cast<Function*>(f);
                } else {
                    GuestAddr g;
                    g.addr = lo;
                    v.payload = g;
                }
                return v;
            }
            if (rec & mem::kCellProxyTag) {
                const Value* pv = cell_proxy_value(rec);
                if (pv) {
                    Value out = *pv;
                    out.type = t;
                    out.set_indeterminate(false);
                    return out;
                }
            }
            if (lo == 0) {
                v.payload = static_cast<Value*>(nullptr);
                return v;
            }
            GuestAddr g;
            g.addr = lo;
            g.prov = (rec & mem::kCellProxyTag) ? 0 : rec;
            v.payload = g;
            return v;
        }
        default:
            break;
    }
    fail("byte load of a non-scalar type");
    return v;
}

void GuestMemory::store(TypePtr t, GuestAddr at, const Value& v,
                        const FailFn& fail) {
    if (!codec_scalar(t)) fail("byte store of a non-scalar type");
    const ScalarDesc& d = desc(t);
    const mem::Resolved r = resolve(at, d.size, d.align, mem::Access::Write, fail);
    if (!r.block->overlays) {
        encode(*r.block, r.off, t, v, fail);
        return;
    }
    OverlayAccess oa(*this, *r.block, r.off, d.size, true, fail);
    encode(*r.block, r.off, t, v, fail);
    oa.commit(fail);
}

void GuestMemory::encode(mem::Block& b, std::uint64_t off, TypePtr t,
                         const Value& v, const FailFn& fail) {
    const ::target::TargetInfo& ti = tg_.info;
    if (!codec_scalar(t)) fail("byte store of a non-scalar type");
    const std::uint64_t size = desc(t).size;
    drop_prov(b, off, size);
    // #2300 T7c-2b — an indeterminate register ([basic.indet]/2) may only
    // land in an object of an unsigned ordinary character type (or
    // std::byte): its bytes become uninitialised again.
    if (v.is_indeterminate()) {
        if (!indeterminate_copyable(ti, t))
            indeterminate_use("its store into a `" + type_text(t) + "`");
        b.set_init(off, size, false);
        return;
    }
    if (t->member_of) {
        encode_member_ptr(b, off, t, v, fail);
        return;
    }
    switch (t->kind) {
        case TypeKind::Bool:
            write_uint(b, off, size, to_bool(v) ? 1 : 0, 0);
            b.set_init(off, size, true);
            return;
        case TypeKind::Int: {
            Wide w;
            if (const GuestAddr* g = std::get_if<GuestAddr>(&v.payload))
                w = Wide::from_u64(g->addr);
            else
                w = to_wide(v);
            write_uint(b, off, size, w.lo, w.hi);
            b.set_init(off, size, true);
            return;
        }
        case TypeKind::Float: {
            const ::target::FloatFormat f = ti.float_format(t->float_.kind);
            // The format's value bytes; the rest of the object is padding.
            const std::uint64_t vb = ::target::format_width_bits(f) / 8;
            Value cv = v;
            ::target::FloatFormat pf;
            if (!float_payload_format(cv, pf) || pf != f) {
                Value tmp;
                if (!convert_scalar(ti, v, nullptr, t, tmp, fail))
                    fail("byte store: not a floating value");
                cv = tmp;
            }
            switch (f) {
                case ::target::FloatFormat::IEEESingle: {
                    const float x = std::get<float>(cv.payload);
                    std::uint32_t bits = 0;
                    std::memcpy(&bits, &x, sizeof bits);
                    write_uint(b, off, vb, bits, 0);
                    break;
                }
                case ::target::FloatFormat::IEEEDouble: {
                    const double x = std::get<double>(cv.payload);
                    std::uint64_t bits = 0;
                    std::memcpy(&bits, &x, sizeof bits);
                    write_uint(b, off, vb, bits, 0);
                    break;
                }
                case ::target::FloatFormat::X87DoubleExtended: {
                    const SoftFloat x = std::get<SoftFloat>(cv.payload);
                    write_uint(b, off, vb, x.sig, x.se);
                    break;
                }
                case ::target::FloatFormat::IEEEHalf:
                case ::target::FloatFormat::BFloat16: {
                    const SoftFloat x = std::get<SoftFloat>(cv.payload);
                    write_uint(b, off, vb, soft_ieee_bits(x, soft_params(f)), 0);
                    break;
                }
                default:
                    refuse_float_format(ti, t, fail);
            }
            b.set_init(off, vb, true);
            // The padding is not part of the value: it reads as
            // uninitialised, as it is on the hardware.
            for (std::uint64_t i = vb; i < size; ++i) b.bytes[off + i] = 0;
            if (size > vb) b.set_init(off + vb, size - vb, false);
            return;
        }
        case TypeKind::Reference:   // #2300 T7c-2c — a reference member
        case TypeKind::Pointer: {
            std::uint64_t addr = 0, rec = 0;
            if (const GuestAddr* g = std::get_if<GuestAddr>(&v.payload)) {
                addr = g->addr;
                rec = g->prov;
            } else if (Function* const* fp = std::get_if<Function*>(&v.payload)) {
                addr = *fp ? code_address(*fp) : 0;
            } else if (Value* const* cp = std::get_if<Value*>(&v.payload)) {
                if (*cp) {
                    rec = cell_proxy(v);
                    addr = static_cast<std::uint64_t>(
                        reinterpret_cast<std::uintptr_t>(*cp));
                }
            } else if (const Wide* w = std::get_if<Wide>(&v.payload)) {
                addr = w->lo;
            }
            // The address in the pointer's own width (an exposed integer
            // may carry more bits than an ILP32 pointer holds).
            addr = wide_wrap(Wide::from_u64(addr),
                             tg_.info.pointer_rep(is_fn_pointer(t)
                                                      ? ::target::AddressSpace::Code
                                                      : ::target::AddressSpace::Data)
                                 .width_bits,
                             false).lo;
            write_uint(b, off, size, addr, 0);
            b.set_init(off, size, true);
            if (rec != 0) b.set_prov(off, rec);
            return;
        }
        default:
            break;
    }
    fail("byte store of a non-scalar type");
}

void GuestMemory::zero(TypePtr t, GuestAddr at, const FailFn& fail) {
    const std::uint64_t size = static_cast<std::uint64_t>(type_byte_size(tg_, t));
    fill(at, 0, size, fail);
    null_member_ptrs(at, t, false, fail);
}

bool GuestMemory::has_nonzero_null(TypePtr t) {
    if (!t) return false;
    if (t->member_of)
        return !tg_.cxx_abi().member_pointer_null_is_zero(member_kind_of(t));
    if (t->kind == TypeKind::Array) return has_nonzero_null(t->array.elem);
    if (t->kind != TypeKind::Struct || !t->class_def) return false;
    auto it = nonzero_null_.find(t);
    if (it != nonzero_null_.end()) return it->second;
    nonzero_null_[t] = false;   // a (malformed) self-containing class
    const Class* c = t->class_def;
    bool any = false;
    for (std::size_t i = 0; !any && i < c->fields.size(); ++i) {
        if (c->is_union_shadow_slot(i) || c->fields[i].bit_width >= 0) continue;
        any = has_nonzero_null(c->fields[i].type);
    }
    nonzero_null_[t] = any;
    return any;
}

void GuestMemory::null_member_ptrs(mem::Block& b, std::uint64_t off, TypePtr t,
                                   bool only_uninit, const FailFn& fail, bool as_base) {
    if (!has_nonzero_null(t)) return;
    if (t->member_of) {
        const std::uint64_t size = desc(t).size;
        if (only_uninit && b.range_init(off, size)) return;
        drop_prov(b, off, size);
        Value null;
        null.type = t;
        null.payload = MemberPtr{};
        encode_member_ptr(b, off, t, null, fail);
        return;
    }
    if (t->kind == TypeKind::Array) {
        const std::uint64_t es =
            static_cast<std::uint64_t>(type_byte_size(tg_, t->array.elem));
        for (std::uint64_t i = 0; i < t->array.size; ++i)
            null_member_ptrs(b, off + i * es, t->array.elem, only_uninit, fail);
        return;
    }
    const Class* c = t->class_def;
    for (std::size_t i = as_base ? c->virtual_subobjects.size() : 0; i < c->fields.size();
         ++i) {
        // [dcl.init.general]/6.3: a union's FIRST member is the one zero-
        // initialised; the others are shadow slots of the same storage.
        if (c->is_union_shadow_slot(i) || c->fields[i].bit_width >= 0) continue;
        const std::int64_t fo = field_byte_offset(tg_, c, i);
        if (fo < 0) continue;
        TypePtr ft = c->fields[i].type;
        const bool base_slot = i < c->field_origin.size() && c->field_origin[i] != c
                               && ft && ft->kind == TypeKind::Struct
                               && ft->class_def == c->field_origin[i];
        null_member_ptrs(b, off + static_cast<std::uint64_t>(fo), ft, only_uninit, fail,
                         base_slot);
    }
}

void GuestMemory::null_member_ptrs(GuestAddr at, TypePtr t, bool only_uninit,
                                   const FailFn& fail, bool as_base) {
    if (!has_nonzero_null(t)) return;
    std::uint64_t n = static_cast<std::uint64_t>(type_byte_size(tg_, t));
    if (as_base && t->kind == TypeKind::Struct && t->class_def
        && t->class_def->layout.record.nvsize > 0)
        n = static_cast<std::uint64_t>(t->class_def->layout.record.nvsize);
    const mem::Resolved r = resolve(at, n, 1, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    OverlayAccess oa(*this, b, r.off, n, true, fail);
    null_member_ptrs(b, r.off, t, only_uninit, fail, as_base);
    oa.commit(fail);
}

void GuestMemory::fill(GuestAddr dst, std::uint8_t byte, std::uint64_t n,
                       const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved r = resolve(dst, n, 1, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    OverlayAccess oa(*this, b, r.off, n, true, fail);
    for (std::uint64_t i = 0; i < n; ++i) b.bytes[r.off + i] = byte;
    b.set_init(r.off, n, true);
    drop_prov(b, r.off, n);
    oa.commit(fail);
}

void GuestMemory::uninit(GuestAddr at, std::uint64_t n, const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved r = resolve(at, n, 1, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    if (b.overlays) retire_overlays(b, r.off, n);
    b.set_init(r.off, n, false);
    drop_prov(b, r.off, n);
}

bool GuestMemory::initialised(GuestAddr at, std::uint64_t n, const FailFn& fail) {
    if (n == 0) return true;
    const mem::Resolved r = resolve(at, n, 1, mem::Access::Read, fail);
    return r.block->range_init(r.off, n);
}

void GuestMemory::copy(GuestAddr dst, GuestAddr src, std::uint64_t n,
                       const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved s = resolve(src, n, 1, mem::Access::Read, fail);
    const mem::Resolved d = resolve(dst, n, 1, mem::Access::Write, fail);
    OverlayAccess src_access(*this, *s.block, s.off, n, false, fail);
    OverlayAccess dst_access(*this, *d.block, d.off, n, true, fail);
    copy_blocks(*d.block, d.off, *s.block, s.off, n);
    dst_access.commit(fail);
}

void GuestMemory::copy_in(GuestAddr dst, const mem::Block& sb,
                          std::uint64_t soff, std::uint64_t n,
                          const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved d = resolve(dst, n, 1, mem::Access::Write, fail);
    OverlayAccess dst_access(*this, *d.block, d.off, n, true, fail);
    copy_blocks(*d.block, d.off, sb, soff, n);
    dst_access.commit(fail);
}

void GuestMemory::copy_out(mem::Block& db, std::uint64_t doff, GuestAddr src,
                           std::uint64_t n, const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved s = resolve(src, n, 1, mem::Access::Read, fail);
    OverlayAccess src_access(*this, *s.block, s.off, n, false, fail);
    copy_blocks(db, doff, *s.block, s.off, n);
}

void GuestMemory::copy_blocks(mem::Block& db, std::uint64_t doff,
                              const mem::Block& sb, std::uint64_t soff,
                              std::uint64_t n) {
    mem::Resolved s, d;
    s.off = soff;
    d.off = doff;
    // Through a buffer: memmove's overlap rule for free.
    std::vector<std::uint8_t> bytes(sb.bytes.begin() + static_cast<std::ptrdiff_t>(s.off),
                                    sb.bytes.begin() + static_cast<std::ptrdiff_t>(s.off + n));
    std::vector<std::uint8_t> init(n);
    for (std::uint64_t i = 0; i < n; ++i) init[i] = sb.byte_init(s.off + i) ? 1 : 0;
    // The pointers wholly inside the source range, at their offsets. A
    // cell pointer's proxy entry is owned by its slot, so the copy gets an
    // entry of its own (taken before the destination's are dropped: the
    // ranges may overlap).
    std::vector<std::pair<std::uint64_t, std::uint64_t>> provs;
    std::vector<Value> proxied;
    if (!sb.prov.empty()) {
        const std::uint64_t st = sb.prov_stride;
        for (std::uint64_t o = ((s.off + st - 1) / st) * st; o + st <= s.off + n; o += st) {
            const std::uint64_t p = sb.prov_at(o);
            if (p == 0) continue;
            if (p & mem::kCellProxyTag) {
                const Value* pv = cell_proxy_value(p);
                if (!pv) continue;
                provs.push_back(std::make_pair(o - s.off, mem::kCellProxyTag));
                proxied.push_back(*pv);
            } else {
                provs.push_back(std::make_pair(o - s.off, p));
            }
        }
    }
    for (std::uint64_t i = 0; i < n; ++i) db.bytes[d.off + i] = bytes[i];
    drop_prov(db, d.off, n);
    std::vector<std::pair<std::uint64_t, std::uint8_t>> partial;
    if (!sb.partial.empty())
        for (auto it = sb.partial.lower_bound(s.off);
             it != sb.partial.end() && it->first < s.off + n; ++it)
            partial.push_back(std::make_pair(it->first - s.off, it->second));
    for (std::uint64_t i = 0; i < n; ++i) db.set_init(d.off + i, 1, init[i] != 0);
    for (const auto& q : partial) db.partial[d.off + q.first] = q.second;
    std::size_t next_proxied = 0;
    for (const auto& pr : provs) {
        const std::uint64_t o = d.off + pr.first;
        const bool cell = pr.second == mem::kCellProxyTag;
        const Value* pv = cell ? &proxied[next_proxied++] : nullptr;
        // A pointer copied to a misaligned place can never be loaded as
        // one (the load traps); its provenance has nowhere to live.
        if (o % db.prov_stride != 0) continue;
        db.set_prov(o, cell ? cell_proxy(*pv) : pr.second);
    }
}


// #2300 T7c-2d — [class.dtor]/8: the destructor of `c` is trivial when it
// is not user-provided and not virtual and every base and member (an array
// of class type: its element) has a trivial destructor. What the C++ ABI's
// array cookie asks of an element type (`CXXABI::array_cookie`).
bool GuestMemory::class_trivially_destructible(const Class* c) {
    if (!c) return true;
    for (const Function* m : c->methods) {
        if (!m || !m->is_destructor || m->owning_class != c) continue;
        if (m->is_virtual) return false;
        if (m->implicitly_declared || (m->ast_back && m->ast_back == c->ast_back)
            || detail::callable_select::is_explicitly_defaulted(m))
            continue;
        return false;   // user-provided
    }
    for (const Field& f : c->fields) {
        TypePtr t = f.type;
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        if (t && t->kind == TypeKind::Struct && t->class_def != c
            && !class_trivially_destructible(t->class_def))
            return false;
    }
    return true;
}

// #2300 T7c — [class.prop]/1, over the class's OWN special members (a
// base's or member's are checked by the caller's walk): no user-provided
// copy / move constructor, copy / move assignment or destructor, and at
// least one of the copy / move constructors and assignments it declares
// not deleted (a class whose every copy and move is deleted — a mutex, an
// atomic — is not trivially copyable). Not user-provided: minted by the
// synthesis (an implicit member carries the class's own AST node, or the
// `implicitly_declared` stamp), or defaulted on its first declaration. A
// DELETED member is not eligible ([special]/6): `M(const M&) = delete`
// beside a defaulted move leaves M trivially copyable.
bool GuestMemory::class_trivially_copyable(const Class* c) {
    if (!c) return false;
    // `declared`: a copy / move operation is declared; `ctor_declared`: a
    // copy / move CONSTRUCTOR is — when none is, the implicit copy
    // constructor exists (it is not materialised as a Function) and is
    // eligible.
    bool declared = false, eligible = false, ctor_declared = false;
    for (const Function* m : c->methods) {
        if (!m || m->owning_class != c) continue;
        const bool ctor = m->is_constructor;
        const bool assign = m->name == "operator=";
        bool copy_or_move = false;
        if ((ctor || assign) && m->params.size() == 2 && m->params[1]) {
            TypePtr pt = m->params[1]->type;
            copy_or_move = pt && pt->kind == TypeKind::Reference && pt->pointee
                           && pt->pointee->kind == TypeKind::Struct
                           && pt->pointee->class_def == c;
        }
        const bool deleted = detail::callable_select::is_deleted_function(m);
        if (copy_or_move) {
            declared = true;
            if (ctor) ctor_declared = true;
            if (!deleted) eligible = true;
        }
        if (m->implicitly_declared || (m->ast_back && m->ast_back == c->ast_back)
            || detail::callable_select::is_explicitly_defaulted(m) || deleted)
            continue;
        if (m->is_destructor) return false;
        if (copy_or_move) return false;
    }
    return !declared || eligible || !ctor_declared;
}

// #2300 T7c-1 — the class predicate (docs/design/interp-byte-heap.md §3
// T7c): a complete class with a valid layout whose every base and member
// is byte-representable (a reference member and a pointer to member are).
// Closed under subobjects. A dynamic class since T7d-2b (one with a
// virtual base since T7d-3) needs a valid vtable group as well. A coroutine frame
// is no exception since T7c-2c review r1: its intrinsics read either form
// (`Machine::CoroFrame`), so a local of a class in bytes is built in the
// frame itself rather than relocated into a cell. A class whose layout is
// not known yet (asked while lowering still runs, by a constant
// evaluation) is answered "no" without caching the verdict.
bool GuestMemory::class_repr(const ::target::Target& tg, const Class* c) {
    if (!c) return false;
    if (c->byte_repr_verdict >= 0) return c->byte_repr_verdict == 1;
    if (!c->flattened || c->incomplete) return false;
    const std::int64_t ds = class_data_size(tg, c);
    if (ds < 0) return false;
    // #2300 T7d-2b / T7d-3 — a polymorphic class is bytes (its vptr written
    // by `InitVPtrs`, its dynamic type and its virtual bases' offsets read
    // from it); it needs a valid vtable group to have a vptr to write.
    bool ok = true;
    if (c->layout.record.vptr_offset >= 0 && !c->abi_vtables.valid) ok = false;
    // Guard a (malformed) self-containing class: asked again while being
    // decided, it answers "cell".
    c->byte_repr_verdict = 0;
    for (std::size_t i = 0; ok && i < c->fields.size(); ++i) {
        TypePtr ft = c->fields[i].type;
        if (!ft || field_byte_offset(tg, c, i) < 0) { ok = false; break; }
        // A reference member is bytes since T7c-2c (a pointer to its
        // referent, `codec_scalar`); a pointer to member since T7c-2a.
        if (ft->kind == TypeKind::Reference) continue;
        if (!byte_repr(tg, ft)) ok = false;
    }
    c->byte_repr_verdict = ok ? 1 : 0;
    return ok;
}

bool GuestMemory::flatten(Value* cell, TypePtr t, std::int64_t off,
                          std::vector<CellLeaf>& out,
                          bool trivially_copyable) const {
    throw std::runtime_error("cps-interp: internal: flatten (a byte image of a host cell of type "
                             + type_text(t ? t : (cell ? cell->type : nullptr)) + ")"
                             " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
    if (!cell) return false;
    if (!t) t = cell->type;
    if (!t) return false;
    if (t->kind == TypeKind::Array) {
        ValueList* elems = get_list_if(&cell->payload);
        const std::int64_t es = type_byte_size(tg_, t->array.elem);
        if (!elems || es <= 0 || elems->size() != t->array.size) return false;
        for (std::size_t i = 0; i < elems->size(); ++i)
            if (!flatten(&(*elems)[i], t->array.elem,
                         off + static_cast<std::int64_t>(i) * es, out,
                         trivially_copyable))
                return false;
        return true;
    }
    if (t->kind == TypeKind::Struct) {
        const Class* c = t->class_def;
        ValueList* fields = get_list_if(&cell->payload);
        if (!c || !fields || !c->vtable.empty() || !c->virtual_subobjects.empty())
            return false;
        if (fields->size() != c->fields.size()) return false;
        if (trivially_copyable) {
            // [class.prop]/1: no user-provided copy / move constructor,
            // copy / move assignment or destructor (a base or member's
            // own are checked as the walk reaches them).
            for (const Function* m : c->methods) {
                // Not user-provided: minted by the synthesis (an
                // implicit member carries the class's own AST node, or
                // the `implicitly_declared` stamp), or defaulted.
                // A DELETED member is not eligible ([special]/6,
                // [class.prop]/1): `M(const M&) = delete` beside a
                // defaulted move leaves M trivially copyable.
                if (!m || m->owning_class != c || m->implicitly_declared
                    || (m->ast_back && m->ast_back == c->ast_back)
                    || detail::callable_select::is_explicitly_defaulted(m)
                    || detail::callable_select::is_deleted_function(m))
                    continue;
                if (m->is_destructor) return false;
                const bool ctor = m->is_constructor;
                const bool assign = m->name == "operator=";
                if ((ctor || assign) && m->params.size() == 2 && m->params[1]) {
                    TypePtr pt = m->params[1]->type;
                    if (pt && pt->kind == TypeKind::Reference && pt->pointee
                        && pt->pointee->kind == TypeKind::Struct
                        && pt->pointee->class_def == c)
                        return false;
                }
            }
        }
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0)
                return false;
            // A bit-field shares its allocation unit with its neighbours:
            // a byte image of it is T7c's (a leaf per field would overlap
            // them at full width).
            if (c->fields[i].bit_width >= 0) return false;
            const std::int64_t fo = field_byte_offset(tg_, c, i);
            TypePtr ft = c->fields[i].type;
            if (fo < 0 || !ft || ft->kind == TypeKind::Reference) return false;
            if (!flatten(&(*fields)[i], ft, off + fo, out, trivially_copyable))
                return false;
        }
        return true;
    }
    if (!byte_repr(tg_, t)) return false;
    CellLeaf l;
    l.cell = cell;
    l.type = t;
    l.off = off;
    out.push_back(l);
    return true;
}

std::uint64_t GuestMemory::value_bytes(TypePtr t) const {
    if (t && t->kind == TypeKind::Float)
        return ::target::format_width_bits(tg_.info.float_format(t->float_.kind)) / 8;
    return static_cast<std::uint64_t>(type_byte_size(tg_, t));
}

mem::Block GuestMemory::scratch(std::uint64_t size) const {
    mem::Block b;
    b.size = size;
    b.kind = mem::BlockKind::Heap;
    b.prov_stride = tg_.info.pointer_rep(::target::AddressSpace::Data).align;
    b.bytes.assign(size, 0);
    b.init.assign((size + 63) / 64, 0);
    return b;
}

mem::Resolved GuestMemory::range(GuestAddr at, std::uint64_t len,
                                 mem::Access acc, const FailFn& fail) {
    return resolve(at, len, 1, acc, fail);
}

void GuestMemory::seal(GuestAddr base) {
    if (mem::Block* b = space_.block_at(base.addr)) b->read_only = true;
}

void GuestMemory::check_access(GuestAddr at, std::uint64_t len,
                               std::uint64_t align, const FailFn& fail) {
    resolve(at, len, align, mem::Access::Write, fail);
}

std::uint8_t GuestMemory::read_byte(GuestAddr at, const FailFn& fail) {
    const mem::Resolved r = resolve(at, 1, 1, mem::Access::Read, fail);
    OverlayAccess oa(*this, *r.block, r.off, 1, false, fail);
    if (!r.block->byte_init(r.off))
        fail("read of uninitialised memory: the byte at offset "
             + std::to_string(r.off) + " of " + mem::sized(r.block->size) + " "
             + mem::block_kind_name(r.block->kind) + " allocation was never written");
    return r.block->bytes[r.off];
}

void GuestMemory::write_byte(GuestAddr at, std::uint8_t byte,
                             const FailFn& fail) {
    const mem::Resolved r = resolve(at, 1, 1, mem::Access::Write, fail);
    OverlayAccess oa(*this, *r.block, r.off, 1, true, fail);
    r.block->bytes[r.off] = byte;
    r.block->set_init(r.off, 1, true);
    drop_prov(*r.block, r.off, 1);
    oa.commit(fail);
}

mem::Block* GuestMemory::block_for(GuestAddr at) const {
    if (at.prov != 0) return space_.block_of(at.prov);
    mem::Block* b = space_.block_containing(at.addr);
    return (b && b->live) ? b : nullptr;
}

void GuestMemory::check_arith(GuestAddr at, std::int64_t k, std::int64_t elem,
                              const char* what, const FailFn& fail) const {
    mem::Block* b = block_for(at);
    if (!b) {
        if (at.prov != 0 && space_.issued(at.prov))
            fail(std::string(what) + " on a pointer into a released allocation");
        return;
    }
    // A code or host-handle block is an allocation too (one byte, its
    // address the identity): arithmetic that leaves it is undefined
    // ([expr.add]/4) and traps like any other — a handle forged as
    // `(FILE*)((char*)a + (ub - ua))` included (#2300 T7b review round 2).
    const std::int64_t off = static_cast<std::int64_t>(at.addr - b->base);
    const std::int64_t size = static_cast<std::int64_t>(b->size);
    if (elem <= 0) elem = 1;
    // Bound `k` against the block instead of forming `off + k * elem`:
    // the guest may hand us any int64 and the product would overflow
    // before the comparison could reject it.
    const bool fits = k >= 0 ? k <= (size - off) / elem
                             : (static_cast<std::uint64_t>(k) != (std::uint64_t{1} << 63)
                                && -k <= off / elem);
    if (fits) return;
    if (off % elem == 0 && size % elem == 0) {
        // In the units the program used (the #452 wording): element
        // indices of the allocation's elements.
        const std::int64_t target = static_cast<std::int64_t>(
            static_cast<std::uint64_t>(off / elem) + static_cast<std::uint64_t>(k));
        const std::int64_t n = size / elem;
        fail(std::string(what) + ": index " + std::to_string(target)
             + " is out of bounds for a block of " + std::to_string(n)
             + " element" + (n == 1 ? "" : "s"));
    }
    fail(std::string(what) + ": " + std::to_string(k) + " element"
         + (k == 1 || k == -1 ? "" : "s") + " of " + std::to_string(elem)
         + " bytes from byte offset " + std::to_string(off)
         + " leaves its " + mem::sized(static_cast<std::uint64_t>(size)) + " "
         + mem::block_kind_name(b->kind)
         + " allocation ([expr.add]/4; one past the end is the limit)");
}

std::uint64_t GuestMemory::code_address(const Function* f) {
    auto it = code_of_.find(f);
    if (it != code_of_.end()) return it->second;
    mem::Address a = 0;
    try {
        // A function's code occupies at least one byte (an allocation
        // needs an extent; how many bytes it really has is unobservable,
        // since the code region is not data) at the target's function
        // alignment.
        a = space_.allocate(1, tg_.info.function_align, mem::BlockKind::Code);
    } catch (const mem::MemoryFault& f) {
        throw std::runtime_error("cps-interp: " + f.what);
    }
    code_of_.emplace(f, a);
    fn_at_.emplace(a, f);
    return a;
}

namespace {
// The class of a vtable's record shape: `c` or one of its (direct or
// indirect, virtual or not) bases.
const Class* class_of_shape(const Class* c, const ::target::RecordShape* r, int depth = 0) {
    if (!c || depth > 64) return nullptr;
    if (&c->layout.shape == r) return c;
    for (const Class* b : c->bases)
        if (const Class* hit = class_of_shape(b, r, depth + 1)) return hit;
    return nullptr;
}

// #2300 T7d-3 — the classes the vtable of the `s` subobject at `o` in a
// complete `tc` serves: its primary chain, a virtual primary base included
// only where the complete object places it at the same address.
std::vector<const Class*> served_classes(const Class* tc, const Class* s, std::int64_t o) {
    std::vector<const Class*> out;
    for (int depth = 0; s && depth < 64; ++depth) {
        out.push_back(s);
        const ::target::RecordLayout& l = s->layout.record;
        if (!l.primary) break;
        const Class* next = nullptr;
        for (const Class* b : s->bases)
            if (b && &b->layout.shape == l.primary) { next = b; break; }
        // A virtual primary base may be an INDIRECT one (Itanium 2.4).
        if (!next && l.primary_is_virtual)
            for (const Class* b : s->virtual_subobjects)
                if (b && &b->layout.shape == l.primary) { next = b; break; }
        if (!next) break;
        if (l.primary_is_virtual) {
            bool here = false;
            for (const ::target::VirtualBaseOffset& v : tc->layout.record.vbases)
                if (v.record == l.primary && v.offset == o) here = true;
            if (!here) break;
        }
        s = next;
    }
    return out;
}
// The class a pointer / reference return type names (null: none).
const Class* returned_class(TypePtr t) {
    if (!t || (t->kind != TypeKind::Pointer && t->kind != TypeKind::Reference)) return nullptr;
    TypePtr p = t->pointee;
    return p && p->kind == TypeKind::Struct ? p->class_def : nullptr;
}
}  // namespace

void GuestMemory::make_group(const Class* c, const ::target::VTableLayout& vt,
                             const Class* true_complete, std::int64_t base_offset,
                             std::vector<std::uint64_t>& aps) {
    if (!vt.valid || vt.size <= 0 || vt.entry_size <= 0) return;
    mem::Address base = 0;
    try {
        base = space_.allocate(static_cast<std::uint64_t>(vt.size),
                               static_cast<std::uint64_t>(vt.entry_size),
                               mem::BlockKind::Code);
    } catch (const mem::MemoryFault& f) {
        throw std::runtime_error("cps-interp: " + f.what);
    }
    using Kind = ::target::VTableEntry::Kind;
    for (std::size_t i = 0; i < vt.vtables.size(); ++i) {
        const ::target::VTable& t = vt.vtables[i];
        VTableRecord r;
        r.complete = c;
        r.subobject = class_of_shape(true_complete, t.record);
        r.index = i;
        r.offset = t.offset;
        r.offsets = t.offsets;
        r.true_complete = true_complete;
        r.true_offset = base_offset + t.offset;
        r.serves = served_classes(true_complete, r.subobject, r.true_offset);
        r.layout = &vt;
        r.group = &aps;
        for (const ::target::VTableEntry& e : t.functions) {
            const Function* fn = abi_virtual_function(e.overrider);
            if (!fn) { r.entries.push_back(0); continue; }
            const bool plain = (e.kind == Kind::Function || e.kind == Kind::CompleteDtor)
                               && e.this_adjustment == 0 && e.return_adjustment == 0
                               && !e.this_adjustment_virtual
                               && !e.return_adjustment_virtual;
            if (plain) { r.entries.push_back(code_address(fn)); continue; }
            mem::Address a = 0;
            try {
                a = space_.allocate(1, tg_.info.function_align, mem::BlockKind::Code);
            } catch (const mem::MemoryFault& f) {
                throw std::runtime_error("cps-interp: " + f.what);
            }
            ThunkRecord th;
            th.fn = fn;
            th.kind = e.kind;
            th.this_adjustment = e.this_adjustment;
            th.this_virtual = e.this_adjustment_virtual;
            if (th.this_virtual) {
                th.this_vbase = class_of_shape(true_complete, e.this_vbase);
                th.vcall_offset = e.this_vcall_offset;
            }
            th.return_adjustment = e.return_adjustment;
            th.return_virtual = e.return_adjustment_virtual;
            if (th.return_virtual) {
                const Function* slot = abi_virtual_function(e.slot);
                th.return_from = returned_class(fn->return_type);
                th.return_to = slot ? returned_class(slot->return_type) : nullptr;
            }
            thunk_at_.emplace(a, th);
            r.entries.push_back(a);
        }
        const std::uint64_t ap = base + static_cast<std::uint64_t>(t.address_point);
        vtable_at_.emplace(ap, std::move(r));
        aps.push_back(ap);
    }
}

const std::vector<std::uint64_t>& GuestMemory::vtable_group(const Class* c) {
    auto it = vtable_groups_.find(c);
    if (it != vtable_groups_.end()) return it->second;
    std::vector<std::uint64_t>& aps = vtable_groups_[c];
    if (!c) return aps;
    make_group(c, c->abi_vtables, c, 0, aps);
    return aps;
}

const std::vector<std::uint64_t>& GuestMemory::construction_group(const Class* c,
                                                                  const Class* base,
                                                                  std::int64_t offset) {
    auto key = std::make_tuple(c, base, offset);
    auto it = construction_groups_.find(key);
    if (it != construction_groups_.end()) return it->second.second;
    auto& slot = construction_groups_[key];
    if (!c || !base || !c->abi_virtuals_built) return slot.second;
    slot.first = std::make_unique<::target::VTableLayout>(
        tg_.cxx_abi().construction_vtable_layout(c->layout.shape, c->layout.record,
                                                 c->abi_virtuals, &base->layout.shape,
                                                 offset));
    make_group(base, *slot.first, c, offset, slot.second);
    return slot.second;
}

const GuestMemory::VTableRecord* GuestMemory::vtable_at(std::uint64_t a) const {
    auto it = vtable_at_.find(a);
    return it == vtable_at_.end() ? nullptr : &it->second;
}

const GuestMemory::ThunkRecord* GuestMemory::thunk_at(std::uint64_t a) const {
    auto it = thunk_at_.find(a);
    return it == thunk_at_.end() ? nullptr : &it->second;
}

std::uint64_t GuestMemory::host_handle_address() {
    try {
        return space_.allocate(1, tg_.info.function_align, mem::BlockKind::HostHandle);
    } catch (const mem::MemoryFault& f) {
        throw std::runtime_error("cps-interp: " + f.what);
    }
}

const Function* GuestMemory::function_at(std::uint64_t a) const {
    auto it = fn_at_.find(a);
    return it == fn_at_.end() ? nullptr : it->second;
}

bool GuestMemory::member_function_ptr(const Function* f, MemberPtr& out) {
    out = MemberPtr{};
    if (!f) return true;
    if (f->is_virtual) {
        const std::int64_t off = virtual_member_offset(f);
        if (off < 0) return false;
        out = MemberPtr{0, (static_cast<std::uint64_t>(off) << 1) | 1};
        return true;
    }
    out = MemberPtr{0, code_address(f)};
    return true;
}

std::uint64_t GuestMemory::cell_proxy(const Value& cell_ptr) {
    Value* const* cp = std::get_if<Value*>(&cell_ptr.payload);
    throw std::runtime_error(
        "cps-interp: internal: cell_proxy (a pointer to a host cell of type "
        + type_text(cp && *cp ? (*cp)->type : nullptr)
        + " stored into bytes) reached: no class object is a host cell since"
          " #2300 T7d-4 (stage 1 armed this bridge; report the program)");
    Value rec = cell_ptr;
    rec.type = nullptr;
    rec.set_indeterminate(false);
    std::uint64_t idx;
    if (!proxy_free_.empty()) {
        idx = proxy_free_.back();
        proxy_free_.pop_back();
        proxy_values_[idx] = std::move(rec);
    } else {
        idx = proxy_values_.size();
        proxy_values_.push_back(std::move(rec));
    }
    return mem::kCellProxyTag | idx;
}

const Value* GuestMemory::cell_proxy_value(std::uint64_t rec) const {
    if (!(rec & mem::kCellProxyTag)) return nullptr;
    const std::uint64_t idx = rec & ~mem::kCellProxyTag;
    return idx < proxy_values_.size() ? &proxy_values_[idx] : nullptr;
}

void GuestMemory::drop_prov_slow(mem::Block& b, std::uint64_t off, std::uint64_t len) {
    if (b.prov.empty() || len == 0) return;
    const std::uint64_t st = b.prov_stride;
    std::uint64_t first = off / st;
    std::uint64_t last = (off + len - 1) / st;
    if (last >= b.prov.size()) last = b.prov.size() - 1;
    for (std::uint64_t k = first; k <= last && k < b.prov.size(); ++k) {
        const std::uint64_t rec = b.prov[k];
        if (rec & mem::kCellProxyTag) {
            const std::uint64_t idx = rec & ~mem::kCellProxyTag;
            if (idx < proxy_values_.size()) {
                proxy_values_[idx] = Value{};
                proxy_free_.push_back(idx);
            }
        }
        b.prov[k] = 0;
    }
}

void GuestMemory::release(GuestAddr base) {
    mem::Block* b = space_.block_at(base.addr);
    if (b && b->overlays) {
        auto it = overlays_.lower_bound(std::make_pair(b->id, std::uint64_t{0}));
        while (it != overlays_.end() && it->first.first == b->id) {
            overlay_of_cell_.erase(it->second.cell.get());
            overlay_graveyard_.push_back(std::move(it->second.cell));
            // By key, then re-seek (#2395: cpplet's own std::map resolves
            // `erase(it)` to `erase(const Key&)` with the iterator as the
            // key, so its self-interpretation refused this line).
            const auto dead_key = it->first;
            overlays_.erase(dead_key);
            it = overlays_.upper_bound(dead_key);
        }
        b->overlays = 0;
    }
    // The cell pointers the block holds own proxy entries: free them.
    if (b) drop_prov(*b, 0, b->size);
    space_.release(base.addr);
}

void GuestMemory::retire_overlays(mem::Block& b, std::uint64_t off,
                                  std::uint64_t len) {
    // The storage of a class object is reused: the object's lifetime ends
    // ([basic.life]/1.5) and its cell is retired (never freed — a stale
    // cell pointer stays a guest-level bug).
    auto it = overlays_.lower_bound(std::make_pair(b.id, std::uint64_t{0}));
    while (it != overlays_.end() && it->first.first == b.id) {
        const std::uint64_t o = it->first.second;
        if (o < off + len && off < o + it->second.size) {
            overlay_of_cell_.erase(it->second.cell.get());
            overlay_graveyard_.push_back(std::move(it->second.cell));
            // By key, then re-seek (#2395: cpplet's own std::map resolves
            // `erase(it)` to `erase(const Key&)` with the iterator as the
            // key, so its self-interpretation refused this line).
            const auto dead_key = it->first;
            overlays_.erase(dead_key);
            it = overlays_.upper_bound(dead_key);
            --b.overlays;
        } else {
            ++it;
        }
    }
}

void GuestMemory::end_overlay(GuestAddr at) {
    mem::Block* b = block_for(at);
    if (!b || !b->overlays) return;
    auto it = overlays_.find(std::make_pair(b->id, at.addr - b->base));
    if (it != overlays_.end()) it->second.ended = true;
}

void GuestMemory::end_overlay_cell(const Value* cell) {
    auto c = overlay_of_cell_.find(cell);
    if (c == overlay_of_cell_.end()) return;
    auto it = overlays_.find(c->second);
    if (it != overlays_.end()) it->second.ended = true;
}

void GuestMemory::retire_overlays_at(GuestAddr at, std::uint64_t len,
                                     const FailFn& fail) {
    mem::Block* b = block_for(at);
    if (!b || !b->overlays) return;
    (void)fail;
    retire_overlays(*b, at.addr - b->base, len);
}

Value* GuestMemory::overlay_find(GuestAddr at, const FailFn& fail) {
    mem::Block* b = block_for(at);
    if (!b || !b->overlays) return nullptr;
    (void)fail;
    auto it = overlays_.find(std::make_pair(b->id, at.addr - b->base));
    return it == overlays_.end() ? nullptr : it->second.cell.get();
}

Value* GuestMemory::overlay_containing(GuestAddr at, std::uint64_t& inner) {
    mem::Block* b = block_for(at);
    if (!b || !b->overlays) return nullptr;
    const std::uint64_t off = at.addr - b->base;
    auto it = overlays_.upper_bound(std::make_pair(b->id, off));
    if (it == overlays_.begin()) return nullptr;
    --it;
    if (it->first.first != b->id || off >= it->first.second + it->second.size)
        return nullptr;
    inner = off - it->first.second;
    return it->second.cell.get();
}

Value* GuestMemory::overlay_install(GuestAddr at, TypePtr t, Value v,
                                    const FailFn& fail) {
    fail("internal: overlay_install (a " + type_text(t) + " placed as a host cell)"
         " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
    // #2300 T7c-2c — the bridge is NARROWED to the classes still held as
    // cells (polymorphic, or holding one): an object of a byte class
    // placed into byte storage IS its bytes, never an overlay.
    if (byte_repr(tg_, t))
        fail("internal: an overlay cell for a " + type_text(t)
             + " object, whose class is bytes (#2300 T7c-2c)");
    const std::uint64_t size = static_cast<std::uint64_t>(type_byte_size(tg_, t));
    const std::uint64_t align = static_cast<std::uint64_t>(type_byte_align(tg_, t));
    const mem::Resolved r =
        resolve(at, size, align, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    const auto key = std::make_pair(b.id, r.off);
    // Whatever overlapped is gone ([basic.life]/1.5: reusing the storage
    // ends its objects' lifetime); its cells are retired, not freed.
    auto it = overlays_.lower_bound(std::make_pair(b.id, std::uint64_t{0}));
    while (it != overlays_.end() && it->first.first == b.id) {
        const std::uint64_t o = it->first.second;
        if (o < r.off + size && r.off < o + it->second.size) {
            overlay_of_cell_.erase(it->second.cell.get());
            overlay_graveyard_.push_back(std::move(it->second.cell));
            // By key, then re-seek (#2395: cpplet's own std::map resolves
            // `erase(it)` to `erase(const Key&)` with the iterator as the
            // key, so its self-interpretation refused this line).
            const auto dead_key = it->first;
            overlays_.erase(dead_key);
            it = overlays_.upper_bound(dead_key);
            --b.overlays;
        } else {
            ++it;
        }
    }
    Overlay ov;
    ov.size = size;
    ov.cell.reset(new Value(std::move(v)));
    ov.cell->type = t;
    Value* cell = ov.cell.get();
    overlays_[key] = std::move(ov);
    overlay_of_cell_[cell] = key;
    ++b.overlays;
    // The bytes underneath hold no value of their own now.
    b.set_init(r.off, size, false);
    drop_prov(b, r.off, size);
    return cell;
}


// ---- #2300 T7c — class objects in bytes ---------------------------------

std::uint64_t GuestMemory::data_size(TypePtr t) const {
    if (t && t->kind == TypeKind::Struct) {
        const std::int64_t ds = class_data_size(tg_, t->class_def);
        if (ds >= 0) return static_cast<std::uint64_t>(ds);
    }
    const std::int64_t s = type_byte_size(tg_, t);
    return s > 0 ? static_cast<std::uint64_t>(s) : 0;
}

ObjectImage GuestMemory::blank_image(TypePtr t) const {
    ObjectImage img;
    const std::int64_t s = type_byte_size(tg_, t);
    const std::uint64_t n = s > 0 ? static_cast<std::uint64_t>(s) : 0;
    img.bytes.assign(n, 0);
    img.init.assign((n + 63) / 64, 0);
    return img;
}

mem::Block GuestMemory::image_to_block(const ObjectImage& img) {
    mem::Block b = scratch(img.bytes.size());
    b.bytes = img.bytes;
    b.init = img.init;
    b.init.resize((b.size + 63) / 64, 0);
    for (const auto& p : img.prov)
        if (p.first % b.prov_stride == 0) b.set_prov(p.first, p.second);
    for (const auto& c : img.cells)
        if (c.first % b.prov_stride == 0) b.set_prov(c.first, cell_proxy(c.second));
    for (const auto& q : img.partial) b.partial[q.first] = q.second;
    return b;
}

void GuestMemory::block_to_image(const mem::Block& b, std::uint64_t off,
                                 std::uint64_t n, ObjectImage& img) const {
    img.bytes.assign(b.bytes.begin() + static_cast<std::ptrdiff_t>(off),
                     b.bytes.begin() + static_cast<std::ptrdiff_t>(off + n));
    img.init.assign((n + 63) / 64, 0);
    if (off % 64 == 0) {
        for (std::uint64_t w = 0; w < img.init.size(); ++w)
            img.init[w] = b.init[off / 64 + w];
        if (n % 64) img.init.back() &= (std::uint64_t{1} << (n % 64)) - 1;
    } else {
        for (std::uint64_t i = 0; i < n; ++i)
            if (b.byte_init(off + i)) img.init[i >> 6] |= std::uint64_t{1} << (i & 63);
    }
    img.prov.clear();
    img.cells.clear();
    img.partial.clear();
    if (!b.partial.empty())
        for (auto it = b.partial.lower_bound(off);
             it != b.partial.end() && it->first < off + n; ++it)
            img.partial.push_back(std::make_pair(it->first - off, it->second));
    if (b.prov.empty()) return;
    const std::uint64_t st = b.prov_stride;
    for (std::uint64_t o = ((off + st - 1) / st) * st; o + st <= off + n; o += st) {
        const std::uint64_t p = b.prov_at(o);
        if (p == 0) continue;
        if (p & mem::kCellProxyTag) {
            if (const Value* pv = cell_proxy_value(p))
                img.cells.push_back(std::make_pair(o - off, *pv));
        } else {
            img.prov.push_back(std::make_pair(o - off, p));
        }
    }
}

void GuestMemory::read_image(TypePtr t, GuestAddr at, ObjectImage& img,
                             const FailFn& fail) {
    const std::int64_t s = type_byte_size(tg_, t);
    const std::int64_t a = type_byte_align(tg_, t);
    if (s <= 0) fail("byte load of an object with no layout");
    const std::uint64_t n = static_cast<std::uint64_t>(s);
    const mem::Resolved r = resolve(at, n, a > 0 ? static_cast<std::uint64_t>(a) : 1,
                                    mem::Access::Read, fail);
    if (!r.block->overlays) {
        block_to_image(*r.block, r.off, n, img);
    } else {
        mem::Block sb = scratch(n);
        copy_out(sb, 0, at, n, fail);
        block_to_image(sb, 0, n, img);
        drop_scratch(sb);
    }
    // The tail padding a derived member may occupy is no part of the
    // object's value.
    const std::uint64_t ds = data_size(t);
    for (std::uint64_t i = ds; i < n; ++i)
        img.init[i >> 6] &= ~(std::uint64_t{1} << (i & 63));
    if (ds < n) {
        std::vector<std::pair<std::uint64_t, std::uint8_t>> qv;
        for (const auto& q : img.partial) if (q.first < ds) qv.push_back(q);
        img.partial.swap(qv);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pv;
        for (const auto& p : img.prov) if (p.first < ds) pv.push_back(p);
        img.prov.swap(pv);
        std::vector<std::pair<std::uint64_t, Value>> cv;
        for (auto& c : img.cells) if (c.first < ds) cv.push_back(c);
        img.cells.swap(cv);
    }
}

void GuestMemory::write_image(TypePtr t, GuestAddr at, const ObjectImage& img,
                              std::uint64_t len, const FailFn& fail) {
    const std::int64_t a = type_byte_align(tg_, t);
    if (len > img.bytes.size()) len = img.bytes.size();
    if (len == 0) return;
    const mem::Resolved r = resolve(at, len, a > 0 ? static_cast<std::uint64_t>(a) : 1,
                                    mem::Access::Write, fail);
    if (!r.block->overlays && img.cells.empty()) {
        // The common case, straight into the block: the bytes, their init
        // bits, the provenance (the image holds allocation ids only).
        mem::Block& b = *r.block;
        std::memcpy(&b.bytes[r.off], img.bytes.data(), len);
        drop_prov(b, r.off, len);
        if (r.off % 64 == 0) {
            const std::uint64_t words = len / 64;
            for (std::uint64_t w = 0; w < words; ++w) b.init[r.off / 64 + w] = img.init[w];
            for (std::uint64_t i = words * 64; i < len; ++i)
                b.set_init(r.off + i, 1, (img.init[i >> 6] >> (i & 63)) & 1u);
        } else {
            for (std::uint64_t i = 0; i < len; ++i)
                b.set_init(r.off + i, 1, (img.init[i >> 6] >> (i & 63)) & 1u);
        }
        for (const auto& p : img.prov)
            if (p.first < len && (r.off + p.first) % b.prov_stride == 0)
                b.set_prov(r.off + p.first, p.second);
        b.drop_partial(r.off, len);
        for (const auto& q : img.partial)
            if (q.first < len) b.partial[r.off + q.first] = q.second;
        return;
    }
    mem::Block sb = image_to_block(img);
    if (!r.block->overlays) {
        copy_blocks(*r.block, r.off, sb, 0, len);
    } else {
        copy_in(at, sb, 0, len, fail);
    }
    drop_scratch(sb);
}

void GuestMemory::zero_uninit(GuestAddr at, std::uint64_t n, const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved r = resolve(at, n, 1, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    OverlayAccess oa(*this, b, r.off, n, true, fail);
    zero_uninit_block(b, r.off, n);
    oa.commit(fail);
}

void GuestMemory::zero_uninit_block(mem::Block& b, std::uint64_t off, std::uint64_t n) {
    for (std::uint64_t i = 0; i < n; ++i) {
        const std::uint64_t o = off + i;
        const std::uint8_t bits = b.init_bits(o);
        if (bits == 0xFF) continue;
        b.bytes[o] = static_cast<std::uint8_t>(b.bytes[o] & bits);
        drop_prov(b, o, 1);
        b.set_init(o, 1, true);
    }
}

void GuestMemory::zero_members(GuestAddr at, TypePtr t, const FailFn& fail, bool as_base) {
    if (!t) fail("internal: zero of an untyped object");
    if (t->kind == TypeKind::Array) {
        const std::uint64_t es =
            static_cast<std::uint64_t>(type_byte_size(tg_, t->array.elem));
        for (std::uint64_t i = 0; i < t->array.size; ++i) {
            GuestAddr e = at;
            e.addr += i * es;
            zero_members(e, t->array.elem, fail);
        }
        return;
    }
    if (t->kind == TypeKind::Struct && t->class_def) {
        const Class* c = t->class_def;
        // A class with a USER-PROVIDED default constructor is value-
        // initialised by calling it, nothing zeroed ([dcl.init.general]/9.1,
        // reached through [dcl.init.aggr]/5 and [dcl.init.list]/3.5 for an
        // element the list does not reach): the lowering's constructor
        // call initialises what that constructor initialises, and the rest
        // stays indeterminate (review r2's z12).
        for (const Function* m : c->methods) {
            if (m && m->is_constructor && m->params.size() == 1
                && !m->implicitly_declared && !m->synth_default_ctor_body
                && !detail::callable_select::is_explicitly_defaulted(m))
                return;
        }
        for (std::size_t i = as_base ? c->virtual_subobjects.size() : 0; i < c->fields.size();
             ++i) {
            // A union's first member is the one initialised; its other
            // members are shadow slots of the same storage.
            if (c->is_union_shadow_slot(i)) continue;
            const Field& f = c->fields[i];
            GuestAddr fa = at;
            fa.addr += static_cast<std::uint64_t>(field_byte_offset(tg_, c, i));
            if (f.bit_width >= 0) {
                if (f.bit_width == 0) continue;   // an unnamed `:0` — no bits
                Value z;
                z.type = f.type;
                if (f.type && f.type->kind == TypeKind::Bool) z.payload = false;
                else z.payload = Wide::from_i64(0);
                store_bits(f.type, fa,
                           static_cast<unsigned>(field_bit_shift(tg_, c, i)),
                           static_cast<unsigned>(f.bit_width), z, fail);
                continue;
            }
            const bool base_slot = i < c->field_origin.size() && c->field_origin[i] != c
                                   && f.type && f.type->kind == TypeKind::Struct
                                   && f.type->class_def == c->field_origin[i];
            zero_members(fa, f.type, fail, base_slot);
        }
        return;
    }
    zero(t, at, fail);
}

void GuestMemory::write_block(TypePtr t, GuestAddr at, const mem::Block& sb,
                              std::uint64_t len, const FailFn& fail) {
    const std::int64_t a = type_byte_align(tg_, t);
    if (len > sb.size) len = sb.size;
    if (len == 0) return;
    const mem::Resolved r = resolve(at, len, a > 0 ? static_cast<std::uint64_t>(a) : 1,
                                    mem::Access::Write, fail);
    if (!r.block->overlays) copy_blocks(*r.block, r.off, sb, 0, len);
    else copy_in(at, sb, 0, len, fail);
}

namespace {
// An indeterminate cell of scalar type `t` (its value bytes were not all
// initialised): the cell model's "read traps" leaf.
Value indeterminate_cell(const ::target::TargetInfo& ti, TypePtr t,
                         const FailFn& fail) {
    Value v;
    v.type = t;
    if (t && t->kind == TypeKind::Bool) v.payload = false;
    else if (t && t->member_of) v.payload = MemberPtr{};
    else if (t && t->kind == TypeKind::Float) v = make_float_value(ti, t, 0.0, fail);
    else if (is_fn_pointer(t)) v.payload = static_cast<Function*>(nullptr);
    else if (t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference))
        v.payload = static_cast<Value*>(nullptr);
    else v.payload = Wide{};
    v.type = t;
    v.set_indeterminate(true);
    return v;
}
}  // namespace

void GuestMemory::encode_bits(mem::Block& b, std::uint64_t off, TypePtr t,
                              unsigned shift, unsigned width, const Value& v) {
    const unsigned vbits = t && t->kind == TypeKind::Int ? int_value_bits(tg_.info, t)
                                                         : 1u;
    const unsigned w = width < vbits ? width : vbits;
    const std::uint64_t nbytes = (shift + width + 7) / 8;
    Wide x;
    if (t && t->kind == TypeKind::Bool) x = Wide::from_u64(to_bool(v) ? 1 : 0);
    else x = to_wide(v);
    // The bits of the value (w of them), then the padding bits of a
    // bit-field wider than its type, zero.
    for (unsigned k = 0; k < width; ++k) {
        bool bit = false;
        if (k < w) bit = k < 64 ? ((x.lo >> k) & 1u) : ((x.hi >> (k - 64)) & 1u);
        const std::uint64_t pos = shift + k;
        std::uint8_t& byte = b.bytes[off + pos / 8];
        const std::uint8_t m = static_cast<std::uint8_t>(1u << (pos % 8));
        byte = bit ? static_cast<std::uint8_t>(byte | m)
                   : static_cast<std::uint8_t>(byte & ~m);
    }
    drop_prov(b, off, nbytes);
    // Only the field's own bits become initialised (a neighbour that
    // shares the byte stays as it was): per BIT, `Block::partial`.
    for (std::uint64_t k = 0; k < nbytes; ++k) {
        const std::uint64_t lo = k * 8 < shift ? shift - k * 8 : 0;
        const std::uint64_t end = shift + width - k * 8;
        const std::uint64_t hi = end > 8 ? 8 : end;
        std::uint8_t mask = 0;
        for (std::uint64_t q = lo; q < hi; ++q) mask = static_cast<std::uint8_t>(mask | (1u << q));
        const std::uint8_t now = static_cast<std::uint8_t>(b.init_bits(off + k) | mask);
        if (now == 0xFF) {
            b.set_init(off + k, 1, true);
        } else {
            b.partial[off + k] = now;
        }
    }
}

// Are the `width` bits starting `shift` bits into the byte at `off` all
// initialised (per bit: `Block::partial`)?
static bool bits_init(const mem::Block& b, std::uint64_t off, unsigned shift,
                      unsigned width) {
    const std::uint64_t nbytes = (shift + width + 7) / 8;
    for (std::uint64_t k = 0; k < nbytes; ++k) {
        const std::uint64_t lo = k * 8 < shift ? shift - k * 8 : 0;
        const std::uint64_t end = shift + width - k * 8;
        const std::uint64_t hi = end > 8 ? 8 : end;
        std::uint8_t mask = 0;
        for (std::uint64_t q = lo; q < hi; ++q) mask = static_cast<std::uint8_t>(mask | (1u << q));
        if ((b.init_bits(off + k) & mask) != mask) return false;
    }
    return true;
}

Value GuestMemory::decode_bits(const mem::Block& b, std::uint64_t off, TypePtr t,
                               unsigned shift, unsigned width, const FailFn& fail) {
    if (!bits_init(b, off, shift, width))
        fail("read of uninitialised memory: the bit-field at offset "
             + std::to_string(off) + " of " + mem::sized(b.size) + " "
             + mem::block_kind_name(b.kind) + " allocation was never written");
    const unsigned vbits = t && t->kind == TypeKind::Int ? int_value_bits(tg_.info, t)
                                                         : 1u;
    const unsigned w = width < vbits ? width : vbits;
    std::uint64_t lo = 0, hi = 0;
    for (unsigned k = 0; k < w; ++k) {
        const std::uint64_t pos = shift + k;
        if ((b.bytes[off + pos / 8] >> (pos % 8)) & 1u) {
            if (k < 64) lo |= std::uint64_t{1} << k;
            else hi |= std::uint64_t{1} << (k - 64);
        }
    }
    if (t && t->kind == TypeKind::Bool) {
        Value v;
        v.type = t;
        v.payload = lo != 0;
        return v;
    }
    return make_int_value(tg_.info, t, Wide::from_words(lo, hi));
}

Value GuestMemory::load_bits(TypePtr t, GuestAddr at, unsigned shift,
                             unsigned width, const FailFn& fail) {
    if (tg_.info.endian == ::target::Endian::Big)
        fail("a bit-field in byte storage on a big-endian target is not "
             "implemented (its bit order is the ABI's, #2300 T7e)");
    const std::uint64_t nbytes = (shift + width + 7) / 8;
    const mem::Resolved r = resolve(at, nbytes, 1, mem::Access::Read, fail);
    OverlayAccess oa(*this, *r.block, r.off, nbytes, false, fail);
    return decode_bits(*r.block, r.off, t, shift, width, fail);
}

void GuestMemory::store_bits(TypePtr t, GuestAddr at, unsigned shift,
                             unsigned width, const Value& v, const FailFn& fail) {
    if (tg_.info.endian == ::target::Endian::Big)
        fail("a bit-field in byte storage on a big-endian target is not "
             "implemented (its bit order is the ABI's, #2300 T7e)");
    const std::uint64_t nbytes = (shift + width + 7) / 8;
    const mem::Resolved r = resolve(at, nbytes, 1, mem::Access::Write, fail);
    OverlayAccess oa(*this, *r.block, r.off, nbytes, true, fail);
    encode_bits(*r.block, r.off, t, shift, width, v);
    oa.commit(fail);
}

void GuestMemory::encode_cells(mem::Block& b, std::uint64_t off, TypePtr t,
                               const Value& v, const FailFn& fail) {
    if (!t) fail("internal: encode of an untyped cell");
    if (const ObjectImage* img = get_image_if(&v.payload)) {
        const std::uint64_t n = img->bytes.size();
        if (off + n > b.size) fail("internal: an image larger than its object");
        mem::Block sb = image_to_block(*img);
        copy_blocks(b, off, sb, 0, n);
        drop_scratch(sb);
        return;
    }
    if (t->kind == TypeKind::Array) {
        const ValueList* elems = get_list_if(&v.payload);
        if (!elems)
            fail("internal: a non-array value encoded as an array object");
        const std::uint64_t es = static_cast<std::uint64_t>(type_byte_size(tg_, t->array.elem));
        for (std::size_t i = 0; i < elems->size() && i < t->array.size; ++i)
            encode_cells(b, off + i * es, t->array.elem, (*elems)[i], fail);
        return;
    }
    if (t->kind == TypeKind::Struct) {
        const Class* c = t->class_def;
        const ValueList* fields = get_list_if(&v.payload);
        if (!c || !fields || fields->size() != c->fields.size())
            fail("internal: a class value of the wrong shape encoded as an object of "
                 + std::string(c ? c->name : "?"));
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->is_union_shadow_slot(i)) continue;
            const Field& f = c->fields[i];
            const Value& fv = (*fields)[i];
            const std::uint64_t fo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, i));
            if (f.bit_width >= 0) {
                if (f.bit_width == 0 || fv.is_indeterminate()) continue;
                encode_bits(b, off + fo, f.type,
                            static_cast<unsigned>(field_bit_shift(tg_, c, i)),
                            static_cast<unsigned>(f.bit_width), fv);
                continue;
            }
            TypePtr ft = f.type;
            std::uint64_t at = fo;
            // A union's storage: the representative slot holds the member
            // last written, in that member's own type.
            if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0
                && fv.type && fv.type != ft) {
                for (std::size_t j = i + 1; j < c->fields.size(); ++j) {
                    if (j < c->field_union_rep.size()
                        && c->field_union_rep[j] == static_cast<int>(i)
                        && c->fields[j].type == fv.type && c->fields[j].bit_width < 0) {
                        ft = c->fields[j].type;
                        at = static_cast<std::uint64_t>(field_byte_offset(tg_, c, j));
                        break;
                    }
                }
            }
            encode_cells(b, off + at, ft, fv, fail);
        }
        return;
    }
    if (v.is_indeterminate()) return;
    encode(b, off, t, v, fail);
}

Value GuestMemory::decode_cells(const mem::Block& b, std::uint64_t off,
                                TypePtr t, const FailFn& fail) {
    if (!t) fail("internal: decode of an untyped object");
    if (t->kind == TypeKind::Array) {
        const std::uint64_t es = static_cast<std::uint64_t>(type_byte_size(tg_, t->array.elem));
        ValueList elems;
        elems.reserve(t->array.size);
        for (std::uint32_t i = 0; i < t->array.size; ++i)
            elems.push_back(decode_cells(b, off + i * es, t->array.elem, fail));
        Value v;
        v.type = t;
        v.payload = std::move(elems);
        return v;
    }
    if (t->kind == TypeKind::Struct) {
        const Class* c = t->class_def;
        if (!c) fail("internal: decode of a class with no definition");
        ValueList fields;
        fields.reserve(c->fields.size());
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            const Field& f = c->fields[i];
            const std::uint64_t fo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, i));
            if (f.bit_width >= 0) {
                const unsigned sh = static_cast<unsigned>(field_bit_shift(tg_, c, i));
                const unsigned w = static_cast<unsigned>(f.bit_width);
                if (w == 0) {
                    fields.push_back(indeterminate_cell(tg_.info, f.type, fail));
                } else if (bits_init(b, off + fo, sh, w)) {
                    Value fv = decode_bits(b, off + fo, f.type, sh, w, fail);
                    fv.type = f.type;
                    fields.push_back(std::move(fv));
                } else {
                    fields.push_back(indeterminate_cell(tg_.info, f.type, fail));
                }
                continue;
            }
            const int rep = i < c->field_union_rep.size() ? c->field_union_rep[i] : -1;
            if (rep == static_cast<int>(i)) {
                // The representative slot of a union: the member whose value
                // bytes cover every initialised byte of the union's storage.
                std::uint64_t lo = ~std::uint64_t{0}, hi = 0;
                for (std::size_t j = i; j < c->fields.size(); ++j) {
                    if (j >= c->field_union_rep.size() || c->field_union_rep[j] != rep)
                        continue;
                    const std::uint64_t jo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, j));
                    const std::uint64_t js = static_cast<std::uint64_t>(type_byte_size(tg_, c->fields[j].type));
                    if (jo < lo) lo = jo;
                    if (jo + js > hi) hi = jo + js;
                }
                std::size_t best = c->fields.size();
                std::uint64_t best_size = 0;
                for (std::size_t j = i; j < c->fields.size(); ++j) {
                    if (j >= c->field_union_rep.size() || c->field_union_rep[j] != rep
                        || c->fields[j].bit_width >= 0)
                        continue;
                    const std::uint64_t jo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, j));
                    const std::uint64_t js = data_size(c->fields[j].type);
                    if (js > best_size && b.range_init(off + jo, js)) {
                        best = j;
                        best_size = js;
                    }
                }
                if (best == c->fields.size()) {
                    fields.push_back(decode_cells(b, off + fo, f.type, fail));
                    continue;
                }
                const std::uint64_t bo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, best));
                for (std::uint64_t k = lo; k < hi; ++k) {
                    if ((k < bo || k >= bo + best_size) && b.byte_init(off + k))
                        fail("a union value whose bytes no single member covers "
                             "cannot move into a host cell (a member of a class "
                             "still held as cells: #2300 T7c-2)");
                }
                fields.push_back(decode_cells(b, off + bo, c->fields[best].type, fail));
                continue;
            }
            fields.push_back(decode_cells(b, off + fo, f.type, fail));
        }
        Value v;
        v.type = t;
        v.payload = std::move(fields);
        return v;
    }
    if (!b.range_init(off, value_bytes(t))) return indeterminate_cell(tg_.info, t, fail);
    Value v = decode(b, off, t, fail);
    v.type = t;
    return v;
}

TypePtr GuestMemory::bit_cast_intolerant_leaf(const mem::Block& b, std::uint64_t off,
                                              TypePtr t) const {
    if (!t) return nullptr;
    if (t->kind == TypeKind::Array) {
        const std::uint64_t es = static_cast<std::uint64_t>(type_byte_size(tg_, t->array.elem));
        for (std::uint32_t i = 0; i < t->array.size; ++i)
            if (TypePtr l = bit_cast_intolerant_leaf(b, off + i * es, t->array.elem))
                return l;
        return nullptr;
    }
    if (t->kind == TypeKind::Struct) {
        const Class* c = t->class_def;
        if (!c) return nullptr;
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            const Field& f = c->fields[i];
            const std::uint64_t fo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, i));
            if (f.bit_width >= 0) {
                const unsigned w = static_cast<unsigned>(f.bit_width);
                if (w != 0
                    && !bits_init(b, off + fo,
                                  static_cast<unsigned>(field_bit_shift(tg_, c, i)), w)
                    && !indeterminate_copyable(tg_.info, f.type))
                    return f.type;
                continue;
            }
            const int rep = i < c->field_union_rep.size() ? c->field_union_rep[i] : -1;
            if (rep >= 0 && rep != static_cast<int>(i)) continue;   // its union's
            if (rep == static_cast<int>(i)) {
                // A union: the smallest object holding an indeterminate bit
                // is the member that holds it, so one tolerant member makes
                // the union tolerant ([bit.cast]/2 names no active member).
                TypePtr first = nullptr;
                bool ok = false;
                for (std::size_t j = i; j < c->fields.size() && !ok; ++j) {
                    if (j >= c->field_union_rep.size() || c->field_union_rep[j] != rep
                        || c->fields[j].bit_width >= 0)
                        continue;
                    const std::uint64_t jo = static_cast<std::uint64_t>(field_byte_offset(tg_, c, j));
                    TypePtr l = bit_cast_intolerant_leaf(b, off + jo, c->fields[j].type);
                    if (!l) ok = true;
                    else if (!first) first = l;
                }
                if (!ok && first) return first;
                continue;
            }
            if (TypePtr l = bit_cast_intolerant_leaf(b, off + fo, f.type)) return l;
        }
        return nullptr;
    }
    if (!b.range_init(off, value_bytes(t)) && !indeterminate_copyable(tg_.info, t))
        return t;
    return nullptr;
}

}  // namespace ir
