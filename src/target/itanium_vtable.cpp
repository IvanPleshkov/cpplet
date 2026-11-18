#include "target/cxx_abi.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

// #2300 T7d-1 — the Itanium vtable group (C++ ABI 2.5;
// docs/design/interp-byte-heap.md §3 T7d-1). Where the text leaves a
// choice, clang's ItaniumVTableBuilder decides, as for the record layout.
//
// The class's SUBOBJECT GRAPH is built first: one node per dynamic base
// subobject at its offset in the complete object, and one per virtual
// base of any kind (a virtual base is one node, shared by every path that
// reaches it; its offset is the complete layout's). Then:
//
//   * the function slots of a class's primary vtable (2.5.2): its primary
//     base's slots, then, in declaration order, new slots for each virtual
//     function it declares unless it overrides a function of the NEAREST
//     class of the primary chain that declares one without a return
//     adjustment (it then names that function's slot — `method_offsets`,
//     what `&C::f` encodes) — two for a destructor (complete, deleting);
//   * each slot's FINAL OVERRIDER for one subobject X ([class.virtual]/2):
//     among the classes on a path from the most-derived object down to X,
//     the overriders not dominated by an overrider in a more derived
//     subobject — exactly one, or the class has no final overrider for it;
//   * the group: the primary vtable, the secondary vtables of the
//     non-virtual bases in preorder (a non-virtual primary base shares its
//     derived class's vtable), then those of the virtual bases in
//     inheritance-graph order, a virtual base that is some subobject's
//     primary sharing that subobject's vtable.
//
// #2300 T7d-3 — the vcall- and vbase-offset components in front of each
// address point (2.5.2, clang's `VCallAndVBaseOffsetBuilder`), the virtual
// `this` thunks that read a vcall offset, and the CONSTRUCTION groups of
// 2.6.2: the same builder with a base subobject B of the complete class C
// as the MOST-DERIVED node (its overriders, offsets to top from it) over
// C's graph (C's offsets for the virtual bases and the vcall offsets).
//
// Every number is the target's: a component is a pointer of the target
// (`TargetInfo::pointer_rep`), never 8 bytes.
namespace target {

namespace {

using i64 = std::int64_t;
constexpr std::size_t kNone = static_cast<std::size_t>(-1);

struct GraphNode {
    const RecordShape* shape = nullptr;
    const RecordLayout* layout = nullptr;
    // Null for a virtual base that is not dynamic (no vptr, no functions:
    // only its vbase offset is laid out).
    const VirtualSet* set = nullptr;
    i64 offset = 0;
    bool is_vbase = false;
    // A virtual base, or a subobject of one.
    bool in_vbase = false;
    // The node whose NON-VIRTUAL base this one is (kNone: the complete
    // object, or a virtual base).
    std::size_t parent = kNone;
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

    // The group of the complete object.
    VTableLayout build(i64 entry) { return build_from(0, entry); }

    // The construction group of the dynamic subobject of class `base` at
    // `offset` (a virtual base, or a non-virtual one at that offset).
    VTableLayout build_construction(const RecordShape* base, i64 offset, i64 entry) {
        if (!ok_) return VTableLayout{};
        std::size_t b = kNone;
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].shape == base && nodes_[i].offset == offset && nodes_[i].set) {
                b = i;
                break;
            }
        if (b == kNone) return VTableLayout{};
        return build_from(b, entry);
    }

private:
    const RecordLayout& root_layout_;
    std::vector<GraphNode> nodes_;
    bool ok_ = true;
    // reach_[a][b]: b is a (non-strict) subobject of a.
    std::vector<std::vector<bool>> reach_;
    std::unordered_map<const VirtualSet*, std::vector<Slot>> slots_;
    std::unordered_map<const VirtualSet*, std::vector<std::int64_t>> method_slot_;
    // The most-derived node of the group being built (0, or the base of a
    // construction group).
    std::size_t root_ = 0;
    i64 cur_ = 0;
    i64 entry_ = 0;
    // Per virtual-base node: the position of each signature's vcall offset
    // in its vtable (filled on first need).
    std::unordered_map<std::size_t, std::vector<std::pair<std::uint32_t, i64>>> vcall_pos_;

    VTableLayout build_from(std::size_t root, i64 entry) {
        VTableLayout out;
        if (!ok_) return out;
        root_ = root;
        cur_ = 0;
        entry_ = entry;
        const i64 base_off = nodes_[root].offset;
        emit(root, nodes_[root].is_vbase, nodes_[root].is_vbase, base_off, out,
             &out.vbase_offsets);
        secondaries(root, nodes_[root].in_vbase, base_off, out);
        std::vector<bool> seen(nodes_.size(), false);
        virtual_bases(root, seen, base_off, out);
        if (!ok_) return VTableLayout{};
        // The slot each function the class declares names, from the
        // primary vtable's address point.
        for (std::int64_t k : method_slot_[nodes_[root].set])
            out.method_offsets.push_back(k * entry_);
        out.valid = true;
        out.size = cur_;
        out.entry_size = entry_;
        return out;
    }

    std::size_t vbase_node(const RecordShape* r) {
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].is_vbase && nodes_[i].shape == r) return i;
        return kNone;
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
            if (!bs && b.layout->vptr_offset >= 0) { ok_ = false; return; }
            // A base that is not dynamic holds no vptr and no virtual base
            // (either would make it dynamic): only a VIRTUAL one matters,
            // for its vbase offset.
            if (!bs && !b.is_virtual) continue;
            std::size_t c = 0;
            if (b.is_virtual) {
                c = vbase_node(b.record);
                if (c == kNone) {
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
                    if (bs) expand(c);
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
                g.parent = n;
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
            if (nodes_[i].shape == r && nodes_[i].set) return i;
        return kNone;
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

    // The primary node of node `n`'s class (kNone: none).
    std::size_t primary_of(std::size_t n) {
        const RecordLayout* layout = nodes_[n].layout;
        if (!layout->primary) return kNone;
        const std::size_t p = node_of(layout->primary);
        if (p == kNone) ok_ = false;
        return p;
    }

    // The node of node `n`'s class's primary base (kNone: none): a direct
    // non-virtual base, or a virtual base — which Itanium 2.4 lets be an
    // INDIRECT one (the first nearly empty virtual base when all of them
    // are some base's primary already).
    std::size_t primary_child(std::size_t n) {
        const RecordLayout* layout = nodes_[n].layout;
        if (!layout->primary) return kNone;
        if (layout->primary_is_virtual) return vbase_node(layout->primary);
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            const std::size_t c = nodes_[n].children[k];
            if (nodes_[c].shape == layout->primary
                && nodes_[n].child_virtual[k] == layout->primary_is_virtual)
                return c;
        }
        return kNone;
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
        if (p != kNone) out = slots(p);
        std::vector<std::int64_t> mine;
        for (std::size_t i = 0; i < set->functions.size(); ++i) {
            VirtualFunctionRef g;
            g.set = set;
            g.index = static_cast<std::uint32_t>(i);
            std::int64_t reused = -1;
            bool found = false;
            for (std::size_t q = p; !found && q != kNone; q = primary_of(q)) {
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

    // The subobject Y of the class that declares `fn`, under X (on X's
    // primary chain, at X's offset, when there). kNone: none.
    std::size_t declaring_node(const VirtualFunctionRef& fn, std::size_t x) const {
        std::size_t y = kNone;
        for (std::size_t n = 0; n < nodes_.size(); ++n) {
            if (!reach_[x][n] || nodes_[n].set != fn.set) continue;
            if (y == kNone
                || (nodes_[n].offset == nodes_[x].offset
                    && nodes_[y].offset != nodes_[x].offset))
                y = n;
        }
        return y;
    }

    // The final overrider of `fn` for subobject X in the most-derived
    // object `root_` ([class.virtual]/2): its node and function (kNone:
    // no unique one).
    std::pair<std::size_t, VirtualFunctionRef> overrider_of(
            const VirtualFunctionRef& fn, std::size_t x) const {
        const std::size_t y = declaring_node(fn, x);
        if (y == kNone) return {kNone, VirtualFunctionRef{}};
        struct Cand {
            std::size_t node;
            VirtualFunctionRef fn;
        };
        // The candidates: the classes on a path from the most-derived
        // object down to Y (X's ancestors, X, and the subobjects between X
        // and Y).
        std::vector<Cand> cands;
        for (std::size_t n = 0; n < nodes_.size(); ++n) {
            if (!reach_[root_][n] || !reach_[n][y] || !nodes_[n].set) continue;
            const VirtualSet* set = nodes_[n].set;
            for (std::size_t i = 0; i < set->functions.size(); ++i) {
                VirtualFunctionRef g;
                g.set = set;
                g.index = static_cast<std::uint32_t>(i);
                bool adj = false;
                if (overrides(g, fn, adj)) {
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
        if (fin.size() != 1) return {kNone, VirtualFunctionRef{}};   // no unique one
        return {fin[0].node, fin[0].fn};
    }

    // The top of node `n`'s non-virtual subobject tree: the complete
    // object, or the virtual base that holds it.
    std::size_t tree_top(std::size_t n) const {
        while (nodes_[n].parent != kNone) n = nodes_[n].parent;
        return n;
    }

    // ---- the vcall- and vbase-offset components (2.5.2) -----------------
    // clang's `VCallAndVBaseOffsetBuilder` for the vtable of node `x`
    // (`x_virtual`: a virtual base's own vtable — only that one carries
    // vcall offsets of its own). The components are in ADD order (the
    // first nearest the address point).
    struct Offsets {
        std::vector<i64> comps;
        std::vector<VBaseOffsetPosition> vbases;
        std::vector<std::pair<std::uint32_t, i64>> vcalls;
        std::vector<const RecordShape*> visited;
    };
    i64 next_position(const Offsets& o) const {
        return -static_cast<i64>(3 + o.comps.size()) * entry_;
    }
    void add_vcall_and_vbase(std::size_t n, bool n_virtual, i64 real_off, Offsets& o) {
        const RecordLayout* layout = nodes_[n].layout;
        if (layout->primary) {
            const std::size_t p = primary_child(n);
            if (p == kNone) { ok_ = false; return; }
            add_vcall_and_vbase(p, layout->primary_is_virtual, real_off, o);
        }
        add_vbase_offsets(n, real_off, o);
        if (n_virtual) add_vcall_offsets(n, real_off, o);
    }
    void add_vbase_offsets(std::size_t n, i64 real_off, Offsets& o) {
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            const std::size_t c = nodes_[n].children[k];
            if (nodes_[n].child_virtual[k]) {
                bool seen = false;
                for (const RecordShape* v : o.visited)
                    if (v == nodes_[c].shape) seen = true;
                if (!seen) {
                    o.visited.push_back(nodes_[c].shape);
                    VBaseOffsetPosition vp;
                    vp.vbase = nodes_[c].shape;
                    vp.position = next_position(o);
                    o.vbases.push_back(vp);
                    o.comps.push_back(nodes_[c].offset - real_off);
                }
            }
            add_vbase_offsets(c, real_off, o);
        }
    }
    void add_vcall_offsets(std::size_t n, i64 vbase_off, Offsets& o) {
        if (!nodes_[n].set) return;
        const RecordLayout* layout = nodes_[n].layout;
        const std::size_t p = layout->primary && !layout->primary_is_virtual
                                  ? primary_child(n) : kNone;
        if (p != kNone) add_vcall_offsets(p, vbase_off, o);
        const VirtualSet* set = nodes_[n].set;
        for (std::size_t i = 0; i < set->functions.size(); ++i) {
            const std::uint32_t sig = set->functions[i].signature;
            bool have = false;
            for (const auto& v : o.vcalls)
                if (v.first == sig) have = true;
            if (have) continue;
            o.vcalls.emplace_back(sig, next_position(o));
            VirtualFunctionRef f;
            f.set = set;
            f.index = static_cast<std::uint32_t>(i);
            // The offset from the virtual base to the subobject of the
            // final overrider (0 when there is none).
            const std::size_t z = overrider_of(f, n).first;
            o.comps.push_back(z == kNone ? 0 : nodes_[z].offset - vbase_off);
        }
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            const std::size_t c = nodes_[n].children[k];
            if (nodes_[n].child_virtual[k] || c == p) continue;
            add_vcall_offsets(c, vbase_off, o);
        }
    }
    // Where the vcall offset of a function of signature `sig` sits in the
    // vtable of the virtual base `w` (its own builder's order, which every
    // vtable that holds them keeps). 0: none.
    i64 vcall_position(std::size_t w, std::uint32_t sig) {
        auto it = vcall_pos_.find(w);
        if (it == vcall_pos_.end()) {
            Offsets o;
            add_vcall_and_vbase(w, true, nodes_[w].offset, o);
            it = vcall_pos_.emplace(w, std::move(o.vcalls)).first;
        }
        for (const auto& v : it->second)
            if (v.first == sig) return v.second;
        return 0;
    }

    VTableEntry final_overrider(const Slot& s, std::size_t x) {
        VTableEntry e;
        e.kind = s.kind;
        e.slot = s.fn;
        const std::pair<std::size_t, VirtualFunctionRef> f = overrider_of(s.fn, x);
        if (f.first == kNone) return e;   // no unique final overrider
        e.overrider = f.second;
        // #2300 T7d-2b — the thunk. `this` arrives as the address of the
        // vtable's subobject X; the overrider expects its own class's
        // subobject Z.
        const std::size_t z = f.first;
        const std::size_t y = declaring_node(s.fn, x);
        // #2300 T7d-3 — clang's `ComputeThisAdjustmentBaseOffset`: the
        // path from Z down to the slot's subobject Y is non-virtual when Z
        // lies on Y's non-virtual chain; else its last virtual base W is
        // the top of Y's tree, and the thunk is virtual — to W, then W's
        // vcall offset for the slot's signature.
        bool on_chain = false;
        for (std::size_t q = y; q != kNone; q = nodes_[q].parent)
            if (q == z) on_chain = true;
        if (on_chain || y == kNone) {
            e.this_adjustment = nodes_[z].offset - nodes_[x].offset;
        } else {
            const std::size_t w = tree_top(y);
            if (!nodes_[w].is_vbase) { ok_ = false; return e; }
            e.this_adjustment = nodes_[w].offset - nodes_[x].offset;
            e.this_adjustment_virtual = true;
            e.this_vbase = nodes_[w].shape;
            e.this_vcall_offset = vcall_position(w, fshape(s.fn).signature);
            if (e.this_vcall_offset == 0) ok_ = false;
        }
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

    // `x_virtual`: the vtable of a virtual base (clang's
    // `BaseIsVirtualInLayoutClass`), which carries its own vcall offsets.
    void emit(std::size_t x, bool in_vbase, bool x_virtual, i64 base_off,
              VTableLayout& out, std::vector<VBaseOffsetPosition>* vbases = nullptr) {
        VTable t;
        t.record = nodes_[x].shape;
        t.offset = nodes_[x].offset - base_off;
        t.in_virtual_base = in_vbase;
        Offsets o;
        add_vcall_and_vbase(x, x_virtual, nodes_[x].offset, o);
        t.offsets = o.comps;
        if (vbases) *vbases = o.vbases;
        // The vcall / vbase offsets, offset-to-top and the RTTI pointer
        // precede the address point.
        t.address_point = cur_ + static_cast<i64>(2 + o.comps.size()) * entry_;
        const std::vector<Slot> ss = slots(x);
        for (const Slot& s : ss) t.functions.push_back(final_overrider(s, x));
        cur_ = t.address_point + static_cast<i64>(t.functions.size()) * entry_;
        out.vtables.push_back(t);
    }

    void secondaries(std::size_t n, bool in_vbase, i64 base_off, VTableLayout& out) {
        const RecordLayout* layout = nodes_[n].layout;
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            if (nodes_[n].child_virtual[k]) continue;
            const std::size_t c = nodes_[n].children[k];
            const bool primary = nodes_[c].shape == layout->primary
                                 && !layout->primary_is_virtual;
            if (!primary) emit(c, in_vbase, false, base_off, out);
            secondaries(c, in_vbase, base_off, out);
        }
    }

    // A virtual base that is the primary base of a subobject (of the
    // most-derived object) placed at its own offset shares that
    // subobject's vtable.
    bool primary_virtual(std::size_t v) const {
        for (std::size_t g = 0; g < nodes_.size(); ++g)
            if (reach_[root_][g] && nodes_[g].set
                && nodes_[g].layout->primary == nodes_[v].shape
                && nodes_[g].layout->primary_is_virtual
                && nodes_[g].offset == nodes_[v].offset)
                return true;
        return false;
    }

    void virtual_bases(std::size_t n, std::vector<bool>& seen, i64 base_off,
                       VTableLayout& out) {
        for (std::size_t k = 0; k < nodes_[n].children.size(); ++k) {
            const std::size_t c = nodes_[n].children[k];
            if (nodes_[n].child_virtual[k] && !seen[c]) {
                seen[c] = true;
                if (nodes_[c].set && !primary_virtual(c)) {
                    emit(c, true, true, base_off, out);
                    secondaries(c, true, base_off, out);
                }
            }
            virtual_bases(c, seen, base_off, out);
        }
    }
};

i64 vtable_entry_size(const TargetInfo& info) {
    // Every component of a vtable (a vcall / vbase offset, offset-to-top,
    // the RTTI pointer, a function pointer) is one pointer of the target;
    // an ABI variant where they differ is not described.
    const i64 entry = info.pointer_rep(AddressSpace::Code).size;
    if (entry <= 0 || entry != info.pointer_rep(AddressSpace::Data).size
        || entry != info.int_rep(info.ptrdiff_type).size)
        return -1;
    return entry;
}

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
    const i64 entry = vtable_entry_size(info_);
    if (entry <= 0) return VTableLayout{};
    VTableBuilder b(shape, layout, virtuals);
    if (!b.ok()) return VTableLayout{};
    return b.build(entry);
}

VTableLayout ItaniumCXXABI::construction_vtable_layout(const RecordShape& shape,
                                                       const RecordLayout& layout,
                                                       const VirtualSet& virtuals,
                                                       const RecordShape* base,
                                                       std::int64_t base_offset) const {
    if (!layout.valid || layout.vptr_offset < 0 || !base) return VTableLayout{};
    const i64 entry = vtable_entry_size(info_);
    if (entry <= 0) return VTableLayout{};
    VTableBuilder b(shape, layout, virtuals);
    if (!b.ok()) return VTableLayout{};
    return b.build_construction(base, base_offset, entry);
}

}  // namespace target
