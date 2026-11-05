#include "backends/cps_interp/guest_memory.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

#include "ir/softfloat.h"
#include "target/target.h"

namespace ir {

namespace {

std::string hex_addr(std::uint64_t v) {
    static const char* d = "0123456789abcdef";
    std::string s;
    do {
        s.insert(s.begin(), d[v & 15]);
        v >>= 4;
    } while (v != 0);
    return "0x" + s;
}

bool is_fn_pointer(TypePtr t) {
    return t && t->kind == TypeKind::Pointer && t->pointee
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
}

GuestMemory::~GuestMemory() = default;

bool GuestMemory::scalar_repr(TypePtr t) {
    if (!t) return false;
    switch (t->kind) {
        case TypeKind::Bool:
        case TypeKind::Float:
            return true;
        case TypeKind::Int:
        case TypeKind::Pointer:
            return t->member_of == nullptr;
        default:
            return false;
    }
}

bool GuestMemory::byte_repr(const ::target::Target& tg, TypePtr t) {
    while (t && t->kind == TypeKind::Array) {
        if (t->array.size == 0) return false;
        t = t->array.elem;
    }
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
    try {
        return space_.resolve(at.addr, at.prov, len, align, acc);
    } catch (const mem::MemoryFault& f) {
        fail(f.what);
    }
    return mem::Resolved{};
}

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
    for (std::uint64_t i = 0; i < size; ++i) {
        const std::uint64_t byte = b.bytes[off + (big ? size - 1 - i : i)];
        if (i < 8) lo |= byte << (8 * i);
        else hi |= byte << (8 * (i - 8));
    }
}

Value GuestMemory::load(TypePtr t, GuestAddr at, const FailFn& fail) {
    const ::target::TargetInfo& ti = tg_.info;
    if (!scalar_repr(t)) fail("byte load of a non-scalar type");
    const std::uint64_t size = static_cast<std::uint64_t>(type_byte_size(tg_, t));
    const std::uint64_t align = static_cast<std::uint64_t>(type_byte_align(tg_, t));
    const mem::Resolved r = resolve(at, size, align, mem::Access::Read, fail);
    mem::Block& b = *r.block;
    const std::uint64_t off = r.off;
    if (b.overlays) check_overlay(b, off, size, fail);
    // The VALUE bytes of the type: all of them, except a floating
    // format's padding (x87's 80 bits in a 12- or 16-byte object).
    std::uint64_t vbytes = size;
    if (t->kind == TypeKind::Float)
        vbytes = ::target::format_width_bits(ti.float_format(t->float_.kind)) / 8;
    if (!b.range_init(off, vbytes))
        fail("read of uninitialised memory: the `" + type_text(t)
             + "` at offset " + std::to_string(off) + " of "
             + mem::sized(b.size) + " " + mem::block_kind_name(b.kind)
             + " allocation was never written");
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
            // The bytes of a cell pointer whose record did not travel with
            // them (a character-wise copy): found again by its address.
            if (rec == 0) {
                if (const Value* pv = cell_by_address(lo)) {
                    Value out = *pv;
                    out.type = t;
                    out.set_indeterminate(false);
                    return out;
                }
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
    const ::target::TargetInfo& ti = tg_.info;
    if (!scalar_repr(t)) fail("byte store of a non-scalar type");
    const std::uint64_t size = static_cast<std::uint64_t>(type_byte_size(tg_, t));
    const std::uint64_t align = static_cast<std::uint64_t>(type_byte_align(tg_, t));
    const mem::Resolved r = resolve(at, size, align, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    const std::uint64_t off = r.off;
    if (b.overlays) retire_overlays(b, off, size, fail);
    b.clear_prov(off, size);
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
}

void GuestMemory::fill(GuestAddr dst, std::uint8_t byte, std::uint64_t n,
                       const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved r = resolve(dst, n, 1, mem::Access::Write, fail);
    mem::Block& b = *r.block;
    if (b.overlays) retire_overlays(b, r.off, n, fail);
    for (std::uint64_t i = 0; i < n; ++i) b.bytes[r.off + i] = byte;
    b.set_init(r.off, n, true);
    b.clear_prov(r.off, n);
}

void GuestMemory::copy(GuestAddr dst, GuestAddr src, std::uint64_t n,
                       const FailFn& fail) {
    if (n == 0) return;
    const mem::Resolved s = resolve(src, n, 1, mem::Access::Read, fail);
    const mem::Resolved d = resolve(dst, n, 1, mem::Access::Write, fail);
    mem::Block& sb = *s.block;
    mem::Block& db = *d.block;
    if (sb.overlays) check_overlay(sb, s.off, n, fail);
    if (db.overlays) retire_overlays(db, d.off, n, fail);
    // Through a buffer: memmove's overlap rule for free.
    std::vector<std::uint8_t> bytes(sb.bytes.begin() + static_cast<std::ptrdiff_t>(s.off),
                                    sb.bytes.begin() + static_cast<std::ptrdiff_t>(s.off + n));
    std::vector<std::uint8_t> init(n);
    for (std::uint64_t i = 0; i < n; ++i) init[i] = sb.byte_init(s.off + i) ? 1 : 0;
    // The pointers wholly inside the source range, at their offsets.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> provs;
    if (!sb.prov.empty()) {
        const std::uint64_t st = sb.prov_stride;
        for (std::uint64_t o = ((s.off + st - 1) / st) * st; o + st <= s.off + n; o += st) {
            const std::uint64_t p = sb.prov_at(o);
            if (p != 0) provs.push_back(std::make_pair(o - s.off, p));
        }
    }
    for (std::uint64_t i = 0; i < n; ++i) db.bytes[d.off + i] = bytes[i];
    db.clear_prov(d.off, n);
    for (std::uint64_t i = 0; i < n; ++i) db.set_init(d.off + i, 1, init[i] != 0);
    for (const auto& pr : provs) {
        const std::uint64_t o = d.off + pr.first;
        // A pointer copied to a misaligned place can never be loaded as
        // one (the load traps); its provenance has nowhere to live.
        if (o % db.prov_stride == 0) db.set_prov(o, pr.second);
    }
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
    if (r.block->overlays) check_overlay(*r.block, r.off, 1, fail);
    if (!r.block->byte_init(r.off))
        fail("read of uninitialised memory: the byte at offset "
             + std::to_string(r.off) + " of " + mem::sized(r.block->size) + " "
             + mem::block_kind_name(r.block->kind) + " allocation was never written");
    return r.block->bytes[r.off];
}

void GuestMemory::write_byte(GuestAddr at, std::uint8_t byte,
                             const FailFn& fail) {
    const mem::Resolved r = resolve(at, 1, 1, mem::Access::Write, fail);
    if (r.block->overlays) retire_overlays(*r.block, r.off, 1, fail);
    r.block->bytes[r.off] = byte;
    r.block->set_init(r.off, 1, true);
    r.block->clear_prov(r.off, 1);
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
    if (b->kind == mem::BlockKind::Code) return;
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

const Function* GuestMemory::function_at(std::uint64_t a) const {
    auto it = fn_at_.find(a);
    return it == fn_at_.end() ? nullptr : it->second;
}

std::uint64_t GuestMemory::cell_proxy(const Value& cell_ptr) {
    Value* const* cp = std::get_if<Value*>(&cell_ptr.payload);
    const std::uint64_t key =
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(cp ? *cp : nullptr))
        ^ (static_cast<std::uint64_t>(cell_ptr.ptr_meta_id()) << 40)
        ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_ptr.obj_off())) << 8);
    auto it = proxy_index_.find(key);
    if (it != proxy_index_.end()) {
        const Value& pv = proxy_values_[it->second];
        Value* const* pp = std::get_if<Value*>(&pv.payload);
        if (pp && cp && *pp == *cp && pv.ptr_meta_id() == cell_ptr.ptr_meta_id()
            && pv.obj_off() == cell_ptr.obj_off())
            return mem::kCellProxyTag | it->second;
    }
    Value rec = cell_ptr;
    rec.type = nullptr;
    rec.set_indeterminate(false);
    proxy_values_.push_back(rec);
    const std::uint64_t idx = proxy_values_.size() - 1;
    proxy_index_[key] = idx;
    proxy_by_address_[static_cast<std::uint64_t>(
        reinterpret_cast<std::uintptr_t>(cp ? *cp : nullptr))] = idx;
    return mem::kCellProxyTag | idx;
}

const Value* GuestMemory::cell_by_address(std::uint64_t a) const {
    if (a == 0 || space_.block_containing(a)) return nullptr;
    auto it = proxy_by_address_.find(a);
    return it == proxy_by_address_.end() ? nullptr : &proxy_values_[it->second];
}

const Value* GuestMemory::cell_proxy_value(std::uint64_t rec) const {
    if (!(rec & mem::kCellProxyTag)) return nullptr;
    const std::uint64_t idx = rec & ~mem::kCellProxyTag;
    return idx < proxy_values_.size() ? &proxy_values_[idx] : nullptr;
}

void GuestMemory::release(GuestAddr base) {
    mem::Block* b = space_.block_at(base.addr);
    if (b && b->overlays) {
        auto it = overlays_.lower_bound(std::make_pair(b->id, std::uint64_t{0}));
        while (it != overlays_.end() && it->first.first == b->id) {
            overlay_graveyard_.push_back(std::move(it->second.cell));
            it = overlays_.erase(it);
        }
        b->overlays = 0;
    }
    space_.release(base.addr);
}

void GuestMemory::check_overlay(const mem::Block& b, std::uint64_t off,
                                std::uint64_t len, const FailFn& fail) const {
    // A READ of bytes a LIVE class object occupies: its representation is
    // a host cell until T7c. An ended one's bytes are simply uninitialised
    // (`overlay_install` cleared them), which the load reports itself.
    auto it = overlays_.lower_bound(std::make_pair(b.id, std::uint64_t{0}));
    for (; it != overlays_.end() && it->first.first == b.id; ++it) {
        const std::uint64_t o = it->first.second;
        if (!it->second.ended && o < off + len && off < o + it->second.size)
            fail("the bytes of a class object placed in byte storage are "
                 "not observable yet (#2300 T7c: classes become bytes)");
    }
}

void GuestMemory::retire_overlays(mem::Block& b, std::uint64_t off,
                                  std::uint64_t len, const FailFn& fail) {
    // A WRITE over the storage of a class object reuses it: the object's
    // lifetime ends ([basic.life]/1.5) and its cell is retired (never
    // freed — a stale cell pointer stays a guest-level bug).
    (void)fail;
    auto it = overlays_.lower_bound(std::make_pair(b.id, std::uint64_t{0}));
    while (it != overlays_.end() && it->first.first == b.id) {
        const std::uint64_t o = it->first.second;
        if (o < off + len && off < o + it->second.size) {
            overlay_graveyard_.push_back(std::move(it->second.cell));
            it = overlays_.erase(it);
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

void GuestMemory::retire_overlays_at(GuestAddr at, std::uint64_t len,
                                     const FailFn& fail) {
    mem::Block* b = block_for(at);
    if (!b || !b->overlays) return;
    retire_overlays(*b, at.addr - b->base, len, fail);
}

Value* GuestMemory::overlay_find(GuestAddr at, const FailFn& fail) {
    mem::Block* b = block_for(at);
    if (!b || !b->overlays) return nullptr;
    (void)fail;
    auto it = overlays_.find(std::make_pair(b->id, at.addr - b->base));
    return it == overlays_.end() ? nullptr : it->second.cell.get();
}

Value* GuestMemory::overlay_install(GuestAddr at, TypePtr t, Value v,
                                    const FailFn& fail) {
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
            overlay_graveyard_.push_back(std::move(it->second.cell));
            it = overlays_.erase(it);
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
    ++b.overlays;
    // The bytes underneath hold no value of their own now.
    b.set_init(r.off, size, false);
    b.clear_prov(r.off, size);
    return cell;
}

}  // namespace ir
