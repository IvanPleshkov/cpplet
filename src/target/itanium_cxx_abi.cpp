#include "target/cxx_abi.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// THE record layout engine (#2300 T4, design §4): Itanium C++ ABI 2.4
// over the target's scalars. It replaces the IR's `class_layout`
// (lower_type.cpp, #785) — whose algorithm it continues — and the AST's
// `layout_of_simple_class` (constraint.cpp, an LP64 "alignment = size"
// walk); both callers now build a `RecordShape` and ask this.
//
// The algorithm follows the ABI's text (2.4 "Allocation of Members") and,
// where the text leaves a choice, clang's ItaniumRecordLayoutBuilder,
// which the oracles of tools/target-corpus-oracle.sh agree with:
//
//   * a dynamic class's PRIMARY base (2.4 II.3): the first non-virtual
//     dynamic base; else the first nearly empty virtual base (direct or
//     indirect, inheritance-graph preorder) that is not an indirect
//     primary base of another base, else the first nearly empty one;
//     without one, the class allocates its own vptr at offset 0;
//   * the non-virtual bases, then the members, at dsize rounded up to
//     their alignment; an EMPTY base or `[[no_unique_address]]` member of
//     empty class type at offset 0 when no same-type empty subobject is
//     there ([intro.object]/9), else at dsize rounded up, stepping by its
//     alignment; a non-empty potentially-overlapping member occupies
//     max(dsize, nvsize) of its type, so it lends its tail padding to
//     what follows (a POD's dsize is its full size: no reuse);
//   * SysV bit-fields: a bit-field starts at the next bit unless it would
//     cross a boundary of its declared type's size measured from an
//     offset aligned to that type's alignment (`(pos mod align) + width >
//     sizeof`), then at that alignment; width 0 aligns the next member;
//     an unnamed one does not raise the record's alignment;
//   * the virtual bases after the non-virtual part, once each, in
//     inheritance-graph preorder; a virtual base that is the primary base
//     of a base subobject shares that subobject's offset instead.
//
// Not modelled (each one-sided: sizes stay consistent): the empty
// subobjects of a virtual base reached only as the CLAIMED primary of a
// base subobject do not enter the [intro.object]/9 map (they would have
// to be an empty base or empty `[[no_unique_address]]` member of a
// nearly empty class), and the target's preferred alignment
// (`__alignof__`, a TargetInfo fact not modelled yet — §3).
namespace target {

namespace {

using i64 = std::int64_t;

constexpr i64 kNoBound = INT64_MAX;

i64 align_up(i64 v, i64 a) { return a > 1 ? (v + a - 1) / a * a : v; }

// The bit-field policies this engine lays out (target.h `BitFieldPolicy`):
// SysV and AAPCS64 place a bit-field alike and differ only in what it
// adds to the record's alignment.
bool bitfield_policy_implemented(BitFieldPolicy p) {
    return p == BitFieldPolicy::SysV || p == BitFieldPolicy::AAPCS64;
}
// g++'s TYPE_USER_ALIGN of a record (`RecordLayout::user_aligned`).
bool user_aligned(const RecordShape& s) {
    if (s.align_req > 0) return true;
    for (const BaseShape& b : s.bases)
        if (b.layout && b.layout->user_aligned) return true;
    for (const FieldShape& f : s.fields) {
        if (f.align_req > 0) return true;
        if (f.type.kind == TypeShape::Kind::Record && f.type.record_layout
            && f.type.record_layout->user_aligned)
            return true;
    }
    return false;
}
bool bitfield_raises_align(BitFieldPolicy p, const FieldShape& f) {
    switch (p) {
        case BitFieldPolicy::SysV: return !f.unnamed_bit_field && f.bit_width > 0;
        case BitFieldPolicy::AAPCS64: return true;
        case BitFieldPolicy::Microsoft: break;
    }
    throw std::logic_error("bit-field layout: a policy without a layout reached it");
}

struct SizeAlign {
    i64 size = -1;
    i64 align = -1;
};

bool has_vbases(const RecordLayout& l) { return !l.vbases.empty(); }

// The size and alignment of ONE element of a member's type, as a member
// (`record_field_align`: the alignment a scalar has inside a record).
SizeAlign element_layout(const TargetInfo& ti, const CXXABI& abi,
                         const TypeShape& t) {
    switch (t.kind) {
        case TypeShape::Kind::Unknown:
            return {};
        case TypeShape::Kind::Int: {
            const ScalarRep r = ti.int_rep(t.int_kind);
            if (r.size == 0) return {};    // the kind does not exist here
            return {r.size, ti.record_field_align(t.int_kind)};
        }
        case TypeShape::Kind::Float: {
            const ScalarRep r = ti.float_rep(t.float_kind);
            if (r.size == 0) return {};
            return {r.size, ti.record_field_align(t.float_kind)};
        }
        case TypeShape::Kind::Pointer: {
            const ScalarRep r = ti.pointer_rep(t.space);
            return {r.size, r.align};
        }
        case TypeShape::Kind::MemberPointer: {
            const ScalarRep r = abi.member_pointer_rep(t.member_kind);
            return {r.size, r.align};
        }
        case TypeShape::Kind::Record:
            if (!t.record || !t.record_layout || !t.record_layout->valid)
                return {};
            return {t.record_layout->size, t.record_layout->align};
    }
    return {};
}

SizeAlign type_layout(const TargetInfo& ti, const CXXABI& abi,
                      const TypeShape& t) {
    const SizeAlign e = element_layout(ti, abi, t);
    if (e.size < 0 || !t.is_array) return e;
    return {e.size * static_cast<i64>(t.array_count), e.align};
}

// Has the member no alignment of its type, for `packed` on itself or on its record?
bool is_packed(const FieldShape& f, bool packed_record) {
    return f.packed
           || (packed_record && (f.type.kind != TypeShape::Kind::Record || (f.type.record && f.type.record->packed)
                                 || (f.type.record_layout && f.type.record_layout->pod_for_layout)));
}

// The size and alignment a data member occupies: its type's, raised by
// the member's own `alignas`.
SizeAlign field_layout(const TargetInfo& ti, const CXXABI& abi,
                       const FieldShape& f, bool packed_record) {
    SizeAlign l = type_layout(ti, abi, f.type);
    if (l.size >= 0 && is_packed(f, packed_record)) l.align = 1;
    if (l.size >= 0 && static_cast<i64>(f.align_req) > l.align)
        l.align = static_cast<i64>(f.align_req);
    return l;
}

// [intro.object]/9 — the EMPTY-record subobjects a component brings,
// enumerated on demand and windowed to [lo, hi] (the same bound clang's
// EmptySubobjectMap keeps); `emit(record, offset)` returns false to stop.
i64 type_max_empty(const TypeShape& t, const TargetInfo& ti,
                   const CXXABI& abi) {
    if (t.kind != TypeShape::Kind::Record || !t.record_layout
        || !t.record_layout->valid) return -1;
    const i64 em = t.record_layout->max_empty;
    if (!t.is_array || em < 0) return em;
    if (t.array_count == 0) return -1;
    const SizeAlign e = element_layout(ti, abi, t);
    if (e.size <= 0) return -1;
    return (static_cast<i64>(t.array_count) - 1) * e.size + em;
}

template <class F>
bool walk_record(const RecordShape& s, const RecordLayout& l, bool nv, i64 base,
                 i64 lo, i64 hi, F& emit, const TargetInfo& ti,
                 const CXXABI& abi);

template <class F>
bool walk_type(const TypeShape& t, i64 base, i64 lo, i64 hi, F& emit,
               const TargetInfo& ti, const CXXABI& abi) {
    if (base > hi || t.kind != TypeShape::Kind::Record || !t.record
        || !t.record_layout || !t.record_layout->valid) return true;
    if (!t.is_array)
        return walk_record(*t.record, *t.record_layout, false, base, lo, hi,
                           emit, ti, abi);
    const i64 em = t.record_layout->max_empty;
    if (em < 0 || t.array_count == 0) return true;
    const i64 esz = t.record_layout->size;
    if (esz <= 0) return true;
    // Element k's empty subobjects lie in [base + k*e, base + k*e + em]:
    // only the elements whose span meets [lo, hi] are visited.
    i64 k0 = 0;
    if (lo > base + em) k0 = (lo - base - em + esz - 1) / esz;
    i64 k1 = static_cast<i64>(t.array_count) - 1;
    if ((hi - base) / esz < k1) k1 = (hi - base) / esz;
    for (i64 k = k0; k <= k1; ++k) {
        if (!walk_record(*t.record, *t.record_layout, false, base + k * esz,
                         lo, hi, emit, ti, abi))
            return false;
    }
    return true;
}

template <class F>
bool walk_record(const RecordShape& s, const RecordLayout& l, bool nv, i64 base,
                 i64 lo, i64 hi, F& emit, const TargetInfo& ti,
                 const CXXABI& abi) {
    if (!l.valid) return true;
    const i64 m = nv ? l.max_empty_nv : l.max_empty;
    if (m < 0 || base > hi || base + m < lo) return true;
    if (l.empty && base >= lo && !emit(&s, base)) return false;
    for (std::size_t k = 0; k < s.bases.size() && k < l.base_offsets.size();
         ++k) {
        const BaseShape& b = s.bases[k];
        if (b.is_virtual || !b.record || !b.layout) continue;
        if (!walk_record(*b.record, *b.layout, true, base + l.base_offsets[k],
                         lo, hi, emit, ti, abi))
            return false;
    }
    for (std::size_t i = 0; i < s.fields.size() && i < l.field_offsets.size();
         ++i) {
        if (s.fields[i].bit_width >= 0) continue;
        if (!walk_type(s.fields[i].type, base + l.field_offsets[i], lo, hi,
                       emit, ti, abi))
            return false;
    }
    if (!nv) {
        for (const VirtualBaseOffset& v : l.vbases) {
            if (!v.record || !v.layout) continue;
            if (!walk_record(*v.record, *v.layout, true, base + v.offset, lo, hi,
                             emit, ti, abi))
                return false;
        }
    }
    return true;
}

// Itanium C++ ABI 1.1 "POD for the purpose of layout" — the rule as the
// Linux compilers IMPLEMENT it, which is what an ABI is (where the ABI's
// text and g++ / clang differ, the compilers win; design §4, T4 review):
// an aggregate-shaped class — no base, no virtual function, no private or
// protected non-static data member, no default member initializer, no
// user-declared constructor — with no non-static data member of non-POD
// class type (or array thereof) or of reference type, no user-provided
// copy assignment operator and no user-provided destructor (a defaulted /
// deleted one keeps it POD; a move assignment, an `operator=` template or
// `operator=(int)` is not a copy assignment). Only a NON-POD base or
// potentially-overlapping member lends its tail padding to what follows.
//
// Two departures from the ABI's C++03 (TC1) text, both the compilers':
//   * the text excludes a POD with a bit-field wider than its declared
//     type; neither g++ nor clang does (`struct W { long long x; char c;
//     char b : 9; }` keeps its tail padding), so neither does this;
//   * "user-declared constructor" is read by the language's CURRENT
//     aggregate rule ([dcl.init.aggr]/1, C++20: any user-declared one, a
//     defaulted / deleted one included) — g++'s reading in every mode
//     cpplet has (`-std=c++23` / `c++26`; g++ -std=c++17 keeps `P() =
//     default` POD).
// Where g++ and clang split, this follows g++ (§0 decision 3): a
// defaulted / deleted constructor makes the class non-POD (clang 18 reads
// "user-provided"), and so does ANY `[[no_unique_address]]` member (clang
// judges the member's type); a capturing closure is POD (clang: non-POD)
// — no fact marks a closure, and its synthesised init-capture
// initialisers are not default member initializers
// (`semantics::class_decl_facts`).
bool itanium_pod_for_layout(const RecordShape& s, const TargetInfo& ti,
                            const CXXABI& abi) {
    if (s.is_dynamic || !s.bases.empty()) return false;
    const ClassDeclFacts& f = s.decl;
    if (f.user_declared_ctor || f.user_provided_copy_assign
        || f.user_provided_dtor || f.nonpublic_data_member
        || f.reference_member || f.default_member_initializer)
        return false;
    (void)ti;
    (void)abi;
    for (const FieldShape& fs : s.fields) {
        if (fs.no_unique_address) return false;
        if (fs.type.kind == TypeShape::Kind::Record
            && (!fs.type.record_layout || !fs.type.record_layout->pod_for_layout))
            return false;
    }
    return true;
}

// One component being placed, as the empty-subobject map sees it: a base
// subobject (the record as a base: no virtual bases) or a member's type.
struct Comp {
    const RecordShape* record = nullptr;
    const RecordLayout* layout = nullptr;
    const TypeShape* type = nullptr;
};

struct EmptyKey {
    const RecordShape* rec;
    i64 off;
    bool operator==(const EmptyKey& o) const {
        return rec == o.rec && off == o.off;
    }
};
struct EmptyKeyHash {
    std::size_t operator()(const EmptyKey& k) const {
        return std::hash<const void*>()(k.rec)
               ^ (std::hash<i64>()(k.off) * 0x9e3779b97f4a7c15ULL);
    }
};

// A base subobject of the class being laid out, as Itanium 2.4 needs it to
// place the primary virtual bases: which subobject CLAIMS a virtual base
// that is the primary base of several (clang's BaseSubobjectInfo).
struct BaseInfo {
    const RecordShape* shape = nullptr;
    const RecordLayout* layout = nullptr;
    bool is_virtual = false;
    BaseInfo* derived = nullptr;          // who claimed this virtual base
    BaseInfo* primary_vbase = nullptr;    // the virtual base this one claimed
    std::vector<BaseInfo*> bases;         // parallel to shape->bases
};

class Builder {
public:
    Builder(const TargetInfo& ti, const CXXABI& abi, const RecordShape& s)
        : ti_(ti), abi_(abi), s_(s) {}

    RecordLayout run() {
        if (s_.is_union) return run_union();
        for (const BaseShape& b : s_.bases) {
            if (!b.record || !b.layout || !b.layout->valid) return {};
        }
        const std::size_t nb = s_.bases.size();
        const std::size_t nf = s_.fields.size();
        base_off_.assign(nb, -1);
        field_off_.assign(nf, -1);
        field_bit_off_.assign(nf, -1);
        nv_info_.assign(nb, nullptr);
        for (std::size_t k = 0; k < nb; ++k) {
            const BaseShape& b = s_.bases[k];
            BaseInfo* info = compute_info(b.record, b.layout, b.is_virtual);
            if (!info) return {};
            if (!b.is_virtual) nv_info_[k] = info;
        }
        determine_primary();
        compute_probe0();
        if (!layout_nonvirtual_bases() || !layout_fields()) return {};

        const i64 nv_bytes = (pos_ + 7) / 8;
        const i64 nv_extent = (extent_ + 7) / 8;
        const bool dynamic = s_.is_dynamic;
        const bool empty = nv_bytes == 0 && !dynamic;
        i64 nvalign = align_;
        if (static_cast<i64>(s_.align_req) > nvalign)
            nvalign = static_cast<i64>(s_.align_req);
        // What a base subobject of this class occupies in a derived class:
        // a POD base keeps its tail padding (its full size), a non-POD one
        // only its data size, so the derived class's next member may sit
        // in that padding (Itanium "dsize"; `virtual ~B()` is the everyday
        // case).
        const bool pod = itanium_pod_for_layout(s_, ti_, abi_);
        const i64 nvsize =
            (pod || nv_bytes == 0)
                ? align_up(std::max<i64>(std::max(nv_extent, padded_), 1),
                           nvalign)
                : nv_extent;
        if (!layout_virtual_bases(s_, nullptr, true)) return {};
        for (std::size_t k = 0; k < nb; ++k) {
            if (!s_.bases[k].is_virtual) continue;
            base_off_[k] = vbase_offset(s_.bases[k].record);
            if (base_off_[k] < 0) return {};
        }
        if (static_cast<i64>(s_.align_req) > align_)
            align_ = static_cast<i64>(s_.align_req);
        i64 bytes = (extent_ + 7) / 8;
        if ((pos_ + 7) / 8 > bytes) bytes = (pos_ + 7) / 8;
        if (padded_ > bytes) bytes = padded_;

        RecordLayout L;
        L.valid = true;
        L.empty = empty;
        L.user_aligned = user_aligned(s_);
        L.align = align_;
        L.size = align_up(bytes == 0 ? 1 : bytes, align_);
        L.nvsize = nvsize;
        L.nvalign = nvalign;
        L.dsize = pod ? L.size : (pos_ + 7) / 8;
        L.pod_for_layout = pod;
        L.base_offsets = std::move(base_off_);
        L.field_offsets = std::move(field_off_);
        L.field_bit_offsets = std::move(field_bit_off_);
        L.vbases = std::move(vbases_);
        L.vptr_offset = dynamic ? 0 : -1;
        L.own_vptr = dynamic && !primary_;
        L.primary = primary_;
        L.primary_is_virtual = primary_ && primary_virtual_;
        // The largest offset of an empty subobject — the bound every walk
        // of this record's empty subobjects prunes against (exactly the
        // components `walk_record` visits).
        i64 max_nv = empty ? 0 : -1;
        i64 max_all = -1;
        for (std::size_t k = 0; k < nb; ++k) {
            const BaseShape& b = s_.bases[k];
            if (b.is_virtual) continue;
            const i64 m = b.layout->max_empty_nv;
            if (m >= 0 && L.base_offsets[k] + m > max_nv)
                max_nv = L.base_offsets[k] + m;
        }
        for (std::size_t i = 0; i < nf; ++i) {
            if (s_.fields[i].bit_width >= 0) continue;
            const i64 m = type_max_empty(s_.fields[i].type, ti_, abi_);
            if (m >= 0 && L.field_offsets[i] + m > max_nv)
                max_nv = L.field_offsets[i] + m;
        }
        for (const VirtualBaseOffset& v : L.vbases) {
            const i64 m = v.layout->max_empty_nv;
            if (m >= 0 && v.offset + m > max_all) max_all = v.offset + m;
        }
        L.max_empty_nv = max_nv;
        L.max_empty = std::max(max_nv, max_all);
        return L;
    }

private:
    // ---- unions ([class.union]/1: every member at offset 0) -------------
    RecordLayout run_union() {
        const std::size_t nf = s_.fields.size();
        RecordLayout L;
        L.field_offsets.assign(nf, 0);
        L.field_bit_offsets.assign(nf, 0);
        i64 size = 0;
        i64 data = 0;
        i64 align = 1;
        i64 max_empty = -1;
        // Itanium 1.1 "empty class" (unions included — the definition does
        // not exclude them, and g++ and clang lay an empty union out as
        // one; re-review N4): no non-static data member other than an
        // EMPTY data member (a potentially-overlapping member of empty
        // class type) and no unnamed bit-field other than a zero-width one.
        // `std::is_empty` is false for every union ([meta.unary.prop]),
        // which is a different question.
        bool empty = true;
        for (const FieldShape& f : s_.fields) {
            i64 sz = 0;
            i64 a = 1;
            const bool empty_member =
                f.bit_width < 0 && f.no_unique_address
                && f.type.kind == TypeShape::Kind::Record && !f.type.is_array
                && f.type.record_layout && f.type.record_layout->empty;
            if (!(empty_member
                  || (f.bit_width == 0 && f.unnamed_bit_field)))
                empty = false;
            if (f.bit_width >= 0) {
                if (!bitfield_policy_implemented(ti_.bitfield_policy)) return {};
                const SizeAlign u = element_layout(ti_, abi_, f.type);
                if (u.size <= 0) return {};
                sz = (f.bit_width + 7) / 8;
                if (bitfield_raises_align(ti_.bitfield_policy, f) && !is_packed(f, s_.packed)) a = u.align;
            } else {
                const SizeAlign l = field_layout(ti_, abi_, f, s_.packed);
                if (l.size < 0) return {};
                sz = l.size;
                a = l.align;
                const i64 m = type_max_empty(f.type, ti_, abi_);
                if (m > max_empty) max_empty = m;
            }
            if (sz > size) size = sz;
            // An empty member occupies no data (it may overlap anything).
            if (!empty_member && sz > data) data = sz;
            if (a > align) align = a;
        }
        if (static_cast<i64>(s_.align_req) > align)
            align = static_cast<i64>(s_.align_req);
        L.valid = true;
        L.empty = empty;
        L.user_aligned = user_aligned(s_);
        L.align = align;
        L.size = align_up(size == 0 ? 1 : size, align);
        L.nvalign = align;
        const bool pod = itanium_pod_for_layout(s_, ti_, abi_);
        // A non-POD union lends its tail padding like a non-POD class: as
        // a base or a potentially-overlapping member it occupies only its
        // data — the largest member, unrounded (the class path's
        // `nv_extent`; review N-b) — not its rounded size.
        L.nvsize = pod ? L.size : std::max<i64>(data, 1);
        L.dsize = pod ? L.size : data;
        L.pod_for_layout = pod;
        // An empty union is an empty subobject itself, at its offset 0.
        if (empty && max_empty < 0) max_empty = 0;
        L.max_empty_nv = max_empty;
        L.max_empty = max_empty;
        return L;
    }

    // ---- Itanium 2.4 II.3: base subobject info and the primary base ------
    BaseInfo* compute_info(const RecordShape* shape, const RecordLayout* layout,
                           bool is_virtual) {
        if (!shape || !layout || !layout->valid) return nullptr;
        if (is_virtual) {
            auto it = vinfo_.find(shape);
            if (it != vinfo_.end()) return it->second;
        }
        pool_.push_back(std::make_unique<BaseInfo>());
        BaseInfo* info = pool_.back().get();
        info->shape = shape;
        info->layout = layout;
        info->is_virtual = is_virtual;
        if (is_virtual) {
            vinfo_.emplace(shape, info);
            vinfo_order_.push_back(info);
        }
        // Does this base have a primary virtual base it can claim?
        const RecordShape* pv = nullptr;
        BaseInfo* pvi = nullptr;
        if (has_vbases(*layout) && layout->primary_is_virtual) {
            pv = layout->primary;
            auto it = vinfo_.find(pv);
            if (it != vinfo_.end()) {
                pvi = it->second;
                if (pvi->derived) {
                    pv = nullptr;      // primary for another base already
                } else {
                    info->primary_vbase = pvi;
                    pvi->derived = info;
                }
            }
        }
        for (const BaseShape& b : shape->bases) {
            BaseInfo* bi = compute_info(b.record, b.layout, b.is_virtual);
            if (!bi) return nullptr;
            info->bases.push_back(bi);
        }
        if (pv && !pvi) {
            auto it = vinfo_.find(pv);
            if (it == vinfo_.end()) return nullptr;   // not a base: malformed
            info->primary_vbase = it->second;
            it->second->derived = info;
        }
        return info;
    }

    bool nearly_empty(const RecordShape& s, const RecordLayout& l) const {
        return s.is_dynamic && l.valid
               && l.nvsize == static_cast<i64>(
                      ti_.pointer_rep(AddressSpace::Data).size);
    }

    void identify_primary_bases(const RecordShape& s, const RecordLayout& l) {
        if (l.primary_is_virtual && l.primary) indirect_primary_.insert(l.primary);
        for (const BaseShape& b : s.bases) {
            if (b.record && b.layout && has_vbases(*b.layout))
                identify_primary_bases(*b.record, *b.layout);
        }
    }

    void select_primary_vbase(const RecordShape& s) {
        for (const BaseShape& b : s.bases) {
            if (!b.record || !b.layout) continue;
            if (b.is_virtual && nearly_empty(*b.record, *b.layout)) {
                if (!indirect_primary_.count(b.record)) {
                    primary_ = b.record;
                    primary_virtual_ = true;
                    return;
                }
                if (!first_nearly_empty_) first_nearly_empty_ = b.record;
            }
            if (has_vbases(*b.layout)) {
                select_primary_vbase(*b.record);
                if (primary_) return;
            }
        }
    }

    void determine_primary() {
        if (!s_.is_dynamic) return;
        for (const BaseShape& b : s_.bases) {
            if (has_vbases(*b.layout)) identify_primary_bases(*b.record, *b.layout);
        }
        for (std::size_t k = 0; k < s_.bases.size(); ++k) {
            const BaseShape& b = s_.bases[k];
            if (b.is_virtual || !b.record->is_dynamic) continue;
            primary_ = b.record;
            primary_virtual_ = false;
            primary_index_ = k;
            return;
        }
        if (!vinfo_.empty()) {
            select_primary_vbase(s_);
            if (primary_) return;
        }
        if (first_nearly_empty_) {
            primary_ = first_nearly_empty_;
            primary_virtual_ = true;
        }
    }

    // The largest offset an EMPTY component placed at offset 0 reaches:
    // a component is only ever probed at 0 or at/after dsize, so a
    // subobject recorded past this bound and before dsize is dead.
    void compute_probe0() {
        for (const BaseShape& b : s_.bases) {
            if (b.is_virtual) continue;
            if (b.layout->empty && b.layout->max_empty_nv > probe0_)
                probe0_ = b.layout->max_empty_nv;
        }
        for (const BaseInfo* v : vinfo_order_) {
            if (v->layout->empty && v->layout->max_empty_nv > probe0_)
                probe0_ = v->layout->max_empty_nv;
        }
        for (const FieldShape& f : s_.fields) {
            if (f.bit_width >= 0 || !f.no_unique_address || f.type.is_array
                || f.type.kind != TypeShape::Kind::Record || !f.type.record_layout
                || !f.type.record_layout->valid) continue;
            const RecordLayout& ml = *f.type.record_layout;
            if (ml.empty && ml.max_empty > probe0_) probe0_ = ml.max_empty;
        }
    }

    // ---- the [intro.object]/9 map --------------------------------------
    template <class F>
    bool walk_comp(const Comp& c, i64 at, i64 lo, i64 hi, F& emit) {
        if (c.record)
            return walk_record(*c.record, *c.layout, true, at, lo, hi, emit,
                               ti_, abi_);
        return walk_type(*c.type, at, lo, hi, emit, ti_, abi_);
    }

    bool can_place(const Comp& c, i64 at) {
        if (max_placed_ < at) return true;
        auto miss = [&](const RecordShape* k, i64 o) {
            return placed_.count(EmptyKey{k, o}) == 0;
        };
        return walk_comp(c, at, at, max_placed_, miss);
    }

    // `d_after`: dsize (bytes) once the component is placed.
    void record(const Comp& c, i64 at, i64 d_after) {
        auto add = [&](const RecordShape* k, i64 o) {
            placed_.insert(EmptyKey{k, o});
            if (o > max_placed_) max_placed_ = o;
            return true;
        };
        if (d_after <= probe0_ + 1) {
            walk_comp(c, at, at, kNoBound, add);
            return;
        }
        if (probe0_ >= at) walk_comp(c, at, at, probe0_, add);
        walk_comp(c, at, std::max(at, d_after), kNoBound, add);
    }

    void raise_align(i64 a) {
        if (a > align_) align_ = a;
    }

    // An EMPTY component (an empty base, or a `[[no_unique_address]]`
    // member of empty class type) takes no storage: offset 0, else — on a
    // same-type conflict — dsize rounded up, stepping by its alignment. It
    // still counts toward sizeof with its full size, and raises the
    // record's alignment only when that alignment is a user request
    // (`RecordLayout::user_aligned`; g++).
    i64 place_empty(const Comp& c, i64 full, i64 a, bool user_aligned) {
        i64 at = 0;
        while (!can_place(c, at)) {
            const i64 d = (pos_ + 7) / 8;
            at = (at == 0 && d != 0) ? align_up(d, a) : at + (a > 0 ? a : 1);
        }
        record(c, at, (pos_ + 7) / 8);
        if ((at + full) * 8 > extent_) extent_ = (at + full) * 8;
        if (user_aligned) raise_align(a);
        return at;
    }

    // A non-empty component starts at dsize rounded up to its alignment and
    // steps by it past a same-type empty-subobject conflict; it advances
    // dsize by `data` (its nvsize / max(dsize, nvsize) when its tail
    // padding is reusable, its full size otherwise).
    i64 place_data(const Comp& c, i64 data, i64 full, i64 a) {
        i64 at = align_up(pos_, a * 8) / 8;
        while (!can_place(c, at)) at += a;
        record(c, at, at + data);
        pos_ = (at + data) * 8;
        if (pos_ > extent_) extent_ = pos_;
        if (at + full > padded_) padded_ = at + full;
        raise_align(a);
        return at;
    }

    i64 layout_base(const BaseInfo* info) {
        const RecordLayout& bl = *info->layout;
        const Comp c{info->shape, info->layout, nullptr};
        // [intro.object]/8 — an empty base subobject occupies no storage
        // of its own (the empty-base optimisation).
        if (bl.empty) return place_empty(c, bl.size, bl.nvalign, bl.user_aligned);
        return place_data(c, bl.nvsize, bl.nvsize, bl.nvalign);
    }

    bool set_vbase(const RecordShape* rec, const RecordLayout* lay, i64 off) {
        if (vbase_offset(rec) >= 0) return false;
        vbases_.push_back(VirtualBaseOffset{rec, lay, off});
        return true;
    }

    i64 vbase_offset(const RecordShape* rec) const {
        for (const VirtualBaseOffset& v : vbases_)
            if (v.record == rec) return v.offset;
        return -1;
    }

    // A base placed at `off` carries the virtual base it claimed as its
    // primary to the same offset, and so do its non-virtual bases.
    bool add_primary_vbase_offsets(const BaseInfo* info, i64 off) {
        if (!has_vbases(*info->layout)) return true;
        if (info->primary_vbase && info->primary_vbase->derived == info) {
            if (!set_vbase(info->primary_vbase->shape,
                           info->primary_vbase->layout, off))
                return false;
            if (!add_primary_vbase_offsets(info->primary_vbase, off))
                return false;
        }
        for (std::size_t j = 0; j < info->bases.size(); ++j) {
            const BaseInfo* b = info->bases[j];
            if (b->is_virtual) continue;
            if (j >= info->layout->base_offsets.size()) return false;
            if (!add_primary_vbase_offsets(b, off + info->layout->base_offsets[j]))
                return false;
        }
        return true;
    }

    bool layout_virtual_base(const BaseInfo* info) {
        const i64 off = layout_base(info);
        if (!set_vbase(info->shape, info->layout, off)) return false;
        return add_primary_vbase_offsets(info, off);
    }

    bool layout_nonvirtual_base(std::size_t k) {
        const i64 off = layout_base(nv_info_[k]);
        base_off_[k] = off;
        return add_primary_vbase_offsets(nv_info_[k], off);
    }

    bool layout_nonvirtual_bases() {
        if (primary_) {
            if (primary_virtual_) {
                // The class's own primary virtual base is taken from any
                // base that claimed it, and goes first.
                auto it = vinfo_.find(primary_);
                if (it == vinfo_.end()) return false;
                it->second->derived = nullptr;
                indirect_primary_.insert(primary_);
                visited_.insert(primary_);
                if (!layout_virtual_base(it->second)) return false;
            } else if (!layout_nonvirtual_base(primary_index_)) {
                return false;
            }
        } else if (s_.is_dynamic) {
            // No primary base shares a vptr: the class's own, a data
            // pointer of the target, at offset 0.
            const ScalarRep vp = ti_.pointer_rep(AddressSpace::Data);
            pos_ = static_cast<i64>(vp.size) * 8;
            extent_ = pos_;
            if (!s_.packed) raise_align(vp.align);
        }
        for (std::size_t k = 0; k < s_.bases.size(); ++k) {
            if (s_.bases[k].is_virtual) continue;
            if (primary_ && !primary_virtual_ && k == primary_index_) continue;
            if (!layout_nonvirtual_base(k)) return false;
        }
        return true;
    }

    bool layout_fields() {
        for (std::size_t i = 0; i < s_.fields.size(); ++i) {
            const FieldShape& f = s_.fields[i];
            if (f.bit_width >= 0) {
                // [class.bit] / SysV: a bit-field packs at the next bit
                // unless it would cross a boundary of its declared type's
                // size from an offset aligned to that type; width 0 closes
                // the unit. Whether it raises the record's alignment is the
                // policy's (`bitfield_raises_align`): under SysV an unnamed
                // one pads without, under AAPCS64 every one does.
                // A description naming a policy this engine does not
                // implement gets no layout, never another policy's answer.
                if (!bitfield_policy_implemented(ti_.bitfield_policy)) return false;
                const SizeAlign u = element_layout(ti_, abi_, f.type);
                if (u.size <= 0 || f.type.is_array) return false;
                const i64 unit = u.size * 8;
                const bool packed = is_packed(f, s_.packed) && f.bit_width != 0;
                const i64 falign = packed ? 1 : u.align * 8;
                const i64 w = f.bit_width;
                if (w == 0 || (!packed && (pos_ % falign) + w > unit))
                    pos_ = align_up(pos_, falign);
                field_bit_off_[i] = pos_;
                field_off_[i] = pos_ / 8;
                pos_ += w;
                if (pos_ > extent_) extent_ = pos_;
                if (bitfield_raises_align(ti_.bitfield_policy, f) && !packed) raise_align(u.align);
                continue;
            }
            const SizeAlign l = field_layout(ti_, abi_, f, s_.packed);
            if (l.size < 0) return false;
            const Comp c{nullptr, nullptr, &f.type};
            i64 at = -1;
            // [[no_unique_address]] on a member of class type makes it a
            // potentially-overlapping subobject: an EMPTY one takes no
            // storage, like an empty base; a non-empty one occupies only
            // max(dsize, nvsize), so a non-POD member lends its tail
            // padding to the next member (a POD's dsize is its full size).
            if (f.no_unique_address && !f.type.is_array
                && f.type.kind == TypeShape::Kind::Record) {
                const RecordLayout& ml = *f.type.record_layout;
                if (ml.empty)
                    at = place_empty(c, l.size, l.align, ml.user_aligned || f.align_req > 0);
                else
                    at = place_data(c, std::max(ml.dsize, ml.nvsize), l.size,
                                    l.align);
            } else {
                at = place_data(c, l.size, l.size, l.align);
            }
            field_off_[i] = at;
            field_bit_off_[i] = at * 8;
        }
        return true;
    }

    // The virtual bases after the non-virtual part, once each, in
    // inheritance-graph preorder; an indirect primary base is placed by
    // the subobject that claimed it (`add_primary_vbase_offsets`).
    bool layout_virtual_bases(const RecordShape& s, const RecordLayout* l,
                              bool most_derived) {
        const RecordShape* prim = most_derived ? primary_ : l->primary;
        const bool prim_virtual =
            most_derived ? primary_virtual_ : l->primary_is_virtual;
        for (const BaseShape& b : s.bases) {
            if (b.is_virtual && (prim != b.record || !prim_virtual)
                && !indirect_primary_.count(b.record)
                && visited_.insert(b.record).second) {
                auto it = vinfo_.find(b.record);
                if (it == vinfo_.end() || !layout_virtual_base(it->second))
                    return false;
            }
            if (!has_vbases(*b.layout)) continue;
            if (!layout_virtual_bases(*b.record, b.layout, false)) return false;
        }
        return true;
    }

    const TargetInfo& ti_;
    const CXXABI& abi_;
    const RecordShape& s_;

    // Itanium 2.4 extents: `pos_` is dsize (in BITS — bit-fields pack),
    // where the next member starts; `extent_` (bits) also covers empty
    // subobjects and is what nvsize reads; `padded_` (bytes) is the end of
    // every member's FULL size, which only the final sizeof sees (a
    // `[[no_unique_address]]` member lends its tail padding to the next
    // member, never to the class's own size).
    i64 pos_ = 0;
    i64 extent_ = 0;
    i64 padded_ = 0;
    i64 align_ = 1;
    std::vector<i64> base_off_;
    std::vector<i64> field_off_;
    std::vector<i64> field_bit_off_;
    std::vector<VirtualBaseOffset> vbases_;

    std::vector<std::unique_ptr<BaseInfo>> pool_;
    std::unordered_map<const RecordShape*, BaseInfo*> vinfo_;
    std::vector<BaseInfo*> vinfo_order_;
    std::vector<BaseInfo*> nv_info_;
    std::unordered_set<const RecordShape*> indirect_primary_;
    std::unordered_set<const RecordShape*> visited_;
    const RecordShape* primary_ = nullptr;
    bool primary_virtual_ = false;
    std::size_t primary_index_ = 0;
    const RecordShape* first_nearly_empty_ = nullptr;

    // [intro.object]/9: two subobjects of the same type never share an
    // address. Only EMPTY-record subobjects can collide (everything else
    // occupies its own bytes), so the map holds exactly those, keyed by
    // (record, offset), bounded like clang's EmptySubobjectMap: a probe
    // checks only the subobjects at or below `max_placed_`, and a
    // subobject that can never be hit again is never recorded.
    std::unordered_set<EmptyKey, EmptyKeyHash> placed_;
    i64 max_placed_ = -1;
    i64 probe0_ = -1;
};

}  // namespace

RecordLayout ItaniumCXXABI::layout(const RecordShape& shape) const {
    Builder b(info_, *this, shape);
    return b.run();
}

ScalarRep ItaniumCXXABI::member_pointer_rep(MemberKind kind) const {
    // Itanium 2.3: a pointer to data member is a `ptrdiff_t` (the offset,
    // -1 for null); a pointer to member function is `{ptr, adj}`, two
    // `ptrdiff_t`-sized fields — the same size whichever of the two
    // documented encodings (x86's virtual flag in `ptr`, 32-bit ARM's in
    // `adj`) a description uses.
    const ScalarRep p = info_.int_rep(info_.ptrdiff_type);
    if (kind == MemberKind::Data) return p;
    return ScalarRep{static_cast<std::uint16_t>(2 * p.width_bits),
                     static_cast<std::uint16_t>(2 * p.size), p.align};
}

namespace {
// One `ptrdiff_t`-sized word of a member pointer, in the target's byte
// order (two's complement, truncated to the word).
void put_word(const TargetInfo& ti, std::uint8_t* out, std::uint16_t size,
              std::uint64_t v) {
    const bool big = ti.endian == Endian::Big;
    for (std::uint16_t i = 0; i < size; ++i)
        out[big ? size - 1 - i : i] =
            static_cast<std::uint8_t>(i < 8 ? (v >> (8 * i)) & 0xff : 0);
}
// Does `v` fit a word of `size` bytes — as a signed value (an offset, an
// adjustment) or an unsigned one (an address)? A value that does not is
// refused, never truncated into another member's or function's encoding.
bool fits_signed(std::int64_t v, std::uint16_t size) {
    if (size >= 8) return true;
    const std::int64_t lim = std::int64_t{1} << (8 * size - 1);
    return v >= -lim && v < lim;
}
bool fits_unsigned(std::uint64_t v, std::uint16_t size) {
    return size >= 8 || v < (std::uint64_t{1} << (8 * size));
}
// The word, sign-extended to 64 bits (no target has a wider `ptrdiff_t`).
std::int64_t get_word(const TargetInfo& ti, const std::uint8_t* in,
                      std::uint16_t size) {
    const bool big = ti.endian == Endian::Big;
    std::uint64_t v = 0;
    for (std::uint16_t i = 0; i < size && i < 8; ++i)
        v |= static_cast<std::uint64_t>(in[big ? size - 1 - i : i]) << (8 * i);
    if (size > 0 && size < 8 && ((v >> (8 * size - 1)) & 1))
        v |= ~std::uint64_t{0} << (8 * size);
    return static_cast<std::int64_t>(v);
}
}  // namespace

// Itanium 2.3. A pointer to data member is the member's offset, −1 for
// null. A pointer to member function is `{ptr, adj}`: `ptr` the
// function's address (0: null — the null pointer's `adj` is written 0 and
// ignored on decode), or for a VIRTUAL function 1 + the byte offset of
// its slot in the vtable — the generic variant (`ItaniumVariant::
// VirtualBit::InPtr`), whose code addresses are even. The ARM variant
// (`InAdj`, AArch64 — #2300 T6 S5): `ptr` the plain slot offset or the
// function's address, `adj` twice the adjustment, plus 1 for the virtual
// form; null is `ptr` 0 with an even `adj`. Otherwise `adj` is the
// `this` adjustment in bytes. A value no word holds is
// refused, never truncated. A data offset of exactly -1 (a member pointer
// cast down to a base whose offset is one past the member's) encodes as
// null: the ABI's own collision, kept as the hardware has it.
bool ItaniumCXXABI::encode_member_pointer(MemberKind kind, const MemberPointer& v,
                                          std::uint8_t* out) const {
    const std::uint16_t w = info_.int_rep(info_.ptrdiff_type).size;
    using F = MemberPointer::Form;
    if (kind == MemberKind::Data) {
        if (v.form == F::Null) {
            put_word(info_, out, w, ~std::uint64_t{0});
            return true;
        }
        if (v.form != F::Data || !fits_signed(v.offset, w))
            return false;
        put_word(info_, out, w, static_cast<std::uint64_t>(v.offset));
        return true;
    }
    switch (v.form) {
        case F::Null:
            put_word(info_, out, w, 0);
            put_word(info_, out + w, w, 0);
            return true;
        default:
            break;
    }
    if (variant_.member_function_virtual_bit == ItaniumVariant::VirtualBit::InAdj) {
        // `adj` doubled, its low bit the form; the doubled value must fit.
        const std::int64_t lim = static_cast<std::int64_t>((std::uint64_t{1} << (8 * w - 2)) - 1);
        if (v.adjustment > lim || v.adjustment < -lim - 1) return false;
        const std::uint64_t adj2 = static_cast<std::uint64_t>(v.adjustment) * 2;
        if (v.form == F::Function) {
            if (v.code == 0 || !fits_unsigned(v.code, w)) return false;
            put_word(info_, out, w, v.code);
            put_word(info_, out + w, w, adj2);
            return true;
        }
        if (v.form == F::Virtual) {
            if (v.vtable_offset < 0 || !fits_signed(v.vtable_offset, w)) return false;
            put_word(info_, out, w, static_cast<std::uint64_t>(v.vtable_offset));
            put_word(info_, out + w, w, adj2 | 1);
            return true;
        }
        return false;
    }
    switch (v.form) {
        case F::Function:
            // A code address is never 0 (the null page) and is even (every
            // function's allocation is 16-aligned), so it can be mistaken
            // neither for null nor for the virtual form.
            if (v.code == 0 || (v.code & 1) != 0 || !fits_unsigned(v.code, w)
                || !fits_signed(v.adjustment, w))
                return false;
            put_word(info_, out, w, v.code);
            put_word(info_, out + w, w, static_cast<std::uint64_t>(v.adjustment));
            return true;
        case F::Virtual: {
            // #2300 T7d-1 — `ptr` is 1 + the slot's offset from the vtable's
            // address point (`vtable_layout`: a multiple of the entry size,
            // so the low bit is free to mark the form).
            if (v.vtable_offset < 0 || !fits_signed(v.vtable_offset, w)) return false;
            const std::uint64_t ptr = 1 + static_cast<std::uint64_t>(v.vtable_offset);
            if ((ptr & 1) == 0 || !fits_unsigned(ptr, w)
                || !fits_signed(v.adjustment, w))
                return false;
            put_word(info_, out, w, ptr);
            put_word(info_, out + w, w, static_cast<std::uint64_t>(v.adjustment));
            return true;
        }
        case F::Data:
            return false;
    }
    return false;
}

bool ItaniumCXXABI::decode_member_pointer(MemberKind kind, const std::uint8_t* in,
                                          MemberPointer& out) const {
    const std::uint16_t w = info_.int_rep(info_.ptrdiff_type).size;
    out = MemberPointer{};
    if (kind == MemberKind::Data) {
        const std::int64_t off = get_word(info_, in, w);
        if (off == -1) return true;   // the null data member pointer
        out.form = MemberPointer::Form::Data;
        out.offset = off;
        return true;
    }
    std::uint64_t ptr = static_cast<std::uint64_t>(get_word(info_, in, w));
    if (w < 8) ptr &= (std::uint64_t{1} << (8 * w)) - 1;   // an address
    if (variant_.member_function_virtual_bit == ItaniumVariant::VirtualBit::InAdj) {
        const std::int64_t adj = get_word(info_, in + w, w);
        if ((adj & 1) == 0 && ptr == 0) return true;   // null
        out.adjustment = adj >> 1;   // arithmetic: the doubled adjustment's sign
        if (adj & 1) {
            const std::uint64_t max_off = (std::uint64_t{1} << (8 * w - 1)) - 1;
            if (ptr > max_off) return false;
            out.form = MemberPointer::Form::Virtual;
            out.vtable_offset = static_cast<std::int64_t>(ptr);
            return true;
        }
        out.form = MemberPointer::Form::Function;
        out.code = ptr;
        return true;
    }
    if (ptr == 0) return true;   // null, whatever `adj` holds
    out.adjustment = get_word(info_, in + w, w);
    if (ptr & 1) {
        // #2300 T7d-1 review r1 S1 — a vtable offset is a non-negative
        // `ptrdiff_t` of the target: `ptr - 1` above its maximum names no
        // slot of any vtable (forged bytes), never a wrapped small one.
        const std::uint64_t max_off = (std::uint64_t{1} << (8 * w - 1)) - 1;
        if (ptr - 1 > max_off) return false;
        out.form = MemberPointer::Form::Virtual;
        out.vtable_offset = static_cast<std::int64_t>(ptr - 1);
        return true;
    }
    out.form = MemberPointer::Form::Function;
    out.code = ptr;
    return true;
}

bool ItaniumCXXABI::member_pointer_null_is_zero(MemberKind kind) const {
    return kind == MemberKind::Function;
}

// #2300 T7c-2d — Itanium C++ ABI §2.7 "Array Operator new Cookies".
CXXABI::ArrayCookie ItaniumCXXABI::array_cookie(const ArrayCookieFacts& facts) const {
    ArrayCookie c;
    if (!facts.needs_dtor && !facts.sized_dealloc) return c;
    const std::uint64_t sz = info_.int_rep(info_.size_type).size;
    c.size = facts.elem_align > sz ? facts.elem_align : sz;
    c.count_offset = c.size - sz;
    return c;
}

}  // namespace target
