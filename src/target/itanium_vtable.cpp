#include "target/cxx_abi.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

// #2300 T7d-1 — the Itanium vtable group (C++ ABI 2.5;
// docs/design/interp-byte-heap.md §3 T7d-1). Where the text leaves a
// choice, clang's ItaniumVTableBuilder decides, as for the record layout.
//
// The class's SUBOBJECT GRAPH is built first: one node per dynamic base
// subobject at its offset in the complete object (a virtual base is one
// node, shared by every path that reaches it; its offset is the complete
// layout's). Then:
//
//   * the function slots of a class's primary vtable (2.5.2): its primary
//     base's slots, then, in declaration order, new slots for each virtual
//     function it declares unless it overrides a function of the NEAREST
//     class of the primary chain that declares one without a return
//     adjustment (it then names that function's slot — `method_offsets`,
//     what `&C::f` encodes) — two for a destructor (complete, deleting);
//   * each slot's FINAL OVERRIDER for one subobject X ([class.virtual]/2):
//     among the classes on a path from the complete object down to X, the
//     overriders not dominated by an overrider in a more derived subobject
//     — exactly one, or the class has no final overrider for it (the
//     thunk adjustments to it are T7d-2's, with their consumer);
//   * the group: the primary vtable, the secondary vtables of the
//     non-virtual bases in preorder (a non-virtual primary base shares its
//     derived class's vtable), then those of the virtual bases in
//     inheritance-graph order, a virtual base that is some subobject's
//     primary sharing that subobject's vtable.
//
// Every number is the target's: a component is a pointer of the target
// (`TargetInfo::pointer_rep`), never 8 bytes.
namespace target {

namespace {

using i64 = std::int64_t;

struct GraphNode {
    const RecordShape* shape = nullptr;
    const RecordLayout* layout = nullptr;
    const VirtualSet* set = nullptr;
    i64 offset = 0;
    bool is_vbase = false;
    // A virtual base, or a subobject of one: its offset from another
    // subobject is not a constant of the class (T7d-3's vcall offsets).
    bool in_vbase = false;
    std::vector<std::size_t> children;
    std::vector<bool> child_virtual;
};

struct Slot {
    VTableEntry::Kind kind = VTableEntry::Kind::Function;
    VirtualFunctionRef fn;
};

class VTableBuilder {
public:
    VTableBuilder(const RecordShape& shape, const RecordLayout& layout,
                  const VirtualSet& set)
        : root_layout_(layout) {
        GraphNode root;
        root.shape = &shape;
        root.layout = &layout;
        root.set = &set;
        nodes_.push_back(root);
        expand(0);
        if (ok_) close_reach();
    }

    bool ok() const { return ok_; }

    VTableLayout build(i64 entry) {
        VTableLayout out;
        if (!ok_) return out;
        cur_ = 0;
        entry_ = entry;
        emit(0, false, out);
        secondaries(0, false, out);
        std::vector<bool> seen(nodes_.size(), false);
        virtual_bases(0, seen, out);
        if (!ok_) return VTableLayout{};
        // The slot each function the class declares names, from the
        // primary vtable's address point.
        for (std::int64_t k : method_slot_[nodes_[0].set])
            out.method_offsets.push_back(k * entry_);
        out.valid = true;
        out.size = cur_;
        out.entry_size = entry_;
        return out;
    }

private:
    const RecordLayout& root_layout_;
    std::vector<GraphNode> nodes_;
    bool ok_ = true;
    // reach_[a][b]: b is a (non-strict) subobject of a.
    std::vector<std::vector<bool>> reach_;
    std::unordered_map<const VirtualSet*, std::vector<Slot>> slots_;
    std::unordered_map<const VirtualSet*, std::vector<std::int64_t>> method_slot_;
    i64 cur_ = 0;
    i64 entry_ = 0;

    std::size_t vbase_node(const RecordShape* r) {
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].is_vbase && nodes_[i].shape == r) return i;
        return static_cast<std::size_t>(-1);
    }

    void expand(std::size_t n) {
        const RecordShape* shape = nodes_[n].shape;
        const RecordLayout* layout = nodes_[n].layout;
        const VirtualSet* set = nodes_[n].set;
        const i64 base_off = nodes_[n].offset;
        if (!shape || !layout || !layout->valid || !set) { ok_ = false; return; }
        for (std::size_t i = 0; ok_ && i < shape->bases.size(); ++i) {
            const BaseShape& b = shape->bases[i];
            if (!b.record || !b.layout || !b.layout->valid) { ok_ = false; return; }
            const VirtualSet* bs = i < set->bases.size() ? set->bases[i] : nullptr;
            if (!bs) {
                // A base that is not dynamic holds no vptr and no
                // dynamic base (either would make it dynamic).
                if (b.layout->vptr_offset >= 0) ok_ = false;
                continue;
            }
            std::size_t c = 0;
            if (b.is_virtual) {
                c = vbase_node(b.record);
                if (c == static_cast<std::size_t>(-1)) {
                    i64 off = -1;
                    for (const VirtualBaseOffset& v : root_layout_.vbases)
                        if (v.record == b.record) off = v.offset;
                    if (off < 0) { ok_ = false; return; }
                    GraphNode g;
                    g.shape = b.record;
                    g.layout = b.layout;
                    g.set = bs;
                    g.offset = off;
                    g.is_vbase = true;
                    g.in_vbase = true;
                    nodes_.push_back(g);
                    c = nodes_.size() - 1;
                    expand(c);
                }
            } else {
                if (i >= layout->base_offsets.size() || layout->base_offsets[i] < 0) {
                    ok_ = false;
                    return;
                }
                GraphNode g;
                g.shape = b.record;
                g.layout = b.layout;
                g.set = bs;
                g.offset = base_off + layout->base_offsets[i];
                g.in_vbase = nodes_[n].in_vbase;
                nodes_.push_back(g);
                c = nodes_.size() - 1;
                expand(c);
            }
            nodes_[n].children.push_back(c);
            nodes_[n].child_virtual.push_back(b.is_virtual);
        }
    }

    void mark(std::size_t n, std::vector<bool>& out) {
        if (out[n]) return;
        out[n] = true;
        for (std::size_t c : nodes_[n].children) mark(c, out);
    }

    void close_reach() {
        const std::size_t n = nodes_.size();
        reach_.assign(n, std::vector<bool>(n, false));
        for (std::size_t a = 0; a < n; ++a) mark(a, reach_[a]);
    }

    // The node of a class (any one: a class's slots do not depend on the
    // subobject), by its record.
    std::size_t node_of(const RecordShape* r) const {
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].shape == r) return i;
        return static_cast<std::size_t>(-1);
    }

    static const VirtualFunctionShape& fshape(const VirtualFunctionRef& r) {
        return r.set->functions[r.index];
    }

    // Does `g` override `f` (or is it `f`)? `adj`: with a return adjustment.
    static bool overrides(const VirtualFunctionRef& g, const VirtualFunctionRef& f,
                          bool& adj) {
        adj = false;
        if (g == f) return true;
        for (const VirtualFunctionShape::Overridden& o : fshape(g).overrides) {
            if (o.function == f) {
                adj = o.return_adjustment;
                return true;
            }
        }
        return false;
    }

    // The primary node of node `n`'s class (-1: none).
    std::size_t primary_of(std::size_t n) {
        const RecordLayout* layout = nodes_[n].layout;
        if (!layout->primary) return static_cast<std::size_t>(-1);
        const std::size_t p = node_of(layout->primary);
        if (p == static_cast<std::size_t>(-1)) ok_ = false;
        return p;
    }

    // The function slots of the primary vtable of the class of node `n`,
    // and (`method_slot_`, parallel to its set's functions) the slot each
    // function it declares NAMES — what `&C::f` encodes. Itanium 2.5.2, as
    // clang's ItaniumVTableBuilder (`FindNearestOverriddenMethod`): a
    // declared function takes the slot of the function it overrides in the
    // NEAREST class of the primary chain that declares one, when that
    // override needs no return adjustment; otherwise (no such function, or
    // a covariant return that moves the pointer) new slots of its own —
    // two for a destructor (complete, deleting).
    const std::vector<Slot>& slots(std::size_t n) {
        const VirtualSet* set = nodes_[n].set;
        auto it = slots_.find(set);
        if (it != slots_.end()) return it->second;
        std::vector<Slot> out;
        const std::size_t p = primary_of(n);
        if (p != static_cast<std::size_t>(-1)) out = slots(p);
        std::vector<std::int64_t> mine;
        for (std::size_t i = 0; i < set->functions.size(); ++i) {
            VirtualFunctionRef g;
            g.set = set;
            g.index = static_cast<std::uint32_t>(i);
            std::int64_t reused = -1;
            bool found = false;
            for (std::size_t q = p; !found && q != static_cast<std::size_t>(-1);
                 q = primary_of(q)) {
                const VirtualSet* qs = nodes_[q].set;
                (void)slots(q);   // fills method_slot_[qs]
                const std::vector<std::int64_t>& qm = method_slot_[qs];
                for (std::size_t j = 0; j < qs->functions.size(); ++j) {
                    VirtualFunctionRef h;
                    h.set = qs;
                    h.index = static_cast<std::uint32_t>(j);
                    bool adj = false;
                    if (!overrides(g, h, adj)) continue;
                    found = true;
                    if (!adj && j < qm.size()) reused = qm[j];
                    break;
                }
            }
            if (reused >= 0) {
                mine.push_back(reused);
                continue;
            }
            mine.push_back(static_cast<std::int64_t>(out.size()));
            if (set->functions[i].is_destructor) {
                Slot c;
                c.kind = VTableEntry::Kind::CompleteDtor;
                c.fn = g;
                out.push_back(c);
                c.kind = VTableEntry::Kind::DeletingDtor;
                out.push_back(c);
            } else {
                Slot f;
                f.fn = g;
                out.push_back(f);
            }
        }
        method_slot_[set] = mine;
        return slots_[set] = out;
    }

    VTableEntry final_overrider(const Slot& s, std::size_t x) {
        VTableEntry e;
        e.kind = s.kind;
        e.slot = s.fn;
        struct Cand {
            std::size_t node;
            VirtualFunctionRef fn;
        };
        // The subobject Y of the class that declares the slot's function,
        // under X (on X's primary chain, at X's offset, when there).
        std::size_t y = static_cast<std::size_t>(-1);
        for (std::size_t n = 0; n < nodes_.size(); ++n) {
            if (!reach_[x][n] || nodes_[n].set != s.fn.set) continue;
            if (y == static_cast<std::size_t>(-1)
                || (nodes_[n].offset == nodes_[x].offset
                    && nodes_[y].offset != nodes_[x].offset))
                y = n;
        }
        if (y == static_cast<std::size_t>(-1)) return e;
        // The candidates: the classes on a path from the complete object
        // down to Y (X's ancestors, X, and the subobjects between X and Y).
        std::vector<Cand> cands;
        for (std::size_t n = 0; n < nodes_.size(); ++n) {
            if (!reach_[n][y]) continue;
            const VirtualSet* set = nodes_[n].set;
            for (std::size_t i = 0; i < set->functions.size(); ++i) {
                VirtualFunctionRef g;
                g.set = set;
                g.index = static_cast<std::uint32_t>(i);
                bool adj = false;
                if (overrides(g, s.fn, adj)) {
                    Cand c;
                    c.node = n;
                    c.fn = g;
                    cands.push_back(c);
                    break;
                }
            }
        }
        std::vector<Cand> fin;
        for (std::size_t i = 0; i < cands.size(); ++i) {
            bool dominated = false;
            for (std::size_t j = 0; j < cands.size() && !dominated; ++j)
                if (j != i && cands[j].node != cands[i].node
                    && reach_[cands[j].node][cands[i].node])
                    dominated = true;
            if (!dominated) fin.push_back(cands[i]);
        }
        if (fin.size() != 1) return e;   // no unique final overrider
        e.overrider = fin[0].fn;
        // #2300 T7d-2b — the thunk. `this` arrives as the address of the
        // vtable's subobject X; the overrider expects its own class's
        // subobject. Constant unless either side lies in a virtual base.
        const std::size_t z = fin[0].node;
        e.this_adjustment = nodes_[z].offset - nodes_[x].offset;
        e.this_adjustment_virtual = e.this_adjustment != 0
            && (nodes_[z].in_vbase || nodes_[x].in_vbase);
        // The covariant return: from the overrider's return class to the
        // slot's (the overrider lists the slot's function among those it
        // overrides, with the offset the caller computed).
        if (!(e.overrider == e.slot)) {
            for (const VirtualFunctionShape::Overridden& o : fshape(e.overrider).overrides) {
                if (!(o.function == e.slot) || !o.return_adjustment) continue;
                e.return_adjustment = o.return_offset;
                e.return_adjustment_virtual = o.return_virtual;
                break;
            }
        }
        return e;
    }

    void emit(std::size_t x, bool in_vbase, VTableLayout& out) {
        VTable t;
        t.record = nodes_[x].shape;
        t.offset = nodes_[x].offset;
        t.in_virtual_base = in_vbase;
        // offset-to-top and the RTTI pointer precede the address point.
        t.address_point = cur_ + 2 * entry_;
        const std::vector<Slot> ss = slots(x);
        for (const Slot& s : ss) t.functions.push_back(final_overrider(s, x));
        cur_ = t.address_point + static_cast<i64>(t.functions.size()) * entry_;
        out.vtables.push_back(t);
    }

    void secondaries(std::size_t n, bool in_vbase, VTableLayout& out) {
        const RecordLayout* layout = nodes_[n].layout;
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            if (nodes_[n].child_virtual[k]) continue;
            const std::size_t c = nodes_[n].children[k];
            const bool primary = nodes_[c].shape == layout->primary
                                 && !layout->primary_is_virtual;
            if (!primary) emit(c, in_vbase, out);
            secondaries(c, in_vbase, out);
        }
    }

    // A virtual base that is the primary base of a subobject placed at
    // its own offset shares that subobject's vtable.
    bool primary_virtual(std::size_t v) const {
        for (const GraphNode& g : nodes_)
            if (g.layout->primary == nodes_[v].shape && g.layout->primary_is_virtual
                && g.offset == nodes_[v].offset)
                return true;
        return false;
    }

    void virtual_bases(std::size_t n, std::vector<bool>& seen, VTableLayout& out) {
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            const std::size_t c = nodes_[n].children[k];
            if (nodes_[n].child_virtual[k] && !seen[c]) {
                seen[c] = true;
                if (!primary_virtual(c)) {
                    emit(c, true, out);
                    secondaries(c, true, out);
                }
            }
            virtual_bases(c, seen, out);
        }
    }
};

}  // namespace

TypeInfoModel ItaniumCXXABI::type_info_model() const {
    // Itanium 2.9.4: `class type_info { vptr; const char* __name; }` — two
    // data pointers of the target, aligned as one.
    TypeInfoModel m;
    const ScalarRep p = info_.pointer_rep(AddressSpace::Data);
    if (p.size <= 0 || p.align <= 0) return m;
    m.vptr_offset = 0;
    m.name_offset = p.size;
    m.size = 2 * p.size;
    m.align = p.align;
    m.valid = true;
    return m;
}

VTableLayout ItaniumCXXABI::vtable_layout(const RecordShape& shape,
                                          const RecordLayout& layout,
                                          const VirtualSet& virtuals) const {
    if (!layout.valid || layout.vptr_offset < 0) return VTableLayout{};
    // Every component of a vtable (offset-to-top, the RTTI pointer, a
    // function pointer) is one pointer of the target; an ABI variant
    // where they differ is not described.
    const i64 entry = info_.pointer_rep(AddressSpace::Code).size;
    if (entry <= 0 || entry != info_.pointer_rep(AddressSpace::Data).size
        || entry != info_.int_rep(info_.ptrdiff_type).size)
        return VTableLayout{};
    VTableBuilder b(shape, layout, virtuals);
    if (!b.ok()) return VTableLayout{};
    return b.build(entry);
}

}  // namespace target
