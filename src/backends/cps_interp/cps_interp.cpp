#include "backends/cps_interp/cps_interp.h"

#include "runtime/runtime_host.h"
#include "target/target.h"

#include <deque>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "backends/interp_ops.h"
#include "ir/result_lend.h"
#include "backends/cps_interp/guest_memory.h"
#include "semantics/coroutine_frame_layout.h"
#if !defined(__cpplet__)
#include <sys/resource.h>
#endif
#include "ir/arith_conv.h"
#include "ir/callable_select.h"
#include "ir/softmath.h"
#include "ir/dump.h"

namespace ir {
namespace {

// #957 — where the machine was when a trap fired. Every one of this
// file's `boom()` calls used to throw a BARE message: no file, no
// line, nothing. That is the same defect #950 fixed for the three
// "kind not yet supported" traps, and it costs the same thing — under
// the self-interpretation ladder, locating a runtime trap meant a
// second 15-minute run with `CPPLET_TRACE_CALLS=1` instead of reading
// the first one's message.
//
// `boom` is a free function in this anonymous namespace and cannot
// reach interpreter state, so the trampoline parks the node it is
// about to execute here. The wording is deliberately WEAKER than
// `loc_suffix`'s: this is the last node the machine STEPPED ON, which
// for a trap raised inside a continuation's helper is the node that
// scheduled it rather than the exact one that failed. A site holding
// its own `IrNode` should append `loc_suffix(n)` instead and say
// "at" — `boom` leaves any message that already carries a location
// alone.
const IrNode* g_step_node = nullptr;

// #951 — the module whose `tu_paths` turn a node's `tu_index` into a
// file name. Same reason as `g_step_node` above: these two reporters
// are free functions and cannot reach interpreter state. Parked by
// `compile_module`, and null until then, in which case every location
// falls back to the bare `line:col` a single-TU run already prints.
const Module* g_loc_module = nullptr;

// #980 — same story as the two globals above: `boom` cannot reach
// `ctrl_` to walk the call chain itself, so the Machine currently
// stepping parks a callback here (set/restored around each
// `trampoline()` run, so a nested Machine — global initialiser, dtor,
// contract handler — sees its OWN frames while it runs and the outer
// one's come back after). Null only before any Machine has started.
std::function<std::string()> g_frame_dump;

[[noreturn]] void boom(const std::string& m) {
    std::string s = "cps-interp: " + m;
    if (g_step_node && m.find(" (at ") == std::string::npos) {
        s += " (near " + format_ir_loc(*g_step_node, g_loc_module) + ")";
    }
    if (g_frame_dump) s += g_frame_dump();
    throw std::runtime_error(s);
}

// `boom` as the interp_ops `FailFn` — ONE std::function for the process,
// so a hot call site does not build one per operation.
const FailFn& boom_fail() {
    static const FailFn f = [](const std::string& m) { boom(m); };
    return f;
}

// An lvalue: the cell it designates, plus (issue #645) where that cell
// sits in BYTES inside the complete object it belongs to. `root` is the
// cell of that complete object and `off` the byte offset reached from
// it, so `&place` can mint a pointer that knows its own position and a
// later `p - q` / `(char*)p - (char*)q` can answer in the units
// `sizeof` uses. A null `root` means "position unknown"; every place
// the interpreter forms from a variable, a global, a temporary or a
// pointer target starts a fresh anchor at itself, since a slot is
// always the start of SOME complete object.
struct Place {
    Value* slot = nullptr;
    Value* root = nullptr;
    std::int64_t off = 0;
    // #2300 T7d-1 review r3 — the class the #645 anchor proves at `off`
    // (`PtrMeta::obj_cls`), carried from a pointer to the place it
    // designates and back (`place_at`, `addr_of`); null when unknown. Any
    // producer that moves `off` or `slot` builds a fresh Place (null).
    const Class* cls = nullptr;
    // #685 — a union member's place: the slot is the union's shared
    // storage, `view` is the type the ACCESSED member reads it as.
    // Null for every ordinary place, where the slot's own type is
    // already the member's type.
    TypePtr view = nullptr;
    // #921 — `a[N]` on a size-N array. [expr.add]/4 makes FORMING this
    // place well-defined (it is what `&a[N]`, i.e. `end()`, is written
    // as); only reading or writing through it is undefined. The slot is
    // the one-past-the-end host pointer, so `&a[N]` compares equal to
    // `&a[0] + N` as it must — and every consumer that would touch the
    // storage traps instead.
    bool one_past = false;
    // #2300 T7a — a place in GUEST MEMORY (bytes in target layout,
    // docs/design/interp-byte-heap.md §2): `gaddr()` is its address and
    // provenance, `btype()` the object's static type (the codec's key).
    // `slot` is null for such a place; every consumer asks `bytes` first.
    // The fields of the cell form carry it (`off` the address, `view` the
    // type — a byte place is never a union member's view), so a `Place`,
    // which every control-stack entry holds, grows by one word only.
    bool bytes = false;
    // #2300 T7c — a BIT-FIELD in bytes: `bit_width` bits starting
    // `bit_shift` bits into the byte at `gaddr()` (0: not a bit-field).
    // Only a member access forms one; a load / store reads / rewrites
    // only those bits (`load_from`, `store_place`).
    std::uint8_t bit_shift = 0;
    std::uint16_t bit_width = 0;
    std::uint64_t prov = 0;
    GuestAddr gaddr() const {
        GuestAddr g;
        g.addr = static_cast<std::uint64_t>(off);
        g.prov = prov;
        return g;
    }
    TypePtr btype() const { return view; }
    void set_bytes(GuestAddr g, TypePtr t) {
        bytes = true;
        bit_shift = 0;
        bit_width = 0;
        slot = nullptr;
        root = nullptr;
        off = static_cast<std::int64_t>(g.addr);
        prov = g.prov;
        view = t;
    }
};

// #921 — the guard every place-consuming site shares: a one-past-the-end
// place may only have its ADDRESS taken.
#define CPPLET_REJECT_ONE_PAST(pl, what)                                  \
    do {                                                                  \
        if ((pl).one_past)                                                \
            boom(std::string(what)                                        \
                 + " through a one-past-the-end pointer");                \
    } while (0)

// The anchor a place hands to a subobject reached inside it. Falls back
// to anchoring at the place's own slot: unanchored or not, that slot is
// the start of the object we are about to index into.
inline Value* anchor_root(const Place& p) { return p.root ? p.root : p.slot; }
inline std::int64_t anchor_off(const Place& p) { return p.root ? p.off : 0; }

// The place a pointer/reference VALUE designates, inheriting the
// anchor the pointer carries (#645).
inline Place place_at(Value* target, const Value& ptr) {
    Place p{target, ptr.obj_root(), ptr.obj_off()};
    p.cls = ptr.obj_cls();
    return p;
}

// #2300 T5 — a character cell built from a code unit's BITS: a value of
// the element type `t` under the representation invariant (ir/wide.h),
// i.e. the bits read in `t`'s shape. An untyped cell keeps the bits.
inline Value char_cell(const ::target::TargetInfo& ti, TypePtr t,
                       std::uint64_t bits) {
    if (t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool))
        return make_int_value(ti, t, Wide::from_u64(bits));
    Value c;
    c.type = t;
    c.payload = Wide::from_u64(bits);
    return c;
}

std::string render_type(const Type& t) {
    switch (t.kind) {
        case TypeKind::Void:  return "void";
        case TypeKind::Bool:  return "bool";
        // #2300 T3 — a scalar renders its KIND (`long` and `long long`
        // never print alike; #2292).
        case TypeKind::Int:
        case TypeKind::Float:
            // #2291 — a pointer to data member renders as itself.
            if (t.member_of)
                return (t.member_type ? render_type(*t.member_type)
                                      : std::string("?"))
                       + " " + std::string(t.member_of->name) + "::*";
            return scalar_kind_spelling(&t);
        case TypeKind::Pointer:
            if (t.member_of)
                return (t.pointee ? render_type(*t.pointee) : std::string("?"))
                       + " " + std::string(t.member_of->name) + "::*";
            return (t.pointee ? render_type(*t.pointee) : std::string("?")) + "*";
        case TypeKind::Reference:
            return (t.pointee ? render_type(*t.pointee) : std::string("?")) + "&";
        case TypeKind::Array:
            return (t.array.elem ? render_type(*t.array.elem) : std::string("?"))
                   + "[" + std::to_string(t.array.size) + "]";
        case TypeKind::Struct:
            return t.class_def ? std::string(t.class_def->name) : "<struct>";
        default: return "<unknown>";
    }
}
std::string render_type_or_unknown(TypePtr t) {
    return t ? render_type(*t) : std::string("<unknown>");
}
std::string loc_suffix(const IrNode& n) {
    return " (at " + format_ir_loc(n, g_loc_module) + ")";
}

// #950 — the message for a node the interpreter cannot execute. A
// `Placeholder` is the one kind that exists to CARRY the reason it
// could not be lowered (`placeholder_reason`, stamped by the lowerer
// and printed by `--dump-tree-ir`), and the three "kind not yet
// supported" traps used to throw both that and `start_loc` away — so
// the ladder's blockers had to be located with a second, traced run
// instead of being named by the first.
std::string unsupported_kind_msg(const IrNode& n, const char* what) {
    std::string m = std::string(what) + " kind not yet supported: "
                  + ir_kind_name(n.kind);
    if (n.kind == IrKind::Placeholder && !n.placeholder_reason.empty()) {
        m += " \"";
        m.append(n.placeholder_reason.data(), n.placeholder_reason.size());
        m += "\"";
    }
    return m + loc_suffix(n);
}

// #962 — what a `FieldAccess` trap actually needs to say. "index out
// of range" alone names neither the field, the class, nor the shape
// of the value that was too short, so turning any one occurrence into
// a fact cost a separate instrumented run. Everything needed is in
// hand at the trap site.
//
// `field_ident` answers "what was asked for": which field of which
// class, by name where the layout has one.
std::string field_ident(const IrNode& fn, std::size_t index) {
    std::string s = ": field #" + std::to_string(index);
    Class* stat = fn.class_ref;
    if (!stat) return s;
    if (index < stat->fields.size() && !stat->fields[index].name.empty()) {
        s += " (";
        s.append(stat->fields[index].name.data(),
                 stat->fields[index].name.size());
        s += ")";
    }
    s += " of class ";
    s.append(stat->name.data(), stat->name.size());
    s += " [" + std::to_string(stat->fields.size()) + " fields]";
    return s;
}

// `value_shape` answers "what was found". A short value and a
// MIS-INDEXED one produce the same "out of range", with opposite
// causes, and the runtime class is what separates them: the same
// class as the static one means the value was built short, a
// different one means the index was computed against another layout,
// and no struct type at all means the cell was never stamped.
std::string value_shape(std::size_t have, const Value* parent) {
    std::string s = ", but the value holds " + std::to_string(have);
    Class* dyn = (parent && parent->type
                  && parent->type->kind == TypeKind::Struct)
                     ? parent->type->class_def : nullptr;
    if (dyn) {
        s += " and its runtime class is ";
        s.append(dyn->name.data(), dyn->name.size());
    } else {
        s += " and carries no struct type";
    }
    return s;
}

// #963 — "which virtual call?": the method name the call site meant
// and the vtable slot it was going to use. Both traps below fire on a
// receiver that is not the object the call expects, and neither used
// to say what was being called.
std::string vcall_target(const IrNode& vn) {
    std::string s = ": ";
    s += vn.callee ? std::string(vn.callee->name) : std::string("<no callee>");
    s += " @slot=" + std::to_string(vn.field_index);
    return s;
}

// Is `base` reachable from `derived` through PUBLIC base edges only?
// [except.handle]/3 lets a handler match a base of the thrown type
// only when that base is public and unambiguous, so `catch (const B&)`
// must not catch a `struct D : private B`. Accessibility is not
// transitive through a non-public edge: a public base OF a private
// base is not accessible from the most-derived class either, which is
// why the recursion gates every edge on the way down.
bool is_public_base_of(const Class* base, const Class* derived) {
    if (!base || !derived) return false;
    if (base == derived) return true;
    for (std::size_t i = 0; i < derived->bases.size(); ++i) {
        Class* b = derived->bases[i];
        if (!b) continue;
        // Missing access data (a class built by a path that predates
        // the parallel vector) is treated as public, keeping the old
        // behaviour rather than silently dropping a handler.
        const bool pub = i >= derived->base_is_public.size()
                       || derived->base_is_public[i];
        if (pub && is_public_base_of(base, b)) return true;
    }
    return false;
}
bool has_vbase(Class* cls, Class* vb) {
    if (!cls || !vb) return false;
    for (Class* v : cls->virtual_subobjects) if (v == vb) return true;
    return false;
}
bool is_vbase_slot(Class* cls, std::size_t i) {
    if (!cls || i >= cls->field_origin.size()) return false;
    Class* o = cls->field_origin[i];
    if (!o || o == cls) return false;
    return has_vbase(cls, o);
}
bool find_subobject_path(Class* cls, Class* target,
                         std::vector<std::size_t>& out) {
    out.clear();
    if (!cls || !target) return false;
    if (cls == target) return true;
    std::vector<std::vector<std::size_t>> hits;
    auto walk = [&](auto& self, Class* c, bool sub,
                    std::vector<std::size_t> p) -> void {
        if (!c) return;
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->field_origin[i] == c) continue;
            if (sub && is_vbase_slot(c, i)) continue;
            auto pp = p; pp.push_back(i);
            if (c->field_origin[i] == target) hits.push_back(std::move(pp));
            else self(self, c->field_origin[i], true, std::move(pp));
        }
    };
    walk(walk, cls, false, {});
    if (hits.size() != 1) return false;
    out = std::move(hits.front());
    return true;
}
// Navigate `v` down to its `target` base subobject and return that
// cell (`v` itself when its class already IS `target`). Null when
// `v` isn't a struct, its class doesn't reach `target` through a
// unique non-virtual path, or the payload doesn't have the slot.
// The read-side twin of the catch-by-value slicing walk (#568).
Value* subobject_slot(Value* v, Class* target) {
    if (!v || !target) return nullptr;
    if (!v->type || v->type->kind != TypeKind::Struct) return nullptr;
    Class* cls = v->type->class_def;
    if (!cls) return nullptr;
    if (cls == target) return v;
    std::vector<std::size_t> path;
    if (!find_subobject_path(cls, target, path)) return nullptr;
    Value* cur = v;
    for (auto idx : path) {
        auto* f = get_list_if(&cur->payload);
        if (!f || idx >= f->size()) return nullptr;
        cur = &(*f)[idx];
    }
    return cur;
}
// #2070 — the ONE store of a class VALUE into a LIVE object.
// [expr.ass]/2 + [class.copy.assign]/12: assignment modifies the object
// IN PLACE — pointers, references and iterators to its subobjects stay
// valid. A whole-`Value` move (`dst = std::move(src)`) instead hands
// `dst` the source's `ValueList` buffer and frees the old cells under
// every live `Value*` into the object: a HOST use-after-free whose
// outcome was allocator luck (`int* ty = &t1.y; t1 = t2; *ty` read 0,
// a stale value, a `length_error`, or hung). So a list cell is
// assigned cell by cell, recursively for nested class / array
// subobjects; only a cell whose SHAPE differs — a scalar leaf, a
// different payload alternative, a list of another length (a union
// member switch) — has its payload replaced, and even then the cell
// object itself stays where it is. The cell's own non-payload state
// (type, indeterminate bit, pointer metadata) comes from `src` exactly
// as the whole-`Value` store gave it. Only for an ASSIGNMENT
// (`is_assignment_store`): a constructing store adopts the source's
// cells instead, because there the object IS the source (w61).
void assign_in_place(Value& dst, Value&& src) {
    auto* dl = get_list_if(&dst.payload);
    auto* sl = get_list_if(&src.payload);
    if (!dl || !sl || dl->size() != sl->size()) {
        dst = std::move(src);
        return;
    }
    for (std::size_t i = 0; i < dl->size(); ++i)
        assign_in_place((*dl)[i], std::move((*sl)[i]));
    // Take `src`'s cell state without giving up `dst`'s buffer: park
    // the (now assigned) cells, take `src` whole, put the cells back —
    // a vector move transfers the buffer, so no cell moves.
    ValueList keep = std::move(*dl);
    dst = std::move(src);
    *get_list_if(&dst.payload) = std::move(keep);
}
// #2070 — is this `Assign` an ASSIGNMENT to a live class object (the
// store `assign_in_place` serves), or a CONSTRUCTING store? The
// lowering's assignment leg already answers it: `trivial_bitwise`
// (ir.h, #1050) is stamped 1 / 2 (the trivial copy / move operator), 4
// (a deferred-deleted one) or 5 (an unrouted class assignment) on
// every class-object `a = b` the operator lowering
// (lower_operators.cpp) and the synthesized member-wise `operator=`
// (lower_collect.cpp) emit, and stays 0 / 3 on the constructing ones —
// an aggregate element, a mem-init, an array element (placement new's
// stamp 3 constructs in place instead — `is_placement_store`, #2097) —
// whose source object (a relocating read, w61; a by-value return,
// #1941) BECOMES the element and must keep its own cells, so a pointer
// the class holds into its own storage (`std::variant`'s `__active_`)
// still names them.
bool is_assignment_store(const IrNode& assign) {
    return ir::result_lend::is_assignment_store(assign);
}
// #2097 / #2264 — is this `Assign` the store a class placement new
// `::new (p) T(x)` / `::new (p) T{…}` builds its object with? ir.h
// `trivial_bitwise` 3 is stamped on exactly those (lower_call.cpp).
bool is_placement_store(const IrNode& assign) {
    return ir::result_lend::is_placement_store(assign);
}
// #2097 / #2264 — where a placement new's store parks cells it must not
// free. `by_cell`: the list a placement of ANOTHER shape displaced from
// a storage cell, filed under that cell, at most one per length — a
// later placement of that length into the same cell takes it back
// (`place_cells`), so storage reused by alternating types
// (`std::variant`-style buffers) holds one spare per shape instead of
// one per placement. `escaped`: the cells of a SOURCE object a guest
// pointer may still name (an elided prvalue the in-place construction
// of `KPlaceInit` could not reach — see `placement_source_escapes`).
// Neither is ever freed: a stale guest pointer into them stays a guest
// bug, never a host one (the #451 rule for freed heap blocks).
struct PlacementPark {
    std::unordered_map<const Value*, std::vector<ValueListBox>> by_cell;
    std::vector<ValueListBox> escaped;
};
// #2097 / #2264 — construct an object INTO storage that may already hold
// cells: the store of a placement new whose source is a SEPARATE object
// (`::new (&t1) Tri(t2)`, an aggregate prvalue `U{1, V(2)}`); an elided
// prvalue is built in the storage itself instead (`KPlaceInit`).
// [basic.life]/8: an object built over a live (or destroyed) one of the
// same type transparently replaces it, so every pointer / reference into
// the old object's subobjects names the new object's. A whole-`Value`
// move (the adopting constructing store, w61) instead frees the old
// `ValueList` under every such `Value*` — a HOST use-after-free. So,
// like `assign_in_place`, cells of the same shape are filled where they
// are, recursively. Unlike an assignment, the source here BECOMES the
// object, so a pointer the source holds into its own cells (a member's
// `self = &v`, variant's `__active_`) must follow them: `moved` records
// each source cell -> destination cell, and `relocate_into_place`
// re-aims those pointers afterwards. A cell of ANOTHER shape takes the
// source whole; its old cells go to `park` (never freed), and a parked
// list of the source's length is taken back first when there is one.
using PlacedCells = std::vector<std::pair<const Value*, Value*>>;
void place_cells(Value& dst, Value&& src, PlacedCells& moved,
                 PlacementPark& park) {
    auto* dl = get_list_if(&dst.payload);
    if (!dl) {               // no cells under the storage yet
        dst = std::move(src);
        return;
    }
    auto* sl = get_list_if(&src.payload);
    if (!sl || sl->size() != dl->size()) {
        auto& spare = park.by_cell[&dst];
        ValueListBox back{ValueList{}};
        bool have_back = false;
        if (sl) {
            for (auto it = spare.begin(); it != spare.end(); ++it) {
                if (it->get().size() == sl->size()) {
                    back = std::move(*it);
                    spare.erase(it);
                    have_back = true;
                    break;
                }
            }
        }
        if (!dl->empty())
            spare.push_back(std::move(std::get<ValueListBox>(dst.payload)));
        if (!have_back) {
            dst = std::move(src);
            return;
        }
        // The cells this storage held the last time an object of this
        // shape lived here: build the new one in them.
        dst.payload = std::move(back);
        dl = get_list_if(&dst.payload);
    }
    for (std::size_t i = 0; i < dl->size(); ++i) {
        moved.emplace_back(&(*sl)[i], &(*dl)[i]);
        place_cells((*dl)[i], std::move((*sl)[i]), moved, park);
    }
    ValueList keep = std::move(*dl);   // see assign_in_place
    dst = std::move(src);
    *get_list_if(&dst.payload) = std::move(keep);
}
Value* placed_cell_for(const PlacedCells& moved, const Value* p) {
    auto it = std::lower_bound(
        moved.begin(), moved.end(), p,
        [](const std::pair<const Value*, Value*>& e, const Value* k) {
            return std::less<const Value*>()(e.first, k);
        });
    return (it != moved.end() && it->first == p) ? it->second : nullptr;
}
void relocate_into_place(Value& v, const PlacedCells& moved) {
    if (auto* t = std::get_if<Value*>(&v.payload)) {
        if (Value* to = placed_cell_for(moved, *t)) *t = to;
        if (v.ptr_meta_id() != 0) {
            Value* base = v.prov_base();
            Value* root = v.obj_root();
            Value* nb = placed_cell_for(moved, base);
            Value* nr = placed_cell_for(moved, root);
            if (nb || nr)
                v.set_ptr_meta(nb ? nb : base, v.prov_count(),
                               nr ? nr : root, v.obj_off());
        }
        return;
    }
    if (auto* l = get_list_if(&v.payload))
        for (Value& c : *l) relocate_into_place(c, moved);
}
// `escapes` — the source may still be named from outside (an elided
// prvalue `KPlaceInit` could not build in the storage itself, see
// `placement_source_escapes`): copying its cells in and freeing them
// would turn every such pointer into a host use-after-free, so the
// object is ADOPTED whole (w61) and the storage's old cells are parked.
// A pointer into the old object then reads a stale value — a wrong
// answer, never a host fault.
void construct_in_place(Value& dst, Value&& src, PlacementPark& park,
                        bool escapes = false) {
    if (escapes && holds_list(src.payload)) {
        if (auto* dl = get_list_if(&dst.payload); dl && !dl->empty())
            park.escaped.push_back(
                std::move(std::get<ValueListBox>(dst.payload)));
        dst = std::move(src);
        return;
    }
    PlacedCells moved;
    place_cells(dst, std::move(src), moved, park);
    if (moved.empty()) return;
    std::sort(moved.begin(), moved.end(),
              [](const std::pair<const Value*, Value*>& a,
                 const std::pair<const Value*, Value*>& b) {
                  return std::less<const Value*>()(a.first, b.first);
              });
    relocate_into_place(dst, moved);
}
// Rank a candidate override against the statically-resolved
// call target: 3 = same signature, 2 = same arity, 1 = name
// only, 0 = not a candidate. `params[0]` is the implicit `this`
// on both sides and is skipped by the signature compare — the
// receiver class differs by construction. Param types are
// TypeArena-canonical, so pointer equality is type equality.
int override_match_rank(const Function* m, const Function* want) {
    if (!m || !want) return 0;
    if (m->is_destructor || want->is_destructor) {
        if (m->is_destructor != want->is_destructor) return 0;
    } else if (m->name != want->name
               || m->is_const_method != want->is_const_method
               || m->ref_qualifier != want->ref_qualifier) {
        return 0;
    }
    if (m->params.size() != want->params.size()) return 1;
    for (std::size_t i = 1; i < m->params.size(); ++i) {
        const Variable* a = m->params[i].get();
        const Variable* b = want->params[i].get();
        if (!a || !b || a->type != b->type) return 2;
    }
    return 3;
}
// Is `maybe_base` a proper ancestor of `derived` in the class DAG?
// The runtime twin of callable_select.cpp's `owner_is_ancestor_of`
// — same graph question, and deliberately NOT `is_public_base_of`
// above: accessibility decides what a NAME may reach, while the
// final overrider of a virtual is chosen by [class.virtual]/2
// regardless of how the base was inherited.
bool owner_is_ancestor_of(const Class* maybe_base, const Class* derived) {
    if (!maybe_base || !derived || maybe_base == derived) return false;
    std::vector<const Class*> work{derived};
    std::vector<const Class*> seen{derived};
    for (std::size_t i = 0; i < work.size(); ++i) {
        auto push = [&](const Class* b) {
            if (!b) return;
            if (std::find(seen.begin(), seen.end(), b) != seen.end()) return;
            seen.push_back(b);
            work.push_back(b);
        };
        for (const Class* b : work[i]->bases) {
            if (b == maybe_base) return true;
            push(b);
        }
        for (const Class* vb : work[i]->virtual_subobjects) {
            if (vb == maybe_base) return true;
            push(vb);
        }
        if (seen.size() > 256) break;   // malformed-graph backstop
    }
    return false;
}
// A same-signature member in an unrelated base is not an override.
// In particular B<char>::f cannot serve a call to B<long>::f.
bool overrides_target(const Function* candidate, const Function* want) {
    if (!candidate || !want) return false;
    if (candidate == want) return true;
    return candidate->is_virtual && override_match_rank(candidate, want) == 3
        && owner_is_ancestor_of(want->owning_class, candidate->owning_class);
}

// A slot is only a hint across multiple inheritance. On a miss,
// search for the same signature in the target owner's descendant
// classes and prefer the most-derived owner. An unrelated base with
// the same method spelling is a different virtual function (#2259).
Function* dynamic_method_lookup(Class* cls, const Function* want) {
    if (!cls || !want) return nullptr;
    Function* best = nullptr;
    int best_score = 0;
    for (Function* m : cls->methods) {
        if (!overrides_target(m, want)) continue;
        const int rank = override_match_rank(m, want);
        if (rank == 0) continue;
        const int score = rank * 2 + (m->owning_class == cls ? 1 : 0);
        if (score > best_score) { best_score = score; best = m; continue; }
        if (score == best_score && best
            && owner_is_ancestor_of(best->owning_class, m->owning_class)) {
            best = m;
        }
    }
    return best;
}
bool find_field_path(Class* cls, std::string_view name,
                     std::vector<std::size_t>& out) {
    out.clear();
    if (!cls) return false;
    std::vector<std::vector<std::size_t>> hits;
    auto walk = [&](auto& self, Class* c, bool sub,
                    std::vector<std::size_t> p) -> void {
        if (!c) return;
        const std::size_t before = hits.size();
        for (std::size_t i = 0; i < c->fields.size(); ++i)
            if (c->field_origin[i] == c && c->fields[i].name == name) {
                auto pp = p; pp.push_back(i); hits.push_back(std::move(pp));
            }
        if (hits.size() > before) return;
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->field_origin[i] == c) continue;
            if (sub && is_vbase_slot(c, i)) continue;
            auto pp = p; pp.push_back(i);
            self(self, c->field_origin[i], true, std::move(pp));
        }
    };
    walk(walk, cls, false, {});
    if (hits.size() != 1) return false;
    out = std::move(hits.front());
    return true;
}

// catch-handler match: `catch(...)` (null type) always; exact canonical
// type; or base-of-derived (incl. pointer-to-base).
bool catch_matches(TypePtr thrown_type, const IrNode& handler) {
    if (!handler.type) return true;
    if (!thrown_type) return false;
    if (handler.type == thrown_type) return true;
    // [except.handle]/3.3: a pointer handler `cv T` / `const T&` matches
    // a thrown pointer convertible to it — to a public unambiguous base
    // (below), or to `void*` from a pointer to an object. A handler of
    // type `T*&` (a reference to a NON-const pointer, `bool_value`)
    // takes no conversion: only the exact type, matched above.
    if (handler.bool_value) return false;
    if (handler.type->kind == TypeKind::Pointer && handler.type->pointee
        && handler.type->pointee->kind == TypeKind::Void
        && thrown_type->kind == TypeKind::Pointer && thrown_type->pointee
        && thrown_type->pointee->kind != TypeKind::Function
        && !thrown_type->member_of)
        return true;
    if (handler.class_ref) {
        // `handler.class_ref` is the class BEHIND the handler type, with
        // any pointer already peeled by `class_of_catch_type` — so the
        // handler's own kind decides which arm may fire. Without the
        // Struct gate here `catch (const B*)` matched a thrown B VALUE
        // (#568 stage A).
        if (handler.type->kind == TypeKind::Struct
            && thrown_type->kind == TypeKind::Struct
            && is_public_base_of(handler.class_ref, thrown_type->class_def)) return true;
        if (handler.type->kind == TypeKind::Pointer
            && thrown_type->kind == TypeKind::Pointer && thrown_type->pointee
            && thrown_type->pointee->kind == TypeKind::Struct
            && is_public_base_of(handler.class_ref, thrown_type->pointee->class_def))
            return true;
    }
    return false;
}

struct Env {
    std::unordered_map<const Variable*, Value> vars;
    // [except.ctor]/2 (#696) — slots (local, flat element index) whose
    // constructor call ran to completion in THIS activation. A
    // scope-exit destructor statement stamped with a slot
    // (`ctor_progress_guard`) is skipped unless its slot is in here,
    // so an object whose ctor threw — and every array element the
    // aborted sequence never reached — keeps its storage untouched.
    // Per activation, so recursion cannot see an inner call's
    // progress; a Block clears its own cleanup's slots on entry so a
    // loop starts each iteration from "nothing constructed".
    std::set<std::pair<const Variable*, int>> constructed;
    // A CONSTRUCTOR or DESTRUCTOR (of any class since #2101; of a class
    // with virtual bases before it): the `this` argument it runs on (after the whole-object rewrite in
    // `enter_function`) and the class it constructs/destroys. Null for
    // every other activation. Read by the next base-subobject ctor/dtor
    // call (its caller's `this`) and by virtual dispatch
    // ([class.cdtor]/4 — while this frame runs, `this_cls` IS the
    // dynamic type of `*this_ptr`).
    Value this_ptr;
    Value* this_obj = nullptr;
    const Class* this_cls = nullptr;
    // #2300 T7d-3 — the CONSTRUCTION CONTEXT (Q4 a) of a constructor or
    // destructor running on a byte object: the class and address of the
    // complete object under construction / destruction. Its own class and
    // `this` when entered most-derived; the caller's at a
    // `ctor_subobject_call` (or the complete class the call states). Read
    // by its `InitVPtrs` (a base with a virtual base stores the
    // construction vtable of the base in that class) and by `upcast`'s
    // window before those stores. Null: none.
    const Class* cctx_class = nullptr;
    GuestAddr cctx_addr;
    // #2300 T7d-3 review r1 B0 — this activation registered its object in
    // `Shared::under_construction` (removed by `pop_activation`).
    bool registered_construction = false;
    // #2300 T7b — the activation's frame block (docs/design/interp-byte-
    // heap.md §1.6): its byte-representable parameters and locals live
    // there at `Variable::frame_offset`; `vars` holds the rest (class
    // objects until T7c, references, `this`). `frame.addr` 0: no block
    // (a frame with no such variable, or an evaluation outside any
    // function). Released when the activation ends.
    GuestAddr frame;
    const Function* fn = nullptr;
    // Frame blocks of OTHER frame records this activation reached (a
    // default argument's temporaries, evaluated at the call site; an
    // initialiser a sub-Machine evaluates — `Machine::aux_frame`), keyed
    // by the record's function (null: `Module::init_temps`).
    std::vector<std::pair<const Function*, GuestAddr>> aux_frames;
    // #2300 T7c-2c — RESULT OBJECTS ([class.copy.elision]/1,
    // [dcl.init.general]/16.6.1: a prvalue initialises its result object
    // directly). A byte variable of this activation whose object is the
    // result object of a consumer outside it — an elided prvalue's slot,
    // the return object of a call whose caller lent its destination — is
    // built AT that destination: `placed` maps it to the address
    // (`frame_place` reads it first). `result_dst`: the address this
    // activation's caller lent for its return object (0: none).
    std::vector<std::pair<const Variable*, GuestAddr>> placed;
    GuestAddr result_dst;
};

// #1149/#1155 — THE exception object. [except.throw]/4 gives its
// lifetime to the runtime, and more than one thing can hold it at
// once: every handler activation that is running for it (a rethrow
// chain shares ONE object, [except.throw]/8), the throw that is in
// flight, and every live `std::exception_ptr` that captured it. So it
// is REFCOUNTED — `refs` counts holders, and the object is destroyed
// exactly once, when the last of them lets go: the last handler
// exiting by any means other than rethrowing (a rethrowing exit hands
// its reference to the in-flight unwind, which hands it to the next
// activation), an `exception_ptr` destructor or reassignment.
//
// `handle` is the `exception_ptr` handle the object was captured
// under, if `current_exception()` was ever called on it — a property
// of the OBJECT, not of an activation, so every activation in a
// rethrow chain answers the same handle, and the release that
// destroys the object is the one place the slot goes back to the free
// list, whichever holder was last (#1156).
struct ExcObject {
    Value value;                // the exception object itself (a cell)
    // #2300 T7c-2c review r1 F2 — or, for a class in bytes, the object
    // itself: an `Exception` block the throw operand's producer built its
    // result object in ([except.throw]/3 copy-initialises it, and a
    // prvalue initialises it directly: [dcl.init]/17.6.1). `value` is then
    // empty. Released with the record.
    GuestAddr at;
    TypePtr type = nullptr;     // its dynamic type
    long refs = 0;              // holders: activations + unwind + exception_ptrs
    long handle = 0;            // 1-based `captured_exceptions_` slot, 0 = none
    // #2300 T7c review r2 — the temporaries a `const T&` handler of a
    // POINTER type binds when the thrown pointer is converted to it
    // ([except.handle]/3.3: `catch (B* const& e)` of a thrown `C*` refers
    // to a `B*`, never into the `C*` object). They live as long as the
    // object, and are then RETIRED, never freed (`exc_release`): a guest
    // pointer that kept `&e` past the handler is a guest-level use after
    // the end of the temporary's lifetime, not host UB in the interpreter
    // (the #451 rule `Shared::heap` follows).
    std::vector<std::unique_ptr<Value>> converted;
    // (For an object in bytes the temporary is the HANDLER's, not the
    // object's: #2300 T7d-4 review r1 S2, `KPopException`.)
};

// One entry on the unified control stack: either a continuation to run, or
// a frame marker that scopes cleanup / loops / activations and is the
// target of abnormal-completion unwinding.
struct Ctrl {
    enum Tag {
        // descend
        EvalRV, EvalPlace, ExecStmt,
        // expression continuations
        KConvert, KDynCast, KTypeId, KLToR, KBinRhs, KBinComb, KAndRhs,
        KOrRhs, KUnaryVal,
        KIncDec, KAddrOf, KDeref, KAssignLhs, KAssignStore, KPlaceInit, KAssignLend,
        KTernary, KNarrow,
        KTernaryPlace, KCallArg,
        KFieldBase, KMemPtrIdx, KMemPtrBase,
        KSubIndex, KSubBase, KMaterialize, KDerefPlace, KReadPlace,
        KConstructArg, KConstructFinish,
        KNewAlloc, KNewCtorArg, KNewFinish, KNewPlace, KNewCopy,
        KNewArrayCtor, KNewArrayPlace, KNewInitGuard, KNewInitProgress,
        KDelete, KCallTarget,
        KVCallThis, KVCallArg, KCallPlace, KContract,
        // statement continuations
        KVarBind, KRet, KIfBranch, KLoopHead, KLoopCheck, KForStep,
        KResumeUnwind, KThrow, KPopException, KUnbindTemps, KCtorProgress,
        KRestoreConstantEvaluation, KEndLifetime, KZeroFill,
        // #2300 T7d-2b — the vptr stores; a thunk's covariant return
        KInitVPtrs, KRetAdjust,
        // frame markers
        FActivation, FScope, FLoop, FTry, FContract,
    } tag;
    const IrNode* node = nullptr;   // descend target / pending node
    const IrNode* aux = nullptr;    // else-branch / loop body / rhs
    Value held;                     // binop lhs, etc.
    Place place;                    // assign dest
    TypePtr type = nullptr;         // convert/result type; activation ret type
    BinOp binop{};
    UnOp unop{};
    // #2300 T7c-2c — a store that lent its destination to its initializer:
    // `Machine::result_lends_`'s size before the lend; the store drops
    // every lend above it (one the initializer did not consume).
    std::uint32_t lend_mark = 0xffffffffu;
    std::size_t idx = 0;            // call/ctor arg index
    std::size_t base_idx = 0;       // New: first ctor-arg child index; KAssignLhs / KAssignStore of a placement: its lend serial (#2097)
    std::vector<Value> args;        // call arg accumulator
    const Function* callee = nullptr;
    bool flag = false;              // KConvert: __builtin_bit_cast marker
    std::string_view label;         // KResumeUnwind: saved Goto label
    Variable* nrvo = nullptr;       // KResumeUnwind: saved Return NRVO var
    // KResumeUnwind: saved Throw object (#1155). A cleanup that runs
    // mid-unwind can itself throw and catch an exception of its own;
    // the reference the suspended unwind holds rides here so the inner
    // throw cannot adopt (or destroy) the object still in flight.
    ExcObject* exc = nullptr;
};

// Abnormal-completion signal carried while `mode_ == Unwinding`.
struct Unwind {
    enum Kind { Return, Break, Continue, Goto, Throw } kind = Return;
    Value value;
    std::string_view label;   // Goto target
    TypePtr thrown_type = nullptr;   // Throw: dynamic type of the thrown object
    // NRVO (#460): the returned block-local whose scope-exit dtor is
    // elided while this Return unwinds — its value IS the return
    // value, so destroying it would kill the object being returned.
    Variable* nrvo = nullptr;
    // Throw (#1155): the exception object being RE-RAISED — a bare
    // `throw;` or `rethrow_exception(p)`, which raise the object that
    // already exists instead of building one. The unwind HOLDS one
    // reference on it and hands that reference to the activation that
    // catches it; null for a fresh `throw x;`, whose object the
    // handler activation creates.
    ExcObject* exc = nullptr;
};

// #2300 T7b — one entry of the host handle table (`Shared::host_handles`).
struct HostHandle {
    enum Kind : std::uint8_t { None, File, Dir };
    void* host = nullptr;
    Kind kind = None;
    bool open = false;
};

// Process-level shared state (§3 partition). Every Machine — entry and
// nested — points at one of these; nested machines see the same globals,
// heap, and string pool as the top-level run.
// #2300 T7d-3 — the path of a derived -> base conversion (Machine::up_path):
// the last virtual base on it (null: none) and the static offset after it.
// `found` false: no such base, or an ambiguous one.
struct UpPathRec {
    bool found = false;
    const Class* vbase = nullptr;
    std::int64_t rest = 0;
};

struct Shared {
    // #2300 T7a — guest memory: the virtual address space and the byte
    // codec (guest_memory.h). Created on first use from the module's
    // target (`Machine::mem`).
    std::unique_ptr<GuestMemory> memory;
    // #2300 T7c-2c review r1 F2 — a coroutine frame in bytes, by address:
    // its frame class (a `coroutine_handle` holds it as a `void*`). Filed
    // by the ramp's `__cpplet_set_current_frame(__frame)`.
    std::unordered_map<std::uint64_t, Class*> coro_frames;
    // #2300 T7b — the namespace-scope variables of byte-representable
    // type live in ONE static block (`global_block`), laid out in
    // declaration order at `global_off` and zero-initialised as a whole
    // before any initialiser runs ([basic.start.static]/2); `global_done`
    // holds the ones whose initialisation started (the rest still read
    // their zero). A function-local `static` of such a type gets a static
    // block of its own (`static_bytes`).
    GuestAddr global_block;
    bool global_laid_out = false;
    std::unordered_map<const GlobalVar*, std::uint64_t> global_off;
    std::unordered_set<const GlobalVar*> global_done;
    std::unordered_map<const Variable*, GuestAddr> static_bytes;
    // #2300 T7d-4 review r1 S4 — the sealed static character blocks the
    // contract-violation handler's `comment` / `file` arguments name, one
    // per (character type, text): a violation re-raised in a loop reuses
    // its strings instead of allocating new ones each time.
    std::map<std::pair<TypePtr, std::string>, GuestAddr> contract_texts;
    std::unordered_map<const GlobalVar*, std::unique_ptr<Value>> globals;
    // Function references designate functions, not frame-local binding
    // temporaries. One stable carrier per function survives every call.
    std::unordered_map<const Function*, std::unique_ptr<Value>> function_designators;
    // [basic.start.dynamic]/2 — the startup loop's state
    // (`init_globals_eagerly`): while it runs, `init_turn` is the global
    // whose turn it is, and a LATER `ordered_dynamic_init` global an
    // initialiser reads gets a zero-initialised cell filed in
    // `deferred_dynamic` instead of being initialised out of order.
    bool ordered_init_active = false;
    const GlobalVar* init_turn = nullptr;
    std::unordered_set<const GlobalVar*> deferred_dynamic;
    std::vector<std::unique_ptr<std::vector<Value>>> heap;
    std::unordered_map<Value*, std::size_t> heap_array_count;
    // Issue #451 — `delete` recycles its block instead of leaking it.
    // `heap_index` maps a live block's base pointer back to its slot in
    // `heap`; `heap_free` lists the slots of freed blocks, bucketed by
    // the block's SIZE (its high-water element count; #2048: ordered, so
    // a request is served best-fit by `lower_bound`). A reused block
    // never reallocates (which would move its base pointer): it serves
    // any request no larger than its size and never shrinks, so every
    // cell a stale pointer can reach stays a live host object. The
    // block's storage is deliberately NOT released: a guest
    // use-after-free must stay a guest-level bug, not host UB inside
    // the interpreter (and see `free_block` for why the cells'
    // interiors are not released yet either).
    std::unordered_map<Value*, std::size_t> heap_index;
    std::map<std::size_t, std::vector<std::size_t>> heap_free;
    // #2264 — the cells a placement new displaced or must not free
    // (`PlacementPark`): kept, never freed, so a stale guest pointer
    // into them stays a guest-level bug (the #451 rule above).
    PlacementPark placement_park;
    std::vector<std::unique_ptr<std::vector<Value>>> string_pool;
    std::unordered_map<const IrNode*, Value*> string_pool_index;
    // #2300 T7a — string literals in bytes (one static block per node).
    std::unordered_map<const IrNode*, GuestAddr> string_bytes_index;
    // #1696 — array-typed literals (a reference to array bound to a
    // string literal): the literal's array OBJECT, one per node.
    std::vector<std::unique_ptr<Value>> string_array_pool;
    std::unordered_map<const IrNode*, Value*> string_array_index;
    // #626 — interned per-type `std::type_info` cells, keyed by the
    // type's identity spelling (IrNode::text for the static form, the
    // dynamic class's name for the runtime form). Pointer identity of
    // the cell IS type identity — that's what type_info::operator==
    // compares. Name char blocks live in `string_pool` alongside the
    // literal blocks.
    std::unordered_map<std::string, Value*> typeinfo_cells;
    // #2300 T5 — a soft-format literal's value, parsed from its spelling
    // ONCE per run (the decimal conversion is an arbitrary-precision
    // division; a literal in a loop must not repeat it).
    std::unordered_map<const IrNode*, SoftFloat> soft_literals;
    std::vector<std::unique_ptr<Value>> typeinfo_pool;
    std::int64_t typeinfo_next_id = 1;
    // #2300 T7d-2b — the RTTI objects in bytes, one per type spelling.
    std::unordered_map<std::string, GuestAddr> rtti_objects;
    bool rtti_shape_checked = false;
    // #2300 T7d-3 — `Machine::up_path` per (from, to) class pair: the path
    // of a derived -> base conversion is a property of the two classes.
    std::map<std::pair<const Class*, const Class*>, UpPathRec> up_paths;
    // #2300 T7d-3 review r1 B0 — the objects UNDER CONSTRUCTION, keyed by
    // address: each complete object with virtual bases whose most-derived
    // constructor is running (registered at its entry, removed when that
    // activation ends, normally or by an exception). Before a constructor's
    // `InitVPtrs` a `this` converted to a virtual base ([class.cdtor]/3) —
    // wherever the conversion runs, a helper the constructor calls
    // included — is answered from this table by the object's ADDRESS (no
    // stack scan): the complete class's layout places the virtual base.
    // (Review r2: `stored` lists the subobjects — address, class — whose
    // constructor or destructor has run its `InitVPtrs`: from then on that
    // subobject's vptr is its own, and bytes that do not serve it are a
    // corrupted or forged vptr, never the window.)
    struct UnderConstruction {
        std::uint64_t addr = 0;
        std::uint64_t size = 0;
        const Class* cls = nullptr;
        std::vector<std::pair<std::uint64_t, const Class*>> stored;
    };
    std::vector<UnderConstruction> under_construction;
    // Issue #452 — element count of every contiguous block the
    // interpreter hands the guest a pointer into (heap allocations and
    // string-literal cells), keyed by the block's BASE cell. Read only
    // by `ptr_val`, and only on an EXACT key hit, to stamp
    // `Value::prov_base` / `prov_count` onto the pointer it mints; the
    // bounds check downstream then works off the pointer's own
    // provenance and never consults this map. That exactness is the
    // whole point — the reverted first attempt looked a pointer up by
    // address proximity (nearest registered base below it), which
    // mis-attributed pointers into unregistered storage according to
    // the host allocator's layout and trapped legal programs at random.
    std::unordered_map<Value*, std::size_t> block_extent;
    // CB-145 — `static T x;` inside a function body. The slot lives in
    // a stable cell on Shared instead of the call-frame env so `&x`
    // stays the same across calls, and the initializer runs exactly
    // once (gated by `static_inited`). Critical for the per-template-
    // instance tag idiom: `tag<int>()` and `tag<double>()` get
    // distinct Variables (their `&x` differ — distinct per T), while
    // repeated `tag<int>()` calls return the same address.
    std::unordered_map<const Variable*, std::unique_ptr<Value>> static_locals;
    std::unordered_set<const Variable*> static_inited;
    // [basic.start.term]/1 (#640) — the function-local statics whose
    // declaration was actually reached, in the order it happened.
    // Destroyed in reverse at program exit. (This is order of START
    // of initialisation; the standard says order of COMPLETION, which
    // differs only when one static's initialiser constructs another.)
    std::vector<const Variable*> static_init_order;
    // RuntimeHost lives on Shared (not per-Machine) because every
    // thread in a Process shares one IO/FS view. nullptr means
    // intrinsics fall back to direct host stdio or surface as
    // Placeholder (filesystem ops).
    RuntimeHost* runtime_host = nullptr;
    // #2300 T7b — the host handle table (docs/design/interp-byte-heap.md
    // §1.5): handle address -> the host object (an open file, a
    // directory walk) `runtime_host` returned. The guest holds only the
    // address (as its `std::FILE*` / `__cpplet_DIR*` value: a block of
    // its own in the code region). Addresses are never reused, so a
    // closed handle stays closed.
    std::unordered_map<std::uint64_t, HostHandle> host_handles;
    // #906 — machine steps taken by every Machine sharing this run's
    // state. Lives on Shared, not on Machine, for exactly the reason
    // `runtime_host` does: the count must span main, spawned threads and
    // every nested sub-machine, because "did this program actually run"
    // is a property of the run, not of one Machine. No `RuntimeHost`
    // intrinsic addresses it, so a guest cannot forge it — see
    // execution_liveness.h and the design in #901.
    std::uint64_t transitions = 0;
    // #2048 — the CPPLET_HEAP_STATS census (`print_heap_census` below).
    // Written only when the knob is on: the alloc path pays one
    // static-bool read otherwise. `heap_pointee` is parallel to `heap`
    // (the pointee type of the block's CURRENT allocation), the counters
    // are cumulative over the run, and `stat_next_pow2` is the next
    // cumulative-cell threshold that prints a trajectory line.
    std::vector<TypePtr> heap_pointee;
    std::uint64_t stat_cells_allocated = 0;
    std::uint64_t stat_blocks_allocated = 0;
    std::uint64_t stat_blocks_reused = 0;
    std::uint64_t stat_byte_blocks = 0;   // #2300 T7a — heap blocks in bytes
    std::uint64_t stat_next_pow2 = 65536;   // 2^16
    // Returns true when the allocation crossed the next trajectory
    // threshold — the CALLER (a Machine, which knows its own control
    // and environment stacks, #2116) then prints the line.
    bool note_alloc(std::size_t idx, TypePtr pointee, std::size_t n,
                    bool reused);
};

// #2048 — CPPLET_HEAP_STATS=1: a census of the interpreter heap. One
// cached static bool, so an unset knob costs one branch per allocation.
bool heap_stats_enabled() {
    static const bool on = std::getenv("CPPLET_HEAP_STATS") != nullptr;
    return on;
}

double heap_stat_peak_rss_mb() {
#if defined(__cpplet__)
    return 0.0;
#else
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0.0;
#if defined(__APPLE__)
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0;
#endif
#endif
}

// Every `Value` held INSIDE `v` (the elements of a struct's / array's
// `ValueList`, recursively) — not `v` itself, which the caller counts
// as a top-level cell.
struct HeapNested {
    std::uint64_t cells = 0;      // Values inside nested ValueLists
    std::uint64_t cap = 0;        // their vectors' capacity, in Values
    std::uint64_t lists = 0;      // nested ValueLists (one host buffer each)
};
void heap_count_nested(const Value& v, HeapNested& out) {
    const auto* l = get_list_if(&v.payload);
    if (!l) return;
    ++out.lists;
    out.cells += l->size();
    out.cap += l->capacity();
    for (const Value& e : *l) heap_count_nested(e, out);
}

struct HeapCensus {
    std::uint64_t blocks = 0, live = 0, freed = 0, unindexed = 0;
    std::uint64_t free_sizes = 0;     // distinct sizes on the free list
    std::uint64_t live_cells = 0;     // registered extents of live blocks
    std::uint64_t live_slack = 0;     // cells of a live block past its extent
    std::uint64_t free_cells = 0;     // size() of freed / unindexed blocks
    std::uint64_t cap_cells = 0;      // capacity() of every block
    HeapNested nested_live, nested_free;
    std::uint64_t str_blocks = 0, str_cells = 0;
    std::uint64_t est_bytes = 0;
};

// #2116 — one row of the by-pointee-type breakdown (live blocks:
// cells = registered extent; freed blocks: cells = the block's size).
struct HeapTypeRow { std::uint64_t blocks = 0, cells = 0, nested = 0; };

HeapCensus take_heap_census(
        const Shared& sh,
        std::unordered_map<const Type*, HeapTypeRow>* live_by = nullptr) {
    HeapCensus c;
    c.blocks = sh.heap.size();
    c.free_sizes = sh.heap_free.size();
    std::vector<char> state(sh.heap.size(), 0);   // 1 live, 2 free
    for (const auto& kv : sh.heap_index)
        if (kv.second < state.size()) state[kv.second] = 1;
    for (const auto& kv : sh.heap_free)
        for (std::size_t idx : kv.second)
            if (idx < state.size()) state[idx] = 2;
    for (std::size_t i = 0; i < sh.heap.size(); ++i) {
        const auto& blk = sh.heap[i];
        if (!blk) continue;
        c.cap_cells += blk->capacity();
        if (state[i] == 1) {
            ++c.live;
            Value* base = const_cast<Value*>(blk->data());
            auto ext = sh.block_extent.find(base);
            std::size_t n = ext != sh.block_extent.end() ? ext->second
                                                         : blk->size();
            if (n > blk->size()) n = blk->size();
            c.live_cells += n;
            c.live_slack += blk->size() - n;
            const std::uint64_t before = c.nested_live.cells;
            for (const Value& v : *blk) heap_count_nested(v, c.nested_live);
            if (live_by) {
                const Type* t = i < sh.heap_pointee.size()
                                    ? sh.heap_pointee[i] : nullptr;
                HeapTypeRow& r = (*live_by)[t];
                ++r.blocks;
                r.cells += n;
                r.nested += c.nested_live.cells - before;
            }
        } else {
            if (state[i] == 2) ++c.freed; else ++c.unindexed;
            c.free_cells += blk->size();
            for (const Value& v : *blk) heap_count_nested(v, c.nested_free);
        }
    }
    for (const auto& blk : sh.string_pool) {
        if (!blk) continue;
        ++c.str_blocks;
        c.str_cells += blk->capacity();
    }
    // Estimated host bytes of the heap: every top-level and nested cell
    // the vectors hold room for, plus one `std::vector` header per heap
    // block (a nested ValueList's header lives inside its parent cell's
    // variant, so it is already in sizeof(Value)).
    c.est_bytes = (c.cap_cells + c.nested_live.cap + c.nested_free.cap)
                      * sizeof(Value)
                  + c.blocks * sizeof(std::vector<Value>);
    return c;
}

// The teardown census: one `[heap-stat]` summary line plus the top-10
// pointee types of the LIVE blocks by cells (top-level + nested).
void print_heap_census(const Shared& sh) {
    const HeapCensus c = take_heap_census(sh);
    std::fprintf(stderr,
        "[heap-stat] blocks=%llu live=%llu free=%llu unindexed=%llu "
        "live_cells=%llu live_slack=%llu free_cells=%llu cap_cells=%llu "
        "nested_live=%llu nested_free=%llu nested_lists=%llu "
        "strpool=%llu/%llu sizeof(Value)=%zu est_bytes=%llu "
        "allocs=%llu reused=%llu cum_cells=%llu peak_rss_mb=%.0f\n",
        (unsigned long long)c.blocks, (unsigned long long)c.live,
        (unsigned long long)c.freed, (unsigned long long)c.unindexed,
        (unsigned long long)c.live_cells, (unsigned long long)c.live_slack,
        (unsigned long long)c.free_cells, (unsigned long long)c.cap_cells,
        (unsigned long long)c.nested_live.cells,
        (unsigned long long)c.nested_free.cells,
        (unsigned long long)(c.nested_live.lists + c.nested_free.lists),
        (unsigned long long)c.str_blocks, (unsigned long long)c.str_cells,
        sizeof(Value), (unsigned long long)c.est_bytes,
        (unsigned long long)sh.stat_blocks_allocated,
        (unsigned long long)sh.stat_blocks_reused,
        (unsigned long long)sh.stat_cells_allocated,
        heap_stat_peak_rss_mb());
    // #2300 T7a — guest memory in bytes (the virtual address space).
    if (sh.memory) {
        GuestMemory& gm = *sh.memory;
        std::fprintf(stderr,
            "[heap-stat] bytes: live_blocks=%llu live_bytes=%llu "
            "peak_bytes=%llu allocations=%llu heap_byte_blocks=%llu "
            "cell_proxies=%llu overlays=%llu\n",
            (unsigned long long)gm.space().live_blocks(),
            (unsigned long long)gm.space().live_bytes(),
            (unsigned long long)gm.space().peak_bytes(),
            (unsigned long long)gm.space().total_allocations(),
            (unsigned long long)sh.stat_byte_blocks,
            (unsigned long long)gm.proxies(),
            (unsigned long long)gm.overlay_count());
    }
    // Top-10 by pointee type (the type of the block's last allocation):
    // first the LIVE blocks (cells = registered extent), then the FREED
    // ones the heap still retains (cells = the block's size).
    struct Row { std::uint64_t blocks = 0, cells = 0, nested = 0; };
    std::unordered_map<const Type*, std::string> spelled;
    auto spell = [&](std::size_t idx) -> const std::string& {
        const Type* t = idx < sh.heap_pointee.size() ? sh.heap_pointee[idx]
                                                     : nullptr;
        auto sp = spelled.find(t);
        if (sp == spelled.end()) {
            // The interpreter's own type printer (`render_type`, the one
            // its trap messages use): no stream, so this TU keeps no
            // call into the stream library's body-less stubs.
            std::string s = t ? render_type(*t) : std::string("<untyped>");
            if (s.size() > 90) { s.resize(87); s += "..."; }
            sp = spelled.emplace(t, std::move(s)).first;
        }
        return sp->second;
    };
    auto print_rows = [&](const char* what, std::map<std::string, Row>& by) {
        std::vector<std::pair<std::string, Row>> rows(by.begin(), by.end());
        std::sort(rows.begin(), rows.end(),
                  [](const std::pair<std::string, Row>& a,
                     const std::pair<std::string, Row>& b) {
            const std::uint64_t ta = a.second.cells + a.second.nested;
            const std::uint64_t tb = b.second.cells + b.second.nested;
            if (ta != tb) return ta > tb;
            return a.first < b.first;
        });
        if (rows.size() > 10) rows.resize(10);
        for (const auto& row : rows)
            std::fprintf(stderr,
                "[heap-stat]   %-4s %10llu cells %10llu nested %8llu blocks  %s\n",
                what, (unsigned long long)row.second.cells,
                (unsigned long long)row.second.nested,
                (unsigned long long)row.second.blocks, row.first.c_str());
    };
    std::map<std::string, Row> live_by, free_by;
    for (const auto& kv : sh.heap_index) {
        const std::size_t idx = kv.second;
        if (idx >= sh.heap.size() || !sh.heap[idx]) continue;
        const auto& blk = *sh.heap[idx];
        Row& r = live_by[spell(idx)];
        ++r.blocks;
        auto ext = sh.block_extent.find(kv.first);
        r.cells += ext != sh.block_extent.end() ? ext->second : blk.size();
        HeapNested nn;
        for (const Value& v : blk) heap_count_nested(v, nn);
        r.nested += nn.cells;
    }
    for (const auto& kv : sh.heap_free)
        for (std::size_t idx : kv.second) {
            if (idx >= sh.heap.size() || !sh.heap[idx]) continue;
            const auto& blk = *sh.heap[idx];
            Row& r = free_by[spell(idx)];
            ++r.blocks;
            r.cells += blk.size();
            HeapNested nn;
            for (const Value& v : blk) heap_count_nested(v, nn);
            r.nested += nn.cells;
        }
    print_rows("live", live_by);
    print_rows("free", free_by);
}

// #2116 — what the ALLOCATING Machine holds outside the heap, for the
// trajectory line: its control stack (`ctrl_`, with the Values its
// frames carry in `held` / `args`), its environment stack (`envs_`:
// one Env per activation: the locals and temporaries bound in it and
// every cell nested inside those locals), the [except.ctor] progress
// sets, and the live exception objects. A leak the heap census cannot
// see — a frame or a temporary that is never popped, a scope's locals
// that outlive it — shows here as a depth that grows with the run.
struct MachineStat {
    std::uint64_t ctrl = 0, ctrl_vals = 0, envs = 0, env_vars = 0,
                  env_nested = 0, constructed = 0, exc_objects = 0;
};

// One trajectory line per power of two of cumulative allocated cells up
// to 2^24, then one per further 2^24 cells (#2116: a runaway at GB/min
// must leave a curve, not two points), so a run the OOM killer ends
// still leaves how it got there in the log. `ms` = the allocating
// Machine's stacks; the top-5 LIVE pointee types follow on their own
// `[heap-stat]   traj` lines. `why` = what crossed a threshold: `cells`
// (cumulative allocation) or `depth` (the Machine's control or
// environment stack doubled — a runaway recursion or a frame leak
// allocates nothing on the heap, so it would never print otherwise).
void heap_stat_trajectory(const Shared& sh, const MachineStat& ms,
                          const char* why) {
    std::unordered_map<const Type*, HeapTypeRow> live_by;
    const HeapCensus c = take_heap_census(sh, &live_by);
    std::fprintf(stderr,
        "[heap-stat] at=%s cum_cells=%llu allocs=%llu reused=%llu blocks=%llu "
        "live=%llu free=%llu live_cells=%llu free_cells=%llu "
        "nested_live=%llu nested_free=%llu est_bytes=%llu "
        "free_sizes=%llu ctrl=%llu ctrl_vals=%llu envs=%llu "
        "env_vars=%llu env_nested=%llu constructed=%llu exc=%llu "
        "ptr_meta=%llu peak_rss_mb=%.0f\n",
        why, (unsigned long long)sh.stat_cells_allocated,
        (unsigned long long)sh.stat_blocks_allocated,
        (unsigned long long)sh.stat_blocks_reused,
        (unsigned long long)c.blocks, (unsigned long long)c.live,
        (unsigned long long)c.freed, (unsigned long long)c.live_cells,
        (unsigned long long)c.free_cells,
        (unsigned long long)c.nested_live.cells,
        (unsigned long long)c.nested_free.cells,
        (unsigned long long)c.est_bytes,
        (unsigned long long)c.free_sizes,
        (unsigned long long)ms.ctrl, (unsigned long long)ms.ctrl_vals,
        (unsigned long long)ms.envs, (unsigned long long)ms.env_vars,
        (unsigned long long)ms.env_nested,
        (unsigned long long)ms.constructed,
        (unsigned long long)ms.exc_objects,
        (unsigned long long)ptr_meta_table_size(),
        heap_stat_peak_rss_mb());
    std::vector<std::pair<const Type*, HeapTypeRow>> rows(live_by.begin(),
                                                          live_by.end());
    std::sort(rows.begin(), rows.end(),
              [](const std::pair<const Type*, HeapTypeRow>& a,
                 const std::pair<const Type*, HeapTypeRow>& b) {
        const std::uint64_t ta = a.second.cells + a.second.nested;
        const std::uint64_t tb = b.second.cells + b.second.nested;
        if (ta != tb) return ta > tb;
        return a.second.blocks > b.second.blocks;
    });
    if (rows.size() > 5) rows.resize(5);
    for (const auto& row : rows) {
        std::string t = row.first ? render_type(*row.first)
                                  : std::string("<untyped>");
        if (t.size() > 90) { t.resize(87); t += "..."; }
        std::fprintf(stderr,
            "[heap-stat]   traj %10llu cells %10llu nested %8llu blocks  %s\n",
            (unsigned long long)row.second.cells,
            (unsigned long long)row.second.nested,
            (unsigned long long)row.second.blocks, t.c_str());
    }
}

// CPPLET_HEAP_STATS bookkeeping for one allocation into heap slot `idx`
// (called by `alloc_block` only with the knob on). True = a trajectory
// line is due; `alloc_block` prints it with its Machine's stacks.
bool Shared::note_alloc(std::size_t idx, TypePtr pointee, std::size_t n,
                        bool reused) {
    if (heap_pointee.size() <= idx) heap_pointee.resize(idx + 1);
    heap_pointee[idx] = pointee;
    stat_blocks_allocated += 1;
    if (reused) stat_blocks_reused += 1;
    stat_cells_allocated += n;
    if (stat_cells_allocated < stat_next_pow2) return false;
    constexpr std::uint64_t kLinearStep = std::uint64_t(1) << 24;
    while (stat_next_pow2 <= stat_cells_allocated)
        stat_next_pow2 = stat_next_pow2 < kLinearStep
                             ? stat_next_pow2 * 2
                             : stat_next_pow2 + kLinearStep;
    return true;
}

class Scheduler;   // forward decl — Machine carries a back-pointer

// #2300 T7b — the frame records (docs/design/interp-byte-heap.md §1.6).
// A variable lives in a frame when it is an automatic object of byte-
// representable type: not a reference (a register), not `this` (a
// prvalue), not a class object (cells until T7c), not static or
// thread_local (blocks of their own).
bool frame_var(const Module& m, const Variable* v) {
    return v && v->type && !v->is_static && !v->is_thread_local
           && GuestMemory::byte_repr(m.target, v->type);
}
// Append `v` to a record being laid out: at its type's target alignment.
void frame_add(const Module& m, const Variable* v, const Function* owner,
               std::uint64_t& off, std::uint64_t& al) {
    const std::uint64_t a = static_cast<std::uint64_t>(type_byte_align(m.target, v->type));
    const std::uint64_t sz = static_cast<std::uint64_t>(type_byte_size(m.target, v->type));
    if (a > 1) off = (off + a - 1) / a * a;
    v->frame_offset = static_cast<std::int64_t>(off);
    v->frame_owner = owner;
    off += sz;
    if (a > al) al = a;
}
// The frame record of `fn`: parameters first, then the locals
// (temporaries included) in declaration order.
void layout_frame_record(const Module& m, const Function& fn) {
    std::uint64_t off = 0, al = 1;
    for (std::size_t i = 0; i < fn.params.size(); ++i) {
        const Variable* p = fn.params[i].get();
        if (i == 0 && fn.owning_class && p && p->name == "this") continue;
        // #2300 T7c-2c — a by-value parameter of a class passed by address
        // (D2') is no object of this frame: its register holds the
        // caller's `&temp`, as a reference's holds its referent.
        if (p && p->type && p->type->kind == TypeKind::Struct && p->type->class_def
            && p->type->class_def->passed_by_address == 1)
            continue;
        if (frame_var(m, p)) frame_add(m, p, &fn, off, al);
    }
    for (const auto& l : fn.locals)
        if (frame_var(m, l.get())) frame_add(m, l.get(), &fn, off, al);
    fn.frame.size = off;
    fn.frame.align = al;
    fn.frame.valid = true;
}
// The record of `Module::init_temps` (owner null): a namespace-scope
// initialiser's temporaries.
void layout_init_temps_record(const Module& m) {
    std::uint64_t off = 0, al = 1;
    for (const auto& t : m.init_temps)
        if (frame_var(m, t.get())) frame_add(m, t.get(), nullptr, off, al);
    m.init_temps_frame.size = off;
    m.init_temps_frame.align = al;
    m.init_temps_frame.valid = true;
}
// Every record of the module, once, before anything runs: a variable is
// reached from outside its own activation too (a `static_assert` inside a
// body is evaluated before the program runs; a default argument's
// temporaries at the call site), and its slot must already be known.
void layout_frames(const Module& m) {
    for (const auto& f : m.functions)
        if (f && !f->frame.valid) layout_frame_record(m, *f);
    if (!m.init_temps_frame.valid) layout_init_temps_record(m);
}

class Machine {
public:
    // Entry-point ctor: owns its Shared state.
    Machine(const Module* m, const SymbolTable* st)
        : module_(m), symbols_(st),
          shared_owned_(std::make_unique<Shared>()), shared_(shared_owned_.get()) {
        (void)symbols_; (void)module_;
    }
    // Nested ctor: borrows the parent's Shared state (globals/heap/pools)
    // AND the parent's `thread_local` view. A sub-Machine (global /
    // field initialiser, coroutine ramp, destructor, contract handler)
    // runs on behalf of the SAME guest thread as its parent, so it must
    // see the parent's thread-local cells — otherwise a write to a
    // `thread_local` from inside such a run lands in the sub-Machine's
    // own map and is discarded when it dies (#450). A Scheduler-spawned
    // Machine is a genuinely different guest thread and keeps its own.
    // The `Nested` tag keeps this from reading (and binding) as a copy
    // constructor.
    struct Nested {};
    Machine(Machine& parent, Nested)
        : module_(parent.module_), symbols_(parent.symbols_),
          shared_(parent.shared_), tls_host_(&parent.tls_host()) {
        const_eval_ = parent.const_eval_;
        (void)symbols_; (void)module_;
    }
    // Mark this Machine as performing a compile-time (constant)
    // evaluation — see `const_eval_`.
    void set_constant_evaluation(bool on) { const_eval_ = on; }
    // #2319 — a constant evaluation refuses the undefined behaviour a
    // run wraps (signed overflow); see `EvalMode` (interp_ops.h).
    EvalMode eval_mode() const {
        EvalMode m;
        m.constant = const_eval_;
        return m;
    }
    // Scheduled ctor: borrows Shared + plugged into a Scheduler that owns
    // multiple Machines (each a cooperative thread).
    Machine(const Module* m, const SymbolTable* st, Shared* shared,
            Scheduler* sched)
        : module_(m), symbols_(st), shared_(shared), sched_(sched) {
        (void)symbols_; (void)module_;
    }

    Value run_entry(const Function& fn, const std::vector<Value>& args) {
        Value out;
        if (run_entry_uncaught(fn, args, out))
            throw std::runtime_error(
                "terminate called after throwing an instance of '"
                + render_type_or_unknown(uw_.thrown_type) + "'");
        return out;
    }

    // Run to completion; returns true (and leaves the machine in Unwinding/
    // Throw) if an exception escaped the entry function uncaught. Lets the
    // coroutine resume path run `promise.unhandled_exception()` instead of
    // terminating.
    bool run_entry_uncaught(const Function& fn, const std::vector<Value>& args,
                            Value& out) {
        enter_function(fn, args);
        trampoline();
        out = result_;
        return unwinding_ && uw_.kind == Unwind::Throw;
    }

    // --- scheduler-facing API: prepare(thread) + resume() until yielded ---
    // Push the entry activation but DO NOT run the trampoline. Pairs with
    // resume() so the scheduler can drive multiple Machines cooperatively.
    void prepare(const Function& fn, const std::vector<Value>& args) {
        // #980 — the true guest entry (main, or a spawned thread's start
        // function): no call site to park, so force "<entry>" rather
        // than trust whatever `g_step_node` last held.
        enter_function(fn, args, /*most_derived=*/true, /*is_entry=*/true);
    }
    void resume() { suspended_ = false; trampoline(); }
    bool finished_ok() const { return ctrl_.empty() && !suspended_; }
    bool terminated_by_throw() const {
        return ctrl_.empty() && unwinding_ && uw_.kind == Unwind::Throw;
    }
    int  wait_tid() const { return wait_tid_; }
    void clear_wait() { wait_tid_ = -1; }
    // Self-tid: the Scheduler stamps this on `spawn()` so the
    // `__cpplet_thread_current_tid` intrinsic (used by
    // `std::this_thread::get_id`) can read it back. Defaults to -1
    // for Machines that don't belong to a Scheduler.
    int  self_tid() const { return self_tid_; }
    void set_self_tid(int t) { self_tid_ = t; }
    // Does this Machine wait for a mutex word (a cell, or #2300 T7c-2c a
    // word in bytes — a `std::mutex` member of an object in bytes)?
    bool waits_on_mutex() const {
        return wait_mutex_ != nullptr || wait_mutex_word_.addr != 0;
    }
    bool mutex_word_free() {
        if (wait_mutex_) return to_int(*wait_mutex_) == 0;
        return to_int(gmem().load(wait_mutex_t_, wait_mutex_word_, boom_fail())) == 0;
    }
    // Acquire-on-wake: scheduler observed the word free and flipped it
    // to held atomically before resuming us; clear the wait.
    void acquire_mutex() {
        if (wait_mutex_) { wait_mutex_->payload = Wide::from_i64(1); }
        else if (wait_mutex_word_.addr != 0)
            gmem().store(wait_mutex_t_, wait_mutex_word_,
                         make_int_value(tinfo(), wait_mutex_t_, Wide::from_i64(1)),
                         boom_fail());
        wait_mutex_ = nullptr;
        wait_mutex_word_ = GuestAddr{};
    }
    Value result_value() const { return result_; }
    // #2300 T7b — the guest thread this Machine runs has finished.
    void end_thread() { release_thread_storage(); }
    TypePtr uncaught_throw_type() const { return uw_.thrown_type; }

    // Bridges to the Scheduler (out-of-line below — Scheduler is forward-
    // declared at the top of this anon namespace).
    int  sched_spawn(const Function& fn, const std::vector<Value>& args);
    bool sched_thread_done(int tid) const;

    // [basic.start.dynamic] (#483) — materialise every namespace-scope
    // global once, in declaration order, before the entry point runs.
    // `global_slot` alone is lazy-on-first-READ, which diverges twice
    // from C++: a global nobody reads never runs its ctor at all (the
    // registrar pattern `Reg r;` whose whole point is the side effect),
    // and cross-global init order becomes access order. Touching each
    // slot here fixes both; the lazy path stays as-is and simply finds
    // the cell already present. `thread_local` globals are deliberately
    // skipped — their dynamic init is per-thread on first use.
    //
    // [basic.start.static]/2 — zero-initialisation precedes every
    // dynamic one: an initialiser that reads a LATER global whose own
    // initialiser is dynamic (`GlobalVar::ordered_dynamic_init`) sees
    // its zero-initialised cell, and that global is initialised over
    // the SAME cell when its turn comes (`global_slot`).
    void init_globals_eagerly() {
        if (!module_) return;
        shared_->ordered_init_active = true;
        for (const auto& g : module_->globals) {
            if (!g || g->is_thread_local || g->definition_on_use) continue;
            shared_->init_turn = g.get();
            const bool bytes = global_in_bytes(g.get());
            if (shared_->deferred_dynamic.erase(g.get())) {
                run_global_init(g.get(), bytes ? nullptr
                                               : shared_->globals.at(g.get()).get());
            } else if (bytes) {
                Place pl;
                global_place(g.get(), pl);
            } else {
                global_slot(g.get());
            }
        }
        shared_->ordered_init_active = false;
        shared_->init_turn = nullptr;
        shared_->deferred_dynamic.clear();
    }

    // Read a lowered once-flag without materialising its cell: a guard
    // that was never reached has no entry and reads false (#651).
    bool guard_is_set(const Variable* g) {
        if (var_in_bytes(g)) {   // #2300 T7b — a static in bytes
            auto b = shared_->static_bytes.find(g);
            if (b == shared_->static_bytes.end()) return false;
            return to_bool(gmem().load(g->type, b->second, boom_fail()));
        }
        auto it = shared_->static_locals.find(g);
        if (it == shared_->static_locals.end() || !it->second) return false;
        return to_bool(*it->second);
    }

    // [basic.start.term]/1 (#640) — destroy every function-local
    // `static` that was actually constructed, in reverse order of
    // construction, after the entry point returns. `static_init_order`
    // is the run-time record of which declarations were reached (a
    // static in a never-called function is never destroyed); the
    // Module side only supplies the per-object dtor statement.
    // Runs on the main thread's Machine — its `Shared` owns the static
    // cells — with a fresh env: the objects live in
    // `Shared::static_locals`, not in any call frame.
    void run_static_local_dtors() {
        if (!module_ || module_->static_local_dtors.empty()) return;
        const auto& order = shared_->static_init_order;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            // #2175 — EVERY entry filed under the declaration, in
            // filing order: a static reference files the temporary it
            // binds under its own name (`wrap_static_local_once`).
            for (const auto& d : module_->static_local_dtors) {
                if (d.object != *it || !d.stmt) continue;
                // Reaching the declaration is not constructing the
                // object: an initializer that threw left the once-flag
                // false and there is nothing to destroy (#651).
                if (d.guard && !guard_is_set(d.guard)) continue;
                envs_.push_back({});
                push(xs(d.stmt.get()));
                trampoline();
                pop_activation();
            }
        }
    }

    // #2300 T7d-1 — the characters `__cpplet_static_assert_message` read.
    std::string static_assert_message_;
    bool have_static_assert_message_ = false;

    // Evaluate a standalone rvalue expression to completion (used for
    // global initializers). No activation/return — the trampoline ends
    // when the single expression's konts drain.
    // `self_var` / `self_obj` seed the one binding a default member
    // initializer can need: the object being constructed, so an
    // initializer naming a sibling member reads it (#680).
    // `self_at` (#2300 T7c): the object under construction is in bytes.
    // `result_at` (#2300 T7c-2c review r1 F2): the bytes of an object of
    // type `result_t` this evaluation initialises (a namespace-scope or
    // thread_local variable, a member's default initializer): the
    // initializer's producers build their result object there.
    Value eval_standalone(const IrNode& expr,
                          const Variable* self_var = nullptr,
                          Value* self_obj = nullptr,
                          const GuestAddr* self_at = nullptr,
                          const GuestAddr* result_at = nullptr,
                          TypePtr result_t = nullptr) {
        // #2300 T7b — its temporaries (a namespace-scope initialiser's
        // `Module::init_temps`, or another function's) are frame blocks
        // of this evaluation's activation (`aux_frame`), released at its
        // end.
        layout_init_temps();
        const std::size_t depth = envs_.size();
        envs_.push_back({});
        if (result_at && result_t && (result_t->kind == TypeKind::Struct || result_t->kind == TypeKind::Array)
            && byte_repr(result_t))
            // A constructor call that IS the initializer (`T g = src;`,
            // `T g(7);`: its slot is the object, #2408) builds there too.
            collect_lends(&expr, *result_at, result_t,
                          expr.kind == IrKind::Construct && expr.callee
                              ? expr.var_ref : nullptr);
        if (self_var && (self_obj || self_at)) {
            Value tv; tv.type = self_var->type;
            if (self_at) tv.payload = *self_at;
            else tv.payload = self_obj;
            // #2300 T7b — a pointer variable of a frame record is bytes.
            if (Place bp; var_bytes(self_var, bp))
                store_var_bytes(bp, std::move(tv));
            else
                envs_.back().vars[self_var] = std::move(tv);
        }
        push(ev(&expr));
        trampoline();
        Value r = reg_;
        if (envs_.size() == depth + 1 && ctrl_.empty()) pop_activation();
        return r;
    }

private:
    std::vector<Env> envs_;
    std::vector<Ctrl> ctrl_;
    // #2097 / #2264 — the storage a pending placement new lends to the
    // callee temp its by-value call initializer is constructed as
    // (`KPlaceInit`, armed by `arm_call_lend`, consumed by
    // `construct_slot`, which builds the object in `dst` itself).
    struct PlaceLend {
        Value* dst = nullptr;              // the placement's storage cell
        const Variable* var = nullptr;     // the callee temp the prvalue is
                                           // built as (null until known)
        const IrNode* call = nullptr;      // the by-value Call whose activation
                                           // the lend waits for (null once known)
        std::size_t call_depth = 0;        // envs_.size() that Call runs from
        std::size_t depth = 0;             // envs_.size() of `var`'s frame
        std::size_t mark = 0;              // ctrl_.size() while the store pends:
                                           // its `KAssignLhs` is ctrl_[mark-1]
        std::size_t serial = 0;            // == that Ctrl's `base_idx`
        bool taken = false;                // the object was built in `dst`
    };
    std::vector<PlaceLend> lends_;
    // #2300 T7c-2c — the result address a constructing store into bytes
    // lends to a by-value CALL its initializer makes (`collect_lends`): the
    // call's activation, when it begins at `depth` (`arm_result_lend`),
    // builds its return object there (`Env::result_dst`, `return_slot`).
    struct ResultLend {
        const IrNode* call = nullptr;
        std::size_t depth = 0;
        GuestAddr dst;
    };
    std::vector<ResultLend> result_lends_;
    // #2300 T7c-2c — the FieldAccess of a reference member that the
    // pending store BINDS (`binds_reference_member`): its place is the
    // member's own bytes, not the referent.
    const IrNode* ref_bind_node_ = nullptr;
    // Taken by the next `enter_function` (set right before it).
    GuestAddr pending_result_dst_;
    // #2300 T7d-3 — the construction context a subobject call hands the
    // constructor / destructor it enters (`arm_subobject_context`).
    const Class* pending_cctx_class_ = nullptr;
    GuestAddr pending_cctx_addr_;
    // `return_slot`'s cache.
    std::unordered_map<const Function*, const Variable*> return_slot_;
    std::size_t lend_serial_ = 0;
    // What a function's every `return` hands back without a copy: the one
    // temp its `return T(…);` builds in, or the one by-value call its
    // `return f(…);` forwards (`elided_return`).
    struct ElidedReturn {
        const Variable* var = nullptr;
        const IrNode* fwd = nullptr;
    };
    std::unordered_map<const Function*, ElidedReturn> elided_return_;
    // #2116 — the next `envs_` / `ctrl_` sizes that print a
    // CPPLET_HEAP_STATS trajectory line (`enter_function`).
    std::size_t stat_envs_next_ = 4096;
    std::size_t stat_ctrl_next_ = 65536;
    std::unique_ptr<Shared> shared_owned_;   // entry machine only
    Shared* shared_ = nullptr;               // pointed at the live shared state
    Scheduler* sched_ = nullptr;             // multi-thread driver (or null)
    bool suspended_ = false;                 // yield/join → trampoline exits
    // C++23 P1938 — true while this Machine is performing a COMPILE-
    // TIME evaluation (`CpsInterpBackend::evaluate_expr` and friends).
    // Read by `IrKind::IsConstantEvaluated`; inherited by nested
    // Machines so a sub-evaluation started from a constant evaluation
    // (field initialiser, dtor, …) keeps answering the same way.
    bool const_eval_ = false;
    int  wait_tid_ = -1;                     // joined tid (or -1)
    int  self_tid_ = -1;                     // own tid in the Scheduler (or -1)
    // `thread_local` storage — one cell per Variable / GlobalVar*
    // per guest THREAD. Each thread initialises its own copy on first
    // access (gated by `*_inited` sets). Mirrors `Shared::static_
    // locals` but lives here so worker threads can't see main's
    // value (or each other's). Required for any std code that uses
    // `thread_local` for per-thread caches / TLS-style state.
    // Only ever touched through `tls_host()`: sub-Machines share the
    // thread that spawned them, so their own maps stay empty (#450).
    Machine* tls_host_ = nullptr;            // owning thread's Machine (or self)
    std::unordered_map<const Variable*, std::unique_ptr<Value>> thread_local_locals_;
    std::unordered_set<const Variable*> thread_local_inited_;
    std::unordered_map<const GlobalVar*, std::unique_ptr<Value>> thread_local_globals_;
    std::unordered_set<const GlobalVar*> thread_local_global_inited_;
    // #2300 T7b — the byte-representable `thread_local`s of this thread:
    // one block each, zero-initialised on the thread's first access.
    std::unordered_map<const Variable*, GuestAddr> thread_local_bytes_;
    std::unordered_map<const GlobalVar*, GuestAddr> thread_local_global_bytes_;
    Value* wait_mutex_ = nullptr;            // mutex cell to acquire (or null)
    GuestAddr wait_mutex_word_;              // #2300 T7c-2c — or word in bytes
    TypePtr wait_mutex_t_ = nullptr;
    // The frame pointer `__cpplet_current_frame()` answers: a cell
    // (`Value*`) or, a frame in bytes, its `GuestAddr` (#2300 T7c-2c).
    std::vector<Value> coro_current_frame_;
    // #2300 T7c-2c review r1 F2 — a coroutine frame, whichever form it has:
    // a host cell (a frame class that is not byte-representable: a local
    // of a polymorphic class) or bytes (`Shared::coro_frames`).
    struct CoroFrame {
        Value* cell = nullptr;
        GuestAddr at;
        Class* cls = nullptr;
    };
    bool coro_frame_of(const Value& a, CoroFrame& f) {
        if (Value* const* p = std::get_if<Value*>(&a.payload)) {
            if (!*p || !(*p)->type || (*p)->type->kind != TypeKind::Struct
                || !(*p)->type->class_def || !holds_list((*p)->payload))
                return false;
            boom("internal: a coroutine frame held as a host cell ("
                 + render_type_or_unknown((*p)->type) + ")" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
            f.cell = *p;
            f.cls = (*p)->type->class_def;
            return true;
        }
        if (const GuestAddr* g = std::get_if<GuestAddr>(&a.payload)) {
            auto it = shared_->coro_frames.find(g->addr);
            if (it == shared_->coro_frames.end() || !it->second) return false;
            f.at = *g;
            f.cls = it->second;
            return true;
        }
        return false;
    }
    static bool same_coro_frame(const Value& a, const Value& b) {
        if (Value* const* p = std::get_if<Value*>(&a.payload))
            return std::holds_alternative<Value*>(b.payload)
                   && std::get<Value*>(b.payload) == *p;
        if (const GuestAddr* g = std::get_if<GuestAddr>(&a.payload))
            return std::holds_alternative<GuestAddr>(b.payload)
                   && std::get<GuestAddr>(b.payload).addr == g->addr;
        return false;
    }
    // #2300 T7d-1 — a frame member by its POSITION (the lowering's
    // contract, semantics/coroutine_frame_layout.h), never by its name;
    // -1 when the frame has no such member.
    std::size_t coro_field(const CoroFrame& f, std::size_t i) const {
        return i < f.cls->fields.size() ? i : static_cast<std::size_t>(-1);
    }
    // The frame's field `i`: its cell, or its bytes.
    Value* coro_field_cell(const CoroFrame& f, std::size_t i) {
        auto& l = get_list(f.cell->payload);
        return i < l.size() ? &l[i] : nullptr;
    }
    GuestAddr coro_field_at(const CoroFrame& f, std::size_t i) {
        GuestAddr g = f.at;
        g.addr += static_cast<std::uint64_t>(field_byte_offset(module_->target, f.cls, i));
        return g;
    }
    // The resume state; -1 = done (lower_coroutines.cpp).
    std::int64_t coro_state(const CoroFrame& f) {
        if (f.cell) {
            Value* s = coro_field_cell(f, coroutine_frame::kState);
            return s && std::holds_alternative<Wide>(s->payload)
                       ? std::get<Wide>(s->payload).low_i64() : 0;
        }
        return to_int(gmem().load(f.cls->fields[coroutine_frame::kState].type,
                                  coro_field_at(f, coroutine_frame::kState),
                                  boom_fail()));
    }
    void set_coro_done(const CoroFrame& f) {
        if (f.cell) {
            if (Value* s = coro_field_cell(f, coroutine_frame::kState))
                s->payload = Wide::from_i64(static_cast<std::int64_t>(-1));
            return;
        }
        TypePtr st = f.cls->fields[coroutine_frame::kState].type;
        gmem().store(st, coro_field_at(f, coroutine_frame::kState),
                     make_int_value(tinfo(), st, Wide::from_i64(-1)), boom_fail());
    }
    // A pointer to the frame's field `i` (`this` of its promise).
    Value coro_field_ptr(const CoroFrame& f, std::size_t i) {
        Value v;
        if (f.cell) {
            Value* slot = coro_field_cell(f, i);   // #2395: a typed `Value*`
            v.payload = slot;
            return v;
        }
        return gptr_val(nullptr, coro_field_at(f, i));
    }
    // #1149/#1155 — the exception objects this Machine has alive; the
    // record and its refcount contract live at file scope (`ExcObject`).
    // Stable addresses (a `catch (S& r)` binds a `Value*` into the
    // object), so the slots are `unique_ptr`s and a released one is
    // NULLED and reused rather than erased — `i_loop`'s 2500 throws
    // must not grow this vector by 2500 entries.
    std::vector<std::unique_ptr<ExcObject>> exception_objects_;
    std::vector<std::size_t> free_exception_objects_;
    // The exception objects being HANDLED, innermost activation last.
    // A rethrow chain repeats the SAME pointer, once per activation
    // holding it ([except.throw]/4) — the object outlives every
    // activation but the last, which is what makes an outer
    // `catch (S& r)` still valid after an inner `catch` for the same
    // object exits (#1155).
    std::vector<ExcObject*> active_exceptions_;
    // Retired `catch (B* const&)` temporaries (see ExcObject::converted);
    // never recycled, so they grow with the program (#2399).
    std::vector<std::unique_ptr<Value>> dead_catch_temps_;
    // [except.uncaught]/1 — an exception is UNCAUGHT from the moment
    // its object is initialised until a handler for it is activated;
    // a rethrown exception is uncaught again. This counts exactly
    // those, and backs `std::uncaught_exceptions()` through the
    // `__cpplet_uncaught_exceptions` intrinsic. It is NOT the depth of
    // `active_exceptions_`, which counts the opposite population (the
    // exceptions currently BEING HANDLED, for `throw;`).
    int uncaught_count_ = 0;
    // `std::exception_ptr` backing store: a handle is a 1-based index
    // into this vector (0 == null) and names an `ExcObject` the ptr
    // holds a REFERENCE on. A slot whose last reference died is nulled
    // and reused. The guest side is std/exception's `exception_ptr`,
    // whose copy constructor / assignment / destructor call
    // `__cpplet_exception_ptr_addref` / `_release`.
    std::vector<ExcObject*> captured_exceptions_;
    std::vector<std::size_t> free_captured_slots_;
    Value reg_;
    Place reg_place_;
    bool unwinding_ = false;
    Unwind uw_;
    Value result_;
    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;

    // ---- helpers ----
    // #2300 T3 — the target every width, signedness and floating format
    // of an IR scalar type is asked of: the MODULE's (design §2, §6 — the
    // executor has no ABI of its own). Format-dispatched arithmetic is T5;
    // until then the facts read here only decide what the int64 / host
    // double carrier is wrapped or rounded to.
    const ::target::TargetInfo& tinfo() const { return module_->target.info; }
    // ---- #2300 T7b — every scalar object in bytes (docs/design/interp-
    // byte-heap.md §1.6) ------------------------------------------------
    //
    // A variable of byte-representable type (a scalar or an array of
    // scalars; `GuestMemory::byte_repr`) lives in guest memory wherever
    // its storage duration puts it: an automatic one in its activation's
    // FRAME block, a function-local `static` in a static block of its own,
    // a `thread_local` in a block of its own per thread, a namespace-scope
    // one in the module's ONE static block. A reference is no object (its
    // slot holds the pointer it bound, a register), and `this` is a
    // prvalue: both stay `Env::vars` entries, as does every class object
    // until T7c.
    bool var_in_bytes(const Variable* v) const {
        return v && v->type && byte_repr(v->type);
    }
    // #2300 T7c-2c — a class object (or an array of them) in bytes whose
    // declaration or construction this activation reached: its binding
    // in `Env::vars` is a monostate MARKER (the object is its bytes), so
    // the presence test of `cleanup_live` / `KUnbindTemps` — which runs a
    // scope-exit destructor only for a variable actually reached — reads
    // the same for a byte object as for a cell.
    void note_byte_live(const Variable* v) {
        if (!v || !v->type || v->is_static || v->is_thread_local) return;
        TypePtr t = v->type;
        while (t->kind == TypeKind::Array && t->array.elem) t = t->array.elem;
        if (t->kind != TypeKind::Struct) return;
        envs_.back().vars.try_emplace(v);
    }
    // The frame record of `fn`, laid out once: parameters first, then the
    // locals (temporaries included) in declaration order, each at its
    // type's target alignment.
    void layout_frame(const Function& fn) {
        if (!fn.frame.valid) layout_frame_record(*module_, fn);
    }
    // The place of `v` in the CURRENT activation's frame. False when `v`
    // has no frame slot, or the activation is not one of its function (a
    // sub-Machine evaluating an initialiser on its own — those variables
    // stay cells of that evaluation).
    bool frame_place(const Variable* v, Place& out) {
        if (v->frame_offset < 0) return false;
        Env& e = envs_.back();
        for (const auto& pl : e.placed)   // #2300 T7c-2c — a result object
            if (pl.first == v) {
                out = byte_place(pl.second, v->type);
                return true;
            }
        GuestAddr g = (e.fn == v->frame_owner && e.frame.addr != 0)
                          ? e.frame : aux_frame(e, v->frame_owner);
        g.addr += static_cast<std::uint64_t>(v->frame_offset);
        out = byte_place(g, v->type);
        return true;
    }
    // A variable of ANOTHER frame record reached from this activation —
    // a temporary of a default argument (lowered in the callee, evaluated
    // at the call site), or of an initialiser a sub-Machine evaluates on
    // its own (a `constexpr` local's, a namespace-scope variable's:
    // `Module::init_temps`, record owner null): its storage is a block of
    // that record owned by this activation, released with it.
    GuestAddr aux_frame(Env& e, const Function* owner) {
        for (const auto& a : e.aux_frames)
            if (a.first == owner) return a.second;
        const Function::FrameLayout& rec =
            owner ? owner->frame : module_->init_temps_frame;
        GuestAddr g = gmem().allocate(rec.size, rec.align,
                                      mem::BlockKind::Frame, nullptr);
        e.aux_frames.push_back(std::make_pair(owner, g));
        return g;
    }
    // The frame record of `Module::init_temps`, laid out once (owner
    // null): a namespace-scope initialiser's temporaries.
    void layout_init_temps() {
        if (!module_->init_temps_frame.valid) layout_init_temps_record(*module_);
    }
    // An activation ends: its frame block is released with it, so a
    // pointer to one of its locals that outlives it is a use after free
    // ([basic.stc.auto]/1, [basic.stc.general]/4).
    void pop_activation() {
        if (envs_.back().registered_construction) {
            auto& uc = shared_->under_construction;
            for (std::size_t i = uc.size(); i > 0; --i)
                if (uc[i - 1].addr == envs_.back().cctx_addr.addr
                    && uc[i - 1].cls == envs_.back().cctx_class) {
                    uc.erase(uc.begin() + static_cast<std::ptrdiff_t>(i - 1));
                    break;
                }
        }
        const GuestAddr f = envs_.back().frame;
        std::vector<std::pair<const Function*, GuestAddr>> aux =
            std::move(envs_.back().aux_frames);
        envs_.pop_back();
        if (f.addr != 0) gmem().release(f);
        for (const auto& a : aux) gmem().release(a.second);
    }
    // A fresh zero-initialised block for one object of type `t` with
    // static or thread storage duration ([basic.start.static]/2).
    GuestAddr zeroed_block(TypePtr t, mem::BlockKind kind) {
        const std::uint64_t s =
            static_cast<std::uint64_t>(type_byte_size(module_->target, t));
        const std::uint64_t a =
            static_cast<std::uint64_t>(type_byte_align(module_->target, t));
        GuestAddr g = gmem().allocate(s, a, kind, t);
        gmem().fill(g, 0, s, boom_fail());
        gmem().null_member_ptrs(g, t, false, boom_fail());   // #2300 T7c-2a
        return g;
    }
    // A function-local `static` in bytes: its own static block, zeroed on
    // first use (its initialiser runs at the declaration, `static_inited`).
    bool static_place(const Variable* v, Place& out) {
        if (!var_in_bytes(v)) return false;
        auto it = shared_->static_bytes.find(v);
        if (it == shared_->static_bytes.end())
            it = shared_->static_bytes.emplace(
                v, zeroed_block(v->type, mem::BlockKind::Static)).first;
        out = byte_place(it->second, v->type);
        return true;
    }
    // A `thread_local` local in bytes: a block per variable per thread.
    bool thread_local_place(const Variable* v, Place& out) {
        if (!var_in_bytes(v)) return false;
        Machine& h = tls_host();
        auto it = h.thread_local_bytes_.find(v);
        if (it == h.thread_local_bytes_.end())
            it = h.thread_local_bytes_.emplace(
                v, zeroed_block(v->type, mem::BlockKind::ThreadLocal)).first;
        out = byte_place(it->second, v->type);
        return true;
    }
    // THE place of a byte-representable variable, by storage duration
    // (the order `var_slot` uses: per thread first, then per process).
    bool var_bytes(const Variable* v, Place& out) {
        if (!v) return false;
        // An automatic object (the common case): only those have a slot.
        if (v->frame_offset >= 0) return frame_place(v, out);
        if (v->is_thread_local) return thread_local_place(v, out);
        if (v->is_static) return static_place(v, out);
        return frame_place(v, out);
    }
    // Initialise a byte variable's object from `val` (a binding point).
    // `narrowed`: `val` already went through the binding point's
    // conversion to the variable's type.
    void store_var_bytes(const Place& pl, Value val, bool narrowed = false) {
        Value v = std::move(val);
        if (v.type && v.type->kind == TypeKind::Reference) {
            Place rp;
            if (place_of_ptr(v, pointee_of(v.type), rp)) v = load_from(rp, nullptr);
        }
        store_object(pl.btype(), pl.gaddr(), v, narrowed);
    }
    // The object of a declaration without an initializer: an automatic
    // one starts indeterminate ([basic.indet]/1 — its bytes uninitialised,
    // so a read before a store traps: P2795's erroneous value, or the
    // `[[indeterminate]]` one). Every entry of the declaration begins a
    // new object (a loop body's), so the bytes are cleared again.
    void mark_indeterminate(const Place& pl) {
        const std::uint64_t s = static_cast<std::uint64_t>(
            type_byte_size(module_->target, pl.btype()));
        gmem().uninit(pl.gaddr(), s, boom_fail());
    }
    // #2408 — the dynamic initialisation of a namespace-scope object is
    // evaluated into a temporary and stored (a constructor runs on that
    // temporary, not in place): every byte the constructor left unwritten
    // arrives uninitialised and would overwrite the zero-initialisation
    // that preceded it ([basic.start.static]/2). Those bytes are the
    // object's zero (a member pointer's the ABI's null) again.
    void keep_static_zero(const Place& pl) {
        if (!pl.bytes || pl.bit_width || !pl.btype() || !static_storage(pl.gaddr()))
            return;
        gmem().null_member_ptrs(pl.gaddr(), pl.btype(), true, boom_fail());
        gmem().zero_uninit(pl.gaddr(),
                           static_cast<std::uint64_t>(
                               type_byte_size(module_->target, pl.btype())),
                           boom_fail());
    }
    // #2408 — a VARIABLE of static or thread storage duration is ZERO-
    // initialised before any other initialisation ([basic.start.static]/2:
    // its block is zeroed when allocated, the ABI's null member pointers
    // included). A function-local static's declaration keeps those zeros
    // already (its VarDecl arm never makes them indeterminate); a
    // namespace-scope one needs `keep_static_zero`. (A temporary of
    // static storage, a reference's, is not zero-initialised: /2 names
    // variables.)
    bool static_storage(GuestAddr g) {
        const mem::Block* b = gmem().block_for(g);
        return b && (b->kind == mem::BlockKind::Static
                     || b->kind == mem::BlockKind::ThreadLocal);
    }
    // A read of `[[indeterminate]]` variable bytes no store has written:
    // the P2795 diagnostic (C10), which names the variable.
    [[noreturn]] void indeterminate_read(const IrNode* src) {
        std::string name;
        if (src && src->kind == IrKind::VarRef && src->var_ref)
            name = " '" + std::string(src->var_ref->name) + "'";
        std::string msg = "read of `[[indeterminate]]` variable" + name
            + " before any assignment ([P2795], C++26)";
        if (src) msg += loc_suffix(*src);
        throw std::runtime_error(msg);
    }
    // The namespace-scope variables in bytes: the module's ONE static
    // block, laid out in declaration order and zeroed as a whole.
    bool global_in_bytes(const GlobalVar* g) const {
        return g && g->type && !g->is_thread_local && byte_repr(g->type);
    }
    void layout_globals() {
        if (shared_->global_laid_out) return;
        shared_->global_laid_out = true;
        std::uint64_t off = 0, al = 1;
        for (const auto& gp : module_->globals) {
            const GlobalVar* g = gp.get();
            if (!global_in_bytes(g)) continue;
            const std::uint64_t a = static_cast<std::uint64_t>(
                type_byte_align(module_->target, g->type));
            const std::uint64_t s = static_cast<std::uint64_t>(
                type_byte_size(module_->target, g->type));
            if (a > 1) off = (off + a - 1) / a * a;
            shared_->global_off[g] = off;
            off += s;
            if (a > al) al = a;
        }
        if (off == 0) return;
        shared_->global_block =
            gmem().allocate(off, al, mem::BlockKind::Static, nullptr);
        gmem().fill(shared_->global_block, 0, off, boom_fail());
        // #2300 T7c-2a — zero-initialisation's null member pointers.
        for (const auto& [g, goff] : shared_->global_off) {
            GuestAddr ga = shared_->global_block;
            ga.addr += goff;
            gmem().null_member_ptrs(ga, g->type, false, boom_fail());
        }
    }
    // The place of a namespace-scope variable in bytes, initialised on
    // first use exactly as `global_slot` does a cell.
    bool global_place(const GlobalVar* g, Place& out) {
        if (!global_in_bytes(g)) return false;
        layout_globals();
        auto it = shared_->global_off.find(g);
        if (it == shared_->global_off.end())
            boom("namespace-scope variable '" + std::string(g->name)
                 + "' is not in the module's static block");
        GuestAddr a = shared_->global_block;
        a.addr += it->second;
        out = byte_place(a, g->type);
        if (!shared_->global_done.insert(g).second) return true;
        // [basic.start.dynamic]/2 — read before its turn by an earlier
        // global's initialiser: its zero only; the dynamic initialisation
        // waits for `init_globals_eagerly`.
        if (g->init && g->ordered_dynamic_init && shared_->ordered_init_active
            && g != shared_->init_turn) {
            shared_->deferred_dynamic.insert(g);
            return true;
        }
        run_global_init(g, nullptr);
        return true;
    }
    // A `thread_local` namespace-scope variable in bytes: per thread.
    bool thread_local_global_place(const GlobalVar* g, Place& out) {
        if (!g || !g->type || !byte_repr(g->type)) return false;
        Machine& h = tls_host();
        auto it = h.thread_local_global_bytes_.find(g);
        bool fresh = false;
        if (it == h.thread_local_global_bytes_.end()) {
            it = h.thread_local_global_bytes_.emplace(
                g, zeroed_block(g->type, mem::BlockKind::ThreadLocal)).first;
            fresh = true;
        }
        out = byte_place(it->second, g->type);
        if (fresh && !g->init)   // #2300 T7c — default member initialisers
            init_bytes_nsdmi(out.gaddr(), g->type, NsdmiMode::Eager);
        if (g->init && h.thread_local_global_inited_.insert(g).second) {
            Machine sub(*this, Nested{});
            if (g->is_constinit) sub.set_constant_evaluation(true);
            const GuestAddr at = out.gaddr();
            Value v = narrow_arith(sub.eval_standalone(*g->init, nullptr, nullptr,
                                                       nullptr, &at, g->type),
                                   g->type);
            store_var_bytes(out, std::move(v));
            keep_static_zero(out);   // #2408
        }
        return true;
    }
    // The thread this Machine runs has ended: its thread_local blocks
    // are released.
    void release_thread_storage() {
        if (tls_host_) return;   // a nested Machine owns none
        for (auto& kv : thread_local_bytes_) gmem().release(kv.second);
        for (auto& kv : thread_local_global_bytes_) gmem().release(kv.second);
        thread_local_bytes_.clear();
        thread_local_global_bytes_.clear();
    }
    // Either form of a namespace-scope variable, for its references.
    bool global_bytes(const GlobalVar* g, Place& out) {
        if (g && g->is_thread_local) return thread_local_global_place(g, out);
        return global_place(g, out);
    }
    Value* var_slot(const Variable* v) {
        // `thread_local T x;` — per-thread stable cell on this
        // Machine. Checked BEFORE `is_static` because at function
        // scope `thread_local` implies static storage too, but the
        // cell needs to be PER THREAD (Shared::static_locals is
        // per process). The two flags are independent at the AST
        // level; for slot lookup the thread-local route wins.
        if (v && v->is_thread_local) return thread_local_slot(v);
        // CB-145 — `static T x;` slot lives in Shared, not the
        // per-call env, so `&x` is stable across calls and across
        // template instances (each instance has its own Variable*).
        if (v && v->is_static) return static_slot(v);
        auto it = envs_.back().vars.find(v);
        if (it == envs_.back().vars.end()) boom("use of unbound variable");
        return &it->second;
    }

    // The Machine that owns the `thread_local` cells this Machine
    // sees: itself for an entry / scheduled Machine, the spawning
    // parent for a nested sub-Machine (#450). `tls_host_` is already
    // the top of the chain, so this never walks.
    Machine& tls_host() { return tls_host_ ? *tls_host_ : *this; }

    // Per-thread stable cell for a `thread_local` local. Mirrors
    // `static_slot` but the map lives on the owning thread's Machine
    // instead of Shared, so each thread gets its own copy.
    Value* thread_local_slot(const Variable* v, bool ctor_follows = false) {
        Machine& h = tls_host();
        auto it = h.thread_local_locals_.find(v);
        if (it != h.thread_local_locals_.end()) return it->second.get();
        auto [pos, _] = h.thread_local_locals_.emplace(
            v, std::make_unique<Value>(
                   default_value(v ? v->type : nullptr, ctor_follows)));
        return pos->second.get();
    }

    // CB-145 — stable cell for a function-scope `static` local. The
    // first call to `static_slot(v)` allocates a default-initialised
    // Value; subsequent calls return the same address. The
    // initializer (if any) runs at VarDecl time, gated by
    // `static_inited`.
    // #704 — `ctor_follows` comes from the declaring VarDecl's
    // `ctor_init_storage`; the lazy VarRef route materialises the cell
    // with the eager NSDMI evaluation as before.
    Value* static_slot(const Variable* v, bool ctor_follows = false) {
        auto it = shared_->static_locals.find(v);
        if (it != shared_->static_locals.end()) return it->second.get();
        auto [pos, _] = shared_->static_locals.emplace(
            v, std::make_unique<Value>(
                   default_value(v ? v->type : nullptr, ctor_follows)));
        return pos->second.get();
    }

    // #2175 — a namespace-scope reference: its cell holds the address
    // its initialiser bound (`lower_global_initializers`), never an
    // object of its own.
    static bool global_is_reference(const GlobalVar* g) {
        return g && g->type && g->type->kind == TypeKind::Reference;
    }

    // Globals: stable-address cells, lazily initialised. The init value is
    // computed by a NESTED machine (globals settle before any thread runs,
    // so a non-suspendable sub-run is fine); the cell lives here so `&g`
    // stays stable for the whole program.
    Value* global_slot(const GlobalVar* g) {
        // `thread_local T g;` — route to the per-Machine map so each
        // thread sees its own copy. First access in each thread runs
        // the initializer against this Machine's view of state.
        if (g && g->is_thread_local) return thread_local_global_slot(g);
        auto it = shared_->globals.find(g);
        if (it != shared_->globals.end()) return it->second.get();
        // [basic.start.dynamic]/2 — read before its turn by an earlier
        // global's initialiser: zero-initialised storage only
        // (`NsdmiMode::None` evaluates no member initialiser), the
        // dynamic initialisation waits for `init_globals_eagerly`.
        if (g && g->init && g->ordered_dynamic_init
            && shared_->ordered_init_active && g != shared_->init_turn) {
            auto [pos, _] = shared_->globals.emplace(
                g, std::make_unique<Value>(
                       default_value_m(g->type, NsdmiMode::None)));
            shared_->deferred_dynamic.insert(g);
            return pos->second.get();
        }
        // #704 — an initialised global's payload is replaced wholesale
        // below, so the fresh cell's sibling-reading NSDMI evaluations
        // are dead — skip them or their side effects fire on top of
        // the initializer's own (`S g(4);` called `f` twice).
        auto [pos, _] = shared_->globals.emplace(
            g, std::make_unique<Value>(
                   default_value(g ? g->type : nullptr,
                                 g && g->init != nullptr)));
        Value* cell = pos->second.get();
        run_global_init(g, cell);
        return cell;
    }

    // The initialiser of a namespace-scope global, stored into its
    // (already materialised) cell.
    void run_global_init(const GlobalVar* g, Value* cell) {
        if (g && !g->init && !cell) {
            // #2300 T7c — a class object in the static block without an
            // initializer: zero-initialised, then its default member
            // initialisers ([dcl.init]/7 over [basic.start.static]/2).
            Place pl;
            if (global_place(g, pl))
                init_bytes_nsdmi(pl.gaddr(), pl.btype(), NsdmiMode::Eager);
            return;
        }
        if (g && g->init) {
            Machine sub(*this, Nested{});
            // [expr.const]/20 + [basic.start.static] (#691) — a
            // `constexpr` global, and any static-storage global whose
            // initializer IS a constant expression, are constant-
            // INITIALISED, and that initialization is manifestly
            // constant-evaluated. `const_evaluable_init` is the
            // approximation of "is a constant expression" the
            // interpreter can afford: literals, arithmetic and calls
            // to `constexpr` functions. Only ever turned ON here — a
            // sub-Machine spawned from a constant evaluation inherits
            // the parent's mode.
            const bool constant =
                g->is_constexpr || g->is_constinit
                || const_evaluable_init(*g->init, true);
            if (constant) sub.set_constant_evaluation(true);
            // #2300 T7c-2c review r1 F2 — a global in bytes is the result
            // object of its initializer's producers.
            Place gpl;
            GuestAddr gat;
            const GuestAddr* res_at = nullptr;
            if (!cell && global_place(g, gpl) && !gpl.bit_width) {
                gat = gpl.gaddr();
                res_at = &gat;
            }
            // #2325 — a namespace-scope initialiser is a binding point
            // like any other: the global holds a value of ITS type.
            Value v;
            try {
                v = narrow_arith(sub.eval_standalone(*g->init, nullptr, nullptr,
                                                     nullptr, res_at, g->type),
                                 g->type);
            } catch (const std::runtime_error& e) {
                // #2319 — `const_evaluable_init` only APPROXIMATES "is a
                // constant expression": an initialiser it accepted whose
                // evaluation hits undefined behaviour (signed overflow)
                // is not one, so a non-`constexpr` global is dynamically
                // initialised instead ([basic.start.static]/2), where the
                // run's convention applies. The initialiser has no side
                // effects to repeat (literals, arithmetic, constexpr
                // calls), so evaluating it again is safe.
                if (g->is_constexpr || g->is_constinit || !constant
                    || std::string_view(e.what()).find(
                           "in a constant expression") == std::string_view::npos)
                    throw;
                Machine dyn(*this, Nested{});
                dyn.set_constant_evaluation(false);
                v = narrow_arith(dyn.eval_standalone(*g->init, nullptr, nullptr,
                                                     nullptr, res_at, g->type),
                                 g->type);
            }
            if (!cell) {
                // #2300 T7b — a global in the module's static block.
                Place pl;
                if (!global_place(g, pl)) boom("global has no byte place");
                store_var_bytes(pl, std::move(v));
                keep_static_zero(pl);
                return;
            }
            if (v.type) cell->type = v.type;
            // #452 — the cell is freshly default-constructed, so this
            // payload-only store is the initialiser value arriving; carry
            // its provenance too or a heap pointer in a global loses it.
            cell->copy_ptr_meta_from(v);      // #645 — same reason
            cell->payload = cells_of(std::move(v)).payload;
        }
    }

    // Per-thread slot for a `thread_local` global. Each thread runs
    // the initializer exactly once on first access, gated by
    // `thread_local_global_inited_`. The initialiser is computed by
    // a nested Machine that borrows the owning thread's thread-local
    // view (so a write to another `thread_local` from inside the
    // initialiser is not lost, #450) — but the cells live on that
    // Machine, so other threads can't see the value.
    Value* thread_local_global_slot(const GlobalVar* g) {
        Machine& h = tls_host();
        auto it = h.thread_local_globals_.find(g);
        if (it != h.thread_local_globals_.end()) return it->second.get();
        // #704 — same dead-evaluation skip as `global_slot`.
        auto [pos, _] = h.thread_local_globals_.emplace(
            g, std::make_unique<Value>(
                   default_value(g ? g->type : nullptr,
                                 g && g->init != nullptr)));
        Value* cell = pos->second.get();
        if (g && g->init
            && h.thread_local_global_inited_.insert(g).second) {
            Machine sub(*this, Nested{});
            if (g->is_constinit) sub.set_constant_evaluation(true);
            Value v = narrow_arith(sub.eval_standalone(*g->init), g->type);
            if (v.type) cell->type = v.type;
            // #452 — the cell is freshly default-constructed, so this
            // payload-only store is the initialiser value arriving; carry
            // its provenance too or a heap pointer in a global loses it.
            cell->copy_ptr_meta_from(v);      // #645 — same reason
            cell->payload = cells_of(std::move(v)).payload;
        }
        return cell;
    }

    // C10 / P2795 — trap a read of an `[[indeterminate]]` slot.
    Value read_through(const IrNode* src, Value* slot) {
        if (slot && slot->is_indeterminate()) {
            std::string name;
            if (src && src->kind == IrKind::VarRef && src->var_ref)
                name = " '" + std::string(src->var_ref->name) + "'";
            std::string msg = "read of `[[indeterminate]]` variable" + name
                + " before any assignment ([P2795], C++26)";
            if (src) msg += loc_suffix(*src);
            // CPPLET_HEAP_POISON debugging context: the IR node kind
            // and the current frame's function make the stale-read
            // site identifiable even when the node's source loc is
            // borrowed (synthesized/instantiated IR).
            if (std::getenv("CPPLET_HEAP_POISON")) {
                if (src) {
                    msg += std::string(" [node=") + ir_kind_name(src->kind);
                    msg += "]";
                }
                // #980 — was its own hand-rolled ctrl_ walk (6 frames,
                // "[fn=name]" tags, no call site); now the same shared
                // backtrace boom() prints, from the hook this Machine's
                // own trampoline() parked.
                if (g_frame_dump) msg += g_frame_dump();
            }
            throw std::runtime_error(msg);
        }
        return slot ? *slot : Value{};
    }

    Value scalar_default(TypePtr t) {
        Value v; v.type = t;
        // #2300 T7c-2a — a pointer to member's zero is its null value
        // ([dcl.init.general]/6.1).
        if (t && t->member_of)                    v.payload = MemberPtr{};
        else if (t && t->kind == TypeKind::Bool)  v.payload = false;
        // #2300 T5 — a floating zero in the type's own format (an
        // unimplemented format is refused, never a host double).
        else if (t && t->kind == TypeKind::Float)
            return make_float_value(tinfo(), t, 0.0,
                                    boom_fail());
        else if (t && t->kind == TypeKind::Pointer && t->pointee
                 && t->pointee->kind == TypeKind::Function)
            v.payload = static_cast<Function*>(nullptr);
        else if (t && (t->kind == TypeKind::Pointer
                       || t->kind == TypeKind::Reference))
            v.payload = static_cast<Value*>(nullptr);
        else                                       v.payload = Wide{};
        return v;
    }

    // Full default value — structs/arrays recurse into a flat ValueList.
    // Field default-member-initializers are evaluated by a NESTED machine
    // (default-construction is not a suspend point in practice).
    // #704 — `ctor_follows` means a constructor is about to run over
    // this storage: sibling-reading initializers
    // (`Class::field_init_sibling`) are then re-evaluated by its
    // prologue, so the eager evaluation here must be skipped or the
    // initializer's side effects run twice. That #704 skip stays top
    // level only — the sibling re-emit reaches the ctor's own direct
    // field-assign targets and nothing deeper. The #787 skip below is
    // the one that recurses, because the ctor prologue that owns it
    // also invokes every subobject's ctor.
    // #787 — how much of a class's default member initialisers this
    // storage build is allowed to evaluate.
    //   Eager     — all of them (no constructor is coming).
    //   CtorOwned — a constructor runs next: a class that marked
    //               `nsdmi_ctor_owned` applies its own initialisers
    //               itself (`IrKind::NsdmiInit`, at the standard's
    //               position and suppressed by a mem-initializer), so
    //               evaluating them here would run them twice and too
    //               early. Propagates into base/member subobjects,
    //               whose own ctors the prologue chain invokes; each
    //               class's own flag decides again.
    //   None      — build inert storage only: the caller overwrites
    //               this value wholesale (the slot an `NsdmiInit` is
    //               about to fill), so any initializer evaluated here
    //               would be a pure duplicated side effect.
    enum class NsdmiMode { Eager, CtorOwned, None };

    Value default_value(TypePtr t, bool ctor_follows = false) {
        return default_value_m(t, ctor_follows ? NsdmiMode::CtorOwned
                                               : NsdmiMode::Eager);
    }

    Value default_value_m(TypePtr t, NsdmiMode mode) {
        if (!t) return scalar_default(t);
        if (t->kind == TypeKind::Struct) {
            Value v; v.type = t;
            v.payload = build_struct_fields_m(t->class_def, t, mode);
            return v;
        }
        if (t->kind == TypeKind::Array) {
            ValueList elems; elems.reserve(t->array.size);
            for (std::uint32_t i = 0; i < t->array.size; ++i)
                elems.push_back(default_value_m(t->array.elem, mode));
            Value v; v.type = t; v.payload = std::move(elems); return v;
        }
        return scalar_default(t);
    }

    // #2300 T7d-4 (Q9 a) — the one refusal of an object of a class with no
    // valid byte layout, where the object would be created.
    [[noreturn]] static void refuse_no_layout(const Class* c) {
        boom("an object of class `" + std::string(c ? c->name : std::string_view("?"))
             + "`, which has no valid byte layout (an array member with no"
               " or a zero bound, a base or member with none, a floating"
               " format with no implementation, or a template instance"
               " cpplet did not form): refused (#2300 T7d-4, Q9)");
    }
    // The same refusal for an object of type `t` — a class, or an array of
    // them — wherever it is created from values (an aggregate, a value-
    // initialisation, a closure's captures, a thrown object).
    void refuse_if_no_layout(TypePtr t) const {
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        if (t && t->kind == TypeKind::Struct && t->class_def
            && !GuestMemory::class_repr(module_->target, t->class_def))
            refuse_no_layout(t->class_def);
    }
    ValueList build_struct_fields(Class* c, TypePtr self_t = nullptr,
                                  bool ctor_follows = false) {
        return build_struct_fields_m(c, self_t,
                                     ctor_follows ? NsdmiMode::CtorOwned
                                                  : NsdmiMode::Eager);
    }

    ValueList build_struct_fields_m(Class* c, TypePtr self_t,
                                    NsdmiMode mode) {
        // #680 — the fields are built INSIDE a Value so a default
        // member initializer that names a sibling (`int b = a * 2;`)
        // has an object to read it from. Slots 0..i-1 are complete
        // when slot i's initializer runs, which is exactly what
        // [class.base.init]/13.4 permits it to observe; a read past
        // that lands on the "FieldAccess index out of range" trap
        // rather than on an uninitialised value.
        Value self; self.type = self_t; self.payload = ValueList{};
        ValueList& fields = *get_list_if(&self.payload);
        if (!c) return std::move(fields);
        // #2300 T7d-4 (Q9 a) — an object of a class with no valid byte
        // layout is refused where it is created, never built as host
        // cells: a member array with no or a zero bound, a base or member
        // with no layout, a floating format with no implementation, a
        // template instance cpplet failed to form (#2452: a `sizeof` /
        // `alignof` of a class as its argument names the primary's).
        if (!GuestMemory::class_repr(module_->target, c)) refuse_no_layout(c);
        fields.reserve(c->fields.size());
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            const bool own = (i < c->field_origin.size()
                              && c->field_origin[i] == c);
            // #704 — the constructor about to run re-evaluates this
            // sibling-reading initializer in place (with the REAL
            // sibling values); the eager value is dead, and its side
            // effects must not fire a second time.
            if (own && mode == NsdmiMode::CtorOwned
                && i < c->field_init_sibling.size()
                && c->field_init_sibling[i]) {
                fields.push_back(scalar_default(c->fields[i].type));
                continue;
            }
            // #787 — the constructor about to run owns every one of
            // this class's own initialisers: it emits an `NsdmiInit`
            // for each member the mem-initializer list leaves out, at
            // that member's declaration-order position and after the
            // base ctors. The slot gets inert storage here (mode
            // `None` all the way down: the `NsdmiInit` replaces this
            // value wholesale, so a nested initializer evaluated now
            // would be a duplicated side effect).
            const bool ctor_owned_slot =
                own && mode == NsdmiMode::CtorOwned && c->nsdmi_ctor_owned
                && i < c->field_init_ir.size() && c->field_init_ir[i];
            if (ctor_owned_slot) {
                fields.push_back(
                    default_value_m(c->fields[i].type, NsdmiMode::None));
                continue;
            }
            if (own && mode != NsdmiMode::None
                && i < c->field_init_ir.size() && c->field_init_ir[i]) {
                // #2300 T7d-4 review r1 B1 — an initializer naming `this`
                // runs on the object's bytes, at its destination: every
                // creation of such an object default-initialises it there
                // (`init_bytes_nsdmi`; an aggregate member left to its
                // default, `assemble_construct`'s `default_in_bytes`). It
                // is never bound to this register list (that was a host
                // cell, #2300 T7d-4).
                if (c->field_init_this)
                    boom("internal: the default member initializers of `"
                         + std::string(c->name) + "` name `this`, but its object"
                         " is being built with no address (#2300 T7d-4 review"
                         " r1 B1; report the program)");
                Machine sub(*this, Nested{});
                Value fv = sub.eval_standalone(*c->field_init_ir[i]);
                if (c->fields[i].type) fv.type = c->fields[i].type;
                // (A byte class's register list holds a class member as it
                // came, an image or a list: its store encodes it whole.)
                fields.push_back(std::move(fv));
            } else if (own) {
                // #787 — an ARRAY member used to be the one subobject
                // the prologue chain did NOT reach: both emitters that
                // would call an element's ctor (`emit_implicit_field
                // _default` and the kind-0 loop in
                // `synthesize_implicit_constructors`) bailed on a
                // field whose type is not a Struct, so `S arr[2];`
                // inside a class got no per-element ctor call at all.
                // Handing `CtorOwned` down would then suppress the
                // elements' own initialisers with nothing left to
                // apply them — 0 ctors, 0 dtors, a zeroed member.
                //
                // #1012 — the kind-0 loop DOES reach a class-typed
                // array member now, and the element ctor it calls
                // applies the element's own initialisers itself. The
                // element class's `nsdmi_ctor_owned` is that promise
                // (it is set exactly when every reachable ctor of that
                // class emits an `NsdmiInit` for each own member), so
                // the eager fallback narrows to the element types that
                // still have no ctor to own them — otherwise every
                // initialiser fired TWICE. (`None` still means "this
                // whole slot is about to be overwritten", which is
                // true whatever the field's type is.)
                TypePtr ft = c->fields[i].type;
                NsdmiMode sub = member_nsdmi_mode(ft, mode);
                if (sub == NsdmiMode::CtorOwned && ft
                    && ft->kind == TypeKind::Array) {
                    TypePtr el = ft;
                    while (el && el->kind == TypeKind::Array) {
                        el = el->array.elem;
                    }
                    // #1012 round 2 — TWO conditions, and the first
                    // one is the lowerer's own verdict. `c->array_
                    // fields_ctor_owned` is stamped by `Lowerer::mark_
                    // array_fields_ctor_owned` from the single
                    // predicate every unrolling emitter also asks, so
                    // "the prologue constructs these elements" is one
                    // answer rather than two that can drift: when an
                    // emitter declined (too many elements to unroll,
                    // no callable element ctor or dtor) the stamp is
                    // false and the elements stay eager, which is the
                    // pre-#1012 behaviour and never a gap.
                    const bool elem_ctor_owns =
                        c->array_fields_ctor_owned
                        && el && el->kind == TypeKind::Struct
                        && el->class_def
                        && el->class_def->nsdmi_ctor_owned;
                    if (!elem_ctor_owns) sub = NsdmiMode::Eager;
                }
                fields.push_back(default_value_m(ft, sub));
            } else {
                Class* base = (i < c->field_origin.size())
                                  ? c->field_origin[i] : nullptr;
                Value sv; sv.type = c->fields[i].type;
                sv.payload = build_struct_fields_m(base, c->fields[i].type,
                                                   mode);
                fields.push_back(std::move(sv));
            }
        }
        // #685 — a default member initializer on a union member
        // initialises the union's SHARED storage, whoever carries it:
        // `union V { int i; unsigned u = 7; };` starts life with `u`
        // active, so the value belongs in the representative slot,
        // not in the member's own (never-read) one. [class.union]/8
        // allows at most one such member, so there is nothing to
        // arbitrate between.
        for (std::size_t i = 0; i < c->fields.size()
                                && i < c->field_union_rep.size(); ++i) {
            const int rep = c->field_union_rep[i];
            if (rep < 0 || static_cast<std::size_t>(rep) == i) continue;
            if (i < c->field_init_ir.size() && c->field_init_ir[i]
                && static_cast<std::size_t>(rep) < fields.size())
                fields[static_cast<std::size_t>(rep)] = fields[i];
        }
        return std::move(fields);
    }

    // #2300 T7c-2c — the mode a class-typed MEMBER's storage build takes
    // under its enclosing object's `mode`. `CtorOwned` promises that a
    // constructor applies the member's default member initialisers — but
    // the enclosing constructor default-initialises a member only by
    // calling the member class's default constructor
    // (`emit_implicit_field_default`), and a class whose implicit default
    // constructor was never materialised has none to call: its
    // initialisers then ran nowhere (`Box head_{}` inside std::variant's
    // storage never constructed its Box; the cell model's zero cells hid
    // it). Such a member is built eagerly.
    // #1144 — a class with NO default constructor at all: it declares a
    // constructor and none of them takes no argument (copy / move ones
    // included), so no default-initialisation of it is well-formed.
    // #1144 / #2437 (#2300 T7c-2c review r3, B1) — does default-
    // initialization of an object of class `c` call no usable constructor
    // ([class.default.ctor]/2: none is declared because another one is, or
    // the defaulted one is deleted — a member or base without a usable one,
    // a reference or const member without a default member initializer)?
    // A program cannot default-initialize such a class (ill-formed); only
    // std/'s one remaining departure does: the list sentinel is a `new
    // __list_node<T>` holding a T (#1144). The cell model handed that slot
    // a zero cell, which std/ then destroys; the byte model zero-
    // initializes its storage the same way, a temporary bridge reverted
    // with the sentinel's fix. `allocator::allocate` is raw storage since
    // #2300 T7d-2b review r1 B2, and an array `new T[n]` of such a class is
    // a compile-time error there; the predicate moved to callable_select,
    // where that diagnostic asks it too.
    static bool class_lacks_default_ctor(const Class* c) {
        return detail::callable_select::class_lacks_default_ctor(c);
    }
    NsdmiMode member_nsdmi_mode(TypePtr ft, NsdmiMode mode) const {
        if (mode != NsdmiMode::CtorOwned || !ft || ft->kind != TypeKind::Struct
            || !ft->class_def)
            return mode;
        for (const Function* m : ft->class_def->methods)
            if (m && m->is_constructor && m->owning_class == ft->class_def
                && m->body && m->params.size() == 1)
                return mode;
        return NsdmiMode::Eager;
    }
    // #2300 T7c — default-initialisation of an object of byte type `t`
    // at `g`, whose bytes the caller has already set (uninitialised for an
    // automatic or dynamic object, [dcl.init]/7.3 — so a member no
    // initialiser reaches reads as indeterminate; zero for a static or a
    // value-initialised one): the default member initialisers
    // `build_struct_fields_m` evaluates, in the same modes (#704, #787,
    // #1012), stored at the members' offsets. Nothing else is written.
    // #2300 T7d-3 — `as_base`: the object is a BASE subobject (every base
    // slot is walked as one): its virtual-base slots — its first
    // `virtual_subobjects.size()` fields, at its own class's complete-object
    // offsets, which in a more derived object are other subobjects' bytes —
    // are the complete object's to initialise, not its own.
    void init_bytes_nsdmi(GuestAddr g, TypePtr t, NsdmiMode mode, bool as_base = false) {
        if (!t || mode == NsdmiMode::None) return;
        if (t->kind == TypeKind::Array) {
            TypePtr el = t->array.elem;
            while (el && el->kind == TypeKind::Array) el = el->array.elem;
            if (!el || el->kind != TypeKind::Struct) return;
            const std::uint64_t es =
                static_cast<std::uint64_t>(type_byte_size(module_->target, t->array.elem));
            for (std::uint32_t i = 0; i < t->array.size; ++i) {
                GuestAddr e = g;
                e.addr += es * i;
                init_bytes_nsdmi(e, t->array.elem, mode);
            }
            return;
        }
        if (t->kind != TypeKind::Struct || !t->class_def) return;
        Class* c = t->class_def;
        for (std::size_t i = as_base ? c->virtual_subobjects.size() : 0; i < c->fields.size();
             ++i) {
            const bool own = (i < c->field_origin.size() && c->field_origin[i] == c);
            const std::int64_t fo = field_byte_offset(module_->target, c, i);
            if (fo < 0) continue;
            GuestAddr fg = g;
            fg.addr += static_cast<std::uint64_t>(fo);
            const Field& f = c->fields[i];
            const bool has_init = i < c->field_init_ir.size() && c->field_init_ir[i];
            if (own && mode == NsdmiMode::CtorOwned
                && i < c->field_init_sibling.size() && c->field_init_sibling[i])
                continue;   // #704 — the ctor re-evaluates it in place
            if (own && mode == NsdmiMode::CtorOwned && c->nsdmi_ctor_owned
                && has_init)
                continue;   // #787 — the ctor's `NsdmiInit` applies it
            if (own && has_init) {
                Machine sub(*this, Nested{});
                // #2300 T7c-2c review r1 F2 — the member is the result
                // object of its initializer's producers.
                Value fv = sub.eval_standalone(*c->field_init_ir[i],
                                               c->field_init_this, nullptr, &g,
                                               f.bit_width < 0 ? &fg : nullptr,
                                               f.type);
                Place fp = byte_place(fg, f.type);
                if (f.bit_width > 0) {
                    fp.bit_shift = static_cast<std::uint8_t>(
                        field_bit_shift(module_->target, c, i));
                    fp.bit_width = static_cast<std::uint16_t>(f.bit_width);
                }
                store_place(fp, std::move(fv));
                continue;
            }
            // A default member initializer with no IR is an EMPTY one
            // (`T w{};`): value-initialisation, i.e. zero for a member
            // with no constructor to run.
            if (own && !has_init && i < c->field_init_ast.size()
                && c->field_init_ast[i] && f.bit_width < 0) {
                const std::int64_t fs = type_byte_size(module_->target, f.type);
                if (fs > 0)
                    gmem().zero(f.type, fg, boom_fail());
                init_bytes_nsdmi(fg, f.type, mode);
                continue;
            }
            // A union member without an initialiser of its own: its
            // storage is the union's, which no other initialiser reaches.
            if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0) continue;
            if (own) {
                TypePtr ft = f.type;
                NsdmiMode sub = member_nsdmi_mode(ft, mode);
                if (sub == NsdmiMode::CtorOwned && ft && ft->kind == TypeKind::Array) {
                    TypePtr el = ft;
                    while (el && el->kind == TypeKind::Array) el = el->array.elem;
                    const bool elem_ctor_owns =
                        c->array_fields_ctor_owned && el
                        && el->kind == TypeKind::Struct && el->class_def
                        && el->class_def->nsdmi_ctor_owned;
                    if (!elem_ctor_owns) sub = NsdmiMode::Eager;
                }
                init_bytes_nsdmi(fg, ft, sub);
            } else {
                init_bytes_nsdmi(fg, f.type, mode, true);   // a base subobject
            }
        }
    }
    // A fresh object of byte class type `t` at `g` default-initialised
    // ([dcl.init]/7): indeterminate bytes, then its default member
    // initialisers. `value_init`: zero first ([dcl.init]/9).
    void default_init_bytes(GuestAddr g, TypePtr t, NsdmiMode mode,
                            bool value_init) {
        const std::uint64_t n =
            static_cast<std::uint64_t>(type_byte_size(module_->target, t));
        if (value_init) gmem().zero(t, g, boom_fail());
        else gmem().uninit(g, n, boom_fail());
        init_bytes_nsdmi(g, t, mode);
    }

    // Reinterpret a value read out of a union's shared slot as the
    // member that was actually named. `bitcast` gives the Float↔Int
    // pair the object-representation reading `memcpy` would ([basic.
    // types]); Int↔Int falls through to the ordinary mask/sign-extend
    // rule, which IS the little-endian narrowing read. #685.
    static bool punnable(TypePtr t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                     || t->kind == TypeKind::Bool);
    }
    Value union_view(const Value& v, TypePtr view) {
        if (!view || v.type == view) return v;
        if (!punnable(v.type) || !punnable(view)) return v;
        Value out = convert(v, view, /*bitcast=*/true);
        // The bitcast arm hands back the raw object representation
        // (32 or 64 bits of it); an integer member still only reads
        // as many bits as it has, so run it through the ordinary
        // mask/sign-extend rule. Idempotent for the Int↔Int arm,
        // which already went through it.
        if (view->kind == TypeKind::Int) out = convert(out, view);
        return out;
    }

    // The one conversion of a value to type `t`. `from` is the static
    // type of the source expression when the caller has one (a Convert's
    // operand node; null: the value's own type) — the source integer is
    // read in ITS shape (#2293, #2325). `bitcast` (`__builtin_bit_cast`,
    // a union member read) reinterprets the object representation
    // instead of converting the value.
    // #2300 T7c-2a — the member pointer a value of pointer-to-member type
    // `t` holds (docs/design/interp-byte-heap.md §3 T7c-2a): a `MemberPtr`
    // as it is; the null pointer constant (`nullptr`, a value-less
    // register) as the null member pointer ([conv.mem]/1); a member
    // function's `Function*` / code address (a function pointer value the
    // lowering typed as the member's) as that function with no
    // adjustment. Anything else — an integer above all, the #611 field
    // index carrier — is a producer this landing missed: loud.
    // #2300 T7d-1 — `&C::f`: the Virtual form for a virtual `f` (its
    // slot's offset in its class's primary vtable), else its code address.
    MemberPtr member_fn_value(const Function* f) {
        MemberPtr m;
        if (!gmem().member_function_ptr(f, m))
            boom("internal: virtual member function `" + std::string(f->name)
                 + "` has no slot in its class's vtable layout (#2300 T7d-1)");
        return m;
    }
    // #2300 T7d-1 review r1 — the subobjects of class `want` in an object
    // of class `dyn` (the dynamic class of a host cell, whose pointer names
    // the whole object), with their offsets in `dyn`'s layout; `path`
    // collects, per subobject, the offsets of the subobjects on every path
    // from the complete object down to it. A virtual base is ONE subobject
    // at its offset in `dyn` (`RecordLayout::vbases`), however reached.
    struct SubobjectAt {
        const Class* cls = nullptr;
        std::int64_t off = 0;
        std::vector<std::int64_t> path;
    };
    void collect_subobjects(const Class* cls, std::int64_t off, const Class* dyn,
                            const Class* want, std::vector<std::int64_t>& path,
                            std::vector<SubobjectAt>& out, bool& ok) const {
        path.push_back(off);
        if (cls == want) {
            SubobjectAt* hit = nullptr;
            for (SubobjectAt& s : out)
                if (s.off == off) hit = &s;
            if (!hit) {
                out.push_back(SubobjectAt{cls, off, {}});
                hit = &out.back();
            }
            hit->path.insert(hit->path.end(), path.begin(), path.end());
            path.pop_back();
            return;
        }
        const ::target::RecordLayout& rl = cls->layout.record;
        std::size_t k = 0;   // index into RecordShape::bases (no null bases)
        for (std::size_t i = 0; ok && i < cls->bases.size(); ++i) {
            const Class* b = cls->bases[i];
            if (!b) continue;
            const bool virt = i < cls->base_is_virtual.size() && cls->base_is_virtual[i];
            std::int64_t boff = -1;
            if (virt) {
                for (const ::target::VirtualBaseOffset& v : dyn->layout.record.vbases)
                    if (v.record == &b->layout.shape) boff = v.offset;
            } else if (k < rl.base_offsets.size() && rl.base_offsets[k] >= 0) {
                boff = off + rl.base_offsets[k];
            }
            ++k;
            if (boff < 0) { ok = false; break; }
            collect_subobjects(b, boff, dyn, want, path, out, ok);
        }
        path.pop_back();
    }
    // Is class `to` reached from class `cls` through non-virtual bases at
    // offset 0 only (`cls` itself included) — the conversions that move no
    // address, which base_adjust leaves as relabels?
    static bool zero_chain(const Class* cls, const Class* to) {
        if (!cls) return false;
        if (cls == to) return true;
        const ::target::RecordLayout& rl = cls->layout.record;
        std::size_t k = 0;
        for (std::size_t i = 0; i < cls->bases.size(); ++i) {
            const Class* b = cls->bases[i];
            if (!b) continue;
            const bool virt = i < cls->base_is_virtual.size() && cls->base_is_virtual[i];
            const bool zero = !virt && k < rl.base_offsets.size() && rl.base_offsets[k] == 0;
            ++k;
            if (zero && zero_chain(b, to)) return true;
        }
        return false;
    }
    // The offset of the `want` subobject a host-cell pointer's #645 anchor
    // PROVES, -1 when it proves none. The anchor is `{offset a, class K}`:
    // every explicit derived <-> base `Convert` — a static offset (2 / 3) or
    // a step through a virtual base (6) — moves it and records the class it
    // reached (`PtrMeta::obj_cls`). A MOST-DERIVED object's own position
    // proves its class too: the place of a named class object
    // (`named_object_class`), of a member or an array element
    // (`prove_complete`), and a pointer or dereference whose static type is
    // the class of the complete object its anchor stands at
    // (`located_class`, review r4). Any other anchor (one rebuilt from a
    // place, which cannot tell the whole cell from a base subobject the
    // cell pointer designates) carries no class and proves nothing. What the executor does not see is a zero-offset
    // relabel, which moves neither the address nor the subobject's offset:
    // so the answer is the `want` subobject AT offset `a` that a chain of
    // offset-0 non-virtual bases joins to K (up or down). Only for the
    // complete object `cell` — the anchor's own object, or one inside it
    // (a member, an array element: the anchor keeps the enclosing object's
    // byte position, #645), whose offset there `locate_cell` finds by
    // descending to it.
    std::int64_t anchored_offset(const Class* complete, const Class* want,
                                 const Value& ptr, const Value* cell) {
        Value* const root = ptr.obj_root();
        const Class* k = ptr.obj_cls();
        if (!complete || !root || !cell || !k) return -1;   // no class proves nothing
        std::int64_t a = ptr.obj_off();
        if (root != cell) {
            std::int64_t at = -1;
            bool whole = false;
            if (!locate_in(root, a, cell, at, whole) || !whole) return -1;
            a -= at;
        }
        std::vector<SubobjectAt> cands;
        std::vector<std::int64_t> path;
        bool ok = true;
        collect_subobjects(complete, 0, complete, want, path, cands, ok);
        if (!ok) return -1;
        std::int64_t hit = -1;
        int n = 0;
        for (const SubobjectAt& c : cands)
            if (c.off == a && (zero_chain(k, want) || zero_chain(want, k))) {
                hit = c.off;
                ++n;
            }
        return n == 1 ? hit : -1;
    }
    // The offset in `dyn` of the `want` subobject a host-cell pointer
    // designates (`ptr`, the whole object `cell`). A unique one is the
    // answer; with several (a repeated base), only what the anchor proves
    // (`anchored_offset`). An anchor of another object (taken during
    // construction, when the dynamic class is not the complete one),
    // several candidates, or no anchor: never guessed — it traps.
    std::int64_t resolve_subobject(const Class* dyn, const Class* want,
                                   const Value& ptr, const Value* cell,
                                   const std::string& what) {
        if (dyn == want) return 0;
        boom("internal: resolve_subobject (" + what + " through a host-cell pointer)" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        std::vector<SubobjectAt> cands;
        std::vector<std::int64_t> path;
        bool ok = true;
        collect_subobjects(dyn, 0, dyn, want, path, cands, ok);
        if (!ok)
            boom("internal: " + what + ": the layout of `" + std::string(dyn->name)
                 + "` does not place its bases (#2300 T7d-1)");
        if (cands.empty())
            boom(what + ": a `" + std::string(dyn->name) + "` object has no `"
                 + std::string(want->name) + "` subobject");
        if (cands.size() == 1) return cands[0].off;
        const Class* complete = cell && cell->type && cell->type->kind == TypeKind::Struct
                                    ? cell->type->class_def : nullptr;
        if (dyn == complete) {
            const std::int64_t at = anchored_offset(complete, want, ptr, cell);
            if (at >= 0) return at;
        }
        boom(what + " on a `" + std::string(dyn->name) + "` object, which has "
             + std::to_string(cands.size()) + " `" + std::string(want->name)
             + "` subobjects: this host-cell pointer does not say which one it "
             "designates (it records a subobject only through its explicit base "
             "conversions)");
        return 0;
    }
    // #2300 T7d-1 review r3 — `Convert` 6, a derived -> base conversion
    // through a virtual base, on a host-cell pointer: the anchor moves to
    // the base's ONE subobject below the source subobject the anchor proves
    // (the virtual base's offset in the complete object's layout), with its
    // class. When the source subobject is not proven the anchor is dropped,
    // never kept stale.
    void virtual_step_anchor(Value& v, const Class* from, const Class* to) {
        Value* const* cp = std::get_if<Value*>(&v.payload);
        if (!cp || !*cp || !v.obj_root()) return;
        boom("internal: virtual_step_anchor (a virtual-base conversion of a host-cell pointer)" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        Value* root = v.obj_root();
        Value* cell = *cp;   // the whole object (a host-cell pointer names it)
        const Class* complete = cell->type && cell->type->kind == TypeKind::Struct
                                    ? cell->type->class_def : nullptr;
        std::int64_t at = 0;
        bool whole = true;
        if (root != cell && !locate_in(root, v.obj_off(), cell, at, whole))
            whole = false;
        const std::int64_t fo = whole && complete && from
                                    ? anchored_offset(complete, from, v, cell) : -1;
        if (fo >= 0) {
            std::vector<SubobjectAt> below;
            std::vector<std::int64_t> path;
            bool ok = true;
            collect_subobjects(from, fo, complete, to, path, below, ok);
            if (ok && below.size() == 1) {
                v.set_anchor(root, at + below[0].off, to);
                return;
            }
        }
        v.set_anchor(nullptr, 0);
    }
    // #2300 T7d-1 — the function a call through the Virtual form of a
    // pointer to member function of class `pm_class` calls on the object
    // `recv` points to ([expr.mptr.oper]/4: the final overrider for the
    // object's dynamic type, [class.cdtor]/4 during its construction): the
    // entry at the pointer's vtable offset of the vtable of the object's
    // subobject at `this + adj`, in the C++ ABI's group of its dynamic
    // class (`Class::abi_vtables`). Until T7d-2 such an object is a host
    // cell, whose pointer names the whole object: the subobject's offset is
    // the static class's in the dynamic class's layout plus `adj`.
    // ---- #2300 T7d-2b: the dynamic type of a byte object -----------------
    // A vptr's bytes: a pointer-width unsigned integer holding the address
    // point of a vtable of a recorded group (`GuestMemory::vtable_group`).
    // No provenance: the code region is not data, and the record — not the
    // bits — is what the executor trusts.
    TypePtr vptr_type() const {
        return const_cast<TypeArena&>(module_->types).int_t(tinfo().uintptr_type);
    }
    // The record of the vtable a byte object's `s` subobject at `at` names,
    // or null with `why` set: 1 — the vptr bytes are uninitialised (never
    // constructed, or destroyed: `KEndLifetime` uninitialised them); 2 —
    // they name no vtable; 3 — the vtable does not serve `s` (#2453: the
    // object is not an `s` — its subobject class neither is `s` nor has it
    // on its primary chain, a virtual primary base placed there included).
    const GuestMemory::VTableRecord* try_dynamic_of(GuestAddr at, const Class* s, int& why) {
        why = 0;
        const ::target::RecordLayout& l = s->layout.record;
        GuestAddr v = at;
        v.addr = wrap_addr(at.addr + static_cast<std::uint64_t>(l.vptr_offset));
        const FailFn& fail = boom_fail();
        TypePtr vt = vptr_type();
        const std::uint64_t n = static_cast<std::uint64_t>(type_byte_size(module_->target, vt));
        if (!gmem().initialised(v, n, fail)) { why = 1; return nullptr; }
        const std::uint64_t ap = to_wide(gmem().load(vt, v, fail)).lo;
        const GuestMemory::VTableRecord* r = gmem().vtable_at(ap);
        if (!r) { why = 2; return nullptr; }
        if (!r->serves_class(s)) { why = 3; return r; }
        return r;
    }
    const GuestMemory::VTableRecord& dynamic_of(GuestAddr at, const Class* s,
                                                const std::string& what) {
        if (!s) boom("internal: " + what + " with no static class");
        const ::target::RecordLayout& l = s->layout.record;
        if (!l.valid || l.vptr_offset < 0)
            boom("internal: " + what + " on `" + std::string(s->name)
                 + "`, which has no vptr");
        int why = 0;
        const GuestMemory::VTableRecord* r = try_dynamic_of(at, s, why);
        if (why == 1)
            boom(what + " on a `" + std::string(s->name) + "` object whose vptr is "
                 "uninitialised: the object was never constructed, or its lifetime "
                 "has ended ([basic.life]/6-7)");
        if (why == 2)
            boom(what + " on a `" + std::string(s->name) + "` object whose vptr "
                 "names no vtable: its bytes were not written by a constructor "
                 "([basic.life]/6)");
        if (why == 3)
            boom(what + " through a `" + std::string(s->name) + "` glvalue on storage "
                 "holding a `" + std::string(r->subobject ? r->subobject->name : "?")
                 + "` subobject of a `" + std::string(r->complete->name)
                 + "` object ([basic.lval]/11, [basic.life]/7)");
        return *r;
    }
    // #2300 T7d-3 — the vcall / vbase-offset component of record `r` at
    // `position` bytes from its address point (negative: the k-th
    // component sits k + 3 entries below it, `VTable::offsets`).
    std::int64_t vtable_component(const GuestMemory::VTableRecord& r, std::int64_t position,
                                  const std::string& what) {
        const std::int64_t es = r.layout ? r.layout->entry_size : 0;
        const std::int64_t k = es > 0 && position % es == 0 ? -position / es - 3 : -1;
        if (k < 0 || static_cast<std::size_t>(k) >= r.offsets.size())
            boom("internal: " + what + ": no vcall / vbase offset at " + std::to_string(position)
                 + " in the vtable of the `" + std::string(r.subobject ? r.subobject->name : "?")
                 + "` subobject of a `" + std::string(r.complete->name) + "` object");
        return r.offsets[static_cast<std::size_t>(k)];
    }
    // [class.cdtor]/4 — the vptr stores of C's constructor / destructor on
    // the byte object at `at` (InitVPtrs, ir.h): at the vptr of each of C's
    // dynamic subobjects, the address point of that subobject's vtable in
    // C's group — or, when C has a virtual base and is a BASE subobject of
    // the object under construction (the activation's construction
    // context, Q4 a), in the construction group of C-in-the-complete-class
    // (Itanium 2.6.2): C's overriders over the complete object's offsets.
    void init_vptrs(GuestAddr at, const Class* c) {
        if (!c) return;
        const Env* e = envs_.empty() ? nullptr : &envs_.back();
        const bool vbases = !c->layout.record.vbases.empty();
        const std::vector<std::uint64_t>* aps = nullptr;
        if (!vbases || !e || !e->cctx_class
            || (e->cctx_class == c && e->cctx_addr.addr == at.addr)) {
            if (vbases && (!e || !e->cctx_class))
                boom("internal: constructing the vptrs of a `" + std::string(c->name)
                     + "` object with no construction context (#2300 T7d-3)");
            aps = &gmem().vtable_group(c);
        } else {
            const std::int64_t off = static_cast<std::int64_t>(at.addr - e->cctx_addr.addr);
            aps = &gmem().construction_group(e->cctx_class, c, off);
            if (aps->empty())
                boom("internal: no construction vtable for the `" + std::string(c->name)
                     + "` subobject at offset " + std::to_string(off) + " of a `"
                     + std::string(e->cctx_class->name) + "` object (#2300 T7d-3)");
        }
        if (aps->empty())
            boom("internal: class `" + std::string(c->name)
                 + "` has no vtable group to store (#2300 T7d-2b)");
        // Review r2 — record the store on the object under construction
        // that holds this subobject (`vbase_address`'s window ends here).
        auto& uc = shared_->under_construction;
        for (std::size_t i = uc.size(); i > 0; --i)
            if (at.addr >= uc[i - 1].addr && at.addr - uc[i - 1].addr < uc[i - 1].size) {
                uc[i - 1].stored.emplace_back(at.addr, c);
                break;
            }
        const FailFn& fail = boom_fail();
        TypePtr vt = vptr_type();
        for (std::uint64_t ap : *aps) {
            const GuestMemory::VTableRecord* r = gmem().vtable_at(ap);
            if (!r || !r->subobject || r->subobject->layout.record.vptr_offset < 0)
                boom("internal: a vtable of `" + std::string(c->name)
                     + "` serves no polymorphic subobject");
            GuestAddr v = at;
            v.addr = wrap_addr(at.addr + static_cast<std::uint64_t>(r->offset)
                               + static_cast<std::uint64_t>(
                                     r->subobject->layout.record.vptr_offset));
            gmem().store(vt, v, make_int_value(tinfo(), vt, Wide::from_u64(ap)), fail);
        }
    }
    // #2300 T7d-3 — the non-virtual part of an object of type `t` (`nvsize`
    // for a class with virtual bases, else its data size): what a BASE
    // subobject's end of lifetime and zero step reach — its complete-object
    // layout would reach into other subobjects.
    std::uint64_t lifetime_size(TypePtr t) {
        if (t && t->kind == TypeKind::Struct && t->class_def
            && !t->class_def->layout.record.vbases.empty()
            && t->class_def->layout.record.nvsize > 0)
            return static_cast<std::uint64_t>(t->class_def->layout.record.nvsize);
        return gmem().data_size(t);
    }
    // ---- #2300 T7d-3: the one run-time derived -> base conversion -------
    // The unique `to` subobject below a `from` object, as a path: the last
    // virtual base on it (null: none) and the static offset after it (from
    // `from` when there is none). `found` false: no such subobject, or
    // several (ambiguous).
    using UpPath = UpPathRec;
    static void up_paths(const Class* c, const Class* to, const Class* vb, std::int64_t acc,
                         std::vector<UpPath>& out, int depth = 0) {
        if (!c || depth > 64) return;
        if (c == to) {
            for (const UpPath& p : out)
                if (p.vbase == vb && p.rest == acc) return;   // one subobject
            UpPath p;
            p.found = true;
            p.vbase = vb;
            p.rest = acc;
            out.push_back(p);
            return;
        }
        const ::target::RecordLayout& l = c->layout.record;
        std::size_t j = 0;
        for (std::size_t i = 0; i < c->bases.size(); ++i) {
            const Class* b = c->bases[i];
            if (!b) continue;
            const std::int64_t bo = j < l.base_offsets.size() ? l.base_offsets[j] : -1;
            ++j;
            if (i < c->base_is_virtual.size() && c->base_is_virtual[i])
                up_paths(b, to, b, 0, out, depth + 1);
            else if (bo >= 0)
                up_paths(b, to, vb, acc + bo, out, depth + 1);
        }
    }
    const UpPath& up_path(const Class* from, const Class* to) {
        auto key = std::make_pair(from, to);
        auto it = shared_->up_paths.find(key);
        if (it != shared_->up_paths.end()) return it->second;
        std::vector<UpPath> all;
        up_paths(from, to, nullptr, 0, all);
        UpPath p;
        if (all.size() == 1) p = all[0];
        return shared_->up_paths.emplace(key, p).first->second;
    }
    // The address of the virtual base `vb` of the `from` object at `a`:
    // `a` plus the vbase offset read from the object's vtable at `from`'s
    // position for `vb` (Itanium 2.5.2). In the window a constructor's
    // `InitVPtrs` has not reached yet ([class.cdtor]/3 allows the
    // conversion once the class's construction has started), the vptr does
    // not serve `from`: an object UNDER CONSTRUCTION holding a `from`
    // subobject at `a` (`Shared::under_construction`, looked up by address
    // — review r1 B0) answers, the virtual base's offset being its complete
    // class's layout's. Anything else traps.
    GuestAddr vbase_address(GuestAddr a, const Class* from, const Class* vb,
                            const std::string& what) {
        std::int64_t pos = 0;
        for (const ::target::VBaseOffsetPosition& p : from->abi_vtables.vbase_offsets)
            if (p.vbase == &vb->layout.shape) pos = p.position;
        if (pos == 0)
            boom("internal: " + what + ": `" + std::string(vb->name)
                 + "` is no virtual base of `" + std::string(from->name)
                 + "` in its vtable layout (#2300 T7d-3)");
        int why = 0;
        const GuestMemory::VTableRecord* r = try_dynamic_of(a, from, why);
        if (why == 0) {
            GuestAddr out = a;
            out.addr = wrap_addr(a.addr + static_cast<std::uint64_t>(
                                              vtable_component(*r, pos, what)));
            return out;
        }
        // Review r2 — the window ends at the `from` subobject's own
        // `InitVPtrs`: once that ran, a vptr that does not serve `from`
        // (bytes naming no vtable included) is corrupted or forged and
        // traps below. Before it the bytes are not yet the object's vptr
        // (uninitialised, a base's, or whatever the storage held: a zeroed
        // static, reused storage).
        const auto& uc = shared_->under_construction;
        for (std::size_t i = uc.size(); i > 0; --i) {
            const Shared::UnderConstruction& u = uc[i - 1];
            if (a.addr < u.addr || a.addr - u.addr >= u.size) continue;
            bool own_stored = false;
            for (const auto& st : u.stored)
                if (st.first == a.addr && st.second == from) own_stored = true;
            if (own_stored) continue;
            const Class* cc = u.cls;
            const std::int64_t off = static_cast<std::int64_t>(a.addr - u.addr);
            std::vector<SubObj> fs;
            subobjects_static(cc, from, fs);
            bool here = false;
            for (const SubObj& s : fs)
                if (s.off == off) here = true;
            std::int64_t vo = -1;
            for (const ::target::VirtualBaseOffset& v : cc->layout.record.vbases)
                if (v.record == &vb->layout.shape) vo = v.offset;
            if (here && vo >= 0) {
                GuestAddr out = a;
                out.addr = wrap_addr(u.addr + static_cast<std::uint64_t>(vo));
                return out;
            }
        }
        if (why == 1)
            boom(what + " on a `" + std::string(from->name) + "` object whose vptr is "
                 "uninitialised and which is no object under construction (its "
                 "constructor's pre-vptr window covers only the object it builds): "
                 "it was never constructed, or its lifetime has ended "
                 "([basic.life]/6-7, [class.cdtor]/3)");
        (void)dynamic_of(a, from, what);   // the trap, with its message
        boom("internal: " + what + ": no vbase offset");
    }
    // [except.handle]/3 — a handler of a base class (or a pointer to one)
    // binds the thrown object's (or pointer's) base subobject: `upcast`,
    // static or through a virtual base. False (nothing moved) when `to` is
    // no unique base of `from`.
    bool handler_upcast(GuestAddr& a, const Class* from, const Class* to) {
        if (!from || !to || from == to || !up_path(from, to).found) return false;
        a = upcast(a, from, to, "a handler's base conversion");
        return true;
    }
    // [conv.ptr]/3, [expr.static.cast]/11's inverse — a pointer to a `from`
    // object at `a` converted to its unique `to` base subobject: the static
    // offset, or, through a virtual base, that base's address from the
    // object's vtable and then the static rest.
    GuestAddr upcast(GuestAddr a, const Class* from, const Class* to, const std::string& what) {
        if (!from || !to || from == to) return a;
        const UpPath& p = up_path(from, to);
        if (!p.found)
            boom("internal: " + what + ": `" + std::string(to->name)
                 + "` is no unique base of `" + std::string(from->name) + "`");
        GuestAddr out = p.vbase ? vbase_address(a, from, p.vbase, what) : a;
        out.addr = wrap_addr(out.addr + static_cast<std::uint64_t>(p.rest));
        return out;
    }
    // The function a vtable entry runs, and its thunk (`entry` is a code
    // address of the record: the overrider's own, or a thunk's).
    struct VEntry {
        Function* fn = nullptr;
        const GuestMemory::ThunkRecord* thunk = nullptr;
        ::target::VTableEntry::Kind kind = ::target::VTableEntry::Kind::Function;
    };
    VEntry virtual_entry(const GuestMemory::VTableRecord& r, std::uint64_t slot_off,
                         const std::string& what) {
        const std::uint64_t es = r.layout ? static_cast<std::uint64_t>(r.layout->entry_size) : 0;
        if (es == 0 || slot_off % es != 0 || slot_off / es >= r.entries.size())
            boom(what + ": vtable offset " + std::to_string(slot_off)
                 + " names no slot of the vtable of the `"
                 + std::string(r.subobject ? r.subobject->name : "?") + "` subobject of a `"
                 + std::string(r.complete->name) + "` object");
        const std::uint64_t code = r.entries[slot_off / es];
        if (code == 0)
            boom(what + ": `" + std::string(r.complete->name)
                 + "` has no unique final overrider for the slot ([class.virtual]/2)");
        VEntry out;
        if (const GuestMemory::ThunkRecord* th = gmem().thunk_at(code)) {
            out.fn = const_cast<Function*>(th->fn);
            out.thunk = th;
            out.kind = th->kind;
            return out;
        }
        out.fn = const_cast<Function*>(gmem().function_at(code));
        if (!out.fn) boom("internal: a vtable entry names no function");
        return out;
    }
    // A thunk's `this` adjustment (Itanium 2.5.3): the non-virtual part,
    // then — for a virtual thunk — the vcall offset read from the vtable of
    // the virtual base `this` then points to.
    GuestAddr thunk_this(const VEntry& e, GuestAddr at, const std::string& what) {
        if (!e.thunk) return at;
        at.addr = wrap_addr(at.addr + static_cast<std::uint64_t>(e.thunk->this_adjustment));
        if (e.thunk->this_virtual) {
            if (!e.thunk->this_vbase)
                boom("internal: " + what + ": a virtual thunk names no virtual base");
            const GuestMemory::VTableRecord& w =
                dynamic_of(at, e.thunk->this_vbase, what + " (a virtual thunk)");
            at.addr = wrap_addr(at.addr + static_cast<std::uint64_t>(
                                              vtable_component(w, e.thunk->vcall_offset, what)));
        }
        return at;
    }
    // #2300 T7d-2b (Q5 a) — the RTTI object of the type spelled `name`: one
    // sealed static block per type, laid out by the ABI's
    // `type_info_model()` — the vptr (std::type_info's group), then the
    // name pointer — which std/typeinfo's class must match (checked once,
    // by SHAPE: one data member, a pointer to `char`, at the model's
    // offset; never read by name). `operator==` is address identity: one
    // object per type. `name()` is cpplet's spelling ([type.info]/9).
    GuestAddr rtti_object(std::string_view name, const Class* ti) {
        std::string key(name);
        auto it = shared_->rtti_objects.find(key);
        if (it != shared_->rtti_objects.end()) return it->second;
        if (!ti) boom("typeid without <typeinfo> ([expr.typeid]/6)");
        const ::target::TypeInfoModel m = module_->target.cxx_abi().type_info_model();
        const ::target::RecordLayout& l = ti->layout.record;
        std::size_t name_field = static_cast<std::size_t>(-1);
        std::size_t own = 0;
        for (std::size_t i = 0; i < ti->fields.size(); ++i) {
            if (i < ti->field_origin.size() && ti->field_origin[i] != ti) continue;
            ++own;
            name_field = i;
        }
        TypePtr nt = name_field < ti->fields.size() ? ti->fields[name_field].type : nullptr;
        TypePtr char_t = nt && nt->kind == TypeKind::Pointer ? nt->pointee : nullptr;
        const bool shape_ok =
            m.valid && l.valid && byte_repr(struct_type_of(const_cast<Class*>(ti)))
            && l.vptr_offset == m.vptr_offset
            && type_byte_size(module_->target, struct_type_of(const_cast<Class*>(ti))) == m.size
            && own == 1 && char_t && char_t->kind == TypeKind::Int
            && char_t->int_.kind == ::target::IntKind::Char
            && field_byte_offset(module_->target, ti, name_field) == m.name_offset;
        if (!shape_ok)
            boom("internal: std::type_info's declaration (std/typeinfo) does not "
                 "match the ABI's type_info model (a vptr, then one `const char*` "
                 "at offset " + std::to_string(m.name_offset) + ", "
                 + std::to_string(m.size) + " bytes)");
        GuestAddr g = gmem().allocate(static_cast<std::uint64_t>(m.size),
                                      static_cast<std::uint64_t>(m.align),
                                      mem::BlockKind::Literal,
                                      struct_type_of(const_cast<Class*>(ti)));
        init_vptrs(g, ti);
        std::vector<std::uint64_t> units;
        for (char ch : key) units.push_back(static_cast<std::uint8_t>(ch));
        GuestAddr name_at = static_chars(char_t, units);
        gmem().seal(name_at);
        GuestAddr f = g;
        f.addr += static_cast<std::uint64_t>(m.name_offset);
        gmem().store(nt, f, gptr_val(nt, name_at), boom_fail());
        gmem().seal(g);
        shared_->rtti_objects.emplace(std::move(key), g);
        return g;
    }
    // #2300 T7d-2b — every subobject of class `t` in an object of class
    // `c` at `at`, with whether a path to it from `c` is all public bases
    // (the [expr.dynamic.cast]/8 search). #2300 T7d-3 — a virtual base sits
    // where `vbo` places it (its offset from the MOST-DERIVED object, which
    // is what `at` counts from; -1: unknown), once however many paths reach
    // it ([class.mi]/4): a subobject is listed once, public when any path
    // to it is. `kNoVBase`: `vbo` cannot place it.
    struct SubObj { std::int64_t off; bool pub; };
    static constexpr std::int64_t kNoVBase = std::numeric_limits<std::int64_t>::min();
    template <class VBO>
    static void subobjects_in(const Class* c, const Class* t, std::int64_t at, bool pub,
                              const VBO& vbo, std::vector<SubObj>& out, int depth = 0) {
        if (!c || depth > 64) return;
        if (c == t) {
            bool merged = false;
            for (SubObj& o : out)
                if (o.off == at) { o.pub = o.pub || pub; merged = true; }
            if (!merged) out.push_back({at, pub});
        }
        const ::target::RecordLayout& l = c->layout.record;
        std::size_t j = 0;
        for (std::size_t i = 0; i < c->bases.size(); ++i) {
            const Class* b = c->bases[i];
            if (!b) continue;
            const std::int64_t bo = j < l.base_offsets.size() ? l.base_offsets[j] : -1;
            ++j;
            const bool bp = pub && (i >= c->base_is_public.size() || c->base_is_public[i]);
            if (i < c->base_is_virtual.size() && c->base_is_virtual[i]) {
                const std::int64_t vo = vbo(b);
                if (vo != kNoVBase) subobjects_in(b, t, vo, bp, vbo, out, depth + 1);
                continue;
            }
            if (bo < 0) continue;
            subobjects_in(b, t, at + bo, bp, vbo, out, depth + 1);
        }
    }
    // The subobjects of class `t` in a COMPLETE object of class `cc` (its
    // virtual bases where its own layout places them).
    static void subobjects_static(const Class* cc, const Class* t, std::vector<SubObj>& out) {
        auto vbo = [cc](const Class* vb) -> std::int64_t {
            for (const ::target::VirtualBaseOffset& v : cc->layout.record.vbases)
                if (v.record == &vb->layout.shape) return v.offset;
            return kNoVBase;
        };
        subobjects_in(cc, t, 0, true, vbo, out);
    }
    // The subobjects of class `t` in the most-derived object of record `r`
    // (`r.complete` at offset-to-top from `r`'s subobject) — or, with `in`,
    // in its `in` subobject at `at` — offsets from the most-derived object:
    // its virtual bases where the vbase offsets of its own vtable place
    // them — during construction, the construction group's
    // ([class.cdtor]/6).
    void subobjects_dynamic(const GuestMemory::VTableRecord& r, const Class* t,
                            std::vector<SubObj>& out, const std::string& what,
                            const Class* in = nullptr, std::int64_t at = 0) {
        const Class* m = r.complete;
        const GuestMemory::VTableRecord* top =
            r.group && !r.group->empty() ? gmem().vtable_at((*r.group)[0]) : nullptr;
        auto vbo = [&](const Class* vb) -> std::int64_t {
            for (const ::target::VBaseOffsetPosition& p : m->abi_vtables.vbase_offsets)
                if (p.vbase == &vb->layout.shape) {
                    if (!top) boom("internal: " + what + ": a group with no primary vtable");
                    return vtable_component(*top, p.position, what);
                }
            boom("internal: " + what + ": `" + std::string(vb->name)
                 + "` is no virtual base of `" + std::string(m->name) + "`");
        };
        subobjects_in(in ? in : m, t, at, true, vbo, out);
    }

    // #2300 T7d-2b — a pointer the byte arms of the dynamic type serve: a
    // byte address that is not inside a host cell placed in byte storage
    // (an overlay: since #2300 T7d-3 only an object of a class with no
    // valid byte layout is a cell — T7d-4 refuses those and deletes this).
    bool byte_object(const Value& v) {
        if (!is_gptr(v)) return false;
        std::uint64_t in = 0;
        return gmem().overlay_containing(std::get<GuestAddr>(v.payload), in) == nullptr;
    }

    // #2300 T7d-2b — the host cell a CELL-path receiver of the dynamic type
    // designates: its own `Value*`, or the cell placed over a byte address
    // (`cellify_this`: a byte-class base of a placed virtual-base object
    // included). Null for anything else.
    Value* cell_of_receiver(const Value& v) {
        if (auto* p = std::get_if<Value*>(&v.payload)) return *p;
        if (!is_gptr(v)) return nullptr;
        Value t = v;
        cellify_this(t);
        auto* q = std::get_if<Value*>(&t.payload);
        return q ? *q : nullptr;
    }

    // Does `c` have a virtual destructor (its own, or overriding a base's)?
    static bool has_virtual_destructor(const Class* c) {
        for (const Function* m : c->vtable)
            if (m && m->is_destructor) return true;
        return false;
    }
    // A covariant return's adjustment, run when the overrider returns: a
    // constant offset, or (#2300 T7d-3, `flag`) a conversion through a
    // virtual base — `upcast` of the returned pointer from the thunk's
    // `return_from` to its `return_to`, the thunk record carried in
    // `held` as its host address.
    void push_return_adjustment(const VEntry& e, TypePtr to) {
        if (!e.thunk) return;
        Ctrl k = mk(Ctrl::KRetAdjust);
        k.type = to;
        if (e.thunk->return_virtual) {
            k.flag = true;
            k.held.payload = Wide::from_u64(static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(e.thunk)));
        } else {
            if (e.thunk->return_adjustment == 0) return;
            k.held.payload = Wide::from_i64(e.thunk->return_adjustment);
        }
        push(std::move(k));
    }

    const Function* virtual_member_callee(const MemberPtr& pm, const Class* pm_class,
                                          Value& recv, TypePtr call_type = nullptr) {
        // A class with no vptr has no vtable for the bytes to index: they
        // were not made by `&C::f` (forged, or copied from another class).
        if (pm_class && pm_class->layout.record.valid
            && pm_class->layout.record.vptr_offset < 0)
            boom("call through an invalid pointer to member function: its bytes "
                 "name a virtual function's vtable slot (offset "
                 + std::to_string(pm.word >> 1) + "), and `"
                 + std::string(pm_class->name)
                 + "` has no vtable (it is not polymorphic)");
        // #2300 T7d-2b — a byte object: the dynamic class from the vptr of
        // its `pm_class` subobject, then the vtable of the subobject at
        // `this + adj` in that class's group, then the entry at the
        // pointer's vtable offset — the function or thunk the vtable holds
        // (its `this` adjustment applied on top of `adj`, which the caller
        // adds; a covariant return adjusted when it returns).
        if (byte_object(recv)) {
            if (!pm_class)
                boom("call through a virtual member function pointer on an object "
                     "that is not of a class type");
            GuestAddr a = std::get<GuestAddr>(recv.payload);
            const GuestMemory::VTableRecord& r0 =
                dynamic_of(a, pm_class, "a call through a virtual member function pointer");
            const Class* dyn = r0.complete;
            const std::int64_t at = r0.offset + pm.delta;
            // The record's own group: a construction group during a base's
            // construction ([class.cdtor]/4).
            const ::target::VTableLayout& vt = *r0.layout;
            const std::vector<std::uint64_t>& aps = *r0.group;
            const GuestMemory::VTableRecord* rec = nullptr;
            const ::target::VTable* table = nullptr;
            for (std::size_t i = 0; i < vt.vtables.size() && i < aps.size(); ++i)
                if (vt.vtables[i].offset == at) {
                    rec = gmem().vtable_at(aps[i]);
                    table = &vt.vtables[i];
                }
            const std::uint64_t off = pm.word >> 1;
            const std::uint64_t es = static_cast<std::uint64_t>(vt.entry_size);
            if (!rec)
                boom("call through an invalid pointer to member function: the `"
                     + std::string(dyn->name) + "` object has no vtable at offset "
                     + std::to_string(at) + " (its adjustment names no polymorphic "
                     "subobject)");
            if (es == 0 || off % es != 0 || off / es >= rec->entries.size())
                boom("call through an invalid pointer to member function: vtable "
                     "offset " + std::to_string(off) + " names no slot of the "
                     "vtable of the `" + std::string(dyn->name) + "` object at offset "
                     + std::to_string(at) + " (" + std::to_string(rec->entries.size())
                     + " slots of " + std::to_string(es) + " bytes)");
            // The slot's kind is the ABI's (a destructor's entry with no
            // adjustment is the destructor's own address, no thunk record).
            if (table && off / es < table->functions.size()
                && table->functions[off / es].kind != ::target::VTableEntry::Kind::Function)
                boom("call through an invalid pointer to member function: vtable "
                     "offset " + std::to_string(off) + " names a destructor's slot");
            VEntry e = virtual_entry(*rec, off, "call through a pointer to member function");
            // The thunk adjusts the subobject at `this + adj`; the caller
            // adds `adj` afterwards.
            GuestAddr t = a;
            t.addr = wrap_addr(a.addr + static_cast<std::uint64_t>(pm.delta));
            t = thunk_this(e, t, "a call through a pointer to member function");
            a.addr = wrap_addr(t.addr - static_cast<std::uint64_t>(pm.delta));
            recv.payload = a;
            push_return_adjustment(e, call_type);
            return e.fn;
        }
        cellify_this(recv);   // #2300 T7a — an overlay receiver
        Value* const* pp = std::get_if<Value*>(&recv.payload);
        if (!pp || !*pp) {
            if (is_gptr(recv))
                boom("internal: a call through a virtual member function pointer "
                     "on a byte address that names no host cell (#2300 T7d-2b: "
                     "only a class with a virtual base is a cell)");
            boom("call through a pointer to member function on a null object pointer");
        }
        Class* dyn = dynamic_class_of(*pp);
        if (!dyn || !pm_class)
            boom("call through a virtual member function pointer on an object "
                 "that is not of a class type");
        std::int64_t at = resolve_subobject(dyn, pm_class, recv, *pp,
                                            "a call through a virtual member "
                                            "function pointer");
        at += pm.delta;
        const ::target::VTableLayout& vt = dyn->abi_vtables;
        if (!vt.valid || vt.entry_size <= 0)
            boom("internal: class `" + std::string(dyn->name)
                 + "` has no vtable layout (#2300 T7d-1)");
        const ::target::VTable* table = nullptr;
        for (const ::target::VTable& t : vt.vtables)
            if (t.offset == at) table = &t;
        const std::uint64_t off = pm.word >> 1;
        const std::uint64_t es = static_cast<std::uint64_t>(vt.entry_size);
        if (!table)
            boom("call through an invalid pointer to member function: the `"
                 + std::string(dyn->name) + "` object has no vtable at offset "
                 + std::to_string(at) + " (its adjustment names no polymorphic "
                 "subobject)");
        if (off % es != 0 || off / es >= table->functions.size())
            boom("call through an invalid pointer to member function: vtable "
                 "offset " + std::to_string(off) + " names no slot of the "
                 "vtable of the `" + std::string(dyn->name) + "` object at offset "
                 + std::to_string(at) + " (" + std::to_string(table->functions.size())
                 + " slots of " + std::to_string(es) + " bytes)");
        const ::target::VTableEntry& e = table->functions[off / es];
        if (e.kind != ::target::VTableEntry::Kind::Function)
            boom("call through an invalid pointer to member function: vtable "
                 "offset " + std::to_string(off) + " names a destructor's slot");
        const Function* f = abi_virtual_function(e.overrider);
        if (!f)
            boom("call through a pointer to member function: `"
                 + std::string(dyn->name) + "` has no unique final overrider "
                 "for the virtual function it names");
        return f;
    }
    MemberPtr member_ptr_value(const Value& v, TypePtr t) {
        if (const MemberPtr* m = std::get_if<MemberPtr>(&v.payload)) return *m;
        if (std::holds_alternative<std::monostate>(v.payload)) return MemberPtr{};
        if (Value* const* p = std::get_if<Value*>(&v.payload); p && !*p)
            return MemberPtr{};
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        const bool fn = t && t->kind == TypeKind::Pointer;
        if (fn) {
            if (Function* const* f = std::get_if<Function*>(&v.payload))
                return member_fn_value(*f);
            if (const GuestAddr* g = std::get_if<GuestAddr>(&v.payload))
                return MemberPtr{0, g->addr};
        }
        boom("internal: a value of pointer-to-member type `" + render_type_or_unknown(t)
             + "` holds no member pointer (#2300 T7c-2a)");
        return MemberPtr{};
    }

    Value convert(const Value& v, TypePtr t, bool bitcast = false,
                  TypePtr from = nullptr) {
        Value out; out.type = t;
        if (!t) { out = v; out.type = t; return out; }
        // #2300 T7c-2b — [basic.indet]/2: the conversion of an
        // indeterminate register is a USE, whatever arm below would carry
        // its (meaningless) zero payload — the integer hot path, the
        // integer-to-pointer and bit-cast arms included — except the copy
        // into an unsigned ordinary character type (/2.3), which keeps it
        // indeterminate. A discarded value (`(void)x`) reads nothing.
        if (v.is_indeterminate()) {
            if (t->kind == TypeKind::Void) return out;
            if (indeterminate_copyable(tinfo(), t)) return indeterminate_value(t);
            indeterminate_use("its conversion to `" + render_type_or_unknown(t) + "`");
        }
        const FailFn& fail = boom_fail();
        // #2300 T7c-2a — `__builtin_bit_cast` to or from a pointer to
        // member: its object representation is the ABI's (the codec).
        if (bitcast && ((t->member_of && from && !from->member_of)
                        || (from && from->member_of && !t->member_of))) {
            TypePtr ft = from;
            while (ft && ft->kind == TypeKind::Reference) ft = ft->pointee;
            const std::int64_t sz = type_byte_size(module_->target, t);
            if (!ft || sz <= 0 || sz != type_byte_size(module_->target, ft)
                || !GuestMemory::scalar_repr(ft) || !GuestMemory::scalar_repr(t))
                boom("__builtin_bit_cast between types of different sizes");
            mem::Block sb = gmem().scratch(static_cast<std::uint64_t>(sz));
            gmem().encode(sb, 0, ft, v, fail);
            Value r = gmem().decode(sb, 0, t, fail);
            gmem().drop_scratch(sb);
            return r;
        }
        // #2300 T7c-2a — to a pointer to member: the same value ([conv.mem],
        // `reinterpret_cast` between two of them, [expr.reinterpret.cast]/10:
        // the base adjustments are their own `Convert`s).
        if (t->member_of) {
            out.payload = member_ptr_value(v, t);
            return out;
        }
        if (bitcast && from && from->kind == TypeKind::Float) {
            // #2300 T5 — the object representation is the VALUE of the
            // source's type: a `double` carrying excess precision (an
            // x87 payload under FLT_EVAL_METHOD 2) is rounded to binary64
            // first, as storing it would.
            ::target::FloatFormat pf;
            if (float_payload_format(v, pf)
                && pf != tinfo().float_format(from->float_.kind)) {
                Value rounded;
                if (convert_scalar(tinfo(), v, nullptr, from, rounded, boom_fail()))
                    return convert(rounded, t, true, from);
            }
        }
        if (bitcast) {
            // The object representation of a floating value of format
            // IEEESingle / IEEEDouble is its 32 / 64 encoding bits; an
            // integer destination reads them in its own shape. The
            // FORMAT is the payload's (the source) or the destination
            // type's (the target) — never a width guessed from a type.
            if (t->kind == TypeKind::Int) {
                if (auto* f = std::get_if<float>(&v.payload)) {
                    std::uint32_t b = 0;
                    std::memcpy(&b, f, sizeof(b));
                    return make_int_value(tinfo(), t, Wide::from_u64(b));
                }
                if (auto* d = std::get_if<double>(&v.payload)) {
                    std::uint64_t b = 0;
                    std::memcpy(&b, d, sizeof(b));
                    return make_int_value(tinfo(), t, Wide::from_u64(b));
                }
                // A soft format's object representation: x87's 80-bit
                // encoding is the storage itself; an IEEE interchange
                // format drops the explicit leading bit.
                if (auto* x = std::get_if<SoftFloat>(&v.payload)) {
                    const Wide b =
                        x->fmt == ::target::FloatFormat::X87DoubleExtended
                            ? soft_x87_bits(*x)
                            : Wide::from_u64(soft_ieee_bits(*x, soft_params(x->fmt)));
                    return make_int_value(tinfo(), t, b);
                }
            } else if (t->kind == TypeKind::Float) {
                if (auto* i = std::get_if<Wide>(&v.payload)) {
                    switch (tinfo().float_format(t->float_.kind)) {
                        case ::target::FloatFormat::IEEESingle: {
                            const std::uint32_t b =
                                static_cast<std::uint32_t>(i->lo);
                            float f = 0; std::memcpy(&f, &b, sizeof(b));
                            out.payload = f;
                            return out;
                        }
                        case ::target::FloatFormat::IEEEDouble: {
                            const std::uint64_t b = i->lo;
                            double d = 0; std::memcpy(&d, &b, sizeof(b));
                            out.payload = d;
                            return out;
                        }
                        default: {
                            const ::target::FloatFormat f =
                                tinfo().float_format(t->float_.kind);
                            if (float_carrier(f) != FloatCarrier::Soft)
                                refuse_float_format(tinfo(), t, fail);
                            if (f == ::target::FloatFormat::X87DoubleExtended) {
                                SoftFloat x;
                                x.fmt = f;
                                x.sig = i->lo;
                                x.se = static_cast<std::uint16_t>(i->hi & 0xffff);
                                out.payload = x;
                            } else {
                                out.payload = soft_from_ieee_bits(
                                    f, soft_params(f), i->lo);
                            }
                            return out;
                        }
                    }
                }
            }
        }
        // Integer -> integer of at most 64 bits, the hot implicit
        // conversion (T5 review round 3, N3): [conv.integral] is the
        // source read in ITS shape (the static type's, else the value's —
        // as convert_scalar reads it) wrapped to the destination's.
        if (!bitcast && t->kind == TypeKind::Int && !t->int_.field_bits) {
            if (const Wide* w = std::get_if<Wide>(&v.payload)) {
                TypePtr st = from;
                while (st && st->kind == TypeKind::Reference) st = st->pointee;
                if (!st || st->kind != TypeKind::Int) {
                    st = v.type;
                    while (st && st->kind == TypeKind::Reference) st = st->pointee;
                }
                if (st && st->kind == TypeKind::Int) {
                    const IntShape ss = int_shape(tinfo(), st);
                    const IntShape ds = int_shape(tinfo(), t);
                    if (ss.bits >= 1 && ss.bits <= 64 && ds.bits >= 1 && ds.bits <= 64) {
                        out.payload = wide_wrap(wide_wrap(*w, ss.bits, ss.sgn), ds.bits, ds.sgn);
                        return out;
                    }
                }
            }
        }
        // #2300 T7a — a function pointer converted to an integer is its
        // address in the code region (it used to read as 0).
        if (t->kind == TypeKind::Int && !t->member_of) {
            if (auto* f = std::get_if<Function*>(&v.payload); f && *f)
                return make_int_value(tinfo(), t,
                                      Wide::from_u64(gmem().code_address(*f)));
        }
        // #2300 T7a — an integer converted to a pointer ([expr.reinterpret.
        // cast]/5) is the address it spells, of the target's pointer width.
        // It carries no provenance (the "exposed" rule: an access resolves
        // it by address); 0 is the null pointer; a function pointer is the
        // function at that address, or a forged one a call traps on.
        if (t->kind == TypeKind::Pointer && !t->member_of) {
            if (auto* w = std::get_if<Wide>(&v.payload)) {
                const bool fnp = t->pointee && t->pointee->kind == TypeKind::Function;
                const unsigned pw = tinfo().pointer_rep(
                    fnp ? ::target::AddressSpace::Code
                        : ::target::AddressSpace::Data).width_bits;
                const std::uint64_t a = wide_wrap(*w, pw, false).lo;
                if (a == 0) {
                    if (fnp) out.payload = static_cast<Function*>(nullptr);
                    else out.payload = static_cast<Value*>(nullptr);
                    return out;
                }
                if (fnp) {
                    if (const Function* f = gmem().function_at(a)) {
                        out.payload = const_cast<Function*>(f);
                        return out;
                    }
                }
                GuestAddr g;
                g.addr = a;
                out.payload = g;
                return out;
            }
        }
        if (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
            || t->kind == TypeKind::Float) {
            if (convert_scalar(tinfo(), v, from, t, out, fail, eval_mode()))
                return out;
            out = Value{}; out.type = t;
        }
        out.payload = v.payload;
        // #525 — provenance is a property of the pointer VALUE, not of
        // its static type, so a pointer routed through an IR Convert
        // (the placement-new `void* -> T*` adjust is the live one, see
        // lower_call.cpp) must keep the block it came from. Dropping it
        // here silently disabled the bounds check for everything built
        // through placement new. Carrying it is safe even for a cast
        // that moved the payload elsewhere: check_ptr_bounds only fires
        // on a pointer still inside its own recorded extent.
        if (std::holds_alternative<Value*>(out.payload)) {
            // #645 — a byte offset is type-independent, so it survives
            // any retyping cast unchanged. This is precisely what lets
            // `(char*)&s.c - (char*)&s` be answered in bytes.
            out.copy_ptr_meta_from(v);
        }
        return out;
    }

    // Land an arithmetic value in a slot of DECLARED arithmetic type `t`
    // — a binding point: variable initialisation, a by-value parameter, a
    // `return`, an assignment's store (`KAssignStore`), a namespace-scope
    // initialiser and a conditional's result (#2325). The lowerer emits
    // no `Convert` for a same-category conversion (`promote_integral_if_
    // needed`, lower_internal.h) — `int` -> `unsigned char`, `double` ->
    // `float`, `int` -> `bool` (#2315: `b += 1`) — so the binding point
    // converts, through the one owner of the conversions (`convert`).
    // After it the slot holds a value OF ITS TYPE: an integer wrapped to
    // its shape, a floating value in its format (#1834, #2323: a `float`
    // slot holds binary32), a `bool` a bool.
    //
    // The payload guard (not a `v.type` guard) mirrors KAssignStore's:
    // an expression over a reference operand is typed `Reference(Int)`
    // while carrying a plain integer payload, and pointers / references
    // proper / structs / arrays never hold these payload alternatives.
    // Leaves the value (and its type) untouched when the rule doesn't
    // apply, so the non-arithmetic binding paths keep their own typing.
    //
    // No `v.type == t` shortcut: an arithmetic node lowering typed with a
    // sub-`int` type (`bool` for the sum in a compound `+=` on a bool,
    // #2315) carries a value wrapped at the PROMOTED type under that
    // narrower type, so the type alone does not prove the value is in
    // `t`'s shape.
    // Is `v` a floating value of `t`'s EVALUATION format (wider than t's
    // own under FLT_EVAL_METHOD 1 / 2), i.e. a `t` carrying the excess
    // the method allows outside binding points and casts?
    bool keeps_excess(const Value& v, TypePtr t) const {
        if (!t || t->kind != TypeKind::Float) return false;
        const ::target::TargetInfo& ti = tinfo();
        if (ti.flt_eval_method != 1 && ti.flt_eval_method != 2) return false;
        const ::target::FloatKind tk = t->float_.kind;
        ::target::FloatKind ek = tk;
        if (ti.flt_eval_method == 2
            && (tk == ::target::FloatKind::Float || tk == ::target::FloatKind::Double))
            ek = ::target::FloatKind::LongDouble;
        if (ti.flt_eval_method == 1 && tk == ::target::FloatKind::Float)
            ek = ::target::FloatKind::Double;
        if (ek == tk) return false;
        ::target::FloatFormat pf;
        return float_payload_format(v, pf) && pf == ti.float_format(ek);
    }

    Value narrow_arith(Value v, TypePtr t) {
        if (!t) return v;
        if (t->kind != TypeKind::Int && t->kind != TypeKind::Bool
            && t->kind != TypeKind::Float)
            return v;
        if (!std::holds_alternative<Wide>(v.payload)
            && !std::holds_alternative<bool>(v.payload)
            && !std::holds_alternative<float>(v.payload)
            && !std::holds_alternative<double>(v.payload)
            && !std::holds_alternative<SoftFloat>(v.payload))
            return v;
        // #2300 T7c-2b — the binding point of an indeterminate register
        // (an initialisation, a return, an argument): only a type that may
        // hold one keeps it ([basic.indet]/2).
        if (v.is_indeterminate()) {
            if (indeterminate_copyable(tinfo(), t)) {
                v.type = t;
                return v;
            }
            indeterminate_use("its conversion to `" + render_type_or_unknown(t) + "`");
        }
        // The hot case, integer -> integer, in place: under the
        // representation invariant (ir/wide.h) the value is its own
        // kind's, so [conv.integral] is the wrap to `t`'s shape. A
        // 128-bit source (whose unsigned upper half reads differently
        // signed) takes the general path.
        if (t->kind == TypeKind::Int) {
            if (Wide* w = std::get_if<Wide>(&v.payload)) {
                const TypePtr st = v.type;
                if (!st || st->kind != TypeKind::Int
                    || tinfo().int_rep(st->int_.kind).width_bits < 128) {
                    const IntShape s = int_shape(tinfo(), t);
                    *w = wide_wrap(*w, s.bits, s.sgn);
                    v.type = t;
                    return v;
                }
            }
        }
        // A floating value already in `t`'s format is its own conversion
        // (T5 review round 3, N3: the float -> same-float store went
        // through convert_scalar). A payload in another format — an
        // evaluation method's excess, a narrower source — converts.
        if (t->kind == TypeKind::Float) {
            const ::target::FloatFormat tf = tinfo().float_format(t->float_.kind);
            const bool same =
                (tf == ::target::FloatFormat::IEEEDouble && std::holds_alternative<double>(v.payload))
                || (tf == ::target::FloatFormat::IEEESingle && std::holds_alternative<float>(v.payload));
            if (same) {
                v.type = t;
                return v;
            }
        }
        return convert(v, t);
    }

    // #2300 T5 — a floating literal's value. It is EVALUATED in the
    // target's evaluation format (C 5.2.4.2.2/9: FLT_EVAL_METHOD 2
    // evaluates "all operations and constants" of `float` / `double` in
    // `long double`, 1 those of `float` in `double`), so on i386 `0.1`
    // carries the x87 value of 0.1 under its `double` type until a
    // binding point or a cast rounds it. A value in a format the spelling
    // can say more precisely than binary64 (x87 `long double`, or the
    // excess format) is read from the SPELLING, rounded once, and cached
    // per literal (the decimal conversion is an arbitrary-precision
    // division — B3 of the T5 review: a literal in a loop re-parsed it).
    Value float_const_value(const IrNode& n) {
        const ::target::TargetInfo& ti = tinfo();
        const ::target::FloatKind tk = n.type->float_.kind;
        ::target::FloatKind ek = tk;
        if (ti.flt_eval_method == 2
            && (tk == ::target::FloatKind::Float || tk == ::target::FloatKind::Double))
            ek = ::target::FloatKind::LongDouble;
        if (ti.flt_eval_method == 1 && tk == ::target::FloatKind::Float)
            ek = ::target::FloatKind::Double;
        const ::target::FloatFormat ef = ti.float_format(ek);
        const FloatCarrier car = float_carrier(ef);
        if (car == FloatCarrier::None) refuse_float_kind(ti, ek, boom_fail());
        if (ek == tk && car == FloatCarrier::Double) {   // the hot case
            Value v;
            v.type = n.type;
            v.payload = n.float_value;
            return v;
        }
        if (ek == tk && car != FloatCarrier::Soft)
            return make_float_value(ti, n.type, n.float_value, boom_fail());
        SoftFloat x;
        if (!n.text.empty()) {
            auto it = shared_->soft_literals.find(&n);
            if (it == shared_->soft_literals.end()) {
                SoftFloat parsed;
                if (!soft_parse(n.text, ef, parsed))
                    boom("floating literal `" + std::string(n.text)
                         + "` has no value in its format");
                it = shared_->soft_literals.emplace(&n, parsed).first;
            }
            x = it->second;
        } else {
            // A synthesised constant: its binary64 value, exactly.
            std::uint64_t b = 0;
            std::memcpy(&b, &n.float_value, sizeof b);
            x = soft_from_ieee(ef, b, soft_binary64_params(),
                               ::target::FloatFormat::IEEEDouble);
        }
        Value v;
        v.type = n.type;   // the literal's type; the payload may be wider
        if (car == FloatCarrier::Soft) {
            v.payload = x;
        } else if (car == FloatCarrier::Double) {
            const std::uint64_t b = soft_ieee_bits(x, soft_params(ef));
            double d = 0; std::memcpy(&d, &b, sizeof d);
            v.payload = d;
        } else {
            const std::uint32_t b = static_cast<std::uint32_t>(soft_ieee_bits(x, soft_params(ef)));
            float f = 0; std::memcpy(&f, &b, sizeof f);
            v.payload = f;
        }
        return v;
    }

    void push(Ctrl c) { ctrl_.push_back(std::move(c)); }
    static Ctrl mk(Ctrl::Tag t) { Ctrl c; c.tag = t; return c; }
    static Ctrl ev(const IrNode* n) { Ctrl c; c.tag = Ctrl::EvalRV; c.node = n; return c; }
    static Ctrl evp(const IrNode* n) { Ctrl c; c.tag = Ctrl::EvalPlace; c.node = n; return c; }
    static Ctrl xs(const IrNode* n) { Ctrl c; c.tag = Ctrl::ExecStmt; c.node = n; return c; }

    // Bodyless `__cpplet_*` stubs intercepted by name. coro_resume runs
    // the resume function via a NESTED machine (a coroutine resume is a
    // self-contained sub-run; suspension across it is a later refinement).
    // #2300 T7c-2c — the mutex word `std::mutex` hands the intrinsics (its
    // `&__state_`, an explicit operand) in bytes: read and written through
    // the codec as the integer its pointer type names. False: a cell.
    bool byte_mutex_word(const Value& m, TypePtr& t, GuestAddr& g) {
        if (!is_gptr(m)) return false;
        t = pointee_of(m.type);
        if (!t || t->kind != TypeKind::Int)
            boom("a mutex word that is not an integer object");
        g = std::get<GuestAddr>(m.payload);
        return true;
    }
    std::int64_t mutex_word(TypePtr t, GuestAddr g) {
        return to_int(gmem().load(t, g, boom_fail()));
    }
    void set_mutex_word(TypePtr t, GuestAddr g, std::int64_t v) {
        gmem().store(t, g, make_int_value(tinfo(), t, Wide::from_i64(v)), boom_fail());
    }
    // #2300 T7d-2b review r1 B2 — which optional parameters a replaceable
    // global (de)allocation function declares, past its first: a size
    // (`std::size_t`), an alignment (`std::align_val_t`, an enumeration the
    // IR holds as its `size_t` underlying type, so it is told apart by its
    // declared name) and a `const std::nothrow_t&`.
    struct AllocFnForm { bool size = false, align = false, nothrow = false; };
    AllocFnForm alloc_fn_form(const Function& fn) {
        auto it = alloc_fn_forms_.find(&fn);
        if (it != alloc_fn_forms_.end()) return it->second;
        AllocFnForm f;
        const auto names = [](const ::Node* n, std::string_view want) {
            std::vector<const ::Node*> todo{n};
            while (!todo.empty()) {
                const ::Node* c = todo.back();
                todo.pop_back();
                if (!c) continue;
                if (c->text == want) return true;
                for (const auto& ch : c->children) todo.push_back(ch.get());
            }
            return false;
        };
        for (std::size_t i = 1; i < fn.params.size(); ++i) {
            const Variable* p = fn.params[i].get();
            const ::Node* decl = p ? p->ast_back : nullptr;
            if (p && p->type && p->type->kind == TypeKind::Reference) f.nothrow = true;
            else if (decl && names(decl, "align_val_t")) f.align = true;
            else f.size = true;
        }
        alloc_fn_forms_[&fn] = f;
        return f;
    }
    void global_allocation_function(const Function& fn, const std::vector<Value>& args,
                                    Value& out) {
        const std::string_view nm = fn.name;
        const bool array = nm.back() == ']';
        const AllocFnForm form = alloc_fn_form(fn);
        const std::uint64_t def_align = tinfo().default_new_align;
        const auto u64 = [](const Value& v) {
            return static_cast<std::uint64_t>(to_wide(v).lo);
        };
        out = Value{};
        out.type = fn.return_type;
        if (nm.rfind("operator new", 0) == 0) {
            if (args.empty()) boom("internal: `" + std::string(nm) + "` without a size");
            const std::uint64_t n = u64(args[0]);
            std::uint64_t al = def_align;
            if (form.align) {
                if (args.size() < 2) boom("internal: `" + std::string(nm) + "` without an alignment");
                al = u64(args[1]);
                // The alignment is a power of two ([basic.align]/4); any
                // other value is undefined.
                if (al == 0 || (al & (al - 1)) != 0)
                    boom("`" + std::string(nm) + "` with an alignment of " + std::to_string(al)
                         + ", which is not a power of two ([basic.align]/4)");
            }
            GuestAddr g = gmem().allocate(n, al,
                                         array ? mem::BlockKind::OperatorNewArray
                                               : mem::BlockKind::OperatorNew,
                                         nullptr);
            if (heap_stats_enabled()) {
                ++shared_->stat_blocks_allocated;
                shared_->stat_byte_blocks += 1;
            }
            out = gptr_val(fn.return_type, g);
            return;
        }
        // `operator delete` / `operator delete[]`.
        out = Value{};
        out.type = fn.return_type;
        if (args.empty() || !to_bool(args[0])) return;   // a null pointer: no effect
        const std::string what = "`" + std::string(nm) + "`";
        if (!is_gptr(args[0]))
            boom(what + " of a pointer no `operator new` returned (a class object "
                        "the executor holds as a host cell)");
        const GuestAddr g = std::get<GuestAddr>(args[0].payload);
        mem::Block* b = gmem().block_for(g);
        if (!b) {
            if (g.prov && gmem().space().issued(g.prov))
                boom(what + " of storage already released (a double free)");
            boom(what + " of a pointer no `operator new` returned");
        }
        const mem::BlockKind want = array ? mem::BlockKind::OperatorNewArray
                                          : mem::BlockKind::OperatorNew;
        // #2300 T7d-2b review r2 — a new-expression obtains its storage from
        // the allocation function it selects, the global one when the class
        // has none: its block (`Heap` / `HeapArray`) is storage the global
        // `operator new` / `operator new[]` returned, and a class
        // `operator delete` forwarding to the global one releases it.
        const mem::BlockKind expr_kind = array ? mem::BlockKind::HeapArray
                                               : mem::BlockKind::Heap;
        if (b->kind != want && b->kind != expr_kind) {
            if (b->kind == mem::BlockKind::OperatorNew
                || b->kind == mem::BlockKind::OperatorNewArray)
                boom(what + " of storage `" + mem::block_kind_name(b->kind)
                     + "` returned ([new.delete]: the forms must match)");
            boom(what + " of storage no `" + (array ? "operator new[]" : "operator new")
                 + "` returned (" + mem::block_kind_name(b->kind)
                 + " storage; an object a new-expression created is released by a "
                   "delete-expression)");
        }
        if (b->base != g.addr)
            boom(what + " of an interior pointer (not the address `operator new` returned)");
        std::size_t k = 1;
        if (form.size) {
            const std::uint64_t sz = k < args.size() ? u64(args[k]) : 0;
            ++k;
            if (sz != b->size)
                boom(what + " with a size of " + std::to_string(sz) + " bytes, but the storage "
                     "was allocated for " + std::to_string(b->size)
                     + " ([new.delete.single]/11: the size must be the requested one)");
        }
        const std::uint64_t al = form.align && k < args.size() ? u64(args[k]) : def_align;
        const std::uint64_t got = std::max<std::uint64_t>(al, def_align);
        if (b->align != got)
            boom(what + (form.align ? " with an alignment of " + std::to_string(al)
                                    : std::string(" without an alignment"))
                 + ", but the storage was allocated with an alignment of "
                 + std::to_string(b->align)
                 + " ([new.delete.single]/10: the forms must match)");
        gmem().release(g);
    }
    std::unordered_map<const Function*, AllocFnForm> alloc_fn_forms_;
    bool try_intrinsic(const Function& fn, const std::vector<Value>& args,
                       Value& out) {
        const std::string_view nm = fn.name;
        if (nm == "__cpplet_terminate") {
            // Silent termination — driver exits non-zero, no `cps-interp:`
            // prefix so the harness treats it as a real result, not UNSUP.
            throw std::runtime_error("");
        }
        // `__builtin_unreachable()` (std::unreachable) / `__builtin_trap()`
        // — reaching either ends the program: undefined behaviour for the
        // first, an abnormal termination for the second. cpplet never
        // continues past either; it traps LOUDLY with the builtin's name
        // and — through `boom` — the call site's line:col.
        if (nm == "__builtin_unreachable" || nm == "__builtin_trap") {
            boom(std::string(nm) + "() reached");
        }
        // #2300 T7d-2a review r5 — a generic lambda's conversion to a
        // function pointer that the lowering cannot perform (#1419): it
        // ends the program where the conversion executes, so no use of
        // the pointer (a call, a comparison, a test) ever reads a value.
        if (nm == "__cpplet_unsupported_generic_closure_conversion") {
            boom("unsupported: conversion of a generic lambda to a function "
                 "pointer (#1419)");
        }
        // #2300 T7d-2b review r1 B2 — the replaceable global allocation
        // and deallocation functions std/new declares ([new.delete]): a
        // call of one that the program did not replace (no body).
        if (detail::callable_select::is_executor_served_allocation_fn(fn)) {
            global_allocation_function(fn, args, out);
            return true;
        }
        if (nm == "__cpplet_current_exception") {
            // signature: long __cpplet_current_exception().
            // Captures the exception currently being HANDLED into the
            // side table and returns a 1-based handle; 0 when called
            // outside a handler ([propagation]/current_exception
            // returns a null exception_ptr there).
            out = Value{};
            if (active_exceptions_.empty()) {
                out.payload = Wide::from_i64(0);
                return true;
            }
            ExcObject* o = active_exceptions_.back();
            // #1149 — a handle is a REFERENCE on the exception object
            // itself, not a copy of its bits: the `exception_ptr` the
            // guest builds from it adopts that reference and releases
            // it when it dies, which is what destroys the object when
            // the ptr outlives the handler.
            // #1156 — the handle is a property of the OBJECT, so a
            // second call answers the same handle ([propagation]/2
            // allows it, and two `exception_ptr`s on one object must
            // compare equal) with one more reference on it — whether
            // the second call is in the same handler or in another
            // activation of the same rethrow chain.
            exc_addref(o);
            if (o->handle == 0) {
                std::size_t slot;
                if (!free_captured_slots_.empty()) {
                    slot = free_captured_slots_.back();
                    free_captured_slots_.pop_back();
                    captured_exceptions_[slot] = o;
                } else {
                    slot = captured_exceptions_.size();
                    captured_exceptions_.push_back(o);
                }
                o->handle = static_cast<long>(slot) + 1;
            }
            out.payload = Wide::from_i64(static_cast<std::int64_t>(o->handle));
            return true;
        }
        if (nm == "__cpplet_rethrow_exception") {
            // signature: void __cpplet_rethrow_exception(long handle).
            // Re-raises a captured exception with its original dynamic
            // type, so handler matching downstream is unchanged.
            out = Value{};
            ExcObject* e = captured_object(args.empty() ? 0 : to_int(args[0]));
            if (!e) boom("rethrow_exception on a null exception_ptr");
            uw_ = Unwind{Unwind::Throw, e->value, {}, e->type};
            unwinding_ = true;
            // #1149/#1155 — the handler this reaches gets the very
            // object `p` refers to (rather than one built from its
            // bits), so its exit destroys it only if `p` is gone by
            // then. The in-flight unwind is a HOLDER of it: `p` may be
            // a by-value parameter whose own destructor runs while the
            // unwind is still looking for a handler.
            exc_addref(e);
            uw_.exc = e;
            ++uncaught_count_;
            return true;
        }
        if (nm == "__cpplet_exception_ptr_addref") {
            // signature: void __cpplet_exception_ptr_addref(long handle).
            // #1149 — std/exception's `exception_ptr` copy constructor
            // and copy assignment; a null handle is a no-op.
            out = Value{};
            exc_addref(captured_object(args.empty() ? 0 : to_int(args[0])));
            return true;
        }
        if (nm == "__cpplet_exception_ptr_release") {
            // signature: void __cpplet_exception_ptr_release(long handle).
            // #1149 — std/exception's `exception_ptr` destructor and the
            // overwritten side of its copy assignment: one holder lets
            // go. #1156 — the handle slot is NOT freed here: it belongs
            // to the object, and `exc_release` frees it when the object
            // dies, whichever holder was last. Freeing it on this
            // release alone leaked the slot in the common shape, where
            // the ptr dies first and the handler activation is still
            // holding the object.
            out = Value{};
            exc_release(captured_object(args.empty() ? 0 : to_int(args[0])));
            return true;
        }
        if (nm == "__cpplet_uncaught_exceptions") {
            // signature: int __cpplet_uncaught_exceptions().
            // Backs `std::uncaught_exceptions()` ([except.uncaught]).
            out = Value{};
            out.payload = Wide::from_i64(static_cast<std::int64_t>(uncaught_count_));
            return true;
        }
        // ---- Phase 6 cooperative-scheduler intrinsics ----
        if (nm == "__cpplet_thread_yield") {
            suspended_ = true; out = Value{}; return true;
        }
        if (nm == "__cpplet_thread_current_tid") {
            // signature: int __cpplet_thread_current_tid().
            // Returns this Machine's tid as registered by the
            // Scheduler. -1 if not running under a Scheduler.
            out = Value{};
            out.payload = Wide::from_i64(static_cast<std::int64_t>(self_tid_));
            return true;
        }
        if (nm == "__cpplet_thread_spawn") {
            // signature: int spawn(void(*fn)(void*), void* arg).
            out = Value{}; out.payload = Wide::from_i64(static_cast<std::int64_t>(-1));
            if (!sched_ || args.size() < 2) return true;
            auto* fp = std::get_if<Function*>(&args[0].payload);
            if (!fp || !*fp) return true;
            int tid = sched_spawn(**fp, {args[1]});
            out.payload = Wide::from_i64(static_cast<std::int64_t>(tid));
            return true;
        }
        if (nm == "__cpplet_thread_join") {
            // Block this thread until target finishes; scheduler clears
            // `wait_tid_` once that thread is done and resumes us.
            out = Value{};
            if (args.empty() || !sched_) return true;
            int tid = static_cast<int>(to_int(args[0]));
            if (sched_thread_done(tid)) return true;   // already done — no wait
            wait_tid_ = tid;
            suspended_ = true;
            return true;
        }
        // ---- mutex intrinsics (Phase 7 std/mutex backing) ----
        // Each std::mutex carries a single `int __state_` cell; 0=free, 1=held.
        // The pointer the std header passes is `&__state_` — a `Value*` in
        // cps's payload, pointing at the cell that stores the int.
        // #2300 T7b review — the live cell-proxy entries (slot-owned:
        // freed with the slot that holds them). A census probe the unit
        // corpus uses to pin that release (t7b_cell_proxy_release); it
        // reads interpreter state and changes none.
        if (nm == "__cpplet_debug_cell_proxies") {
            out = Value{};
            out.type = fn.return_type;
            out.payload = Wide::from_u64(shared_->memory ? gmem().proxies() : 0);
            return true;
        }
        if (nm == "__cpplet_mutex_lock") {
            out = Value{};
            if (args.empty()) return true;
            TypePtr wt = nullptr; GuestAddr wg;
            if (byte_mutex_word(args[0], wt, wg)) {
                if (mutex_word(wt, wg) == 0) {
                    set_mutex_word(wt, wg, 1);           // acquire
                } else {
                    wait_mutex_word_ = wg;               // block; scheduler retries
                    wait_mutex_t_ = wt;
                    suspended_ = true;
                }
                return true;
            }
            auto* tgt = std::get_if<Value*>(&args[0].payload);
            if (!tgt || !*tgt) return true;
            if (to_int(**tgt) == 0) {
                (*tgt)->payload = Wide::from_i64(1);   // acquire
            } else {
                wait_mutex_ = *tgt;                  // block; scheduler retries
                suspended_ = true;
            }
            return true;
        }
        if (nm == "__cpplet_mutex_try_lock") {
            out = Value{}; out.payload = Wide::from_i64(0);
            if (args.empty()) return true;
            TypePtr wt = nullptr; GuestAddr wg;
            if (byte_mutex_word(args[0], wt, wg)) {
                if (mutex_word(wt, wg) == 0) {
                    set_mutex_word(wt, wg, 1);
                    out.payload = Wide::from_i64(1);     // acquired
                }
                return true;
            }
            auto* tgt = std::get_if<Value*>(&args[0].payload);
            if (!tgt || !*tgt) return true;
            if (to_int(**tgt) == 0) {
                (*tgt)->payload = Wide::from_i64(1);
                out.payload = Wide::from_i64(1);       // acquired
            }
            return true;
        }
        if (nm == "__cpplet_mutex_unlock") {
            out = Value{};
            if (args.empty()) return true;
            TypePtr wt = nullptr; GuestAddr wg;
            if (byte_mutex_word(args[0], wt, wg)) {
                set_mutex_word(wt, wg, 0);
                return true;
            }
            auto* tgt = std::get_if<Value*>(&args[0].payload);
            if (!tgt || !*tgt) return true;
            (*tgt)->payload = Wide::from_i64(0);
            return true;
        }
        if (nm == "__cpplet_set_current_frame") {
            Value fv;
            if (!args.empty()) {
                if (std::holds_alternative<Value*>(args[0].payload)) {
                    fv.payload = std::get<Value*>(args[0].payload);
                } else if (const GuestAddr* g = std::get_if<GuestAddr>(&args[0].payload)) {
                    // #2300 T7c-2c — a frame in bytes: filed by address
                    // with its class (the ramp's `__frame` is typed).
                    TypePtr ft = pointee_of(args[0].type);
                    if (ft && ft->kind == TypeKind::Struct && ft->class_def)
                        shared_->coro_frames[g->addr] = ft->class_def;
                    fv.payload = *g;
                }
            }
            coro_current_frame_.push_back(std::move(fv)); out = Value{}; return true;
        }
        if (nm == "__cpplet_current_frame") {
            out = Value{};
            if (coro_current_frame_.empty()) out.payload = static_cast<Value*>(nullptr);
            else out.payload = coro_current_frame_.back().payload;
            return true;
        }
        if (nm == "__cpplet_coro_done") {
            bool done = false;
            CoroFrame f;
            if (!args.empty() && coro_frame_of(args[0], f) && !f.cls->fields.empty())
                done = coro_state(f) == -1;
            out = Value{}; out.payload = done; return true;
        }
        if (nm == "__cpplet_coro_promise") {
            // #276 — `coroutine_handle<Promise>::promise()`. The frame
            // stores the promise object in its `promise` field (see
            // lower_coroutines' frame layout), so hand back a pointer
            // TO that slot: the std header derefs it and returns the
            // result by reference, which is what makes
            // `h.promise().x = 1` write through to the live frame.
            out = Value{};
            CoroFrame f;
            if (args.empty() || !coro_frame_of(args[0], f)) return true;
            const std::size_t pf = coro_field(f, coroutine_frame::kPromise);
            if (pf != static_cast<std::size_t>(-1)) out = coro_field_ptr(f, pf);
            return true;
        }
        if (nm == "__cpplet_coro_destroy") {
            CoroFrame f;
            if (!args.empty() && coro_frame_of(args[0], f) && !f.cls->fields.empty())
                set_coro_done(f);
            out = Value{}; return true;
        }
        if (nm == "__cpplet_coro_resume") {
            out = Value{};
            CoroFrame fr;
            if (args.empty() || !coro_frame_of(args[0], fr) || fr.cls->fields.empty())
                return true;
            if (coro_state(fr) == -1) return true;
            // #1037 — a coroutine in a MEMBER function synthesises its
            // frame class INSIDE the owner (`Counter::__CoroFrame_
            // Counter_run` since A6 qualified `Class::name`), while
            // the resume function keeps the flat synth key. Match on
            // the leaf.
            std::string_view cls = fr.cls->leaf;
            const std::string_view pfx = "__CoroFrame_";
            if (cls.size() < pfx.size() || cls.substr(0, pfx.size()) != pfx)
                return true;
            std::string rn = "__"; rn.append(cls.substr(pfx.size()));
            rn.append("_resume");
            const Function* rf = nullptr;
            if (module_)
                for (auto& f : module_->functions)
                    if (f && f->name == rn) { rf = f.get(); break; }
            if (!rf || !rf->body) return true;
            Value arg;
            if (fr.cell) {
                arg.payload = fr.cell;
            } else {
                TypePtr pt = rf->params.empty() ? nullptr : rf->params.back()->type;
                arg = gptr_val(pt, fr.at);
            }
            std::vector<Value> rargs;
            // A member coroutine's resume fn is a non-static method of
            // the same class, so it takes `this` ahead of `__frame`.
            // The ramp stashed the receiver in the frame's `__this`
            // field precisely so we can hand it back here.
            if (rf->owning_class && !rf->is_static) {
                const std::size_t tf = coro_field(fr, coroutine_frame::kThis);
                if (tf == static_cast<std::size_t>(-1)) return true;
                if (fr.cell) {
                    rargs.push_back(*coro_field_cell(fr, tf));
                } else {
                    rargs.push_back(gmem().load(fr.cls->fields[tf].type,
                                                coro_field_at(fr, tf), boom_fail()));
                }
            }
            Value fp;   // this frame, as `__cpplet_current_frame` answers it
            if (fr.cell) fp.payload = fr.cell;
            else fp.payload = fr.at;
            rargs.push_back(std::move(arg));
            Machine sub(*this, Nested{});
            sub.coro_current_frame_ = coro_current_frame_;
            // #396 — the body we are about to run belongs to `fp`, so
            // `__cpplet_current_frame()` (and therefore
            // `coroutine_handle::from_promise`) must answer `fp` while
            // it runs, not whichever coroutine was created last. Push
            // it for the nested Machine only; the parent's stack is
            // untouched by anything the resumed body does.
            sub.coro_current_frame_.push_back(fp);
            // The emitted ramp does `__cpplet_set_current_frame(__frame)`
            // (so `get_return_object` can see the frame) and never pops
            // it — the ramp's very next act is this resume. Treat a
            // resume of the frame currently on top as that missing pop:
            // the ramp's window ends here, and without it a coroutine
            // created *inside* another coroutine's body would leave its
            // frame shadowing the enclosing one for the rest of that
            // body.
            if (!coro_current_frame_.empty()
                && same_coro_frame(coro_current_frame_.back(), fp))
                coro_current_frame_.pop_back();
            Value sout;
            bool uncaught = sub.run_entry_uncaught(*rf, std::move(rargs), sout);
            if (uncaught) {
                // Standard's implicit `catch (...) { promise.
                // unhandled_exception(); }` around the coroutine body.
                const std::size_t pf = coro_field(fr, coroutine_frame::kPromise);
                if (pf != static_cast<std::size_t>(-1)) {
                    const auto& pft = fr.cls->fields[pf].type;
                    Function* ueh = nullptr;
                    if (pft && pft->kind == TypeKind::Struct && pft->class_def)
                        for (Function* m : pft->class_def->methods)
                            if (m && m->name == "unhandled_exception"
                                && m->owning_class == pft->class_def) { ueh = m; break; }
                    if (ueh && ueh->body) {
                        Value ta = coro_field_ptr(fr, pf);
                        if (!fr.cell && !ueh->params.empty())
                            ta.type = ueh->params.front()->type;
                        Machine s2(*this, Nested{});
                        s2.run_entry(*ueh, {std::move(ta)});
                    }
                    set_coro_done(fr);
                }
            }
            out = sout;
            return true;
        }
        // #2300 T7a — memmove / memset over guest memory: bytes, init bits
        // and provenance (std/cstring). False = not both in bytes: the
        // header's character loop copies cells.
        if (nm == "__cpplet_memmove" || nm == "__cpplet_memset") {
            out = Value{};
            out.type = fn.return_type;
            const bool mv = nm == "__cpplet_memmove";
            if (args.size() < 3) { out.payload = false; return true; }
            const std::int64_t n = to_int(args[2]);
            const bool dst_b = is_gptr(args[0]);
            const bool src_b = mv ? is_gptr(args[1]) : true;
            if (n <= 0) { out.payload = true; return true; }
            if (!to_bool(args[0]) || (mv && !to_bool(args[1])))
                boom(std::string(mv ? "memcpy / memmove" : "memset")
                     + " through a null pointer");
            if (!dst_b || !src_b) {
                // A host-cell object on either side: through its image.
                cell_memmove(args[0], mv ? &args[1] : nullptr,
                             static_cast<std::uint8_t>(to_int(args[1]) & 0xff), n);
                out.payload = true;
                return true;
            }
            if (mv)
                gmem().copy(std::get<GuestAddr>(args[0].payload),
                           std::get<GuestAddr>(args[1].payload),
                           static_cast<std::uint64_t>(n), boom_fail());
            else
                gmem().fill(std::get<GuestAddr>(args[0].payload),
                           static_cast<std::uint8_t>(to_int(args[1]) & 0xff),
                           static_cast<std::uint64_t>(n), boom_fail());
            out.payload = true;
            return true;
        }
        if (nm == "__cpplet_static_assert_message") {
            // #2300 T7d-1 — P2741 ([dcl.pre]/12): a static_assert's message
            // is `M.data()` / `M.size()` of its message expression `M`
            // (desugar_static_assert_messages). Both operands are explicit:
            // the characters are copied while the full-expression keeps
            // `M`'s temporaries alive; `evaluate_to_string` hands them on.
            if (args.size() != 2)
                boom("internal: __cpplet_static_assert_message takes (data, size)");
            const std::int64_t n = to_int(args[1]);
            if (n < 0) boom("a static_assert message whose size() is negative");
            static_assert_message_ = n == 0 ? std::string() : read_str(args[0], args[1]);
            have_static_assert_message_ = true;
            out = Value{}; return true;
        }
        if (nm == "__cpplet_write_stdout" || nm == "__cpplet_write_stderr") {
            if (args.size() >= 2
                && (std::holds_alternative<Value*>(args[0].payload)
                    || is_gptr(args[0]))) {
                std::int64_t count = to_int(args[1]);
                if (to_bool(args[0]) && count > 0) {
                    const std::string buf = read_str(args[0], args[1]);
                    if (auto* h = shared_->runtime_host) {
                        if (nm == "__cpplet_write_stderr")
                            h->write_stderr(buf.data(), (std::int64_t)buf.size());
                        else
                            h->write_stdout(buf.data(), (std::int64_t)buf.size());
                    } else {
                        // No host installed: fall back to direct host
                        // streams so constexpr eval / unit-test paths
                        // that don't wire a host still observe output.
                        std::FILE* dest = (nm == "__cpplet_write_stderr")
                                              ? stderr : stdout;
                        std::fwrite(buf.data(), 1, buf.size(), dest);
                        std::fflush(dest);
                    }
                }
            }
            out = Value{}; return true;
        }
        if (nm == "__cpplet_read_stdin_byte") {
            out = Value{};
            int byte = shared_->runtime_host
                ? shared_->runtime_host->read_stdin_byte()
                : std::fgetc(stdin);
            out.payload = Wide::from_i64(static_cast<std::int64_t>(byte));
            return true;
        }
        if (nm == "__cpplet_time_now") {
            // signature: long long __cpplet_time_now().
            // Wall-clock seconds since the Unix epoch; backs
            // `std::time` in std/ctime (#841). Like the stdio arms
            // above, fall back to the host clock directly when no
            // RuntimeHost is installed, so constexpr eval and
            // unit-test paths still get a real answer instead of a
            // Placeholder.
            out = Value{};
            out.payload = Wide::from_i64(shared_->runtime_host
                ? static_cast<std::int64_t>(shared_->runtime_host->time_now())
                : static_cast<std::int64_t>(std::time(nullptr)));
            return true;
        }
        if (nm == "__cpplet_parse_double") {
            // signature:
            //   double __cpplet_parse_double(const char* text, long long len,
            //                                int kind, long long* result)
            // The ONE text → floating conversion (#1975) behind std/'s
            // strtod / strtof / strtold, stod / stof / stold, from_chars
            // and the istream floating extractor: `RuntimeHost::
            // parse_double`. `result[0]` = the bytes consumed (0 = no
            // conversion), `result[1]` = 1 on ERANGE. No host installed
            // (constexpr / pre-execute paths) → not intercepted.
            auto* ph = shared_->runtime_host;
            if (!ph || args.size() < 4 || !is_data_ptr(args[3]))
                return false;
            const std::string text = read_str(args[0], args[1]);
            std::int64_t consumed = 0;
            int range_error = 0;
            const double v = ph->parse_double(
                text.data(), static_cast<std::int64_t>(text.size()),
                static_cast<int>(to_int(args[2])), &consumed, &range_error);
            store_result_pair(fn, 3, args[3], consumed, range_error);
            out = Value{};
            out.payload = v;
            return true;
        }
        if (nm == "__cpplet_parse_long_double") {
            // signature (#2300 T5):
            //   long double __cpplet_parse_long_double(const char* text,
            //       long long len, long long* result)
            // strtold's conversion in the FORMAT of the return type: the
            // host's strtod decides the subject sequence (how many bytes
            // are the number — the grammar is the same for every
            // format), and that text is rounded ONCE to the target's
            // `long double` by the soft engine (x87 on both
            // descriptions). `result` as for `__cpplet_parse_double`;
            // ERANGE = overflow, or a tiny inexact result (glibc's rule).
            auto* ph = shared_->runtime_host;
            if (!ph || args.size() < 3 || !is_data_ptr(args[2]))
                return false;
            const std::string text = read_str(args[0], args[1]);
            std::int64_t consumed = 0;
            int range_error = 0;
            const double hv = ph->parse_double(
                text.data(), static_cast<std::int64_t>(text.size()), 1,
                &consumed, &range_error);
            const TypePtr rt = fn.return_type;
            out = Value{};
            out.type = rt;
            if (consumed > 0 && float_carrier_of(tinfo(), rt) == FloatCarrier::Soft) {
                SoftFloat x;
                SoftFlags fl;
                const std::string_view span(text.data(),
                                            static_cast<std::size_t>(consumed));
                if (!soft_parse(span, tinfo().float_format(rt->float_.kind), x, &fl))
                    boom("__cpplet_parse_long_double: `" + std::string(span)
                         + "` is not a floating spelling");
                out.payload = x;
                range_error = (fl.overflow || (fl.tiny && fl.inexact)) ? 1 : 0;
            } else {
                out = make_float_value(tinfo(), rt, consumed > 0 ? hv : 0.0,
                                       boom_fail());
            }
            store_result_pair(fn, 2, args[2], consumed, range_error);
            return true;
        }
        const int mk = math_intrinsic_kind(nm);
        if (mk >= 0) {
            // signatures (#2300 T5 review B1, round 2 B5), F = float /
            // double / long double for the f / d / ld prefix:
            //   F __cpplet_<p>math(int op, F a, F b, F c, long long n)
            //   long long __cpplet_<p>math_i(int op, F a, F b, long long n)
            // std/cmath's functions of F, computed in the target's FORMAT
            // of F by ir/softmath.h (op = a SoftMathOp number; `_i`
            // returns the integer result) and rounded once. Pure
            // computation: no host needed, so constant evaluation works.
            const bool ires = (mk & 4) != 0;
            const ::target::FloatKind fk = math_kind(mk & 3);
            if (args.size() < (ires ? 4u : 5u)) return false;
            const ::target::FloatFormat ff = tinfo().float_format(fk);
            if (float_carrier(ff) == FloatCarrier::None)
                refuse_float_kind(tinfo(), fk, boom_fail());
            const SoftFloat a = float_value_as_soft(args[1], ff);
            const SoftFloat b = float_value_as_soft(args[2], ff);
            const SoftFloat c = ires ? a : float_value_as_soft(args[3], ff);
            const std::int64_t n = to_int(args[ires ? 3 : 4]);
            SoftMathResult r;
            if (!soft_math(static_cast<int>(to_int(args[0])), a, b, c, n, r))
                boom(std::string(nm) + ": unknown op "
                     + std::to_string(to_int(args[0])));
            if (ires) {
                out = Value{};
                out.type = fn.return_type;
                out.payload = Wide::from_i64(r.i);
            } else {
                out = make_float_from_soft(tinfo(), fn.return_type, r.f, boom_fail());
            }
            return true;
        }
        if (nm == "__cpplet_format_float" || nm == "__cpplet_format_double"
            || nm == "__cpplet_format_long_double") {
            // signature (#2300 T5 review B1, round 2 B5):
            //   long long __cpplet_format_<F>(F v, int conv, int prec,
            //       int flags, char* out, long long cap)
            // The text of `v` IN ITS OWN FORMAT (ir/softfloat.h
            // `soft_format`): conv 'e' 'f' 'g' 'a' with prec >= 0 is
            // printf's %.<prec><conv>, prec < 0 the shortest round-trip
            // form of that style (to_chars), conv 's' to_chars' plain
            // shortest; flags = kSoftFmt*. Returns the full length.
            if (args.size() < 6) return false;
            const ::target::FloatKind fk =
                nm == "__cpplet_format_float" ? ::target::FloatKind::Float
                : nm == "__cpplet_format_double" ? ::target::FloatKind::Double
                : ::target::FloatKind::LongDouble;
            const ::target::FloatFormat ff = tinfo().float_format(fk);
            if (float_carrier(ff) == FloatCarrier::None)
                refuse_float_kind(tinfo(), fk, boom_fail());
            const SoftFloat v = float_value_as_soft(args[0], ff);
            const std::string text = soft_format(
                v, static_cast<char>(to_int(args[1])),
                static_cast<int>(to_int(args[2])),
                static_cast<unsigned>(to_int(args[3])));
            out = Value{};
            out.type = fn.return_type;
            out.payload = Wide::from_i64(write_str(text, args[4], args[5]));
            return true;
        }
        if (nm == "__cpplet_env_get") {
            // signature:
            //   long long __cpplet_env_get(const char* name, long long len,
            //                              char* buf, long long cap)
            // READ-ONLY host environment lookup (#842). Returns the
            // value's FULL length — `result > cap` means the guest saw a
            // truncated prefix and should retry with a bigger buffer —
            // or -1 when the name is unset.
            //
            // With NO RuntimeHost installed the environment is EMPTY by
            // construction: we deliberately do NOT fall back to the
            // process's own `std::getenv`, so a hermetic host (and the
            // constexpr / pre-execute paths) keeps the sandbox stance.
            out = Value{};
            out.payload = Wide::from_i64(-1);
            auto* env_host = shared_->runtime_host;
            if (!env_host || args.size() < 4) return true;
            const std::string key = read_str(args[0], args[1]);
            std::int64_t cap = to_int(args[3]);
            if (cap < 0) cap = 0;
            std::string buf(static_cast<std::size_t>(cap), '\0');
            const std::int64_t got =
                env_host->env_get(key, buf.data(),
                                  static_cast<std::int64_t>(buf.size()));
            if (got < 0) return true;
            buf.resize(static_cast<std::size_t>(
                got < static_cast<std::int64_t>(buf.size())
                    ? got : static_cast<std::int64_t>(buf.size())));
            write_str(buf, args[2], args[3]);
            // Report the host's FULL length, not the number of bytes
            // that fit — otherwise a truncated read looks complete and
            // the guest's retry loop never fires.
            out.payload = Wide::from_i64(got);
            return true;
        }
        // Filesystem intrinsics — all bail when no host installed
        // (constexpr / pre-execute paths shouldn't reach FS), surfacing
        // as Placeholder via the outer dispatch returning false.
        if (nm.size() > 12 && nm.substr(0, 12) == "__cpplet_fs_"
            && shared_->runtime_host) {
            return dispatch_fs_intrinsic(nm, args, fn.return_type, out);
        }
        return false;
    }

    // Guest-string marshalling, shared by every intrinsic that takes or
    // returns a string. Guest memory is a run of `Value` cells, one per
    // byte, and strings cross the boundary as a (ptr, len) pair — never
    // NUL-terminated.
    //   read_str  — (ptr, len) → std::string  for path-style args.
    //   write_str — write `s` into (ptr, cap), returning actual length.
    // The <cmath> intrinsics: -1 for another name, else bits 0-1 the
    // type (0 float, 1 double, 2 long double), bit 2 the `_i` form.
    static int math_intrinsic_kind(std::string_view nm) {
        if (nm == "__cpplet_fmath") return 0;
        if (nm == "__cpplet_dmath") return 1;
        if (nm == "__cpplet_ldmath") return 2;
        if (nm == "__cpplet_fmath_i") return 4;
        if (nm == "__cpplet_dmath_i") return 5;
        if (nm == "__cpplet_ldmath_i") return 6;
        return -1;
    }
    static ::target::FloatKind math_kind(int k) {
        return k == 0 ? ::target::FloatKind::Float
             : k == 1 ? ::target::FloatKind::Double
                      : ::target::FloatKind::LongDouble;
    }
    // A data pointer, cell or byte address, non-null?
    static bool is_data_ptr(const Value& v) {
        if (auto* p = std::get_if<Value*>(&v.payload)) return *p != nullptr;
        return std::holds_alternative<GuestAddr>(v.payload);
    }
    // `result[0] = a; result[1] = b` through the intrinsic's `long long*`
    // out-parameter number `pi` (cells or bytes).
    void store_result_pair(const Function& fn, std::size_t pi, const Value& ptr,
                           std::int64_t a, std::int64_t b) {
        TypePtr et = pi < fn.params.size() && fn.params[pi]
                         ? pointee_of(fn.params[pi]->type) : nullptr;
        if (is_gptr(ptr) && !(et && et->kind == TypeKind::Int))
            boom("intrinsic out-parameter of no integer type");
        Value va = et ? make_int_value(tinfo(), et, Wide::from_i64(a)) : Value{};
        Value vb = et ? make_int_value(tinfo(), et, Wide::from_i64(b)) : Value{};
        if (!et) { va.payload = Wide::from_i64(a); vb.payload = Wide::from_i64(b); }
        store_elem(ptr, 0, et, va);
        store_elem(ptr, 1, et, vb);
    }
    std::string read_str(const Value& p, const Value& l) {
        if (auto* g = std::get_if<GuestAddr>(&p.payload)) {   // #2300 T7a
            const std::int64_t n = to_int(l);
            std::string s;
            if (n <= 0) return s;
            s.reserve(static_cast<std::size_t>(n));
            const FailFn& fail = boom_fail();
            for (std::int64_t k = 0; k < n; ++k) {
                GuestAddr e = *g;
                e.addr += static_cast<std::uint64_t>(k);
                s.push_back(static_cast<char>(gmem().read_byte(e, fail)));
            }
            return s;
        }
        if (!std::holds_alternative<Value*>(p.payload)) return {};
        Value* base = std::get<Value*>(p.payload);
        std::int64_t n = to_int(l);
        if (!base || n <= 0) return {};
        std::string s;
        s.reserve(static_cast<std::size_t>(n));
        for (std::int64_t k = 0; k < n; ++k)
            s.push_back(static_cast<char>(to_int(base[k]) & 0xFF));
        return s;
    }
    std::int64_t write_str(const std::string& s,
                           const Value& p, const Value& l) {
        if (auto* g = std::get_if<GuestAddr>(&p.payload)) {   // #2300 T7a
            const std::int64_t cap = to_int(l);
            const std::int64_t to_copy =
                static_cast<std::int64_t>(s.size()) < cap
                    ? static_cast<std::int64_t>(s.size()) : cap;
            const FailFn& fail = boom_fail();
            for (std::int64_t k = 0; k < to_copy; ++k) {
                GuestAddr e = *g;
                e.addr += static_cast<std::uint64_t>(k);
                gmem().write_byte(e, static_cast<std::uint8_t>(s[static_cast<std::size_t>(k)]), fail);
            }
            return static_cast<std::int64_t>(s.size());
        }
        if (!std::holds_alternative<Value*>(p.payload))
            return static_cast<std::int64_t>(s.size());
        Value* base = std::get<Value*>(p.payload);
        std::int64_t cap = to_int(l);
        if (!base || cap <= 0)
            return static_cast<std::int64_t>(s.size());
        const std::int64_t to_copy =
            static_cast<std::int64_t>(s.size()) < cap
                ? static_cast<std::int64_t>(s.size()) : cap;
        for (std::int64_t k = 0; k < to_copy; ++k) {
            // #2300 T5 — the byte as a value of the destination cell's
            // character type (its signedness is the target's, not the
            // host `char`'s).
            base[k] = char_cell(tinfo(), base[k].type,
                                static_cast<std::uint8_t>(s[k]));
        }
        return static_cast<std::int64_t>(s.size());
    }

    // Filesystem intrinsic dispatch.
    bool dispatch_fs_intrinsic(std::string_view nm,
                               const std::vector<Value>& args, TypePtr ret,
                               Value& out) {
        auto* host = shared_->runtime_host;
        out = Value{};
        if (nm == "__cpplet_fs_exists" && args.size() >= 2) {
            out.payload = Wide::from_i64(host->fs_exists(read_str(args[0], args[1]))
                              ? std::int64_t{1} : std::int64_t{0});
            return true;
        }
        if (nm == "__cpplet_fs_file_type" && args.size() >= 2) {
            out.payload = Wide::from_i64(static_cast<std::int64_t>(
                host->fs_file_type(read_str(args[0], args[1]))));
            return true;
        }
        if (nm == "__cpplet_fs_file_size" && args.size() >= 2) {
            out.payload = Wide::from_i64(host->fs_file_size(read_str(args[0], args[1])));
            return true;
        }
        if (nm == "__cpplet_fs_last_write_time" && args.size() >= 2) {
            out.payload =
                Wide::from_i64(host->fs_last_write_time(read_str(args[0], args[1])));
            return true;
        }
        if (nm == "__cpplet_fs_create_directory" && args.size() >= 2) {
            out.payload = Wide::from_i64(host->fs_create_directory(read_str(args[0], args[1]))
                              ? std::int64_t{1} : std::int64_t{0});
            return true;
        }
        if (nm == "__cpplet_fs_create_directories" && args.size() >= 2) {
            out.payload =
                Wide::from_i64(host->fs_create_directories(read_str(args[0], args[1]))
                    ? std::int64_t{1} : std::int64_t{0});
            return true;
        }
        if (nm == "__cpplet_fs_remove" && args.size() >= 2) {
            out.payload = Wide::from_i64(host->fs_remove(read_str(args[0], args[1])));
            return true;
        }
        if (nm == "__cpplet_fs_remove_all" && args.size() >= 2) {
            out.payload = Wide::from_i64(host->fs_remove_all(read_str(args[0], args[1])));
            return true;
        }
        if (nm == "__cpplet_fs_rename" && args.size() >= 4) {
            out.payload =
                Wide::from_i64(host->fs_rename(read_str(args[0], args[1]),
                                 read_str(args[2], args[3]))
                    ? std::int64_t{1} : std::int64_t{0});
            return true;
        }
        if (nm == "__cpplet_fs_copy_file" && args.size() >= 5) {
            out.payload = Wide::from_i64(
                host->fs_copy_file(read_str(args[0], args[1]),
                                    read_str(args[2], args[3]),
                                    static_cast<int>(to_int(args[4])))
                    ? std::int64_t{1} : std::int64_t{0});
            return true;
        }
        if (nm == "__cpplet_fs_current_path_get" && args.size() >= 2) {
            std::string buf(static_cast<std::size_t>(to_int(args[1])), '\0');
            std::int64_t got =
                host->fs_current_path_get(buf.data(),
                                           static_cast<std::int64_t>(buf.size()));
            if (got < 0) { out.payload = Wide::from_i64(-1); return true; }
            buf.resize(static_cast<std::size_t>(got < (std::int64_t)buf.size()
                                                   ? got : buf.size()));
            out.payload = Wide::from_i64(write_str(buf, args[0], args[1]));
            return true;
        }
        if (nm == "__cpplet_fs_current_path_set" && args.size() >= 2) {
            out.payload =
                Wide::from_i64(host->fs_current_path_set(read_str(args[0], args[1]))
                    ? std::int64_t{1} : std::int64_t{0});
            return true;
        }
        if (nm == "__cpplet_fs_canonical" && args.size() >= 4) {
            std::string in = read_str(args[0], args[1]);
            std::string buf(static_cast<std::size_t>(to_int(args[3])), '\0');
            std::int64_t got =
                host->fs_canonical(in, buf.data(),
                                    static_cast<std::int64_t>(buf.size()));
            if (got < 0) { out.payload = Wide::from_i64(-1); return true; }
            buf.resize(static_cast<std::size_t>(got < (std::int64_t)buf.size()
                                                   ? got : buf.size()));
            out.payload = Wide::from_i64(write_str(buf, args[2], args[3]));
            return true;
        }
        if (nm == "__cpplet_fs_absolute" && args.size() >= 4) {
            std::string in = read_str(args[0], args[1]);
            std::string buf(static_cast<std::size_t>(to_int(args[3])), '\0');
            std::int64_t got =
                host->fs_absolute(in, buf.data(),
                                   static_cast<std::int64_t>(buf.size()));
            if (got < 0) { out.payload = Wide::from_i64(-1); return true; }
            buf.resize(static_cast<std::size_t>(got < (std::int64_t)buf.size()
                                                   ? got : buf.size()));
            out.payload = Wide::from_i64(write_str(buf, args[2], args[3]));
            return true;
        }
        // Directory iteration and file I/O. #2300 T7b — the host object
        // (a `RuntimeHost` directory walk or open file) is an INDEX into
        // the run's host handle table, handed to the guest as the value
        // of its `__cpplet_DIR*` / `std::FILE*` (std/__cpplet_host): never
        // a host address, so an ILP32 pointer holds it whole.
        if (nm == "__cpplet_fs_dir_open" && args.size() >= 2) {
            out = host_handle_value(ret, host->fs_dir_open(read_str(args[0], args[1])),
                                    HostHandle::Dir);
            return true;
        }
        if (nm == "__cpplet_fs_dir_next" && args.size() >= 3) {
            void* h = host_handle(args[0], HostHandle::Dir, nm);
            std::int64_t cap = to_int(args[2]);
            std::string buf(static_cast<std::size_t>(cap > 0 ? cap : 0), '\0');
            std::int64_t got = host->fs_dir_next(h, buf.data(), cap);
            // got==0 → end of iteration. got<0 isn't part of the
            // contract; treat negative defensively as 0.
            if (got <= 0) { out.payload = Wide::from_i64(0); return true; }
            buf.resize(static_cast<std::size_t>(got < cap ? got : cap));
            out.payload = Wide::from_i64(write_str(buf, args[1], args[2]));
            return true;
        }
        if (nm == "__cpplet_fs_dir_close" && args.size() >= 1) {
            host->fs_dir_close(close_host_handle(args[0], HostHandle::Dir, nm));
            return true;
        }
        if (nm == "__cpplet_fs_file_open" && args.size() >= 3) {
            out = host_handle_value(ret,
                                    host->file_open(read_str(args[0], args[1]),
                                                    static_cast<int>(to_int(args[2]))),
                                    HostHandle::File);
            return true;
        }
        if (nm == "__cpplet_fs_file_close" && args.size() >= 1) {
            host->file_close(close_host_handle(args[0], HostHandle::File, nm));
            return true;
        }
        if (nm == "__cpplet_fs_file_read" && args.size() >= 3) {
            void* h = host_handle(args[0], HostHandle::File, nm);
            std::int64_t cap = to_int(args[2]);
            std::string buf(static_cast<std::size_t>(cap > 0 ? cap : 0), '\0');
            std::int64_t got = host->file_read(h, buf.data(), cap);
            if (got <= 0) { out.payload = Wide::from_i64(got); return true; }
            buf.resize(static_cast<std::size_t>(got < cap ? got : cap));
            out.payload = Wide::from_i64(write_str(buf, args[1], args[2]));
            return true;
        }
        if (nm == "__cpplet_fs_file_write" && args.size() >= 3) {
            void* h = host_handle(args[0], HostHandle::File, nm);
            std::string buf = read_str(args[1], args[2]);
            out.payload = Wide::from_i64(host->file_write(h, buf.data(),
                static_cast<std::int64_t>(buf.size())));
            return true;
        }
        if (nm == "__cpplet_fs_file_seek" && args.size() >= 3) {
            void* h = host_handle(args[0], HostHandle::File, nm);
            out.payload = Wide::from_i64(host->file_seek(h, to_int(args[1]),
                                            static_cast<int>(to_int(args[2]))));
            return true;
        }
        if (nm == "__cpplet_fs_file_tell" && args.size() >= 1) {
            void* h = host_handle(args[0], HostHandle::File, nm);
            out.payload = Wide::from_i64(host->file_tell(h));
            return true;
        }
        if (nm == "__cpplet_fs_file_eof" && args.size() >= 1) {
            void* h = host_handle(args[0], HostHandle::File, nm);
            out.payload = Wide::from_i64(static_cast<std::int64_t>(host->file_eof(h)));
            return true;
        }
        if (nm == "__cpplet_fs_file_flush" && args.size() >= 1) {
            host->file_flush(host_handle(args[0], HostHandle::File, nm));
            return true;
        }
        return false;
    }
    // ---- #2300 T7b — the host handle table (§1.5) ----------------------
    // A new host object as the guest's handle value: a fresh address of
    // its own in the code region (`GuestMemory::host_handle_address`,
    // never released, so never reissued), with no provenance — what the
    // guest holds names its table entry and nothing else: a dereference
    // traps, and a FORGED value (`(FILE*)(uintptr_t)1`, a neighbour's
    // address plus one) names no entry and traps too. Null for none.
    Value host_handle_value(TypePtr t, void* h, HostHandle::Kind kind) {
        Value v;
        v.type = t;
        if (!h) {
            v.payload = static_cast<Value*>(nullptr);
            return v;
        }
        HostHandle e;
        e.host = h;
        e.kind = kind;
        e.open = true;
        const std::uint64_t addr = gmem().host_handle_address();
        shared_->host_handles.emplace(addr, e);
        GuestAddr g;
        g.addr = addr;
        v.payload = g;
        return v;
    }
    // The host object a guest handle names. An address the table never
    // issued, of the other kind, or already closed is the program's error.
    HostHandle& host_handle_entry(const Value& v, HostHandle::Kind kind,
                                  std::string_view what) {
        std::uint64_t addr = 0;
        if (auto* g = std::get_if<GuestAddr>(&v.payload)) addr = g->addr;
        else if (auto* w = std::get_if<Wide>(&v.payload)) addr = w->lo;
        else if (!std::holds_alternative<Value*>(v.payload)
                 || std::get<Value*>(v.payload) != nullptr)
            boom(std::string(what) + ": the handle is not a host handle");
        const char* noun = kind == HostHandle::File ? "file" : "directory";
        if (addr == 0)
            boom(std::string(what) + ": a null " + noun + " handle");
        auto it = shared_->host_handles.find(addr);
        if (it == shared_->host_handles.end() || it->second.kind != kind)
            boom(std::string(what) + ": " + hex_u64(addr)
                 + " is not a " + noun + " handle the host issued");
        HostHandle& e = it->second;
        if (!e.open)
            boom(std::string(what) + ": use of a closed " + noun + " handle");
        return e;
    }
    void* host_handle(const Value& v, HostHandle::Kind kind, std::string_view what) {
        return host_handle_entry(v, kind, what).host;
    }
    // Close: the address stays issued (never reused), so a stale handle
    // traps as "closed" instead of naming a later object.
    void* close_host_handle(const Value& v, HostHandle::Kind kind,
                            std::string_view what) {
        HostHandle& e = host_handle_entry(v, kind, what);
        e.open = false;
        void* h = e.host;
        e.host = nullptr;
        return h;
    }


    // #626 — build/find the interned `std::type_info` cell for a type
    // identity. `ti_cls` is the lowered std::type_info class from the
    // TypeId node (null when <typeinfo> wasn't included — the cell is
    // then typeless, which still supports pointer-identity compares).
    // Field layout follows the guest class's own field list by NAME so
    // std/typeinfo can reorder fields freely.
    Value* typeinfo_cell(std::string_view name, const IrNode& dn) {
        boom("internal: typeinfo_cell (a std::type_info object as a host cell, `"
             + std::string(name) + "`)" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        std::string key(name);
        auto it = shared_->typeinfo_cells.find(key);
        if (it != shared_->typeinfo_cells.end()) return it->second;
        Class* ti_cls = dn.class_ref;
        auto cell = std::make_unique<Value>();
        if (ti_cls) {
            cell->type = (dn.type && dn.type->pointee)
                             ? dn.type->pointee : nullptr;
            // Name char block (Int8 cells + NUL), interned alongside
            // string literals.
            TypePtr n_field_t = nullptr;
            for (std::size_t i = 0; i < ti_cls->fields.size(); ++i) {
                if (ti_cls->fields[i].name == "__n") {
                    n_field_t = ti_cls->fields[i].type;
                    break;
                }
            }
            TypePtr char_t = (n_field_t && n_field_t->kind == TypeKind::Pointer)
                                 ? n_field_t->pointee : nullptr;
            // #2300 T7a — the name is a static block of bytes.
            const bool in_bytes = char_t && byte_repr(char_t);
            GuestAddr name_at;
            if (in_bytes) {
                std::vector<std::uint64_t> units;
                for (char ch : key) units.push_back(static_cast<std::uint8_t>(ch));
                name_at = static_chars(char_t, units);
                gmem().seal(name_at);
            }
            auto chars = std::make_unique<std::vector<Value>>();
            chars->reserve(key.size() + 1);
            for (char ch : key) {
                chars->push_back(char_cell(tinfo(), char_t,
                                           static_cast<std::uint8_t>(ch)));
            }
            Value term; term.type = char_t; term.payload = Wide::from_i64(0);
            chars->push_back(std::move(term));
            Value* chars_base = chars->data();
            shared_->block_extent[chars_base] = key.size() + 1;
            shared_->string_pool.push_back(std::move(chars));
            ValueList fields;
            fields.reserve(ti_cls->fields.size());
            for (const auto& f : ti_cls->fields) {
                Value fv; fv.type = f.type;
                if (f.name == "__n") {
                    if (in_bytes) fv.payload = name_at;
                    else fv.payload = chars_base;
                } else if (f.name == "__id") {
                    fv.payload = Wide::from_i64(shared_->typeinfo_next_id++);
                } else {
                    fv.payload = Wide::from_i64(0);
                }
                fields.push_back(std::move(fv));
            }
            cell->payload = std::move(fields);
        } else {
            cell->payload = ValueList{};
        }
        Value* raw = cell.get();
        shared_->typeinfo_pool.push_back(std::move(cell));
        shared_->typeinfo_cells.emplace(std::move(key), raw);
        return raw;
    }

    // #2300 T7a — a string literal's array object in bytes: one static
    // block per literal node, its code units plus the NUL, each a value
    // of the element type. Interned on first use.
    bool string_const_bytes(const IrNode& n, TypePtr char_t, GuestAddr& out) {
        if (!char_t || !byte_repr(char_t)) return false;
        auto it = shared_->string_bytes_index.find(&n);
        if (it != shared_->string_bytes_index.end()) {
            out = it->second;
            return true;
        }
        std::vector<Value> cells;
        string_const_cells(n, char_t, cells);
        const std::uint64_t es =
            static_cast<std::uint64_t>(type_byte_size(module_->target, char_t));
        GuestAddr g = gmem().allocate(es * cells.size(),
                                     static_cast<std::uint64_t>(
                                         type_byte_align(module_->target, char_t)),
                                     mem::BlockKind::Literal, char_t);
        const FailFn& fail = boom_fail();
        for (std::size_t i = 0; i < cells.size(); ++i) {
            GuestAddr e = g;
            e.addr += es * i;
            gmem().store(char_t, e, cells[i], fail);
        }
        gmem().seal(g);
        shared_->string_bytes_index.emplace(&n, g);
        out = g;
        return true;
    }

    Value eval_string_const(const IrNode& n) {
        if (n.type && n.type->kind == TypeKind::Pointer) {
            GuestAddr g;
            if (string_const_bytes(n, n.type->pointee, g)) return gptr_val(n.type, g);
        }
        auto it = shared_->string_pool_index.find(&n);
        if (it != shared_->string_pool_index.end())
            return ptr_val(n.type, it->second);
        // #1696 — an `Array`-typed literal is an lvalue array object and
        // is reached only through `eval_place` (`string_const_array`).
        if (n.type && n.type->kind == TypeKind::Array)
            boom("StringConst: array-typed literal evaluated as a value");
        auto cells = std::make_unique<std::vector<Value>>();
        string_const_cells(n, n.type ? n.type->pointee : nullptr, *cells);
        Value* base = cells->data();
        // #452 — the NUL cell is part of the object, so walking a
        // literal until `*s == 0` stays in bounds.
        shared_->block_extent[base] = cells->size();
        shared_->string_pool.push_back(std::move(cells));
        shared_->string_pool_index.emplace(&n, base);
        return ptr_val(n.type, base);
    }

    // #1696 — the literal as the ARRAY OBJECT it is ([lex.string]/10):
    // one static `Value` of the node's `Array(charT, N)` type whose
    // `ValueList` holds the same cells `eval_string_const` builds, so a
    // reference bound to it subscripts, iterates and decays like any
    // array. One object per node, created on first use.
    Value* string_const_array(const IrNode& n) {
        auto it = shared_->string_array_index.find(&n);
        if (it != shared_->string_array_index.end()) return it->second;
        auto arr = std::make_unique<Value>();
        arr->type = n.type;
        ValueList cells;
        string_const_cells(n, n.type->array.elem, cells);
        arr->payload = std::move(cells);
        Value* raw = arr.get();
        auto& list = get_list(raw->payload);
        shared_->block_extent[list.data()] = list.size();
        shared_->string_array_pool.push_back(std::move(arr));
        shared_->string_array_index.emplace(&n, raw);
        return raw;
    }

    // The literal's code units plus the NUL, one `char_t` cell each.
    template <class Cells>
    void string_const_cells(const IrNode& n, TypePtr char_t, Cells& out) {
        // One payload code unit per element of the character kind's
        // storage size on the target (D12: the lexer's encoding uses it).
        std::size_t eb = 1;
        if (char_t && char_t->kind == TypeKind::Int)
            eb = tinfo().int_rep(char_t->int_.kind).size;
        else if (n.field_index > 0)
            eb = static_cast<std::size_t>(n.field_index / 8);
        if (eb == 0 || eb > 8) boom("StringConst: invalid element width");
        const std::size_t count = n.text.size() / eb;
        out.reserve(count + 1);
        for (std::size_t i = 0; i < count; ++i) {
            std::uint64_t code = 0;
            for (std::size_t b = 0; b < eb; ++b)
                code |= static_cast<std::uint64_t>(
                    static_cast<std::uint8_t>(n.text[i * eb + b])) << (8 * b);
            // The code unit's bits as a value of the element kind (a
            // signed `char` byte 0xFF is -1, #2300 T5).
            out.push_back(char_cell(tinfo(), char_t, code));
        }
        Value term; term.type = char_t; term.payload = Wide::from_i64(0);
        out.push_back(std::move(term));
    }

    // [class.mi]/4 — a class with virtual bases has ONE shared copy of
    // each, owned by the complete object; a base SUBOBJECT cell only
    // carries a dead per-path copy. Everywhere else a pointer to such a
    // base is the WHOLE object with the static class on the access
    // (`Os& r = m` is `&m`), and `enter_field_slot` remaps by that pair.
    // A base-subobject ctor/dtor used to be the exception: its prologue
    // passes `&this->Base`, the narrowed cell, so every virtual-base
    // access in it — and through any `this` it handed out, for the
    // object's whole lifetime — reached the dead copy
    // (`struct S : std::ostringstream {}` lost every insertion).
    //
    // #2101 — the same holds for an ordinary base: everywhere else a
    // pointer to a base subobject (`B* pb = d`, the `this` of
    // `d->bmethod()`) is the whole object with the static class on the
    // access, so a base ctor/dtor that ran on the narrowed cell made
    // a SECOND representation of one subobject — the `this` it stored
    // compared unequal to `d`, kept B's dynamic type for good, and a
    // base dtor could not find the `this` its ctor had registered.
    //
    // So a ctor/dtor entered on a base
    // subobject of its CALLER's object runs on the caller's `this`
    // instead, exactly when the caller's class reaches that subobject
    // by a UNIQUE base path that lands on that very cell: the static
    // class (`fn.owning_class`) then selects it as it does for any
    // other base pointer. The caller is the derived ctor/dtor (its
    // frame is live by construction); the pointer the callee gets — and
    // any copy of it that escapes — is the ordinary whole-object
    // pointer, valid as long as the object is. A non-virtual diamond
    // (`D : L, R` with both `: Os`) is ambiguous by name from `D`, so
    // there the narrowed cell is kept, as before.
    void whole_object_this(const Class* cls, Value& this_val) const {
        if (envs_.empty()) return;
        const Env& caller = envs_.back();
        Value* t = caller.this_obj;
        auto* np = std::get_if<Value*>(&this_val.payload);
        Value* n = np ? *np : nullptr;
        if (!t || !n || t == n || !n->type
            || n->type->kind != TypeKind::Struct
            || n->type->class_def != cls || !t->type
            || t->type->kind != TypeKind::Struct)
            return;
        // Cheap reject first: a ctor/dtor of a MEMBER or a local of a
        // ctor/dtor (by far the common call) is not on a base of the
        // caller's class, and the field walk below allocates.
        const auto reaches_base = [cls](const auto& self,
                                        const Class* c) -> bool {
            if (!c) return false;
            for (const Class* b : c->bases)
                if (b == cls || self(self, b)) return true;
            return false;
        };
        if (!reaches_base(reaches_base, t->type->class_def)) return;
        std::vector<std::size_t> path;
        if (!find_subobject_path(t->type->class_def,
                                 const_cast<Class*>(cls), path)
            || path.empty())
            return;
        Value* cur = t;
        for (std::size_t step : path) {
            auto* f = get_list_if(&cur->payload);
            if (!f || step >= f->size()) return;
            cur = &(*f)[step];
        }
        if (cur != n) return;   // the caller's path names another cell
        boom("internal: whole_object_this (a base-subobject `this` of a host cell)" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        TypePtr ty = this_val.type;
        this_val = caller.this_ptr;
        this_val.type = ty;
    }
    // [class.cdtor]/4 — while a constructor or destructor of class C runs
    // on an object, a virtual call on that object resolves as if C were
    // its most-derived class. With the whole-object `this` above the
    // cell's own type names the complete class, so the innermost live
    // ctor/dtor frame on the same object decides.
    //
    // THE one answer to "what is the dynamic class of this object" —
    // virtual dispatch, the member-pointer call's re-resolve,
    // `typeid` ([class.cdtor]/5) and `dynamic_cast` ([class.cdtor]/6)
    // all ask it (#1052: one predicate per question). Null when `obj`
    // is not a class object.
    Class* dynamic_class_of(Value* obj) const {
        if (!obj || !obj->type || obj->type->kind != TypeKind::Struct)
            return nullptr;
        throw std::runtime_error("cps-interp: internal: dynamic_class_of a host cell of type "
                                 + render_type_or_unknown(obj->type) + " " " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        for (auto it = envs_.rbegin(); it != envs_.rend(); ++it)
            if (it->this_obj == obj && it->this_cls)
                return const_cast<Class*>(it->this_cls);
        return obj->type->class_def;
    }

    // `most_derived` mirrors the callsite's `IrNode::ctor_subobject_call`
    // (inverted): a ctor entered to initialise a BASE subobject binds its
    // `__most_derived` guard to `false`, which is what makes the Phase-1
    // virtual-base block in its prologue a no-op ([class.base.init]/13 —
    // only the most-derived ctor initialises the virtual bases). Every
    // other entry (complete-object construction, ordinary calls) is
    // most-derived, hence the `true` default.
    // #980 — `is_entry` marks the handful of call sites (`prepare`, for
    // the scheduler's per-thread entry) that start a Machine with NO
    // guest call site at all: `g_step_node` there is leftover from
    // whatever this global last stepped (a previous Machine's run, or
    // stale from compile-time evaluation), not this call's caller, so
    // trusting it would print a bogus "called from". Every other
    // caller IS mid-step in an already-running trampoline, where
    // `g_step_node` is exactly the call being made.
    // The `this` an activation being entered binds (null Value: none).
    static Value e_this_for_lifetime(const Function& fn, Env& e) {
        auto it = e.vars.find(fn.params[0].get());
        return it == e.vars.end() ? Value{} : it->second;
    }
    void enter_function(const Function& fn, const std::vector<Value>& args,
                        bool most_derived = true, bool is_entry = false) {
        // Debug aid (paired with CPPLET_HEAP_POISON): print every
        // entered function so the call sequence leading to a
        // poison trap is visible. Noisy by design; off by default.
        static const bool trace_calls =
            std::getenv("CPPLET_TRACE_CALLS") != nullptr;
        if (trace_calls) {
            std::fprintf(stderr, "[call] %.*s (owner=%.*s)\n",
                         (int)fn.name.size(), fn.name.data(),
                         fn.owning_class
                             ? (int)fn.owning_class->name.size() : 0,
                         fn.owning_class
                             ? fn.owning_class->name.data() : "");
        }
        // #2300 T7c-2b — an intrinsic (no body) reads its arguments' values:
        // an indeterminate one is a use ([basic.indet]/2). A function with a
        // body binds each argument at its parameter (`narrow_arith`).
        // #2300 T7c-2c — the result address its caller lent (one call's).
        const GuestAddr result_dst = pending_result_dst_;
        pending_result_dst_ = GuestAddr{};
        const Class* const cctx_class = pending_cctx_class_;
        const GuestAddr cctx_addr = pending_cctx_addr_;
        pending_cctx_class_ = nullptr;
        pending_cctx_addr_ = GuestAddr{};
        if (!fn.body)
            for (const Value& a : args)
                if (a.is_indeterminate())
                    indeterminate_use("an argument of `" + std::string(fn.name) + "`");
        if (Value out; try_intrinsic(fn, args, out)) { reg_ = out; return; }
        if (!fn.body) {
            if (symbols_) {
                Value out;
                // #2300 T7c — the shared dispatcher reads a class
                // argument (`std::meta::info`) in its cell form.
                std::vector<Value> cargs;
                cargs.reserve(args.size());
                for (const Value& a : args) cargs.push_back(register_list_of(a));
                if (try_dispatch_meta(fn, cargs, *symbols_, out)) { reg_ = out; return; }
            }
            boom("function '" + std::string(fn.name) + "' has no body");
        }
        Env e;
        if (result_dst.addr != 0) {   // #2300 T7c-2c
            e.result_dst = result_dst;
            if (const Variable* rs = return_slot(fn))
                e.placed.emplace_back(rs, result_dst);
        }
        // #2300 T7b — ONE frame block per activation for its byte-
        // representable parameters and locals (released at its
        // `FActivation`).
        layout_frame(fn);
        e.fn = &fn;
        if (fn.frame.size > 0)
            e.frame = gmem().allocate(fn.frame.size, fn.frame.align,
                                      mem::BlockKind::Frame, nullptr);
        auto in_frame = [&](const Variable* v, Place& pl) {
            if (!v || v->frame_offset < 0 || v->frame_owner != &fn) return false;
            GuestAddr g = e.frame;
            g.addr += static_cast<std::uint64_t>(v->frame_offset);
            pl = byte_place(g, v->type);
            return true;
        };
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            const Variable* p = fn.params[i].get();
            Value val = (i < args.size()) ? args[i] : default_value(p->type);
            if (p->type) {
                check_relabel(val, p->type);   // #2065
                val = narrow_arith(std::move(val), p->type);
                if (!keeps_class_type(val, p->type)) val.type = p->type;
            }
            // A by-value scalar parameter is a frame slot (a reference
            // stays a register pointer, `this` a prvalue).
            if (Place pl; in_frame(p, pl)) {
                store_var_bytes(pl, std::move(val), p->type != nullptr);
                continue;
            }
            // #2300 T7a — a member function runs on cells: `this` at a
            // byte address (a class object placed into byte storage) is
            // its overlay cell.
            if (i == 0 && fn.owning_class && p->name == "this") {
                // A destructor starting on an object in byte storage ends
                // its lifetime ([basic.life]/1.4): the overlay is then
                // retired by the next write over its bytes.
                if (fn.is_destructor && shared_->memory) {
                    if (is_gptr(val))
                        gmem().end_overlay(std::get<GuestAddr>(val.payload));
                    else if (auto* c = std::get_if<Value*>(&val.payload); c && *c)
                        gmem().end_overlay_cell(*c);
                }
                cellify_this(val);
            }
            e.vars[p] = std::move(val);
        }
        if (fn.most_derived_local) {
            Value md; md.type = fn.most_derived_local->type;
            md.payload = most_derived;
            if (Place pl; in_frame(fn.most_derived_local, pl))
                store_var_bytes(pl, std::move(md));
            else
                e.vars[fn.most_derived_local] = std::move(md);
        }
        // #2101 — EVERY class's ctor/dtor, not only a vbase-bearing
        // one's: a base-subobject ctor that ran on the narrowed cell
        // handed out a second representation of "pointer to the B
        // subobject" (`B() : self_b(this)` != `d` converted to `B*`,
        // and a virtual call through it ran `B::vf` for the object's
        // whole life). The frame must record its `this` for the same
        // reason: it is the CALLER the next base ctor/dtor rewrites by.
        if ((fn.is_constructor || fn.is_destructor) && fn.owning_class
            && !fn.params.empty() && fn.params[0]) {
            Value& tv = e.vars[fn.params[0].get()];
            whole_object_this(fn.owning_class, tv);
            if (auto* t = std::get_if<Value*>(&tv.payload); t && *t) {
                e.this_ptr = tv;
                e.this_obj = *t;
                e.this_cls = fn.owning_class;
            }
            // #2300 T7d-3 review r1 — the COMPLETE-object destructor of a
            // class with virtual bases (any call but a base-subobject one)
            // destroys the virtual bases where a complete object of its
            // class has them. Entered on an object whose vtable says it is
            // a base subobject of something larger (`cp->~C()` on the C of a
            // D), it would destroy bytes of other subobjects: undefined, and
            // refused before anything runs.
            if (is_gptr(tv) && fn.is_destructor && most_derived && !cctx_class
                && !fn.owning_class->layout.record.vbases.empty()
                && fn.owning_class->layout.record.vptr_offset >= 0) {
                int why = 0;
                const GuestMemory::VTableRecord* r =
                    try_dynamic_of(std::get<GuestAddr>(tv.payload), fn.owning_class, why);
                if (why == 0 && (r->true_complete != fn.owning_class || r->true_offset != 0))
                    boom("the destructor of `" + std::string(fn.owning_class->name)
                         + "` called for a complete object on a `"
                         + std::string(fn.owning_class->name)
                         + "` that is a base subobject of a `"
                         + std::string(r->true_complete ? r->true_complete->name : "?")
                         + "`: it would destroy that object's virtual bases at a "
                           "complete `" + std::string(fn.owning_class->name)
                         + "`'s offsets ([class.dtor]/18, [basic.life]/7)");
            }
            // #2300 T7d-3 — the construction context (Q4 a).
            if (is_gptr(tv)) {
                if (cctx_class) {
                    e.cctx_class = cctx_class;
                    e.cctx_addr = cctx_addr;
                } else if (most_derived) {
                    e.cctx_class = fn.owning_class;
                    e.cctx_addr = std::get<GuestAddr>(tv.payload);
                    // #2300 T7d-3 review r1 B0 — a complete object with
                    // virtual bases, under construction from here.
                    if (fn.is_constructor
                        && !fn.owning_class->layout.record.vbases.empty()) {
                        Shared::UnderConstruction u;
                        u.addr = e.cctx_addr.addr;
                        u.size = static_cast<std::uint64_t>(type_byte_size(
                            module_->target, struct_type_of(const_cast<Class*>(fn.owning_class))));
                        u.cls = fn.owning_class;
                        shared_->under_construction.push_back(u);
                        e.registered_construction = true;
                    }
                }
            }
        }
        // #2300 T7c — a destructor that completes on an object in bytes
        // ends its lifetime ([basic.life]/1.4): its bytes read as
        // uninitialised from then on (`KEndLifetime`, which runs after the
        // activation returns normally).
        if (fn.is_destructor && fn.owning_class && !fn.params.empty()
            && fn.params[0] && is_gptr(e_this_for_lifetime(fn, e))
            && byte_repr(pointee_of(fn.params[0]->type))) {
            Ctrl end = mk(Ctrl::KEndLifetime);
            end.held = e_this_for_lifetime(fn, e);
            end.type = pointee_of(fn.params[0]->type);
            // #2300 T7d-3 review r1 F1 — the complete-object destructor
            // ends the whole object (its virtual bases destroyed inside
            // it); a base subobject's ends its non-virtual part only.
            end.idx = static_cast<std::size_t>(most_derived ? gmem().data_size(end.type)
                                                            : lifetime_size(end.type));
            push(std::move(end));
        }
        envs_.push_back(std::move(e));
        Ctrl act = mk(Ctrl::FActivation);
        act.type = fn.return_type;
        act.flag = fn.is_noexcept;   // a throw escaping a noexcept fn terminates
        act.callee = &fn;            // carried for noexcept-violation diagnostics
        act.node = is_entry ? nullptr : g_step_node;  // #980 — call-site, for a backtrace
        push(act);
        push(xs(fn.body.get()));
        // #2116 — CPPLET_HEAP_STATS: a trajectory line each time this
        // Machine's activation or control stack doubles past 4096 /
        // 65536 entries (a runaway recursion never touches the heap).
        if (heap_stats_enabled()
            && (envs_.size() >= stat_envs_next_
                || ctrl_.size() >= stat_ctrl_next_)) {
            while (stat_envs_next_ <= envs_.size()) stat_envs_next_ *= 2;
            while (stat_ctrl_next_ <= ctrl_.size()) stat_ctrl_next_ *= 2;
            heap_stat_trajectory(*shared_, machine_stat(), "depth");
            heap_stat_frames();
        }
    }
    // #2116 — with a `depth` trajectory line: the innermost activations
    // (callee names, innermost first) and the five functions holding
    // the most activations on this Machine's stack — a runaway
    // recursion names its own cycle here.
    void heap_stat_frames() const {
        std::string inner;
        std::unordered_map<const Function*, std::uint64_t> by_fn;
        int shown = 0;
        for (auto it = ctrl_.rbegin(); it != ctrl_.rend(); ++it) {
            if (it->tag != Ctrl::FActivation || !it->callee) continue;
            ++by_fn[it->callee];
            if (shown < 12) {
                if (shown) inner += " <- ";
                if (it->callee->owning_class) {
                    inner += std::string(it->callee->owning_class->name);
                    inner += "::";
                }
                inner += std::string(it->callee->name);
                ++shown;
            }
        }
        std::fprintf(stderr, "[heap-stat]   frames %s\n", inner.c_str());
        std::vector<std::pair<const Function*, std::uint64_t>> rows(
            by_fn.begin(), by_fn.end());
        std::sort(rows.begin(), rows.end(),
                  [](const std::pair<const Function*, std::uint64_t>& a,
                     const std::pair<const Function*, std::uint64_t>& b) {
            return a.second > b.second;
        });
        if (rows.size() > 5) rows.resize(5);
        for (const auto& r : rows)
            std::fprintf(stderr, "[heap-stat]   activations %10llu  %s%s%.*s\n",
                (unsigned long long)r.second,
                r.first->owning_class
                    ? std::string(r.first->owning_class->name).c_str() : "",
                r.first->owning_class ? "::" : "",
                (int)r.first->name.size(), r.first->name.data());
    }

    // --- args helpers for direct calls ---
    static std::size_t arg_count(const IrNode& call) {
        std::size_t n = 0;
        const std::size_t start = (call.callee == nullptr) ? 1 : 0;
        for (std::size_t i = start; i < call.children.size(); ++i)
            if (call.children[i]) ++n;
        return n;
    }
    static const IrNode* arg_node(const IrNode& call, std::size_t k) {
        const std::size_t start = (call.callee == nullptr) ? 1 : 0;
        std::size_t seen = 0;
        for (std::size_t i = start; i < call.children.size(); ++i) {
            if (!call.children[i]) continue;
            if (seen == k) return call.children[i].get();
            ++seen;
        }
        return nullptr;
    }

    // The cleanup statement's primary VarRef target (the destroyed
    // local), found by descending the first-child chain.
    static Variable* cleanup_target(const IrNode* c) {
        const IrNode* cur = c;
        while (cur && cur->kind != IrKind::VarRef && !cur->children.empty())
            cur = cur->children[0].get();
        if (cur && cur->kind == IrKind::VarRef) return cur->var_ref;
        return nullptr;
    }
    // Is the cleanup statement's primary VarRef target live in the current
    // env? (A `return`/goto past a never-run VarDecl leaves it unbound.)
    bool cleanup_live(const IrNode* c) {
        Variable* v = cleanup_target(c);
        if (v) return envs_.back().vars.find(v) != envs_.back().vars.end();
        return true;
    }
    // `skip` (#460): the NRVO-returned local — its dtor is elided on
    // the Return unwind path because its value IS the return value.
    bool scope_has_live_cleanup(const IrNode* block,
                                const Variable* skip = nullptr) {
        for (const auto& c : block->cleanup)
            if (c && cleanup_live(c.get())
                && (!skip || cleanup_target(c.get()) != skip)) return true;
        return false;
    }
    // Push the block's cleanup dtor-statements so they run in destruction
    // order (the list is already in order; reverse-push for LIFO).
    void push_scope_cleanup(const IrNode* block,
                            const Variable* skip = nullptr) {
        if (block->cleanup.empty()) return;
        // Bindings are never erased by KVarBind, and `cleanup_live` tests
        // only presence — so a frame that is evaluated MORE than once (a
        // loop condition's #652 wrapper, a loop-body block) would see last
        // round's temp still "live" even on a round that short-circuited
        // past its Construct, and destroy it a second time. After the
        // dtors run, drop the temp bindings; named locals keep the old
        // presence semantics (intra-block goto resumes without cleanup,
        // so their bindings are never dropped mid-scope).
        bool any_temp = false;
        for (const auto& c : block->cleanup) {
            Variable* v = cleanup_target(c.get());
            if (v && v->is_temp) { any_temp = true; break; }
        }
        if (any_temp) {
            Ctrl ub = mk(Ctrl::KUnbindTemps);
            ub.node = block;
            push(std::move(ub));   // deepest — runs after every dtor
        }
        for (auto it = block->cleanup.rbegin(); it != block->cleanup.rend(); ++it)
            if (*it && cleanup_live(it->get())
                && (!skip || cleanup_target(it->get()) != skip)) push(xs(it->get()));
    }

    // --- Construct (class/array prvalue) ---
    static std::size_t construct_arg_count(const IrNode& n) {
        return ir::result_lend::construct_arg_count(n);
    }
    static const IrNode* construct_arg(const IrNode& n, std::size_t k) {
        return ir::result_lend::construct_arg(n, k);
    }
    // Once all child rvalues are collected, either run the ctor (ctor-init)
    // or assemble the aggregate ValueList directly.
    // #1050 B5 — the cell a `Construct` builds into is the VARIABLE's own,
    // wherever that variable lives: a `static` / `thread_local` declared
    // object initialised by its copy/move constructor (`static V s = a;`)
    // is `VarDecl s (Construct ctor var_ref = s (&a))` now, and a fresh
    // local cell under a static's name would be constructed and thrown
    // away while the static slot got a bitwise copy of it.
    // #2097 / #2264 — guaranteed elision ([dcl.init]/17.6.1) makes a
    // placement new's prvalue initializer the object AT `p`: its
    // constructor runs with `this` = the storage, so a pointer it publishes
    // (`gp = &w`) names the placed object, and — [basic.life]/8 — so does
    // every pointer into the object that lived there before. Both hold
    // only if the prvalue is built in the storage's OWN cells. The lowering
    // does that for `::new (p) T(T(args))` (it IS `::new (p) T(args)`, the
    // mode-4 `KNewPlace` route, lower_call.cpp). A by-value CALL
    // `::new (p) T(make(7))` builds its object in the callee's frame, as
    // the temp its `return T(x);` constructs (#1941's `Return::var_ref`),
    // so the placement LENDS that temp its storage (`KPlaceInit`):
    // `construct_slot` reshapes the storage in place and hands IT to the
    // constructor as `this` — the temp's frame slot is never created, so
    // the return relocation has nothing to move — and the store, seeing
    // the lend taken, leaves the storage as the constructor left it
    // (`KAssignStore`).
    static const IrNode* peel_ltor(const IrNode* c) {
        while (c && c->kind == IrKind::LValueToRValue
               && c->children.size() == 1 && c->children[0])
            c = c->children[0].get();
        return c;
    }
    static bool ctor_builds_into(const IrNode* c, const Variable* v,
                                 const Class* cls = nullptr) {
        if (c && c->kind == IrKind::ExprStmt && c->children.size() == 1)
            c = c->children[0].get();
        return c && c->kind == IrKind::Construct && c->callee
            && c->var_ref == v && (!cls || struct_class(c->type) == cls);
    }
    // A prvalue whose constructor ran in a temp (bare, or in the owning
    // `ExprBlock` the funnel wraps it in) — that constructor saw `this`.
    static bool ctor_built_temp(const IrNode& rhs) {
        const IrNode* c = peel_ltor(&rhs);
        if (!c) return false;
        if (c->kind == IrKind::Construct && c->callee) return true;
        if (c->kind == IrKind::ExprBlock && !c->children.empty()) {
            const IrNode* tail = peel_ltor(c->children.back().get());
            if (tail && tail->kind == IrKind::VarRef && tail->var_ref) {
                for (std::size_t k = 0; k + 1 < c->children.size(); ++k)
                    if (ctor_builds_into(c->children[k].get(), tail->var_ref))
                        return true;
            }
        }
        return false;
    }
    static const Class* struct_class(const TypePtr& t) {
        return (t && t->kind == TypeKind::Struct) ? t->class_def : nullptr;
    }
    // A by-value call, returning an object of class `cls`, whose callee's
    // body the interpreter runs.
    static const IrNode* by_value_call(const IrNode* c, const Class* cls) {
        c = peel_ltor(c);
        return (cls && c && c->kind == IrKind::Call && c->callee
                && c->callee->body && !c->callee->is_virtual
                && struct_class(c->type) == cls) ? c : nullptr;
    }
    // What every `return` of `fn` hands back without a copy: the temp
    // `return T(x);` builds (`Return::var_ref`, #1941) and/or the call
    // `return g(x);` forwards — whose own `elided_return` decides next
    // (`if (n == 0) return T(0); return f(n - 1);`). A named (NRVO) local
    // is not one: its slot is bound by a `VarDecl`, not a `Construct`, and
    // a loop can construct it more than once. Two different temps, two
    // different calls, or any return of another shape answer nothing.
    ElidedReturn elided_return(const Function& fn) {
        auto it = elided_return_.find(&fn);
        if (it != elided_return_.end()) return it->second;
        ElidedReturn er;
        const Class* cls = struct_class(fn.return_type);
        bool ok = fn.body != nullptr && cls != nullptr;
        std::vector<const IrNode*> todo;
        if (fn.body) todo.push_back(fn.body.get());
        while (ok && !todo.empty()) {
            const IrNode* n = todo.back();
            todo.pop_back();
            if (n->kind == IrKind::Return) {
                const Variable* v = n->var_ref;
                const IrNode* op = n->children.empty() ? nullptr
                                 : n->children[0].get();
                const IrNode* fwd = nullptr;
                if (op && v && v->is_temp && !v->is_static
                    && !v->is_thread_local
                    && ctor_builds_into(peel_ltor(op), v, cls)) {
                    ok = !er.var || er.var == v;
                    er.var = v;
                } else if (op && !v && (fwd = by_value_call(op, cls))) {
                    ok = !er.fwd || er.fwd == fwd;
                    er.fwd = fwd;
                } else {
                    ok = false;
                }
            }
            for (const auto& ch : n->children)
                if (ch) todo.push_back(ch.get());
        }
        if (!ok) er = ElidedReturn{};
        elided_return_[&fn] = er;
        return er;
    }
    // Does the placement's initializer — an object of class `cls` — name
    // a temp to lend the storage to? Fills `l`.
    bool placement_lend_target(const IrNode& rhs, const Class* cls,
                               PlaceLend& l) {
        if (const IrNode* c = by_value_call(&rhs, cls)) {
            const ElidedReturn er = elided_return(*c->callee);
            if (er.var || er.fwd) {
                l.call = c;
                l.call_depth = envs_.size();
                return true;
            }
        }
        return false;
    }
    // Could a pointer from OUTSIDE name the source object's cells? Only
    // an elided prvalue's — its constructor saw `this`. A named source
    // (`Tri(t2)`) reaches the store as a copy and an aggregate prvalue
    // is assembled from values, so neither can be named.
    static bool placement_source_escapes(const IrNode& rhs) {
        const IrNode* c = peel_ltor(&rhs);
        if (!c) return false;
        if (c->kind == IrKind::Ternary && c->children.size() >= 3)
            return (c->children[1] && placement_source_escapes(*c->children[1]))
                || (c->children[2] && placement_source_escapes(*c->children[2]));
        if ((c->kind == IrKind::Call || c->kind == IrKind::VirtualCall)
            && c->type && c->type->kind == TypeKind::Struct)
            return true;
        return ctor_built_temp(rhs);
    }
    // Is the lend's placement store still pending? Its `KAssignLhs` sits
    // at ctrl_[mark-1] for as long as the initializer runs; an exception
    // that unwound past it leaves the entry dead, even after the stack
    // grows back over that index (the serial tells the Ctrls apart).
    bool lend_live(const PlaceLend& l) const {
        return l.mark >= 1 && l.mark <= ctrl_.size()
            && ctrl_[l.mark - 1].tag == Ctrl::KAssignLhs
            && ctrl_[l.mark - 1].base_idx == l.serial;
    }
    // The lent call's activation begins (its frame is the next one): the
    // lend moves on to the temp its callee returns, or to the call that
    // callee forwards.
    // #2300 T7c-2c — the ONE slot every `return` of `fn` hands back as its
    // return object (`Return::var_ref`: an NRVO local, an elided prvalue's
    // temp, the slot a copy / move constructor built), of exactly the
    // function's return type; null when the returns name different slots
    // or some return names none. That slot IS the result object, so a
    // caller that lends its destination gets it built there.
    const Variable* return_slot(const Function& fn) {
        auto it = return_slot_.find(&fn);
        if (it != return_slot_.end()) return it->second;
        const Variable* v = nullptr;
        bool ok = fn.body != nullptr && fn.return_type
                  && fn.return_type->kind == TypeKind::Struct;
        std::vector<const IrNode*> todo;
        if (ok) todo.push_back(fn.body.get());
        while (ok && !todo.empty()) {
            const IrNode* n = todo.back();
            todo.pop_back();
            if (n->kind == IrKind::Return) {
                const Variable* r = n->var_ref;
                if (!r || r->is_static || r->is_thread_local
                    || r->type != fn.return_type || (v && v != r))
                    ok = false;
                else
                    v = r;
            }
            for (const auto& ch : n->children)
                if (ch) todo.push_back(ch.get());
        }
        if (!ok) v = nullptr;
        return_slot_[&fn] = v;
        return v;
    }
    // #2300 T7c-2c — a constructing store of an object of class type `dt`
    // into bytes at `dst` is about to evaluate its initializer `e`: every
    // PRODUCER of the result object `e` may yield — an elided prvalue's
    // slot (the funnel's relocating read, a `Construct` into a temp), a
    // by-value call (its return object) — is built AT `dst` instead of in
    // a slot of its own and then relocated. Both arms of a conditional are
    // producers (one runs). Anything else (a copy of a named object, an
    // aggregate assembled from values) is not, and keeps the store.
    // `owned`: a slot a `Construct` builds that IS the result object
    // (the Return's stamped slot, whose cleanup the return skips) — any
    // other constructed temp is a registered one the full-expression
    // destroys after copying it, never a result object.
    void collect_lends(const IrNode* e, GuestAddr dst, TypePtr dt,
                       const Variable* owned = nullptr) {
        while (e) {
            if (e->kind == IrKind::LValueToRValue && e->children.size() == 1) {
                const IrNode* c = e->children[0].get();
                // #2420 — `owned` also names the fresh slot a return
                // copy/move-constructs its operand into (`ExprBlock{
                // Construct slot(..); read(slot) }`): built at `dst`.
                if (c && c->kind == IrKind::VarRef && c->var_ref
                    && (c->var_ref->relocated_by_read
                        || (owned && c->var_ref == owned && !envs_.empty()
                            && !envs_.back().vars.count(owned)))) {   // not built yet
                    lend_slot(c->var_ref, dst, dt);
                    return;
                }
                if (c && (c->kind == IrKind::Call || c->kind == IrKind::VirtualCall)) {
                    e = c;
                    continue;
                }
                return;
            }
            if ((e->kind == IrKind::ExprBlock || e->kind == IrKind::Block)
                && !e->children.empty()) {
                e = e->children.back().get();
                continue;
            }
            // The converting-constructor route's `ExprBlock{ VarDecl slot;
            // slot.T(args); slot }` yields its slot as a glvalue: when that
            // slot is the return object, it is built at `dst`.
            if (e->kind == IrKind::VarRef && owned && e->var_ref == owned
                && !envs_.empty() && !envs_.back().vars.count(owned)) {
                lend_slot(owned, dst, dt);
                return;
            }
            if (e->kind == IrKind::Ternary && e->children.size() >= 3) {
                collect_lends(e->children[1].get(), dst, dt, owned);
                e = e->children[2].get();
                continue;
            }
            if ((e->kind == IrKind::Call || e->kind == IrKind::VirtualCall)
                && e->type == dt) {
                result_lends_.push_back(ResultLend{e, envs_.size(), dst});
                return;
            }
            if (e->kind == IrKind::Construct && e->callee && e->var_ref
                && (e->var_ref->relocated_by_read || e->var_ref == owned))
                lend_slot(e->var_ref, dst, dt);
            // #2300 T7c-2c review r1 F2 — an AGGREGATE prvalue's elements
            // are initialised directly ([dcl.init.aggr]/4.2): an element
            // whose initializer is itself a prvalue of the element's class
            // has its result object AT the element ([dcl.init]/17.6.1), so
            // each element producer is lent its own address.
            if (e->kind == IrKind::Construct && !e->callee && e->type == dt)
                collect_aggregate_lends(*e, dst, dt);
            return;
        }
    }
    // The element slots `assemble_construct` fills from an aggregate
    // `Construct`'s children, in child order (the same mapping: the
    // #667 positional list of bases then own members, or the own members
    // alone; a union is one element) — `-1` for a child no slot takes.
    static std::vector<int> aggregate_child_slots(const IrNode& n) {
        return ir::result_lend::aggregate_child_slots(n);
    }
    // The destination `collect_aggregate_lends` lent the aggregate
    // `Construct` `n` evaluating now, if any.
    const GuestAddr* aggregate_lend_of(const IrNode& n) const {
        for (auto it = result_lends_.rbegin(); it != result_lends_.rend(); ++it)
            if (it->call == &n && it->depth == envs_.size()) return &it->dst;
        return nullptr;
    }
    void collect_aggregate_lends(const IrNode& agg, GuestAddr dst, TypePtr dt) {
        if (!byte_repr(dt)) return;
        // Recorded for the members the list leaves to their default
        // member initializers (`assemble_construct`, `aggregate_lend_of`).
        // (#2300 T7d-4 review r1 B1: an array's too — its elements left
        // to a default initialisation naming `this`, `assemble_construct`.)
        result_lends_.push_back(ResultLend{&agg, envs_.size(), dst});
        const std::vector<int> slots = aggregate_child_slots(agg);
        for (std::size_t k = 0; k < slots.size(); ++k) {
            if (slots[k] < 0) continue;
            const IrNode* ch = construct_arg(agg, k);
            TypePtr ft = nullptr;
            std::int64_t off = 0;
            if (dt->kind == TypeKind::Array) {
                ft = dt->array.elem;
                off = type_byte_size(module_->target, ft) * slots[k];
            } else {
                const Class* c = agg.class_ref;
                const std::size_t i = static_cast<std::size_t>(slots[k]);
                if (!c || i >= c->fields.size() || c->fields[i].bit_width >= 0) continue;
                ft = c->fields[i].type;
                off = field_byte_offset(module_->target, c, i);
            }
            if (!ft || (ft->kind != TypeKind::Struct && ft->kind != TypeKind::Array)
                || off < 0)
                continue;
            GuestAddr fd = dst;
            fd.addr += static_cast<std::uint64_t>(off);
            collect_lends(ch, fd, ft);
        }
    }
    // Does `e` have a producer `collect_lends` would lend to?
    static bool has_producer(const IrNode* e, TypePtr dt) {
        return ir::result_lend::has_producer(e, dt);
    }
    // A place expression whose evaluation has no side effect (no call, no
    // store, no allocation): evaluating it before the initializer is
    // unobservable.
    static bool pure_place(const IrNode& n) {
        return ir::result_lend::pure_place(n);
    }
    // The slot `v` of this activation is the result object at `dst`.
    void lend_slot(const Variable* v, GuestAddr dst, TypePtr dt) {
        if (!v || v->type != dt || v->is_static || v->is_thread_local
            || v->frame_offset < 0 || envs_.empty())   // any record this activation reaches (`frame_place`)
            return;
        auto& pl = envs_.back().placed;
        for (auto& p : pl)
            if (p.first == v) { p.second = dst; return; }
        pl.emplace_back(v, dst);
    }
    // A variable's initializer `init` is about to run: if the variable is
    // a class object in bytes, its producers build in it.
    void lend_result_of(const Variable* v, const IrNode* init) {
        if (!v || !init || !v->type || v->type->kind != TypeKind::Struct) return;
        Place bp;
        if (!var_bytes(v, bp) || bp.bit_width) return;
        collect_lends(init, bp.gaddr(), v->type);
    }
    // The call `call` is about to enter its callee: the result address
    // lent to it, if any, goes with it.
    void arm_result_lend(const IrNode& call) {
        for (auto it = result_lends_.rbegin(); it != result_lends_.rend(); ++it) {
            if (it->call == &call && it->depth == envs_.size()) {
                pending_result_dst_ = it->dst;
                it->call = nullptr;   // consumed (kept: the marks count)
                return;
            }
        }
    }
    // The store whose lend mark is `mark` is done: the lends its
    // initializer registered and did not consume go.
    void drop_result_lends(std::uint32_t mark) {
        if (mark != 0xffffffffu && result_lends_.size() > mark)
            result_lends_.resize(mark);
    }
    std::uint32_t lend_mark() const {
        return static_cast<std::uint32_t>(result_lends_.size());
    }
    void arm_call_lend(const IrNode& call) {
        for (auto it = lends_.rbegin(); it != lends_.rend(); ++it) {
            if (it->call != &call || it->call_depth != envs_.size()
                || it->taken || !lend_live(*it))
                continue;
            // The callee frame builds the object as `er.var`, or forwards
            // the lend on through `er.fwd` (either, per return).
            const ElidedReturn er = elided_return(*call.callee);
            it->call = er.fwd;
            it->call_depth = envs_.size() + 1;
            it->var = er.var;
            it->depth = envs_.size() + 1;
            return;
        }
    }
    PlaceLend* take_lend(const Variable* var) {
        for (auto it = lends_.rbegin(); it != lends_.rend(); ++it) {
            if (it->var == var && !it->taken && it->depth == envs_.size()
                && lend_live(*it))
                return &*it;
        }
        return nullptr;
    }
    // `*lent` — the object is built in a placement's storage, not in the
    // frame (`KConstructFinish` reads it back from there).
    Value* construct_slot(const IrNode& n, bool* lent = nullptr) {
        if (n.var_ref->is_thread_local) {
            return thread_local_slot(n.var_ref, n.callee->body != nullptr);
        }
        if (n.var_ref->is_static) {
            return static_slot(n.var_ref, n.callee->body != nullptr);
        }
        Value fresh = default_value(n.type, n.callee->body != nullptr);  // #704
        if (PlaceLend* l = lends_.empty() ? nullptr : take_lend(n.var_ref)) {
            // #2097 — the temp IS the placed object: reshape the storage
            // in place (a pointer into the object that lived there keeps
            // naming its cell) and construct there, `this` = the storage.
            construct_in_place(*l->dst, std::move(fresh),
                               shared_->placement_park);
            l->taken = true;
            if (lent) *lent = true;
            return l->dst;
        }
        Value& slot = envs_.back().vars[n.var_ref];
        slot = std::move(fresh);
        return &slot;
    }
    // #1050 B5 — does this initializer build the object IN the declared
    // variable itself? A `Construct` / `Materialize` whose `var_ref` is
    // the variable (the funnel's copy / move / retargeted-prvalue form,
    // #662's elision included) or an `ExprBlock` that declares the
    // variable and yields it (the aggregate / converting-ctor routes).
    // Such a `VarDecl` must NOT re-bind the variable from the value the
    // initializer yields: that value is a COPY of the just-built object,
    // and a class that points into its own storage (`std::variant`'s
    // `__active_`, `optional`'s engaged slot) is left pointing at the
    // cell the copy replaced — the parser rung's `bad_variant_access`.
    // #1941 — the return unwind's relocation, run by `FActivation`
    // while the returning frame is still live and its cleanups are done:
    // the Return's stamped slot (`Return::var_ref` — an NRVO local, an
    // elided prvalue's slot, or the slot the copy/move constructor
    // built; its own cleanup is skipped by the same stamp) holds the
    // return object itself, and `rv` holds the IMAGE the operand's read
    // made of it before the cleanups ran. Hand the caller the object
    // instead — MOVED: a `ValueList` move keeps its element cells, which
    // is where every pointer a class keeps into its own storage points
    // (`self = &buf`, std::variant's `__active_`); every hop from here
    // to the caller's slot moves too. Only a class value in a frame slot
    // of THIS activation qualifies; anything else keeps the image.
    // #2300 T7c-2c — the byte form of the #1941 relocation: the return
    // object is the stamped slot, read NOW (after the unwind's cleanups,
    // which a later local's destructor may have written it in). When the
    // slot was built at the caller's lent destination (`Env::placed`), the
    // image is the object where it already lives. Either way the image
    // names the object it was read from (`ObjectImage::built_at`): its
    // consumer must be that object (`check_in_place`, review r1 F2).
    bool reread_return_object(const Variable& var, Value& rv) {
        if (!var.type || var.type->kind != TypeKind::Struct) return false;
        if (!get_image_if(&rv.payload) || rv.type != var.type) return false;
        Place bp;
        if (!var_bytes(&var, bp) || bp.bit_width) return false;
        Value v = load_object(var.type, bp.gaddr());
        ObjectImage* img = get_image_if(&v.payload);
        if (img) img->built_at = bp.gaddr().addr;
        rv = std::move(v);
        return true;
    }
    void relocate_return_object(const Variable& var, Value& rv) {
        if (var.is_static || var.is_thread_local) return;
        if (!holds_list(rv.payload)) return;
        auto& vars = envs_.back().vars;
        auto it = vars.find(&var);
        if (it == vars.end()) return;
        if (!holds_list(it->second.payload)) return;
        TypePtr t = rv.type;
        rv = std::move(it->second);
        it->second.payload = ValueList{};
        if (t) rv.type = t;
    }
    static const Variable* in_place_init_var(const IrNode& init) {
        const IrNode* c = &init;
        while (c && c->kind == IrKind::LValueToRValue && c->children.size() == 1
               && c->children[0]) {
            c = c->children[0].get();
        }
        if (!c) return nullptr;
        if ((c->kind == IrKind::Construct && c->callee) || c->kind == IrKind::Materialize) {
            return c->var_ref;
        }
        // A prvalue conditional whose arms `elide_prvalue_into` retargeted
        // at the variable: in place when EVERY arm is.
        if (c->kind == IrKind::Ternary && c->children.size() >= 3) {
            const Variable* a = c->children[1] ? in_place_init_var(*c->children[1]) : nullptr;
            const Variable* b = c->children[2] ? in_place_init_var(*c->children[2]) : nullptr;
            return (a && a == b) ? a : nullptr;
        }
        if ((c->kind == IrKind::ExprBlock || c->kind == IrKind::Block)
            && !c->children.empty() && c->children.back()) {
            const IrNode* tail = c->children.back().get();
            while (tail && tail->kind == IrKind::LValueToRValue
                   && tail->children.size() == 1 && tail->children[0]) {
                tail = tail->children[0].get();
            }
            if (tail && tail->kind == IrKind::VarRef && tail->var_ref) {
                for (const auto& s : c->children) {
                    if (s && s->kind == IrKind::VarDecl && s->var_ref == tail->var_ref) {
                        return tail->var_ref;
                    }
                }
            }
        }
        return nullptr;
    }
    void construct_enter(const IrNode& n, std::vector<Value>& childVals) {
        // #1184 — ONE predicate with the lowerer's stamping side
        // (`note_ctor_built_temps`), so a guarded slot is always armed.
        if (construct_calls_ctor(n)) {
            if (Place bp; var_bytes(n.var_ref, bp)) {
                note_byte_live(n.var_ref);   // #2300 T7c-2c
                // #2300 T7c — the temp is a byte object (of its frame, or
                // of its static / thread-local block): default-initialised
                // in place, its constructor run on its address.
                // A prvalue `T()` / `T{}` is VALUE-initialisation: with a
                // default constructor that is not user-provided the
                // object is zeroed first ([dcl.init]/9).
                const Function* cf = n.callee;
                const bool zero_first =
                    childVals.empty() && cf
                    && (cf->implicitly_declared
                        || detail::callable_select::is_explicitly_defaulted(cf)
                        || (cf->ast_back && cf->owning_class
                            && cf->ast_back == cf->owning_class->ast_back));
                default_init_bytes(bp.gaddr(), bp.btype(),
                                   n.callee->body ? NsdmiMode::CtorOwned
                                                  : NsdmiMode::Eager,
                                   zero_first);
                std::vector<Value> args; args.reserve(1 + childVals.size());
                args.push_back(gptr_val(n.type, bp.gaddr()));
                for (auto& v : childVals) args.push_back(v);
                Ctrl fin = mk(Ctrl::KConstructFinish); fin.node = &n;
                push(std::move(fin));
                enter_function(*n.callee, args);
                return;
            }
            bool lent = false;
            Value* slot = construct_slot(n, &lent);
            std::vector<Value> args; args.reserve(1 + childVals.size());
            Value this_v; this_v.type = n.type; this_v.payload = slot;
            args.push_back(std::move(this_v));
            for (auto& v : childVals) args.push_back(v);
            Ctrl fin = mk(Ctrl::KConstructFinish); fin.node = &n;
            if (lent) fin.place.slot = slot;   // #2097 — a placement's storage
            push(std::move(fin));
            enter_function(*n.callee, args);
            return;
        }
        reg_ = assemble_construct(n, childVals);
    }
    Value assemble_construct(const IrNode& n, std::vector<Value>& childVals) {
        Value v; v.type = n.type;
        Class* cls = n.class_ref;
        // #2300 T7d-4 review r1 B2 (Q9 a) — an aggregate (or an array of
        // them) of a class with no valid byte layout is refused here, where
        // the object is created, like every other creation of one.
        refuse_if_no_layout(n.type);
        if (!cls) {
            // Array brace-init.
            if (n.type && n.type->kind == TypeKind::Array) {
                ValueList elems;
                const std::size_t extent =
                    static_cast<std::size_t>(n.type->array.size);
                elems.reserve(extent);
                // #2300 T7d-4 review r1 B1 — elements left to a default
                // initialisation that names `this` are initialised in the
                // array's bytes: its lent destination, or a temporary.
                TypePtr et = n.type->array.elem;
                if (childVals.size() < extent && byte_repr(n.type)
                    && ir::result_lend::default_init_names_this(et)) {
                    const FailFn& fail = boom_fail();
                    const GuestAddr* lent = aggregate_lend_of(n);
                    const GuestAddr at = lent ? *lent
                        : gmem().allocate(
                              static_cast<std::uint64_t>(type_byte_size(module_->target, n.type)),
                              static_cast<std::uint64_t>(type_byte_align(module_->target, n.type)),
                              mem::BlockKind::Heap, n.type);
                    const std::uint64_t es =
                        static_cast<std::uint64_t>(type_byte_size(module_->target, et));
                    for (std::size_t i = 0; i < extent; ++i) {
                        GuestAddr e = at;
                        e.addr += es * i;
                        if (i < childVals.size()) store_object(et, e, childVals[i]);
                        else default_init_bytes(e, et, NsdmiMode::Eager, /*value_init=*/true);
                    }
                    Value out = load_object(n.type, at);
                    // (An array loads as its elements' images: each was
                    // built where it lies.)
                    if (ValueList* l = get_list_if(&out.payload); lent && l)
                        for (std::size_t i = 0; i < l->size(); ++i)
                            if (ObjectImage* img = get_image_if(&(*l)[i].payload))
                                img->built_at = at.addr + es * i;
                    if (!lent) gmem().release(at);
                    return out;
                }
                for (std::size_t i = 0; i < extent; ++i) {
                    if (i < childVals.size())
                        elems.push_back(std::move(childVals[i]));  // w61
                    else elems.push_back(default_value(et));
                }
                v.payload = std::move(elems); return v;
            }
            boom("Construct missing class_ref");
        }
        // #667 — `construct_covers_bases` says the children fill the
        // positional ELEMENT list of an aggregate: its direct base
        // subobjects in declaration order first, then its own members
        // ([dcl.init.aggr]/2). Map them to their slots up front; every
        // slot left unsupplied falls through to the same defaulting
        // the own-members-only shape uses.
        // w61 — the children are this construct's to consume: each is
        // MOVED into its field (see KLToR's relocating read).
        std::vector<Value*> by_slot;
        if (n.construct_covers_bases) {
            by_slot.assign(cls->fields.size(), nullptr);
            std::vector<std::size_t> order;
            order.reserve(cls->fields.size());
            // Same base/own test the lowerer used when it filled the
            // children — a slot with no `field_origin` entry counts as
            // own on both sides.
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size()
                    && cls->field_origin[i] != cls) order.push_back(i);
            }
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size()
                    && cls->field_origin[i] != cls) continue;
                // A union is ONE element however many members share
                // its storage — the lowerer left the shadow slots
                // out of the child list, so skip them here too or
                // every element after the union lands one slot off
                // (#675).
                if (cls->is_union_shadow_slot(i)) continue;
                order.push_back(i);
            }
            for (std::size_t k = 0;
                 k < childVals.size() && k < order.size(); ++k) {
                by_slot[order[k]] = &childVals[k];
            }
        }
        // Aggregate brace-init: own fields from children, base subobjects
        // default, field-init fallback for missing trailing own fields.
        // #680 — the list is built INSIDE `v` so a trailing member's
        // default initializer that names an EARLIER member reads the
        // value this very aggregate-init supplied for it.
        v.payload = ValueList{};
        ValueList& fields = *get_list_if(&v.payload);
        fields.reserve(cls->fields.size());
        // #2300 T7d-4 — the object a default member initializer's `this`
        // names ([class.base.init]/9 via [dcl.init.aggr]/5: it reads the
        // members initialised before it) is in BYTES: the aggregate's lent
        // destination, or else a temporary heap object the aggregate is
        // built in and read back from. Set up at the first initializer
        // that needs `this`; from then on every member is stored there as
        // it is initialised, and the result is that object's image. (It
        // used to be `&v`, a pointer to this register list — a host cell
        // that a `this` stored into bytes turned into a cell proxy.)
        GuestAddr self_at;
        bool self_bytes = false, self_temp = false;
        const GuestAddr* self_lent = nullptr;
        const FailFn& afail = boom_fail();
        std::vector<bool> in_bytes(cls->fields.size(), false);   // review r1 B1
        auto spill_field = [&](std::size_t i) {
            if (!self_bytes || i >= fields.size()) return;
            const Field& fd = cls->fields[i];
            const std::int64_t fo = field_byte_offset(module_->target, cls, i);
            if (fo < 0) boom("internal: an aggregate member with no offset (#2300 T7d-4)");
            GuestAddr fa = self_at;
            fa.addr += static_cast<std::uint64_t>(fo);
            if (i < in_bytes.size() && in_bytes[i]) return;   // built there
            const Value& fv = fields[i];
            if (fv.is_indeterminate() && !get_image_if(&fv.payload)
                && !holds_list(fv.payload))
                return;   // a member left default-initialised: no bytes yet
            if (fd.bit_width >= 0) {
                const std::int64_t sh = field_bit_shift(module_->target, cls, i);
                gmem().store_bits(fd.type, fa, static_cast<unsigned>(sh < 0 ? 0 : sh),
                                  static_cast<unsigned>(fd.bit_width),
                                  narrow_arith(fv, fd.type), afail);
                return;
            }
            store_object(fd.type, fa, fv);
        };
        auto begin_self_bytes = [&]() {
            if (self_bytes || !byte_repr(n.type) || n.type->kind != TypeKind::Struct) return;
            self_lent = aggregate_lend_of(n);
            if (self_lent) {
                self_at = *self_lent;
            } else {
                self_at = gmem().allocate(
                    static_cast<std::uint64_t>(type_byte_size(module_->target, n.type)),
                    static_cast<std::uint64_t>(type_byte_align(module_->target, n.type)),
                    mem::BlockKind::Heap, n.type);
                self_temp = true;
            }
            self_bytes = true;
            for (std::size_t j = 0; j < fields.size(); ++j) spill_field(j);
        };
        // #2300 T7d-4 review r1 B1 — a member (or base subobject) left to
        // its DEFAULT initialisation whose class has a default member
        // initializer naming `this` (`default_init_names_this`) is
        // initialised in the aggregate's bytes, at its own offset — never
        // built as a register list with `this` bound to that list (a host
        // cell, #2300 T7d-4). Its slot in `fields` is then only a marker.
        auto default_in_bytes = [&](std::size_t i, bool as_base) {
            TypePtr ft = cls->fields[i].type;
            if (!ir::result_lend::default_init_names_this(ft)) return false;
            begin_self_bytes();
            const std::int64_t fo = field_byte_offset(module_->target, cls, i);
            if (!self_bytes || fo < 0 || cls->fields[i].bit_width >= 0) return false;
            GuestAddr fa = self_at;
            fa.addr += static_cast<std::uint64_t>(fo);
            // [dcl.init.aggr]/5.2: copy-initialised from `{}` — value-
            // initialisation (zero, then the default member initializers);
            // a base the list leaves out the same ([dcl.init.aggr]/5).
            if (as_base) {
                gmem().zero(ft, fa, afail);
                init_bytes_nsdmi(fa, ft, NsdmiMode::Eager, /*as_base=*/true);
            } else {
                default_init_bytes(fa, ft, NsdmiMode::Eager, /*value_init=*/true);
            }
            in_bytes[i] = true;
            Value mark; mark.type = ft;
            fields.push_back(std::move(mark));
            return true;
        };
        std::size_t own_pos = 0;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            spill_field(i == 0 ? static_cast<std::size_t>(-1) : i - 1);
            const bool is_own = (i < cls->field_origin.size())
                                && cls->field_origin[i] == cls;
            Value* supplied = by_slot.empty() ? nullptr : by_slot[i];
            // A member that shares a union's storage without owning
            // its representative slot never consumes an element and
            // is never read — a member access routes to the
            // representative. Its own default member initializer,
            // if any, belongs to the shared slot; the representative
            // arm below picks it up, exactly as `build_struct_fields`
            // does for a default-constructed object (#675).
            if (is_own && cls->is_union_shadow_slot(i)) {
                fields.push_back(default_value(cls->fields[i].type));
                continue;
            }
            if (is_own) {
                // The initializer of ANY member of this union group
                // initialises the shared slot ([class.union]/8 allows
                // at most one), so a representative with no
                // initializer of its own still looks for a sibling's.
                const IrNode* own_init =
                    (i < cls->field_init_ir.size() && cls->field_init_ir[i])
                        ? cls->field_init_ir[i].get() : nullptr;
                if (!own_init && i < cls->field_union_rep.size()
                    && cls->field_union_rep[i] == static_cast<int>(i)) {
                    for (std::size_t j = i + 1; j < cls->fields.size(); ++j) {
                        if (j >= cls->field_union_rep.size()
                            || cls->field_union_rep[j]
                                   != static_cast<int>(i)) continue;
                        if (j < cls->field_init_ir.size()
                            && cls->field_init_ir[j]) {
                            own_init = cls->field_init_ir[j].get();
                            break;
                        }
                    }
                }
                if (supplied) {
                    fields.push_back(std::move(*supplied));
                } else if (by_slot.empty() && own_pos < childVals.size()) {
                    fields.push_back(std::move(childVals[own_pos]));
                } else if (own_init) {
                    // #2300 T7c-2c review r1 F2 — an aggregate built at a
                    // lent destination (`collect_aggregate_lends`): the
                    // member's default initializer builds its result
                    // object at the member.
                    GuestAddr fat;
                    const GuestAddr* res_at = nullptr;
                    if (const GuestAddr* agg = aggregate_lend_of(n)) {
                        const std::int64_t fo = field_byte_offset(module_->target, cls, i);
                        if (fo >= 0 && cls->fields[i].bit_width < 0) {
                            fat = *agg;
                            fat.addr += static_cast<std::uint64_t>(fo);
                            res_at = &fat;
                        }
                    }
                    if (cls->field_init_this) begin_self_bytes();
                    Machine sub(*this, Nested{});
                    Value fv = sub.eval_standalone(
                        *own_init, cls->field_init_this,
                        cls->field_init_this && !self_bytes ? &v : nullptr,
                        self_bytes ? &self_at : nullptr,
                        res_at, cls->fields[i].type);
                    // A byte class's list is encoded whole by its store
                    // (below), which checks a producer's object lands
                    // where it was built. (No class is held as cells:
                    // `refuse_if_no_layout` above.)
                    fields.push_back(std::move(fv));
                } else if (!default_in_bytes(i, /*as_base=*/false)) {
                    fields.push_back(default_value(cls->fields[i].type));
                }
                ++own_pos;
            } else if (supplied) {
                fields.push_back(std::move(*supplied));
            } else if (!default_in_bytes(i, /*as_base=*/true)) {
                Class* base = (i < cls->field_origin.size())
                                  ? cls->field_origin[i] : nullptr;
                Value sv; sv.type = cls->fields[i].type;
                sv.payload = build_struct_fields(base, cls->fields[i].type);
                fields.push_back(std::move(sv));
            }
        }
        // #2300 T7d-4 — built in bytes: the object there is the value (a
        // default member initializer may have written an earlier member
        // through `this`). A lent destination IS the result object; a
        // temporary is read back and released.
        if (self_bytes) {
            spill_field(fields.size() - 1);
            const std::uint64_t sz =
                static_cast<std::uint64_t>(type_byte_size(module_->target, n.type));
            if (n.bool_value) gmem().zero_uninit(self_at, sz, afail);
            Value out = load_object(n.type, self_at);
            if (self_lent) get_image_if(&out.payload)->built_at = self_at.addr;
            if (self_temp) gmem().release(self_at);
            return out;
        }
        // (A byte class's list is encoded whole by the store that takes
        // it; no class is held as cells, `refuse_if_no_layout` above.)
        // `T()` of a class without a user-provided default constructor
        // (`bool_value`) is value-initialisation, i.e. ZERO-initialisation
        // ([dcl.init]/9 → /6): its padding is zero too, so the object is
        // an image with every byte initialised. (`T{}` is aggregate
        // initialisation: its padding stays indeterminate.)
        if (n.bool_value && byte_repr(n.type)) {
            const FailFn& fail = boom_fail();
            // #2300 T7d-2b review r1 B1 — an aggregate built at its lent
            // destination whose polymorphic parts were built there: the
            // zero-filled image IS that object (`vptr_parts_in_place`).
            const GuestAddr* agg = aggregate_lend_of(n);
            const bool in_place = agg && n.type->kind == TypeKind::Struct
                                  && carries_vptr(n.type->class_def)
                                  && vptr_parts_in_place(v, n.type, *agg);
            const std::uint64_t sz =
                static_cast<std::uint64_t>(type_byte_size(module_->target, n.type));
            mem::Block sb = gmem().scratch(sz);
            gmem().encode_cells(sb, 0, n.type, v, fail);
            gmem().null_member_ptrs(sb, 0, n.type, true, fail);   // #2300 T7c-2a
            gmem().zero_uninit_block(sb, 0, sz);
            Value out;
            out.type = n.type;
            out.payload = ImageBox(new ObjectImage());
            gmem().block_to_image(sb, 0, sz, *get_image_if(&out.payload));
            gmem().drop_scratch(sb);
            if (in_place) get_image_if(&out.payload)->built_at = agg->addr;
            return out;
        }
        return v;
    }

    // --- New / Delete (heap) ---
    // `inert_prefix` (#1047): the caller initialises the first N
    // elements WHOLESALE (the explicit per-element stores a braced
    // array-new emits), so their storage must not be initialised here
    // at all — `NsdmiMode::None` all the way down, the same reasoning
    // #787 gives for a slot an `NsdmiInit` is about to replace. Eager
    // NSDMI evaluation on such an element is a side effect the program
    // never asked for, and for an owning member it is a leak: the
    // value it built is overwritten without ever being destroyed.
    Value* alloc_block(TypePtr pointee, std::size_t count,
                       bool ctor_follows = false,
                       std::size_t inert_prefix = 0) {
        const std::size_t n = (count == 0 ? 1 : count);
        auto elem_init = [&](std::size_t i) {
            return i < inert_prefix
                       ? default_value_m(pointee, NsdmiMode::None)
                       : default_value(pointee, ctor_follows);
        };
        // Issue #451 — reuse a block a previous `delete` handed back.
        // #2048 — BEST FIT by size, not an exact match (an exact match
        // never recycled a growing vector's generations 1, 2, 4, …): the
        // smallest freed block whose size is >= n, within the waste
        // bound `heap_reuse_fits`. The block keeps its buffer and its
        // size — only cells [0, n) are re-initialised, the tail keeps the
        // previous allocation's whole values (their interiors are NOT
        // released: that is blocked on #2067) — so the base pointer
        // stays put and every cell a stale pointer can still reach is a
        // live host object (#451). The extent registered for
        // the #452 bounds check is the NEW n, not the block's size.
        auto fit = shared_->heap_free.lower_bound(n);
        if (fit != shared_->heap_free.end() && heap_reuse_fits(fit->first, n)) {
            std::size_t idx = fit->second.back();
            fit->second.pop_back();
            if (fit->second.empty()) shared_->heap_free.erase(fit);
            auto& blk = *shared_->heap[idx];
            for (std::size_t i = 0; i < n; ++i)
                blk[i] = elem_init(i);
            Value* base = blk.data();
            shared_->heap_index[base] = idx;
            shared_->block_extent[base] = n;   // #452 — re-register on reuse
            if (heap_stats_enabled()
                && shared_->note_alloc(idx, pointee, n, true))
                heap_stat_trajectory(*shared_, machine_stat(), "cells");
            return base;
        }
        auto block = std::make_unique<std::vector<Value>>();
        block->reserve(n);
        for (std::size_t i = 0; i < n; ++i)
            block->push_back(elem_init(i));
        Value* base = block->data();
        shared_->heap.push_back(std::move(block));
        shared_->heap_index[base] = shared_->heap.size() - 1;
        shared_->block_extent[base] = n;
        if (heap_stats_enabled()
            && shared_->note_alloc(shared_->heap.size() - 1, pointee, n,
                                   false))
            heap_stat_trajectory(*shared_, machine_stat(), "cells");
        return base;
    }
    // #2116 — this Machine's stacks for the CPPLET_HEAP_STATS trajectory
    // (`MachineStat`); walked only when a trajectory line is due.
    MachineStat machine_stat() const {
        MachineStat ms;
        ms.ctrl = ctrl_.size();
        HeapNested nn;
        for (const Ctrl& c : ctrl_) {
            ms.ctrl_vals += 1 + c.args.size();
            heap_count_nested(c.held, nn);
            for (const Value& v : c.args) heap_count_nested(v, nn);
        }
        ms.ctrl_vals += nn.cells;
        ms.envs = envs_.size();
        HeapNested en;
        for (const Env& e : envs_) {
            ms.env_vars += e.vars.size();
            ms.constructed += e.constructed.size();
            for (const auto& kv : e.vars) heap_count_nested(kv.second, en);
        }
        ms.env_nested = en.cells;
        for (const auto& eo : exception_objects_)
            if (eo) ++ms.exc_objects;
        return ms;
    }
    // Issue #451 — return a `delete`d block to the free list. `base`
    // that isn't a block base (a stack address, an interior pointer, a
    // double delete) is simply ignored, matching the previous
    // destructors-only behaviour.
    void free_block(Value* base) {
        auto it = shared_->heap_index.find(base);
        if (it == shared_->heap_index.end()) return;
        std::size_t idx = it->second;
        shared_->heap_index.erase(it);
        shared_->heap_array_count.erase(base);
        // #452 — erase-on-free: no pointer minted after this point may
        // claim the dead block's extent. Pointers already holding it
        // keep their provenance, which is harmless — the extent is
        // still the truth about the storage, and diagnosing the
        // use-after-free itself is CPPLET_HEAP_POISON's job (#451).
        shared_->block_extent.erase(base);
        auto& blk = shared_->heap[idx];
        if (!blk) return;
        // Debug aid (#451): CPPLET_HEAP_POISON=1 marks every freed
        // cell indeterminate, so a guest use-after-free READ traps
        // loudly in `read_through` (with a source location) instead
        // of silently serving stale data whose visibility depends
        // on the allocation pattern. `alloc_block`'s reuse path
        // re-assigns cells [0, n), which clears the flag there.
        //
        // #2048 — the freed cells' INTERIORS (a struct's fields, a
        // sub-array: the nested `ValueList` buffers) are deliberately
        // still kept until the block is reused. Releasing them here
        // (`ValueList().swap(inner)`, measured in the w96 report: the
        // heavy guest's retained nested cells 2.1M -> 0) turns a
        // pre-existing SILENT double delete into a trap: std/memory has
        // no converting move ctor, so `unique_ptr<Base> b = std::move(d)`
        // / `pipeline.add(std::move(rfp))` (parser.cpp) is a bitwise copy
        // under cpplet, both owners delete, and the second destructor
        // reads the freed object — today from the retained interior.
        // The parser rung and std/memory/make_unique_sink_converting_arg
        // trap with the release in place; it waits on that bug.
        static const bool poison =
            std::getenv("CPPLET_HEAP_POISON") != nullptr;
        if (poison) {
            for (auto& v : *blk) v.set_indeterminate(true);
        }
        shared_->heap_free[blk->size()].push_back(idx);
    }
    // #2048 — the waste bound of best-fit reuse: a freed block of `size`
    // cells (>= n) may serve a request of `n` only inside n's power-of-two
    // SIZE CLASS, `size <= bit_ceil(n)` — a request of 3 takes a freed 4,
    // a string's 12 cells a freed 16, but a power-of-two request takes
    // only its exact size. Measured (w96 report): UNBOUNDED best fit lets
    // one-cell `new Node`s eat a grown buffer's freed generations 2..2^16
    // and the next growth allocates them all again (2x the retained
    // cells); a plain `size <= 2n` bound cascades the same way one class
    // up (a request of 2 takes the freed 4, 4 takes 8, …, the largest is
    // allocated afresh). The class bound wastes < n cells per block and
    // never crosses a class, so an exact-size generation is never stolen.
    static bool heap_reuse_fits(std::size_t size, std::size_t n) {
        if (n > (static_cast<std::size_t>(-1) >> 1)) return size == n;
        std::size_t cls = 1;
        while (cls < n) cls <<= 1;
        return size <= cls;
    }
    // The one place the interpreter mints a data pointer into storage
    // it owns, and therefore (#452) the one place pointer provenance is
    // stamped: if `base` is EXACTLY the base cell of a registered block,
    // the pointer carries that block's extent from here on. Every other
    // `base` — a stack slot, a field, an interior cell — is left with
    // null provenance and is never bounds-checked.
    Value ptr_val(TypePtr t, Value* base) const {
        Value v; v.type = t; v.payload = base;
        auto it = shared_->block_extent.find(base);
        const bool has_prov = it != shared_->block_extent.end();
        // #645 — every `base` handed here is the FIRST cell of some
        // object (a fresh allocation, a `this` target, an array
        // element), so it anchors a byte offset of 0. Unlike
        // provenance this needs no block registration: the anchor only
        // has to identify the object, not its extent.
        v.set_ptr_meta(has_prov ? base : nullptr, has_prov ? it->second : 0,
                       base, 0);
        return v;
    }
    static std::string hex_u64(std::uint64_t v) {
        static const char* d = "0123456789abcdef";
        std::string s;
        do { s.insert(s.begin(), d[v & 15]); v >>= 4; } while (v != 0);
        return "0x" + s;
    }
    // ---- #2300 T7a — guest memory (docs/design/interp-byte-heap.md) ----
    //
    // During T7 an object is either BYTES in the virtual address space
    // (`GuestMemory`, reached through a `GuestAddr` pointer and a byte
    // `Place`) or a host cell (reached through a `Value*`). Which one is
    // decided by its type at ALLOCATION (`GuestMemory::byte_repr`, a
    // predicate that only widens) — T7a: heap allocations of scalars and
    // arrays of them, string literals, typeinfo names, the guest argv.
    // Every consumer of a place or a pointer asks which form it holds;
    // the helpers below are the shared answers.
    // (Named `gmem`, not `mem`: cpplet's own qualified lookup lets a
    // member function hide the namespace `mem::` in this class, #2352.)
    GuestMemory& gmem() {
        if (!shared_->memory)
            shared_->memory.reset(new GuestMemory(module_->target));
        return *shared_->memory;
    }
    bool byte_repr(TypePtr t) const {
        return GuestMemory::byte_repr(module_->target, t);
    }
    static Place byte_place(GuestAddr g, TypePtr t) {
        Place p;
        p.set_bytes(g, t);
        return p;
    }
    // An address computed by arithmetic, in the target's data pointer
    // width (an exposed pointer that belongs to no block is not checked,
    // but it still wraps as the target's pointer does).
    std::uint64_t wrap_addr(std::uint64_t a) const {
        return wide_wrap(Wide::from_u64(a),
                         tinfo().pointer_rep(::target::AddressSpace::Data).width_bits,
                         false).lo;
    }
    static Value gptr_val(TypePtr t, GuestAddr g) {
        Value v;
        v.type = t;
        v.payload = g;
        return v;
    }
    static bool is_gptr(const Value& v) {
        return std::holds_alternative<GuestAddr>(v.payload);
    }
    // What a pointer / reference TYPE points at (null for anything else).
    static TypePtr pointee_of(TypePtr t) {
        if (t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference)) {
            TypePtr p = t->pointee;
            if (p && p->kind == TypeKind::Reference) p = p->pointee;
            return p;
        }
        return nullptr;
    }
    // The canonical `Struct` type of a class. Every class the lowering
    // made has its type interned already, so this is a lookup; the arena
    // is the module's (the executor never adds a type of its own).
    TypePtr struct_type_of(Class* c) const {
        return const_cast<TypeArena&>(module_->types).struct_of(c);
    }
    // #2300 T7c (#2065) — the class a pointer / reference type names.
    static const Class* pointee_class_of(TypePtr t) {
        TypePtr p = pointee_of(t);
        return (p && p->kind == TypeKind::Struct && !t->member_of) ? p->class_def
                                                                   : nullptr;
    }
    // A BYTE pointer whose static class changes between a class and one of
    // its bases at a non-zero offset without the explicit adjustment the
    // lowering emits (base_adjust.cpp) would name the wrong bytes: trap at
    // the relabel instead (the safety net under that pass; a host-cell
    // pointer keeps the lazy remap).
    void check_relabel(const Value& v, TypePtr to) {
        if (!to || v.type == to || !is_gptr(v)) return;
        const Class* a = pointee_class_of(v.type);
        const Class* b = pointee_class_of(to);
        if (!a || !b || a == b) return;
        check_class_relabel(a, b);
    }
    void check_class_relabel(const Class* a, const Class* b) {
        std::int64_t off = 0;
        if ((base_subobject_offset(module_->target, a, b, off)
             || base_subobject_offset(module_->target, b, a, off))
            && off != 0)
            boom("internal: a pointer to " + std::string(a->name)
                 + " relabelled as a pointer to " + std::string(b->name)
                 + " without its base-offset adjustment (an unadjusted "
                   "derived <-> base conversion, #2065)");
        // #2300 T7d-3 — the virtual arm: a path through a virtual base
        // moves the address by an offset read at run time (`Convert` 6);
        // a relabel without that step is the complete layout's guess.
        if (virtual_base_conversion(a, b) || virtual_base_conversion(b, a))
            boom("internal: a pointer to " + std::string(a->name)
                 + " relabelled as a pointer to " + std::string(b->name)
                 + " without its virtual-base step (an unadjusted conversion "
                   "through a virtual base, #2300 T7d-3)");
    }
    // A class object at a byte address: the host cell placed there (T7a
    // overlay — a class is not bytes until T7c). An address with none
    // gets inert storage of the class: the implicit-lifetime object
    // [intro.object]/10 lets an access through a cast pointer name.
    // #2300 T7d-1 review r5 — `inner`, when asked: the offset of `g` in
    // the returned cell's object. A `t` object at `g` that is a BASE
    // subobject of the class object whose storage contains `g` (a placed
    // `D`'s `B2` at `new (buf) D` + 16) is that object's cell at that
    // offset — installing a fresh `t` overlay there would end the
    // complete object ([basic.life]/1.5 is storage REUSE, not a view).
    Value* overlay_cell(GuestAddr g, TypePtr t, std::int64_t* inner = nullptr) {
        const FailFn& fail = boom_fail();
        if (inner) *inner = 0;
        if (Value* c = gmem().overlay_find(g, fail)) return c;
        std::uint64_t in = 0;
        if (Value* c = gmem().overlay_containing(g, in)) {
            const Class* oc = c->type && c->type->kind == TypeKind::Struct
                                  ? c->type->class_def : nullptr;
            const Class* tc = t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
            if (oc && tc) {
                std::vector<SubobjectAt> cands;
                std::vector<std::int64_t> path;
                bool ok = true;
                collect_subobjects(oc, 0, oc, tc, path, cands, ok);
                for (const SubobjectAt& sa : cands)
                    if (ok && sa.off == static_cast<std::int64_t>(in)) {
                        if (inner) *inner = static_cast<std::int64_t>(in);
                        return c;
                    }
            }
            // #2300 T7d-1 review r6 — inside a placed object, no `t`
            // subobject at this offset: the pointer does not point to a
            // `t` ([basic.lval]/11, [expr.static.cast]/11 — a `void*` or
            // reinterpret_cast round trip to the wrong base). Installing
            // a `t` there would end the object it is inside (or, once that
            // one's destructor ran, invent a polymorphic object no
            // constructor made, #2453): it traps.
            boom("access through a `" + render_type_or_unknown(t)
                     + "` pointer to byte offset " + std::to_string(in)
                     + " inside a `" + render_type_or_unknown(c->type)
                     + "` object placed in byte storage, which has no `"
                     + render_type_or_unknown(t)
                     + "` subobject there: the pointer does not point to a `"
                     + render_type_or_unknown(t) + "` (undefined behaviour)");
        }
        if (!t || t->kind == TypeKind::Void || t->kind == TypeKind::Function)
            boom("access through a byte address with no object type");
        return gmem().overlay_install(g, t, default_value_m(t, NsdmiMode::None),
                                     fail);
    }
    // The place a pointer / reference VALUE designates, for an object of
    // static type `t` (null: the pointer type's pointee). False for a
    // null or non-pointer value.
    // #2300 T7d-4 — the place a FUNCTION lvalue designates (`*fp`, a
    // reference to function): the function's code address in the code
    // space, typed by the function type. It is no object: a load yields
    // the function (its decay, `load_from`), `&` its address (`addr_of`),
    // and anything that reads or writes it as data traps (the code space
    // holds no data, §1.8).
    Place function_place(const Function* f, TypePtr fn_t) {
        GuestAddr g;
        g.addr = gmem().code_address(f);
        return byte_place(g, fn_t);
    }
    static bool is_function_place(const Place& p) {
        return p.bytes && p.btype() && p.btype()->kind == TypeKind::Function;
    }
    Value function_value(const Place& p, TypePtr t) {
        Value v;
        v.type = t;
        v.payload = const_cast<Function*>(gmem().function_at(p.gaddr().addr));
        return v;
    }
    bool place_of_ptr(const Value& ptr, TypePtr t, Place& out) {
        if (auto* f = std::get_if<Function*>(&ptr.payload)) {
            while (t && t->kind == TypeKind::Reference) t = t->pointee;
            if (!t) t = pointee_of(ptr.type);
            if (!*f || !t || t->kind != TypeKind::Function) return false;
            out = function_place(*f, t);
            return true;
        }
        if (auto* p = std::get_if<Value*>(&ptr.payload)) {
            if (!*p) return false;
            out = place_at(*p, ptr);
            return true;
        }
        if (auto* g = std::get_if<GuestAddr>(&ptr.payload)) {
            // A glvalue typed `T&` (a `*&r` over a reference) designates
            // a `T`.
            while (t && t->kind == TypeKind::Reference) t = t->pointee;
            if (!t) t = pointee_of(ptr.type);
            if (t && byte_repr(t)) {
                out = byte_place(*g, t);
                return true;
            }
            if (t && (t->kind == TypeKind::Bool || t->kind == TypeKind::Int
                      || t->kind == TypeKind::Float
                      || t->kind == TypeKind::Pointer)) {
                // A scalar the codec does not encode yet (a pointer to
                // member): refused loudly, never reinterpreted.
                boom("a " + render_type_or_unknown(t)
                     + " in byte storage is not supported before T7c");
            }
            std::int64_t in = 0;
            Value* cell = overlay_cell(*g, t, &in);
            out = Place{cell, cell, in};
            out.cls = address_class(t);
            return true;
        }
        return false;
    }
    // The cell a CLASS pointer designates (a byte address: its overlay).
    Value* cell_target(const Value& ptr, TypePtr pointee) {
        if (auto* p = std::get_if<Value*>(&ptr.payload)) return *p;
        if (auto* g = std::get_if<GuestAddr>(&ptr.payload)) {
            if (!pointee) pointee = pointee_of(ptr.type);
            boom("internal: cell_target (a host-cell view of a "
                 + render_type_or_unknown(pointee) + " in byte storage)" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
            // #2300 T7c — an object of a byte class IS its bytes: there is
            // no cell to view it as, and installing one would hide it.
            if (byte_repr(pointee))
                boom("internal: a host-cell view of a " + render_type_or_unknown(pointee)
                     + " object in byte storage");
            return overlay_cell(*g, pointee);
        }
        return nullptr;
    }
    // A `this` argument at a byte address becomes its overlay cell's
    // pointer (T7a: member functions run on cells) — unless its class is
    // a byte class (#2300 T7c): then `this` is the address.
    void cellify_this(Value& tv) {
        if (!is_gptr(tv)) return;
        TypePtr pe = pointee_of(tv.type);
        // #2300 T7d-2b — a byte class's pointer is a byte object's, unless
        // it points INTO a host cell placed in byte storage (a base of a
        // class still held as a cell — since T7d-3, one with no valid byte
        // layout — reached through it).
        if (byte_repr(pe)) {
            std::uint64_t in = 0;
            if (!gmem().overlay_containing(std::get<GuestAddr>(tv.payload), in)) return;
        }
        boom("internal: cellify_this (a `this` of " + render_type_or_unknown(pe)
             + " at a byte address made a host cell)" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        std::int64_t in = 0;
        Value* cell = overlay_cell(std::get<GuestAddr>(tv.payload), pe, &in);
        Value out;
        out.type = tv.type;
        out.payload = cell;
        out.set_ptr_meta(nullptr, 0, cell, in, address_class(pe));
        tv = out;
    }
    // #2300 T7d-1 review r5 — the class a byte ADDRESS of static type `t`
    // proves: an address is exact, and two subobjects of one non-empty
    // class never share one, so a `t` object there is the `t` subobject
    // at that offset (`anchored_offset`). Dynamic classes only.
    static const Class* address_class(TypePtr t) {
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || t->kind != TypeKind::Struct || !t->class_def) return nullptr;
        const Class* c = t->class_def;
        return c->layout.record.valid && c->layout.record.vptr_offset >= 0 ? c : nullptr;
    }
    // A whole object of byte-representable type `t` (a scalar or an
    // array of scalars) read from / written to guest memory. An array
    // becomes the cell form's `ValueList` of its elements.
    Value load_object(TypePtr t, GuestAddr g) {
        if (t && t->kind == TypeKind::Struct) {
            // #2300 T7c — a class object: its image (the object
            // representation, init bits and provenance included).
            Value v;
            v.type = t;
            v.payload = ImageBox(new ObjectImage());
            gmem().read_image(t, g, *get_image_if(&v.payload), boom_fail());
            return v;
        }
        if (t && t->kind == TypeKind::Array) {
            const std::int64_t es = type_byte_size(module_->target, t->array.elem);
            ValueList elems;
            elems.reserve(t->array.size);
            for (std::uint32_t i = 0; i < t->array.size; ++i) {
                GuestAddr e = g;
                e.addr += static_cast<std::uint64_t>(es) * i;
                elems.push_back(load_object(t->array.elem, e));
            }
            Value v;
            v.type = t;
            v.payload = std::move(elems);
            return v;
        }
        Value out;
        if (gmem().load_scalar_fast(t, g, out)) return out;
        return gmem().load(t, g, boom_fail());
    }
    void store_object(TypePtr t, GuestAddr g, const Value& v,
                      bool narrowed = false) {
        if (t && t->kind == TypeKind::Struct) {
            store_class(t, g, v, gmem().data_size(t));
            return;
        }
        if (t && t->kind == TypeKind::Array) {
            const std::int64_t es = type_byte_size(module_->target, t->array.elem);
            const ValueList* elems = get_list_if(&v.payload);
            // An array object takes an array value (its elements, a
            // prefix of them for a partial initializer): anything else is
            // a lowering that put a clause in the wrong element — never a
            // silent no-op (#2300 T7b review: brace elision).
            if (!elems)
                boom("internal: a " + render_type_or_unknown(v.type)
                     + " value stored into an array object of type "
                     + render_type_or_unknown(t)
                     + " (an initializer clause reached the wrong element)");
            for (std::uint32_t i = 0; i < t->array.size; ++i) {
                GuestAddr e = g;
                e.addr += static_cast<std::uint64_t>(es) * i;
                if (elems && i < elems->size())
                    store_object(t->array.elem, e, (*elems)[i]);
            }
            return;
        }
        if (v.type && v.type->kind == TypeKind::Reference) {
            Value cv = v;
            Place rp;
            if (place_of_ptr(cv, pointee_of(cv.type), rp)) cv = load_from(rp, nullptr);
            gmem().store(t, g, narrow_arith(std::move(cv), t), boom_fail());
            return;
        }
        if (narrowed && v.type == t) {
            if (gmem().store_scalar_fast(t, g, v)) return;
            gmem().store(t, g, v, boom_fail());
            return;
        }
        Value nv = narrow_arith(v, t);
        if (gmem().store_scalar_fast(t, g, nv)) return;
        gmem().store(t, g, nv, boom_fail());
    }
    // ---- #2300 T7c — class objects in bytes (docs/design/interp-byte-
    // heap.md §1.7, §3 T7c-1) --------------------------------------------
    //
    // A class value in a register is EITHER form during the mixed period:
    // an image (`ObjectImage`, read from bytes) or a `ValueList` (read
    // from a cell — a member of a class still held as cells — or built by
    // an aggregate `Construct`). Every STORE converts to its destination's
    // form: `store_class` encodes a list into bytes, `cells_of` decodes an
    // image for a cell.
    //
    // Store the class value `v` into the object of class type `t` at `g`:
    // its first `len` bytes (`data_size`: a base subobject's tail padding
    // may hold a derived member).
    // #2300 T7d-2b — does an object of class `c` carry a vptr in its
    // bytes (its own, a base's, or a member's / array element's)?
    static bool carries_vptr(const Class* c, int depth = 0) {
        if (!c || depth > 64) return false;
        if (c->layout.record.valid && c->layout.record.vptr_offset >= 0) return true;
        for (const Field& f : c->fields) {
            TypePtr ft = f.type;
            while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
            if (ft && ft->kind == TypeKind::Struct && carries_vptr(ft->class_def, depth + 1))
                return true;
        }
        return false;
    }
    // #2300 T7d-2b review r1 B1 — is every part of the class value `v`
    // that carries a vptr the object built IN PLACE at its own destination
    // (`g`, plus the part's offset)? An aggregate's assembled value (a
    // `ValueList`: a closure, an aggregate holding a polymorphic member, an
    // array of them) is a CONSTRUCTION when it is: each polymorphic element
    // was built at its slot by its constructor (`collect_aggregate_lends`),
    // and storing its image there writes its own bytes back. An image that
    // names another object (`built_at`) is a relocation; a value with no
    // record of where it was built is not provably in place.
    bool vptr_parts_in_place(const Value& v, TypePtr t, GuestAddr g, int depth = 0) {
        if (!t || depth > 64) return false;
        if (t->kind == TypeKind::Struct) {
            if (!carries_vptr(t->class_def)) return true;
            if (const ObjectImage* img = get_image_if(&v.payload))
                return img->built_at && img->built_at == g.addr;
            const ValueList* fl = get_list_if(&v.payload);
            const Class* c = t->class_def;
            if (!fl || !c || c->layout.record.vptr_offset >= 0 || fl->size() != c->fields.size())
                return false;
            for (std::size_t i = 0; i < c->fields.size(); ++i) {
                TypePtr ft = c->fields[i].type;
                const std::int64_t fo = field_byte_offset(module_->target, c, i);
                if (fo < 0) return false;
                GuestAddr fg = g;
                fg.addr += static_cast<std::uint64_t>(fo);
                if (!vptr_parts_in_place((*fl)[i], ft, fg, depth + 1)) return false;
            }
            return true;
        }
        if (t->kind == TypeKind::Array) {
            TypePtr et = t->array.elem;
            TypePtr base = et;
            while (base && base->kind == TypeKind::Array) base = base->array.elem;
            if (!base || base->kind != TypeKind::Struct || !carries_vptr(base->class_def))
                return true;
            const ValueList* el = get_list_if(&v.payload);
            if (!el) return false;
            const std::uint64_t es = static_cast<std::uint64_t>(type_byte_size(module_->target, et));
            for (std::size_t i = 0; i < el->size(); ++i) {
                GuestAddr eg = g;
                eg.addr += es * i;
                if (!vptr_parts_in_place((*el)[i], et, eg, depth + 1)) return false;
            }
            return true;
        }
        return true;
    }
    void store_class(TypePtr t, GuestAddr g, const Value& v, std::uint64_t len) {
        const FailFn& fail = boom_fail();
        if (v.type && v.type->kind == TypeKind::Reference) {
            Place rp;
            if (!place_of_ptr(v, pointee_of(v.type), rp))
                boom("class store from a null reference");
            store_class(t, g, load_from(rp, nullptr), len);
            return;
        }
        // #2300 T7d-2b (Q8 a) — only a constructor's `InitVPtrs` and memcpy /
        // memmove write a vptr. A class store of an object that carries one
        // would write the SOURCE's vptr (a slicing copy dispatching to the
        // derived class, a relocated object whose pointers stay behind):
        // every such object is constructed by a constructor call since
        // T7d-2a, so a store here is a path the lowering missed — loud. The
        // one store allowed is an object built in place onto itself.
        if (t && t->kind == TypeKind::Struct && carries_vptr(t->class_def)) {
            if (!vptr_parts_in_place(v, t, g))
                boom("internal: a class store of a `" + render_type_or_unknown(t)
                     + "` object, which carries a vptr: only its constructors "
                       "(InitVPtrs) and memcpy / memmove write one (#2300 T7d-2b, "
                       "Q8 a)");
        }
        // A DERIVED class value stored into a base object: the base
        // subobject is what is copied ([class.copy.assign], slicing).
        if (v.type && v.type->kind == TypeKind::Struct && v.type != t
            && t->kind == TypeKind::Struct) {
            std::int64_t off = 0;
            if (base_subobject_offset(module_->target, v.type->class_def,
                                      t->class_def, off)) {
                if (const ObjectImage* img = get_image_if(&v.payload)) {
                    const std::uint64_t n = static_cast<std::uint64_t>(
                        type_byte_size(module_->target, t));
                    mem::Block sb = gmem().image_to_block(*img);
                    ObjectImage sub;
                    gmem().block_to_image(sb, static_cast<std::uint64_t>(off), n, sub);
                    gmem().drop_scratch(sb);
                    gmem().write_image(t, g, sub, len, fail);
                    return;
                }
                Value lv = v;
                if (Value* s = subobject_slot(&lv, t->class_def)) {
                    Value sv = *s;
                    sv.type = t;
                    store_class(t, g, sv, len);
                    return;
                }
            }
        }
        if (v.type && v.type->kind == TypeKind::Struct && v.type != t
            && type_byte_size(module_->target, v.type)
                   != type_byte_size(module_->target, t))
            boom("internal: a " + render_type_or_unknown(v.type)
                 + " value stored into an object of type "
                 + render_type_or_unknown(t));
        if (const ObjectImage* img = get_image_if(&v.payload)) {
            gmem().write_image(t, g, *img, len, fail);
            // #2300 T7c-2c review r1 F2 — an image READ FROM the object a
            // producer built (`ObjectImage::built_at`) may only become
            // that same object: every producer of a result object is lent
            // its destination, so arriving anywhere else is a lend this
            // executor missed, and moving the object would leave every
            // pointer into it (a sentinel's nodes) naming the ended source.
            check_in_place(t, g, v);
            return;
        }
        if (!holds_list(v.payload))
            boom("internal: a " + render_type_or_unknown(v.type)
                 + " value (not an object) stored into an object of type "
                 + render_type_or_unknown(t));
        // A cell value: encoded leaf by leaf into its object representation.
        const std::uint64_t n =
            static_cast<std::uint64_t>(type_byte_size(module_->target, t));
        mem::Block sb = gmem().scratch(n);
        gmem().encode_cells(sb, 0, t, v, fail);
        gmem().write_block(t, g, sb, len, fail);
        gmem().drop_scratch(sb);
        check_in_place(t, g, v);   // #2300 T7c-2c review r1 F2
    }
    // #2300 T7c-2c review r1 F2 — the one rule for a class object built
    // by a producer (a call's return object, an elided temporary): it is
    // built at its final destination, never moved there. An image read
    // from such an object (`ObjectImage::built_at`, an element of an
    // aggregate's assembled value included) that reaches a DIFFERENT object
    // of a class that must stay in place (`passed_by_address`; a trivially
    // copyable one may be copied, [class.temporary]/3) is a lend the
    // executor missed: loud, never a relocation (which no pointer from
    // outside the object would follow).
    void check_in_place(TypePtr t, GuestAddr g, const Value& v) {
        if (!t) return;
        if (const ObjectImage* img = get_image_if(&v.payload)) {
            if (img->built_at && img->built_at != g.addr && v.type == t
                && t->kind == TypeKind::Struct && t->class_def
                && t->class_def->passed_by_address == 1)
                boom("internal: a `" + render_type_or_unknown(t)
                     + "` object built by its producer in a slot of its own reached "
                       "another object, which no copy or move constructor initialises "
                       "(a result object no lend reached, #2300 T7c-2c)");
            return;
        }
        const ValueList* l = get_list_if(&v.payload);
        if (!l) return;
        if (t->kind == TypeKind::Array) {
            const std::uint64_t es = static_cast<std::uint64_t>(
                type_byte_size(module_->target, t->array.elem));
            for (std::size_t i = 0; i < l->size() && i < t->array.size; ++i) {
                GuestAddr e = g;
                e.addr += es * i;
                check_in_place(t->array.elem, e, (*l)[i]);
            }
            return;
        }
        if (t->kind != TypeKind::Struct || !t->class_def) return;
        const Class* c = t->class_def;
        for (std::size_t i = 0; i < l->size() && i < c->fields.size(); ++i) {
            if (c->fields[i].bit_width >= 0) continue;
            const std::int64_t fo = field_byte_offset(module_->target, c, i);
            if (fo < 0) continue;
            GuestAddr e = g;
            e.addr += static_cast<std::uint64_t>(fo);
            check_in_place(c->fields[i].type, e, (*l)[i]);
        }
    }
    // #2300 T7c — `__builtin_bit_cast<To>(v)` where either side is a class
    // ([bit.cast]: the object representation of `v` read as a `To`; the two
    // sizes are equal, checked at compile time): `v` is laid out in a
    // scratch block of `sizeof(To)` bytes and read back as `To` — an image
    // for a class, a scalar decoded (its value bytes must be initialised:
    // padding of the source reads as indeterminate, [bit.cast]/2).
    Value bit_cast_object(const Value& v, TypePtr from, TypePtr to) {
        const FailFn& fail = boom_fail();
        while (from && from->kind == TypeKind::Reference) from = from->pointee;
        Value src = v;
        if (src.type && src.type->kind == TypeKind::Reference) {
            Place rp;
            if (place_of_ptr(src, pointee_of(src.type), rp)) src = load_from(rp, nullptr);
        }
        if (!from) from = src.type;
        const std::int64_t n = type_byte_size(module_->target, to);
        if (n <= 0 || type_byte_size(module_->target, from) != n)
            boom("__builtin_bit_cast between types of different sizes");
        mem::Block sb = gmem().scratch(static_cast<std::uint64_t>(n));
        if (from->kind == TypeKind::Struct || from->kind == TypeKind::Array)
            gmem().encode_cells(sb, 0, from, src, fail);
        else
            gmem().encode(sb, 0, from, narrow_arith(src, from), fail);
        // #2300 T7c-2b — [bit.cast]/2: an indeterminate bit of the result
        // is undefined unless the smallest object holding it is of
        // unsigned ordinary character type or std::byte; that one stays
        // indeterminate.
        if (TypePtr bad = gmem().bit_cast_intolerant_leaf(sb, 0, to)) {
            gmem().drop_scratch(sb);
            indeterminate_use("a bit cast to `" + render_type_or_unknown(to)
                              + "` giving its `" + render_type_or_unknown(bad)
                              + "` subobject indeterminate bits ([bit.cast]/2)");
        }
        Value out;
        if (to->kind != TypeKind::Struct && to->kind != TypeKind::Array
            && !sb.range_init(0, gmem().value_bytes(to))) {
            out = indeterminate_value(to);   // tolerated: see above
        } else if (to->kind == TypeKind::Struct) {
            out.type = to;
            out.payload = ImageBox(new ObjectImage());
            gmem().block_to_image(sb, 0, static_cast<std::uint64_t>(n),
                                  *get_image_if(&out.payload));
        } else {
            out = gmem().decode(sb, 0, to, fail);
            out.type = to;
        }
        gmem().drop_scratch(sb);
        return out;
    }
    // The CELL form of a class (or array) value — an image decoded leaf by
    // leaf, for a destination still held as cells (a member of a cell
    // class, the exception object, a coroutine frame). Any other value is
    // returned as it is.
    // `in_place` (#2300 T7c-2c review r1 F2): the value initialises the
    // cell (not an assignment). An image read from the object its producer
    // built (`ObjectImage::built_at`) of a class that must stay in place
    // cannot become a cell: no pointer into the object would follow it.
    // Every such destination is bytes (the exception object, a coroutine
    // frame of byte locals) or lent, so reaching one is loud.
    //
    // #2300 T7d-4 review r1 B2 — ARMED: no class object is a host cell (an
    // object of a class with no byte layout is refused where it is created,
    // Q9; every other class object is bytes), so a class image reaching a
    // cell destination is an internal error. The one decoding left is a
    // REGISTER value's — `register_list_of`, the reflection dispatcher's
    // by-value class argument — which T7e's register model removes.
    Value cells_of(Value v, bool in_place = true) {
        ObjectImage* img = get_image_if(&v.payload);
        if (!img) return v;
        (void)in_place;
        boom("internal: a " + render_type_or_unknown(v.type)
             + " value stored into a host cell: no class object is a host cell"
               " since #2300 T7d-4 (report the program)");
    }
    // The register-list form of a class value read from bytes (an image),
    // for a consumer that walks a class value's members as a list and
    // keeps no object: the reflection dispatcher's by-value argument.
    Value register_list_of(Value v) {
        ObjectImage* img = get_image_if(&v.payload);
        if (!img) return v;
        mem::Block sb = gmem().image_to_block(*img);
        Value out = gmem().decode_cells(sb, 0, v.type, boom_fail());
        gmem().drop_scratch(sb);
        out.type = v.type;
        return out;
    }
    // #2300 T7c — a class value bound to a variable of a byte class keeps
    // its OWN class until the store, which slices a derived value to the
    // variable's base class (`store_class`): restamping it first would
    // make a `D2` list read as a `B2`'s.
    bool keeps_class_type(const Value& v, TypePtr to) const {
        return v.type && to && v.type != to && v.type->kind == TypeKind::Struct
               && to->kind == TypeKind::Struct && byte_repr(to);
    }
    // A cell value whose type is (or holds) a byte class may arrive in
    // image form anywhere a cell is written: decode it there.
    static bool needs_cells(const Value& v) { return holds_image(v.payload); }
    // Store `v` into the byte place `pl` (a bit-field's bits, or an
    // object of the place's type): the binding point's conversion first.
    void store_place(const Place& pl, Value v) {
        TypePtr dt = pl.btype();
        if (pl.bit_width) {
            if (v.type && v.type->kind == TypeKind::Reference) {
                Place rp;
                if (place_of_ptr(v, pointee_of(v.type), rp)) v = load_from(rp, nullptr);
            }
            v = narrow_arith(std::move(v), dt);
            gmem().store_bits(dt, pl.gaddr(), pl.bit_shift, pl.bit_width, v,
                              boom_fail());
            return;
        }
        store_object(dt, pl.gaddr(), v, false);
    }

    // Read the object a place designates.
    Value load_from(const Place& p, const IrNode* src) {
        // #2300 T7d-4 — a function lvalue read is its decay: the function.
        if (is_function_place(p))
            return function_value(p, p.btype());
        if (p.bytes && p.bit_width) {   // #2300 T7c — a bit-field
            CPPLET_REJECT_ONE_PAST(p, "read");
            return gmem().load_bits(p.btype(), p.gaddr(), p.bit_shift,
                                    p.bit_width, boom_fail());
        }
        if (p.bytes) {
            CPPLET_REJECT_ONE_PAST(p, "read");
            // #2300 T7c-2b — [basic.indet]/2: a glvalue of an unsigned
            // ordinary character type (or std::byte) whose byte was never
            // written reads as an indeterminate REGISTER, which only a copy
            // may use (interp_ops.h); any other load of uninitialised bytes
            // traps in the codec. Not under constant evaluation
            // ([expr.const]/5: such a read is not a constant expression).
            // (A block holding a placed cell object reads through its
            // overlay, whose own rules apply: the general load.)
            if (!const_eval_ && indeterminate_copyable(tinfo(), p.btype())) {
                const mem::Block* ib = gmem().block_for(p.gaddr());
                if (ib && ib->overlays == 0
                    && !gmem().initialised(p.gaddr(), 1, boom_fail()))
                    return indeterminate_value(p.btype());
            }
            if (!src || src->kind != IrKind::VarRef || !src->var_ref)
                return load_object(p.btype(), p.gaddr());
            // #2300 T7b — a variable read before any store: the init bits
            // are the trap, and the diagnostic names the variable (C10 /
            // P2795: an `[[indeterminate]]` one keeps its own message).
            try {
                return load_object(p.btype(), p.gaddr());
            } catch (const std::runtime_error&) {
                if (gmem().initialised(p.gaddr(),
                                       static_cast<std::uint64_t>(type_byte_size(
                                           module_->target, p.btype())),
                                       boom_fail()))
                    throw;
                if (src->var_ref->is_indeterminate) indeterminate_read(src);
                boom("read of uninitialised variable '"
                     + std::string(src->var_ref->name)
                     + "' (its value is erroneous, [basic.indet]/1)");
            }
        }
        return read_through(src, p.slot);
    }
    // The pointer to a place (`&place`).
    Value addr_of(const Place& p, TypePtr t) {
        if (is_function_place(p)) return function_value(p, t);   // #2300 T7d-4
        if (p.bytes) return gptr_val(t, p.gaddr());
        Value v;
        v.type = t;
        v.payload = p.slot;
        v.set_anchor(anchor_root(p), anchor_off(p), p.cls);
        return v;
    }
    // Element `k` of the array a pointer points into, as a value of
    // `elem_t` — cells and bytes alike (the intrinsics' string and
    // out-parameter access).
    Value load_elem(const Value& ptr, std::int64_t k, TypePtr elem_t) {
        if (auto* g = std::get_if<GuestAddr>(&ptr.payload)) {
            const std::int64_t es = type_byte_size(module_->target, elem_t);
            GuestAddr e = *g;
            e.addr += static_cast<std::uint64_t>(es * k);
            return gmem().load(elem_t, e, boom_fail());
        }
        if (auto* p = std::get_if<Value*>(&ptr.payload); p && *p)
            return (*p)[k];
        boom("element access through a null pointer");
    }
    void store_elem(const Value& ptr, std::int64_t k, TypePtr elem_t,
                    const Value& v) {
        if (auto* g = std::get_if<GuestAddr>(&ptr.payload)) {
            const std::int64_t es = type_byte_size(module_->target, elem_t);
            GuestAddr e = *g;
            e.addr += static_cast<std::uint64_t>(es * k);
            gmem().store(elem_t, e, v, boom_fail());
            return;
        }
        if (auto* p = std::get_if<Value*>(&ptr.payload); p && *p) {
            (*p)[k] = v;
            (*p)[k].set_indeterminate(false);
            return;
        }
        boom("element store through a null pointer");
    }
    // ---- #2300 T7a — byte images of host-cell objects (memcpy / memset)
    //
    // An object the executor still holds as cells (a local, a global, a
    // class) has no bytes, so a memcpy that touches one used to fall back
    // to std/cstring's character loop, which steps CELLS: `memcpy(b, a,
    // sizeof a)` over an `int[2]` walked 8 cells of a 2-cell buffer — host
    // memory (#2298). Instead the object is FLATTENED into its scalar
    // leaves at their target-layout offsets (arrays, and classes with no
    // virtual function, virtual base or union), encoded into a scratch
    // block of its `sizeof` (uninitialised: padding, indeterminate
    // cells), the bytes are moved there, and a destination's leaves are
    // decoded back (a leaf left without all its bytes initialised becomes
    // indeterminate). An object that cannot be flattened is refused
    // loudly — never a walk off a host buffer.
    // A cell pointer as (complete object, byte offset into it).
    static bool cell_object(const Value& p, Value*& root, std::int64_t& off) {
        Value* const* c = std::get_if<Value*>(&p.payload);
        if (!c || !*c) return false;
        if (Value* r = p.obj_root()) {
            root = r;
            off = p.obj_off();
        } else {
            root = *c;
            off = 0;
        }
        return true;
    }
    // The byte image of the cell object `root` in a HOST scratch block
    // (not in the guest address space: an image allocates no guest
    // memory and so moves no later guest address).
    // The scratch block's cell pointers own proxy entries (#2300 T7b):
    // the image frees them when it goes.
    struct CellImage {
        mem::Block block;
        std::vector<GuestMemory::CellLeaf> leaves;
        std::int64_t size = 0;
        GuestMemory* gm = nullptr;
        CellImage() = default;
        CellImage(const CellImage&) = delete;
        CellImage& operator=(const CellImage&) = delete;
        ~CellImage() {
            if (gm) gm->drop_scratch(block);
        }
    };
    void cell_image(Value* root, CellImage& img) {
        TypePtr t = root->type;
        img.size = t ? type_byte_size(module_->target, t) : -1;
        if (img.size <= 0 || !gmem().flatten(root, t, 0, img.leaves, false))
            boom("memcpy / memset over an object the executor cannot view as "
                 "bytes yet (a polymorphic class, a union, a bit-field, a "
                 "virtual base or a reference member: #2300 T7c)");
        img.block = gmem().scratch(static_cast<std::uint64_t>(img.size));
        img.gm = &gmem();
        const FailFn& fail = boom_fail();
        for (const GuestMemory::CellLeaf& l : img.leaves) {
            if (l.cell->is_indeterminate()) continue;
            gmem().encode(img.block, static_cast<std::uint64_t>(l.off), l.type,
                          *l.cell, fail);
        }
    }
    // Decode the leaves of `[lo, hi)` back from the image into the cells
    // (a leaf without all its bytes initialised becomes indeterminate).
    void cell_writeback(CellImage& img, std::int64_t lo, std::int64_t hi) {
        const FailFn& fail = boom_fail();
        for (const GuestMemory::CellLeaf& l : img.leaves) {
            const std::int64_t ls = type_byte_size(module_->target, l.type);
            if (l.off + ls <= lo || l.off >= hi) continue;
            // Its VALUE bytes (an x87 long double's padding is none).
            if (img.block.range_init(static_cast<std::uint64_t>(l.off),
                                     gmem().value_bytes(l.type))) {
                Value v = gmem().decode(img.block, static_cast<std::uint64_t>(l.off),
                                        l.type, fail);
                v.type = l.type;
                *l.cell = std::move(v);
            } else {
                l.cell->set_indeterminate(true);
            }
        }
    }
    // memmove / memset where at least one side is a host-cell object
    // (#2298: the character loop stepped cells off the host buffer).
    void cell_memmove(const Value& dst, const Value* src, std::uint8_t fill,
                      std::int64_t n) {
        const FailFn& fail = boom_fail();
        auto range = [&](std::int64_t off, std::int64_t size) {
            if (off < 0 || n > size - off)
                boom("memcpy / memset of " + std::to_string(n)
                     + " bytes at offset " + std::to_string(off) + " of a "
                     + std::to_string(size) + "-byte object leaves it");
        };
        const std::uint64_t un = static_cast<std::uint64_t>(n);
        // The source as a (block, offset): its image, or guest bytes.
        CellImage src_img;
        mem::Block* sb = nullptr;
        std::uint64_t soff = 0;
        if (src && is_gptr(*src) && !is_gptr(dst)) {
            // guest bytes into a cell object: through a scratch copy, so
            // the source's overlay rules apply
            src_img.block = gmem().scratch(un);
            src_img.gm = &gmem();
            gmem().copy_out(src_img.block, 0, std::get<GuestAddr>(src->payload), un, fail);
            sb = &src_img.block;
            soff = 0;
        } else if (src && !is_gptr(*src)) {
            Value* root;
            std::int64_t off;
            if (!cell_object(*src, root, off)) boom("memcpy from a null pointer");
            cell_image(root, src_img);
            range(off, src_img.size);
            sb = &src_img.block;
            soff = static_cast<std::uint64_t>(off);
        }
        if (is_gptr(dst)) {
            // Into guest bytes (the source is an image here).
            if (src) {
                gmem().copy_in(std::get<GuestAddr>(dst.payload), *sb, soff, un, fail);
            } else {
                gmem().fill(std::get<GuestAddr>(dst.payload), fill, un, fail);
            }
            return;
        }
        Value* root;
        std::int64_t off;
        if (!cell_object(dst, root, off)) boom("memcpy to a null pointer");
        CellImage dst_img;
        cell_image(root, dst_img);
        range(off, dst_img.size);
        const std::uint64_t doff = static_cast<std::uint64_t>(off);
        if (src) {
            gmem().copy_blocks(dst_img.block, doff, *sb, soff, un);
        } else {
            for (std::uint64_t i = 0; i < un; ++i) dst_img.block.bytes[doff + i] = fill;
            dst_img.block.set_init(doff, un, true);
            gmem().drop_prov(dst_img.block, doff, un);
        }
        cell_writeback(dst_img, off, off + n);
    }
    // A binary operation with a byte-address operand ([expr.add],
    // [expr.rel], [expr.eq]): `p ± n` steps whole elements of the static
    // pointee and may not leave the allocation (one past the end is the
    // limit), `p - q` needs both in ONE allocation ([expr.add]/5), and
    // the comparisons compare addresses. A byte address is never null
    // and never equal to a cell pointer; the order between the two
    // forms (an unspecified result, [expr.rel]/4) is fixed: cells first.
    Value gptr_bin_op(BinOp op, const Value& l, const Value& r, TypePtr lt,
                      TypePtr rt, TypePtr result_type) {
        const FailFn& fail = boom_fail();
        Value out;
        out.type = result_type;
        const GuestAddr* lg = std::get_if<GuestAddr>(&l.payload);
        const GuestAddr* rg = std::get_if<GuestAddr>(&r.payload);
        auto elem = [&](const Value& v, TypePtr st) -> std::int64_t {
            TypePtr t = (st && st->kind == TypeKind::Pointer) ? st : v.type;
            const std::int64_t es = ptr_elem_bytes(module_->target, t);
            if (es <= 0) boom("arithmetic on a pointer to an incomplete type");
            return es;
        };
        auto is_ptr_val = [](const Value& v) {
            return std::holds_alternative<GuestAddr>(v.payload)
                   || std::holds_alternative<Value*>(v.payload)
                   || std::holds_alternative<Function*>(v.payload);
        };
        if (op == BinOp::Add || (op == BinOp::Sub && !(lg && rg))) {
            const bool left = lg != nullptr && !is_ptr_val(r);
            if (!left && !(rg && !is_ptr_val(l) && op == BinOp::Add))
                boom("invalid pointer arithmetic");
            const Value& pv = left ? l : r;
            const Value& kv = left ? r : l;
            const std::int64_t k = to_int(kv);
            const std::int64_t es = elem(pv, left ? lt : rt);
            const std::int64_t step = (op == BinOp::Sub)
                ? static_cast<std::int64_t>(0u - static_cast<std::uint64_t>(k)) : k;
            GuestAddr g = std::get<GuestAddr>(pv.payload);
            gmem().check_arith(g, step, es, "pointer arithmetic", fail);
            g.addr = wrap_addr(g.addr + static_cast<std::uint64_t>(step * es));
            out.payload = g;
            if (!result_type || result_type->kind != TypeKind::Pointer)
                out.type = pv.type;
            return out;
        }
        if (op == BinOp::Sub) {
            mem::Block* lb = gmem().block_for(*lg);
            mem::Block* rb = gmem().block_for(*rg);
            // A dangling operand: its value is invalid
            // ([basic.stc.general]/4), the difference undefined.
            if ((!lb && lg->prov && gmem().space().issued(lg->prov))
                || (!rb && rg->prov && gmem().space().issued(rg->prov)))
                boom("subtraction of a pointer into a released allocation");
            if (lb && rb && lb != rb)
                boom("subtraction of pointers into different allocations "
                     "([expr.add]/5)");
            const std::int64_t es = elem(l, lt);
            const std::int64_t d =
                static_cast<std::int64_t>(lg->addr - rg->addr) / es;
            if (result_type && result_type->kind == TypeKind::Int)
                return make_int_value(tinfo(), result_type, Wide::from_i64(d));
            out.payload = Wide::from_i64(d);
            return out;
        }
        // A comparison. Each side as (form, address): 0 = null, 1 = a
        // cell (host address), 2 = a function, 3 = a byte address.
        auto key = [&](const Value& v, int& form, std::uint64_t& a) {
            if (auto* g = std::get_if<GuestAddr>(&v.payload)) { form = 3; a = g->addr; return; }
            if (auto* f = std::get_if<Function*>(&v.payload)) {
                if (!*f) { form = 0; a = 0; return; }
                form = 3; a = gmem().code_address(*f); return;
            }
            if (auto* p = std::get_if<Value*>(&v.payload)) {
                if (!*p) { form = 0; a = 0; return; }
                form = 1;
                a = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(*p));
                return;
            }
            if (auto* w = std::get_if<Wide>(&v.payload)) {
                form = w->is_zero() ? 0 : 3; a = w->lo; return;
            }
            form = 0; a = 0;
        };
        int lf = 0, rf = 0;
        std::uint64_t la = 0, ra = 0;
        key(l, lf, la);
        key(r, rf, ra);
        const bool lt_ = lf < rf || (lf == rf && la < ra);
        const bool gt_ = rf < lf || (lf == rf && ra < la);
        const bool eq_ = !lt_ && !gt_;
        switch (op) {
            case BinOp::Eq: out.payload = eq_; return out;
            case BinOp::Ne: out.payload = !eq_; return out;
            case BinOp::Lt: out.payload = lt_; return out;
            case BinOp::Le: out.payload = !gt_; return out;
            case BinOp::Gt: out.payload = gt_; return out;
            case BinOp::Ge: out.payload = !lt_; return out;
            default: break;
        }
        boom("unsupported pointer binary op");
    }
    // A fresh heap block for `count` objects of byte-representable type
    // `t`. `value_init`: zeroed and initialised (value-initialisation of
    // a scalar, [dcl.init]/9); otherwise every byte is uninitialised
    // (default-initialisation, [dcl.init]/7.3 — reading it traps).
    // `cookie` (#2300 T7c-2d, an array new of an element type the C++ ABI
    // gives one, `array_cookie_of`): that many bytes precede the elements,
    // the count stored at its `count_offset` as the target's `size_t`; the
    // address yielded is the first element's.
    // #2300 T7c-2c review r1 F2 — `new T(init)` / `new T{…}` of a byte
    // class whose initializer has a producer of a `T` (a call, an elided
    // temp, an aggregate of them): the allocation is sequenced before the
    // initializer ([expr.new]/19), so the object is allocated first and
    // the producer builds its result object in it ([dcl.init]/17.6.1)
    // instead of in a slot of its own relocated into it afterwards.
    void prealloc_new_result(const IrNode& n, Ctrl& k) {
        TypePtr t = n.type ? n.type->pointee : nullptr;
        if (!t || t->kind != TypeKind::Struct || !byte_repr(t) || n.children.empty()
            || !has_producer(n.children[0].get(), t))
            return;
        k.held = alloc_bytes(n.type, t, 1, /*array=*/false, false);
        k.lend_mark = lend_mark();
        collect_lends(n.children[0].get(), std::get<GuestAddr>(k.held.payload), t);
    }
    Value alloc_bytes(TypePtr ptr_t, TypePtr t, std::uint64_t count,
                      bool array, bool value_init,
                      ::target::CXXABI::ArrayCookie cookie = {}) {
        const std::uint64_t es =
            static_cast<std::uint64_t>(type_byte_size(module_->target, t));
        const std::uint64_t al =
            static_cast<std::uint64_t>(type_byte_align(module_->target, t));
        if (es != 0 && count > ((~std::uint64_t{0}) - cookie.size) / es)
            boom("new[]: the array size overflows the address space");
        GuestAddr g = gmem().allocate(cookie.size + es * count, al,
                                     array ? mem::BlockKind::HeapArray
                                           : mem::BlockKind::Heap,
                                     t);
        if (cookie.size != 0) {
            GuestAddr ca = g;
            ca.addr += cookie.count_offset;
            TypePtr st = size_type();
            gmem().store(st, ca, make_int_value(tinfo(), st, Wide::from_u64(count)),
                         boom_fail());
            g.addr += cookie.size;
        }
        if (value_init) {
            gmem().fill(g, 0, es * count, boom_fail());
            if (gmem().has_nonzero_null(t))   // #2300 T7c-2a
                for (std::uint64_t i = 0; i < count; ++i) {
                    GuestAddr e = g;
                    e.addr += i * es;
                    gmem().null_member_ptrs(e, t, false, boom_fail());
                }
        }
        if (heap_stats_enabled()) {
            ++shared_->stat_blocks_allocated;
            shared_->stat_byte_blocks += 1;
        }
        return gptr_val(ptr_t, g);
    }
    // The target's `size_t` (the array cookie's count).
    TypePtr size_type() const {
        return const_cast<TypeArena&>(module_->types).int_t(tinfo().size_type);
    }
    std::uint64_t int_rep_size_type() const {
        return tinfo().int_rep(tinfo().size_type).size;
    }
    // #2300 T7c-2d — the array cookie of `new T[n]` for element type `t`
    // (`CXXABI::array_cookie`): the facts the ABI reads, stated by the
    // executor — the element's alignment and whether destroying it calls
    // a destructor (a class, or an array of one, with a non-trivial one).
    // `delete[]` of a class-scope `operator delete[]` is never reached
    // (an array new-expression never calls the class's `operator new[]`),
    // so no sized deallocation function asks for one.
    ::target::CXXABI::ArrayCookie array_cookie_of(TypePtr t) const {
        ::target::CXXABI::ArrayCookieFacts f;
        f.elem_align = static_cast<std::uint64_t>(type_byte_align(module_->target, t));
        TypePtr e = t;
        while (e && e->kind == TypeKind::Array) e = e->array.elem;
        f.needs_dtor = e && e->kind == TypeKind::Struct
                       && !GuestMemory::class_trivially_destructible(e->class_def);
        return module_->target.cxx_abi().array_cookie(f);
    }
    // An interned static block of code units (a string literal, a
    // typeinfo name, an argv string): the units plus the terminating
    // zero, each a value of `char_t`.
    GuestAddr static_chars(TypePtr char_t, const std::vector<std::uint64_t>& units) {
        const std::uint64_t es =
            static_cast<std::uint64_t>(type_byte_size(module_->target, char_t));
        GuestAddr g = gmem().allocate(es * (units.size() + 1),
                                     static_cast<std::uint64_t>(
                                         type_byte_align(module_->target, char_t)),
                                     mem::BlockKind::Literal, char_t);
        const FailFn& fail = boom_fail();
        for (std::size_t i = 0; i <= units.size(); ++i) {
            GuestAddr e = g;
            e.addr += es * i;
            const std::uint64_t u = i < units.size() ? units[i] : 0;
            gmem().store(char_t, e, char_cell(tinfo(), char_t, u), fail);
        }
        return g;
    }

    // Begin collecting ctor args for `new T(args)` (mode 3) / placement
    // (mode 4): args are children[baseIdx..], `this` = base. On the last
    // arg, enter the ctor and finish by yielding `result` (block base or
    // placement ptr).
    // #2300 T7c-2c review r3 (S1) — free a `new[]` block given its first
    // element: the block's base, in front of an array cookie.
    void release_array_block(GuestAddr first) {
        if (const mem::Block* b = gmem().block_for(first)) {
            GuestAddr base = first;
            base.addr = b->base;
            gmem().release(base);
        }
    }
    // A braced `new T[n]{…}` (`IrNode::new_array_init_block`) left by an
    // exception after `done` of its statements (the first: the allocation,
    // then one per covered element): the covered elements stored so far and
    // the tail the allocation default-constructed are destroyed in reverse
    // order of construction, and the storage is freed ([expr.new]/26).
    void unwind_new_init(const IrNode& blk, std::size_t done) {
        Place bp;
        if (!var_bytes(blk.var_ref, bp) || bp.bit_width) return;
        const Value pv = gmem().load(blk.var_ref->type, bp.gaddr(), boom_fail());
        if (!is_gptr(pv) || !blk.type || !blk.type->pointee) return;
        TypePtr pe = blk.type->pointee;
        const GuestAddr g = std::get<GuestAddr>(pv.payload);
        if (byte_repr(pe) && (pe->kind == TypeKind::Struct || pe->kind == TypeKind::Array)) {
            const mem::Block* b = gmem().block_for(g);
            const std::uint64_t es = static_cast<std::uint64_t>(
                type_byte_size(module_->target, pe));
            const std::uint64_t n = b && es ? (b->base + b->size - g.addr) / es : 0;
            const std::uint64_t covered = blk.children.size() >= 2
                ? blk.children.size() - 2 : 0;   // the stores
            const std::uint64_t built = done > 1 ? done - 1 : 0;
            for (std::uint64_t i = built; i > 0; --i) {
                GuestAddr e = g;
                e.addr += (i - 1) * es;
                destroy_bytes(e, pe);
            }
            // The uncovered tail was default-initialized by the allocation
            // (completed before the first store began).
            for (std::uint64_t i = n; i > covered; --i) {
                GuestAddr e = g;
                e.addr += (i - 1) * es;
                destroy_bytes(e, pe);
            }
        }
        release_array_block(g);
    }
    // `owns_alloc` (#2300 T7c-2c review r2, R2-3): `byte_at` is the
    // new-expression's own allocation (not a placement's storage), freed if
    // an argument or the constructor exits by an exception ([expr.new]/26).
    void start_new_ctor(const IrNode& n, Value* base, Value* this_target,
                        std::size_t baseIdx, const GuestAddr* byte_at = nullptr,
                        bool owns_alloc = false) {
        // #1102 — a DECLARED-ONLY ctor (a `CtorDecl` with no body, not
        // `= default` in either spelling, not deleted) can only get here
        // through a lowering route that bypassed the #1095/#1106
        // Placeholder: "just yielding the pointer" then ran the program
        // on a zero-filled object in silence. Trap instead, naming the
        // class; the body-less `= default` ctor #704/#1101 route here
        // keeps the yield below.
        if (n.callee && detail::callable_select::ctor_is_declared_only(n.callee)) {
            std::string m = "new: ";
            m += detail::callable_select::declared_only_ctor_reason(
                n.callee->owning_class, n.callee);
            m += " (lowering left the call to the interpreter)";
            boom(m);
        }
        std::size_t total = construct_arg_count(n);
        if (baseIdx >= total || !n.callee || !n.callee->body) {
            // no ctor args / no body — run a no-arg ctor if present.
            if (n.callee && n.callee->body) {
                std::vector<Value> args;
                // #2300 T7c — no cell: the object is the bytes at `byte_at`.
                args.push_back(this_target ? ptr_val(n.type, this_target)
                                           : gptr_val(n.type, *byte_at));
                Ctrl fin = mk(Ctrl::KNewFinish); fin.place.slot = base;
                if (byte_at) fin.place.set_bytes(*byte_at, nullptr);
                fin.type = n.type;
                fin.flag = owns_alloc && byte_at;
                push(std::move(fin));
                enter_function(*n.callee, args);
            } else {
                reg_ = byte_at ? gptr_val(n.type, *byte_at) : ptr_val(n.type, base);
            }
            return;
        }
        Ctrl k = mk(Ctrl::KNewCtorArg); k.node = &n; k.idx = baseIdx;
        k.base_idx = baseIdx; k.place.slot = base;
        if (byte_at) k.place.set_bytes(*byte_at, nullptr);
        k.flag = owns_alloc && byte_at;
        // stash this_target in held.payload as a Value* so KNewFinish/enter
        // can target it (placement reuses an existing slot). #2300 T7c — a
        // byte object (no cell) stashes its address.
        Value tv;
        if (this_target) tv.payload = this_target;
        else tv.payload = *byte_at;
        k.held = tv;
        push(std::move(k));
        push(ev(construct_arg(n, baseIdx)));
    }
    void run_complete_destruction(Value* cell) {
        run_complete_destruction(cell, cell ? cell->type : nullptr);
    }
    // #2300 T7c-2c — the destruction of an object of type `t` in bytes at
    // `g` (a delete-expression's): a class's destructor on its address
    // (a byte class is not polymorphic: its static type is its dynamic
    // type, and it has no virtual base), an array's elements in reverse
    // order. A class without a destructor body has nothing to run.
    // #2300 T7c-2c review r1 F2 — copy-construct the object of class `t` at
    // `dst` from the one at `src` with its copy constructor (`T(const T&)`
    // or `T(T&)`), run to completion now. False when the class has no copy
    // constructor with a body (copied as its bits by the caller).
    bool copy_construct_bytes(TypePtr t, GuestAddr dst, GuestAddr src) {
        if (!t || t->kind != TypeKind::Struct || !t->class_def) return false;
        Class* sc = t->class_def;
        for (const Function* m : sc->methods) {
            if (!m || m->owning_class != sc || !m->is_constructor || !m->body
                || m->params.size() != 2 || !m->params[1])
                continue;
            TypePtr pt = m->params[1]->type;
            if (!pt || pt->kind != TypeKind::Reference || pt->ref_is_rvalue
                || !pt->pointee || pt->pointee->kind != TypeKind::Struct
                || pt->pointee->class_def != sc)
                continue;
            default_init_bytes(dst, t, NsdmiMode::CtorOwned, false);
            std::vector<Value> args;
            args.push_back(gptr_val(m->params[0]->type, dst));
            args.push_back(gptr_val(pt, src));
            Machine sub(*this, Nested{});
            sub.run_entry(*m, std::move(args));
            return true;
        }
        return false;
    }
    void destroy_bytes(GuestAddr g, TypePtr t) {
        if (!t) return;
        if (t->kind == TypeKind::Array) {
            const std::uint64_t es = static_cast<std::uint64_t>(
                type_byte_size(module_->target, t->array.elem));
            for (std::uint64_t i = t->array.size; i > 0; --i) {
                GuestAddr e = g;
                e.addr += (i - 1) * es;
                destroy_bytes(e, t->array.elem);
            }
            return;
        }
        if (t->kind != TypeKind::Struct || !t->class_def) return;
        const Class* cls = t->class_def;
        auto run_dtor = [&](const Class* c, GuestAddr at, bool subobject) {
            for (Function* m : c->methods) {
                if (!m || !m->is_destructor || m->owning_class != c || !m->body)
                    continue;
                Machine sub(*this, Nested{});
                if (subobject) {
                    // #2300 T7d-3 — a virtual base of the complete `cls`
                    // object at `g` (its construction context, Q4 a).
                    sub.pending_cctx_class_ = cls;
                    sub.pending_cctx_addr_ = g;
                }
                sub.run_entry(*m, {gptr_val(m->params.empty() ? nullptr
                                                                : m->params.front()->type,
                                            at)});
                return;
            }
        };
        // (#2300 T7d-3 review r1 F1 — the complete-object destructor
        // destroys the virtual bases itself.)
        run_dtor(cls, g, false);
    }
    // #1149 — the exception object's dynamic type lives on the unwind
    // register (`Unwind::thrown_type`), not on the `Value`, so the
    // caller passes it in rather than trusting `cell->type`.
    void run_complete_destruction(Value* cell, TypePtr dyn_t) {
        if (!cell || !dyn_t) return;
        if (dyn_t->kind != TypeKind::Struct) return;
        Class* dyn = dyn_t->class_def;
        if (!dyn) return;
        auto own_dtor = [](Class* c) -> Function* {
            for (Function* m : c->methods)
                if (m && m->is_destructor && m->owning_class == c) return m;
            return nullptr;
        };
        auto invoke = [&](Function* d) {
            if (!d || !d->body) return;
            Value this_arg;
            this_arg.type = d->params.empty() ? nullptr : d->params.front()->type;
            this_arg.payload = cell;
            Machine sub(*this, Nested{});
            sub.run_entry(*d, {std::move(this_arg)});
        };
        // (#2300 T7d-3 review r1 F1 — the complete-object destructor
        // destroys the virtual bases itself.)
        invoke(own_dtor(dyn));
    }

    // #1149 — the exception object's three refcount primitives. A
    // record is born with one reference (the holder that made it) and
    // dies on the release that takes the count to zero: the dynamic
    // type comes off the RECORD, never off the `Value`, because the
    // value carries the static image the unwind register held.
    ExcObject* new_exception_object(const Value& v, TypePtr dyn_t) {
        std::size_t idx;
        if (!free_exception_objects_.empty()) {
            idx = free_exception_objects_.back();
            free_exception_objects_.pop_back();
            exception_objects_[idx] = std::make_unique<ExcObject>();
        } else {
            idx = exception_objects_.size();
            exception_objects_.push_back(std::make_unique<ExcObject>());
        }
        ExcObject* o = exception_objects_[idx].get();
        o->type = dyn_t;
        o->refs = 1;
        // #2300 T7d-4 — an exception object of a scalar type (an
        // arithmetic, enumeration, pointer or pointer-to-member type:
        // [except.throw]/3 decays an array or function operand) is bytes
        // too: an `Exception` block of the thrown type, initialised from
        // the operand ([except.throw]/3: copy-initialisation).
        if (dyn_t && dyn_t->kind != TypeKind::Struct && byte_repr(dyn_t)
            && (v.type || v.payload.index() != 0)) {
            Value sv = v;
            if (sv.type && sv.type->kind == TypeKind::Reference) {
                Place rp;
                if (place_of_ptr(sv, pointee_of(sv.type), rp)) sv = load_from(rp, nullptr);
            }
            o->at = gmem().allocate(
                static_cast<std::uint64_t>(type_byte_size(module_->target, dyn_t)),
                static_cast<std::uint64_t>(type_byte_align(module_->target, dyn_t)),
                mem::BlockKind::Exception, dyn_t);
            store_object(dyn_t, o->at, narrow_arith(std::move(sv), dyn_t));
            return o;
        }
        if (dyn_t && dyn_t->kind == TypeKind::Struct && !byte_repr(dyn_t))
            refuse_no_layout(dyn_t->class_def);
        // #2300 T7d-4 review r1 S3 — user-reachable, so refusals, not
        // "internal": an operand cpplet could not type, and a scalar type
        // with no byte representation (a floating format with no
        // implementation, `__float128`).
        if (!dyn_t && (v.type || v.payload.index() != 0))
            boom("a thrown operand whose type cpplet could not determine"
                 " (an untyped expression): refused (#2300 T7d-4)");
        if (dyn_t && dyn_t->kind != TypeKind::Struct && !byte_repr(dyn_t))
            boom("an exception object of type " + render_type_or_unknown(dyn_t)
                 + ", which has no byte representation (a floating format with no"
                   " implementation): refused (#2300 T7d-4, Q9)");
        if (v.type || v.payload.index() != 0)
            boom("internal: an exception object of type " + render_type_or_unknown(dyn_t)
                 + " held as a host cell" " reached: no class object is a host cell since #2300 T7d-4 (stage 1 armed this bridge; report the program)");
        o->value = cells_of(v);
        return o;
    }
    static void exc_addref(ExcObject* o) { if (o) ++o->refs; }
    void exc_release(ExcObject* o) {
        if (!o || o->refs <= 0) return;
        if (--o->refs > 0) return;
        // The last holder let go: [except.throw]/4's destruction, run
        // exactly once, here and nowhere else.
        if (o->at.addr != 0) {   // #2300 T7c-2c review r1 F2 — in bytes
            destroy_bytes(o->at, o->type);
            gmem().release(o->at);
            o->at = GuestAddr{};
        } else {
            run_complete_destruction(&o->value, o->type);
        }
        // #2300 T7c review r3 — the handler temporaries' lifetime ended
        // with the object's: indeterminate (a read traps), kept alive.
        for (auto& t : o->converted) {
            t->set_indeterminate(true);
            dead_catch_temps_.push_back(std::move(t));
        }
        o->converted.clear();
        // #1156 — and the `exception_ptr` handle slot, if the object
        // ever had one, goes back to the free list HERE: this is the
        // one moment at which nothing can name the object any more.
        if (o->handle != 0) {
            const std::size_t slot = static_cast<std::size_t>(o->handle) - 1;
            if (slot < captured_exceptions_.size()
                && captured_exceptions_[slot] == o) {
                captured_exceptions_[slot] = nullptr;
                free_captured_slots_.push_back(slot);
            }
            o->handle = 0;
        }
        for (std::size_t i = 0; i < exception_objects_.size(); ++i) {
            if (exception_objects_[i].get() == o) {
                exception_objects_[i].reset();
                free_exception_objects_.push_back(i);
                break;
            }
        }
    }

    // #1149 — a handler is leaving, normally or by unwinding past its
    // #2300 T7d-4 review r1 S2 — a `catch (B* const& e)` handler's
    // temporary (the converted pointer) dies with the handler.
    void release_handler_temp(const Value& t) {
        if (is_gptr(t)) gmem().release(std::get<GuestAddr>(t.payload));
    }
    // `KPopException`: it drops the reference it took when it was
    // activated. Its `exception_ptr` handle, if `current_exception()`
    // made one, is NOT dropped here — that handle belongs to the
    // guest's `exception_ptr` object and dies with it.
    // #1149 — a `std::exception_ptr` handle (1-based, 0 == null) to
    // the object it holds a reference on, or null for a handle that is
    // null, out of range, or already released.
    ExcObject* captured_object(std::int64_t h) const {
        if (h <= 0 || static_cast<std::size_t>(h) > captured_exceptions_.size())
            return nullptr;
        return captured_exceptions_[static_cast<std::size_t>(h) - 1];
    }

    void pop_handler_exception() {
        if (active_exceptions_.empty()) return;
        ExcObject* o = active_exceptions_.back();
        active_exceptions_.pop_back();
        exc_release(o);
    }

    // The built-in violation diagnostic, used when the TU never included
    // <contracts> so there is no `__cpp_contracts_invoke` to route through.
    static std::string builtin_violation_text(const IrNode& n) {
        std::string msg = "contract violation: ";
        msg += (n.int_value == 0) ? "pre"
             : (n.int_value == 1) ? "post" : "contract_assert";
        msg += " ([P2900], C++26)";
        msg += loc_suffix(n);
        return msg;
    }

    // Write to the program's stderr the same way the
    // `__cpplet_write_stderr` intrinsic does — through the runtime host
    // when one is installed, straight to the host stream otherwise.
    void write_stderr_str(const std::string& s) {
        if (auto* h = shared_->runtime_host) {
            h->write_stderr(s.data(), static_cast<std::int64_t>(s.size()));
        } else {
            std::fwrite(s.data(), 1, s.size(), stderr);
            std::fflush(stderr);
        }
    }

    // C2 / P2900 — predicate already evaluated to `ok`. On failure, run the
    // handler (nested machine) and/or terminate per the TU semantic.
    void finish_contract(const IrNode& n, bool ok, bool predicate_threw) {
        const int sem = module_ ? module_->contracts_semantic : 2;
        if (sem == 0) return;
        if (ok && !predicate_threw) return;
        const bool call_handler = (sem == 1 || sem == 2);
        const bool terminate = (sem == 2 || sem == 3);
        bool handler_called = false;
        if (call_handler && module_) {
            Function* invoke = nullptr;
            for (auto& f : module_->functions)
                if (f && f->name == "__cpp_contracts_invoke") { invoke = f.get(); break; }
            if (invoke && invoke->body) {
                handler_called = true;
                // `(int kind, int semantic, int detection, const char*
                // comment, const char* file, int line)` (std/contracts):
                // each argument a value of its parameter's type, the two
                // strings static character blocks in bytes, as literals
                // are (#2300 T7d-4 — they were untyped host cells).
                // A program may declare its own `__cpp_contracts_invoke`:
                // one of another shape is refused, never served (#2300
                // T7d-4 review r1 S3: it was labelled internal).
                const std::string proto =
                    "the contract-violation handler protocol of std/contracts is"
                    " `void __cpp_contracts_invoke(int, int, int, const char*,"
                    " const char*, int)`";
                if (invoke->params.size() != 6)
                    boom("`__cpp_contracts_invoke` takes "
                         + std::to_string(invoke->params.size())
                         + " parameters: " + proto + " (refused)");
                auto param_t = [&](std::size_t i) -> TypePtr {
                    return invoke->params[i] ? invoke->params[i]->type : nullptr;
                };
                auto mk_int = [&](std::size_t i, std::int64_t v) {
                    Value r; r.type = param_t(i); r.payload = Wide::from_i64(v);
                    return r;
                };
                auto mk_cstr = [&](std::size_t i, const std::string& s) {
                    TypePtr pt = param_t(i);
                    TypePtr ct = pointee_of(pt);
                    if (!ct || ct->kind != TypeKind::Int || !byte_repr(ct)
                        || type_byte_size(module_->target, ct) != 1)
                        boom("`__cpp_contracts_invoke`'s parameter "
                             + std::to_string(i + 1) + " is no `const char*`: "
                             + proto + " (refused)");
                    auto key = std::make_pair(ct, s);
                    auto it = shared_->contract_texts.find(key);
                    if (it == shared_->contract_texts.end()) {
                        std::vector<std::uint64_t> units;
                        for (unsigned char ch : s) units.push_back(ch);
                        GuestAddr g = static_chars(ct, units);
                        gmem().seal(g);
                        it = shared_->contract_texts.emplace(std::move(key), g).first;
                    }
                    return gptr_val(pt, it->second);
                };
                const int sem_tag = (sem == 1) ? 2 : (sem == 2) ? 3 : 4;
                std::vector<Value> args;
                args.push_back(mk_int(0, n.int_value + 1));
                args.push_back(mk_int(1, sem_tag));
                args.push_back(mk_int(2, predicate_threw ? 2 : 1));
                args.push_back(mk_cstr(3, std::string(n.text)));
                args.push_back(mk_cstr(4, module_->source_file_path));
                args.push_back(mk_int(5, n.start_loc.line));
                Machine sub(*this, Nested{}); sub.run_entry(*invoke, args);
                if (!terminate) return;
            }
        }
        if (terminate) {
            if (handler_called) {
                Value zero; zero.payload = Wide::from_i64(0);
                uw_ = Unwind{Unwind::Throw, zero, {}, nullptr};
                unwinding_ = true;
                return;
            }
            throw std::runtime_error(builtin_violation_text(n));
        }
        // `observe` with no handler in the TU (#633). The handler branch
        // above already returned when it ran; getting here means the TU
        // never included <contracts>, so nothing has reported the
        // violation yet. P2900's observe semantic is "report, then
        // continue" — without this line observe is observably identical
        // to ignore, which defeats its log-and-continue rollout purpose.
        // Same text the terminating fallback throws with, so the only
        // difference between the two modes is that this one keeps going.
        // The `cpplet: ` prefix is the driver form (see
        // `Diagnostics::emit_tool_error`), spelled out here because this
        // one goes to the *program's* stderr through the runtime host
        // mid-run — it cannot be routed through the compiler's sink (#301).
        if (!handler_called)
            write_stderr_str("cpplet: " + builtin_violation_text(n) + "\n");
    }

    void push_loop_advance(const IrNode* loop) {
        push(mk_node(Ctrl::KLoopHead, loop));
        if (loop->kind == IrKind::For)
            push(mk_node(Ctrl::KForStep, loop));
    }

    // Does `n`'s subtree hold a `Label` named `label` at a spot a
    // `goto` may land on? Mirrors `push_goto_entry`'s traversal
    // exactly — the two must agree, since `push_goto_entry` only
    // descends after this said yes and a disagreement would leave
    // half-pushed frames on the control stack. Deliberately NOT
    // descended into: a `Try` (jumping into a try block or a handler
    // is ill-formed) and anything that is not a statement.
    static bool subtree_has_label(const IrNode* n, std::string_view label) {
        if (!n) return false;
        switch (n->kind) {
            case IrKind::Label:
                if (n->label_name == label) return true;
                return !n->children.empty()
                       && subtree_has_label(n->children[0].get(), label);
            case IrKind::Block:
                for (const auto& c : n->children)
                    if (subtree_has_label(c.get(), label)) return true;
                return false;
            case IrKind::While:
            case IrKind::DoWhile:
            case IrKind::For:
                return subtree_has_label(loop_body(n), label);
            case IrKind::If:
                for (std::size_t j = 1; j < n->children.size() && j < 3; ++j)
                    if (subtree_has_label(n->children[j].get(), label))
                        return true;
                return false;
            default:
                return false;
        }
    }

    // Resume execution AT the `Label` named `label` somewhere inside
    // `n`, pushing the frames every enclosing statement would have
    // pushed had control reached the label the ordinary way. This is
    // what makes a `goto` (and the switch dispatch chain's goto, i.e.
    // Duff's device — #587) able to enter a nested block or a loop
    // body: after the entered statement finishes, its enclosing loop
    // advances / its enclosing block exits exactly as usual.
    //
    // Returns false without pushing anything when the label is not in
    // `n`'s subtree. Every push is guarded by `subtree_has_label`
    // first, so a partial push can never be left behind.
    bool push_goto_entry(const IrNode* n, std::string_view label) {
        if (!n) return false;
        switch (n->kind) {
            case IrKind::Block: {
                const auto& ch = n->children;
                for (std::size_t j = 0; j < ch.size(); ++j) {
                    const IrNode* c = ch[j].get();
                    if (!subtree_has_label(c, label)) continue;
                    // Re-arm this scope, queue the statements AFTER
                    // the one we enter, then descend into it (pushed
                    // last, so it runs first).
                    push(mk_node(Ctrl::FScope, n));
                    for (std::size_t k = ch.size(); k-- > j + 1; )
                        if (ch[k]) push(xs(ch[k].get()));
                    if (c->kind == IrKind::Label && c->label_name == label) {
                        push(xs(c));
                    } else {
                        push_goto_entry(c, label);
                    }
                    return true;
                }
                return false;
            }
            case IrKind::While:
            case IrKind::DoWhile:
            case IrKind::For: {
                const IrNode* body = loop_body(n);
                if (!subtree_has_label(body, label)) return false;
                // Mirror the loop's own entry sequence, minus the
                // parts already behind us: a `do` runs its body then
                // tests (`KLoopHead`), a `while` / `for` re-arms
                // through `push_loop_advance` (which is also what runs
                // a `for`'s iteration-expression) — the same shape
                // `KLoopCheck` pushes for an ordinary iteration.
                push(mk_node(Ctrl::FLoop, n));
                if (n->kind == IrKind::DoWhile) {
                    push(mk_node(Ctrl::KLoopHead, n));
                } else {
                    push_loop_advance(n);
                }
                push_goto_entry(body, label);
                return true;
            }
            case IrKind::If: {
                for (std::size_t j = 1; j < n->children.size() && j < 3; ++j) {
                    const IrNode* br = n->children[j].get();
                    if (!subtree_has_label(br, label)) continue;
                    if (br->kind == IrKind::Label
                        && br->label_name == label) {
                        push(xs(br));
                    } else {
                        push_goto_entry(br, label);
                    }
                    return true;
                }
                return false;
            }
            case IrKind::Label: {
                if (n->label_name == label) { push(xs(n)); return true; }
                if (n->children.empty()) return false;
                return push_goto_entry(n->children[0].get(), label);
            }
            default:
                return false;
        }
    }
    static Ctrl mk_node(Ctrl::Tag t, const IrNode* n) {
        Ctrl c; c.tag = t; c.node = n; return c;
    }

    // #980 — up to 8 activation frames, innermost first. Each
    // `FActivation` records the callee (`callee`, for the name and
    // owning class — same spelling `CPPLET_TRACE_CALLS` prints) and,
    // since `enter_function` below parks it there, the CALL-SITE node:
    // `g_step_node` at the moment the call happened, which is a node in
    // the CALLER's own body. A null node means there was no guest call
    // — the entry activation (`enter_function`'s `is_entry`) — so that
    // frame reads "<entry>" instead of a stale or bogus location.
    std::string format_backtrace() const {
        std::string out;
        int shown = 0;
        for (auto it = ctrl_.rbegin(); it != ctrl_.rend() && shown < 8; ++it) {
            if (it->tag != Ctrl::FActivation || !it->callee) continue;
            out += "\n  #" + std::to_string(shown) + ' ';
            out += std::string(it->callee->name);
            if (it->callee->owning_class)
                out += " (owner=" + std::string(it->callee->owning_class->name) + ')';
            out += " called from ";
            out += it->node ? format_ir_loc(*it->node, g_loc_module)
                             : std::string("<entry>");
            ++shown;
        }
        return out;
    }

    // ---- the trampoline ----
    void trampoline() {
        // #980 — this Machine is the one stepping for as long as this
        // call lasts, so it owns `g_frame_dump` for that span; restoring
        // the PREVIOUS value (not just clearing it) on the way out is
        // what makes a nested Machine (global initialiser, dtor,
        // contract handler, `eval_standalone`) correctly hand the hook
        // back to whichever Machine resumes stepping after it returns.
        struct DumpGuard {
            std::function<std::string()> prev;
            ~DumpGuard() { g_frame_dump = std::move(prev); }
        } dump_guard{std::move(g_frame_dump)};
        g_frame_dump = [this] { return format_backtrace(); };
        // #2300 T7c-2b — a use of an indeterminate register (interp_ops)
        // is diagnosed as every trap is: location and frame stack.
        set_indeterminate_use_handler(&boom_fail());
        // Each iteration honours `suspended_` — a sync-intrinsic (yield /
        // join) sets it and the loop exits; the scheduler can then schedule
        // another thread or resume this one later.
        const FailFn& fail = boom_fail();
        while (!ctrl_.empty() && !suspended_) {
            // #906 — the one liveness probe. Counted here because this is
            // THE step of the machine: nothing the guest does advances
            // execution without passing through it, so a nonzero delta
            // across a scheduler run is proof the program ran.
            ++shared_->transitions;
            if (unwinding_) { unwind_one(); continue; }
            Ctrl c = std::move(ctrl_.back());
            ctrl_.pop_back();
            // #957 — park the node so a trap raised anywhere below can
            // name it. Only node-carrying tags update it: a
            // continuation without one keeps the node that scheduled
            // it, which is the honest answer to "where were we".
            if (c.node) g_step_node = c.node;
            switch (c.tag) {
                case Ctrl::EvalRV:   eval_rv(*c.node); break;
                case Ctrl::EvalPlace: eval_place(*c.node); break;
                case Ctrl::ExecStmt: exec_stmt(*c.node); break;

                case Ctrl::KConvert:
                    // #2300 T7d-1 review r4 — a cell pointer whose static
                    // type names the complete object it stands at proves
                    // that object's class before any conversion (a
                    // relabel included) leaves the type behind.
                    if (c.aux) prove_pointer(reg_, c.aux->type);
                    if (c.idx == 6) {
                        const auto cls_of = [](TypePtr t) -> const Class* {
                            while (t && (t->kind == TypeKind::Pointer
                                         || t->kind == TypeKind::Reference))
                                t = t->pointee;
                            return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
                        };
                        // #2300 T7d-3 — a byte address moves to the virtual
                        // base's subobject the object's vtable places
                        // (`upcast`); a null pointer stays null.
                        if (is_gptr(reg_)) {
                            reg_.payload = upcast(std::get<GuestAddr>(reg_.payload),
                                                  cls_of(c.aux ? c.aux->type : nullptr),
                                                  cls_of(c.type),
                                                  "a conversion to a virtual base");
                            reg_.type = c.type;
                            break;
                        }
                        // #2300 T7d-1 review r3 — a host cell's pointer keeps
                        // naming the whole object; its anchor follows
                        // (`virtual_step_anchor`).
                        virtual_step_anchor(reg_, cls_of(c.aux ? c.aux->type : nullptr),
                                            cls_of(c.type));
                        reg_.type = c.type;
                        break;
                    }
                    if (c.idx == 2 || c.idx == 3) {
                        // #2300 T7c (#2065) — the derived <-> base
                        // adjustment: a byte address moves by the base
                        // subobject's offset (checked against its
                        // allocation: a base -> derived cast of a pointer
                        // that names no such base leaves it); a null
                        // pointer stays null; a host-cell pointer is
                        // relabelled (cells keep the lazy remap).
                        const std::int64_t d = c.idx == 2
                            ? static_cast<std::int64_t>(c.base_idx)
                            : -static_cast<std::int64_t>(c.base_idx);
                        if (c.type && c.type->member_of) {
                            // #2300 T7c-2a — [conv.mem]/2 and its static_cast
                            // inverse: a member pointer moves by the base
                            // subobject's offset (a data member's offset, a
                            // member function's `this` adjustment); null
                            // stays null.
                            MemberPtr m = member_ptr_value(reg_, c.type);
                            if (!m.is_null()) m.delta += d;
                            reg_.clear_meta();
                            reg_.payload = m;
                        } else if (auto* g = std::get_if<GuestAddr>(&reg_.payload)) {
                            GuestAddr a = *g;
                            gmem().check_arith(a, d, 1, "derived-to-base conversion", fail);
                            a.addr = wrap_addr(a.addr + static_cast<std::uint64_t>(d));
                            reg_.payload = a;
                        } else if (Value* const* cp = std::get_if<Value*>(&reg_.payload);
                                   cp && *cp && reg_.obj_root()) {
                            // #2300 T7d-1 review r1 — a host-cell pointer
                            // keeps naming the whole object; its #645 anchor
                            // records WHICH subobject it reached, so the
                            // subobject of a repeated base it designates
                            // stays known (`resolve_subobject`).
                            TypePtr to = c.type;
                            while (to && (to->kind == TypeKind::Pointer
                                          || to->kind == TypeKind::Reference))
                                to = to->pointee;
                            // The class is proven only if the source's was:
                            // an anchor rebuilt from a place (no class) may
                            // name the whole cell where the pointer named a
                            // base subobject, and `off + d` from it is no
                            // position at all.
                            reg_.set_anchor(reg_.obj_root(), reg_.obj_off() + d,
                                            reg_.obj_cls() && to
                                                    && to->kind == TypeKind::Struct
                                                ? to->class_def : nullptr);
                        }
                        reg_.type = c.type;
                        break;
                    }
                    // #2300 T7c — `__builtin_bit_cast` to or from a CLASS
                    // (#2347): the object representation, through bytes.
                    if (c.flag && c.type
                        && (c.type->kind == TypeKind::Struct
                            || (c.aux && c.aux->type
                                && c.aux->type->kind == TypeKind::Struct))) {
                        reg_ = bit_cast_object(reg_, c.aux ? c.aux->type : reg_.type,
                                               c.type);
                        break;
                    }
                    // #2293 / #2325 — the source is read in its operand
                    // node's static type (`aux`; null for a synthesised
                    // bool test).
                    reg_ = convert(reg_, c.type, c.flag,
                                   c.aux ? c.aux->type : nullptr);
                    break;
                case Ctrl::KDynCast: {
                    // #624 — reg_ holds the operand pointer. Check the
                    // pointee's DYNAMIC class (the same identity
                    // virtual dispatch reads) against the target:
                    // success iff the target IS the dynamic class or a
                    // public base of it ([expr.dynamic.cast]/5); a
                    // null target (`dynamic_cast<void*>`) always
                    // succeeds to the most-derived object. Null in →
                    // null out. No address adjustment: a base-
                    // subobject pointer already points at the whole
                    // object in the tagged-value model.
                    const IrNode& dn = *c.node;
                    // #2300 T7d-2b — a byte object: [expr.dynamic.cast]/7-8
                    // over its layout. The most-derived object is at
                    // offset-to-top from the operand; `void*` is it; else
                    // the unique T the source is a public base of (a
                    // downcast), else the unique public T of the complete
                    // object when the source is a public base of it (a
                    // cross cast).
                    if (byte_object(reg_)) {
                        const Class* src = dn.children.empty() || !dn.children[0]
                                               ? nullptr
                                               : pointee_class_of(dn.children[0]->type);
                        GuestAddr g = std::get<GuestAddr>(reg_.payload);
                        const GuestMemory::VTableRecord& r = dynamic_of(g, src, "dynamic_cast");
                        GuestAddr most = g;
                        most.addr = wrap_addr(g.addr - static_cast<std::uint64_t>(r.offset));
                        const Class* tgt = dn.class_ref;
                        std::int64_t found = 0;
                        bool hit = false;   // (an offset may be negative: a construction group's)
                        if (!tgt) {
                            hit = true;
                        } else {
                            // #2300 T7d-3 — the most-derived object's
                            // virtual bases where its vtable places them.
                            std::vector<SubObj> ts;
                            subobjects_dynamic(r, tgt, ts, "dynamic_cast");
                            std::vector<SubObj> sc;
                            subobjects_dynamic(r, src, sc, "dynamic_cast");
                            int down = 0;
                            std::int64_t down_at = -1;
                            for (const SubObj& t : ts) {
                                // The source subobject is inside this `T`
                                // when it is a public `src` subobject of the
                                // `T` at `t.off`: its own non-virtual tree,
                                // and the virtual bases it shares.
                                std::vector<SubObj> ss;
                                subobjects_dynamic(r, src, ss, "dynamic_cast", tgt, t.off);
                                for (const SubObj& s : ss)
                                    if (s.pub && s.off == r.offset) { ++down; down_at = t.off; break; }
                            }
                            if (down == 1) {
                                found = down_at;
                                hit = true;
                            } else {
                                bool src_pub = false;
                                for (const SubObj& s : sc)
                                    if (s.off == r.offset && s.pub) src_pub = true;
                                if (src_pub && ts.size() == 1 && ts[0].pub) {
                                    found = ts[0].off;
                                    hit = true;
                                }
                            }
                        }
                        if (!hit) {
                            if (dn.int_value == 1) {
                                const IrNode* thr = dn.children.size() >= 2
                                                        ? dn.children[1].get() : nullptr;
                                if (!thr) boom("dynamic_cast to reference failed "
                                               "(std::bad_cast)");
                                push(ev(thr));
                                break;
                            }
                            Value nv; nv.type = dn.type;
                            nv.payload = static_cast<Value*>(nullptr);
                            reg_ = nv;
                            break;
                        }
                        GuestAddr out = most;
                        out.addr = wrap_addr(most.addr + static_cast<std::uint64_t>(found));
                        reg_ = gptr_val(dn.type, out);
                        break;
                    }
                    const Value operand = reg_;
                    Value* ptr = cell_of_receiver(reg_);
                    bool ok = false;
                    if (ptr) {
                        Class* dyn = dynamic_class_of(ptr);
                        Class* tgt = dn.class_ref;
                        ok = dyn && (!tgt || tgt == dyn
                                      || is_public_base_of(tgt, dyn));
                    }
                    if (dn.int_value == 1 && !ok) {
                        // #808 — the reference form has no null to
                        // return: [expr.dynamic.cast]/9 requires a
                        // THROWN std::bad_cast, which must unwind and
                        // be catchable by `catch (std::bad_cast&)`,
                        // `catch (std::exception&)` (the base walk in
                        // `catch_matches`) and `catch (...)` alike.
                        //
                        // The lowerer attached the failure path as a
                        // second child — a `Throw` whose `type` is the
                        // interned Struct(std::bad_cast). Raise it the
                        // way `__cpplet_rethrow_exception` does: seed
                        // the unwind register with a real object of
                        // that type, and the existing machinery
                        // (unwind_one / FTry / catch_matches) handles
                        // matching, binding and destructors unchanged.
                        // `bad_cast` has no data members and a trivial
                        // ctor, so `default_value` IS a complete,
                        // correct object; its dynamic type — what
                        // handler matching reads — is `Value::type`.
                        const IrNode* thr = dn.children.size() >= 2
                                                ? dn.children[1].get()
                                                : nullptr;
                        // #2300 T7d-2b — the constructed `throw bad_cast()`.
                        if (thr) {
                            push(ev(thr));
                            break;
                        }
                        // <typeinfo> absent: no bad_cast class exists
                        // to throw. Abort loudly rather than hand back
                        // a wrong object.
                        boom("dynamic_cast to reference failed "
                             "(std::bad_cast)");
                    }
                    // #2300 T7d-2b — an operand that is a BYTE address into a
                    // placed cell (a byte-class base of a placed virtual-base
                    // object) answers a byte address: the placed object's
                    // start plus the target's offset in the dynamic class.
                    if (ok && is_gptr(operand)) {
                        GuestAddr g = std::get<GuestAddr>(operand.payload);
                        std::uint64_t in = 0;
                        if (gmem().overlay_containing(g, in)) {
                            Class* dyn = dynamic_class_of(ptr);
                            const Class* tgt = dn.class_ref;
                            std::int64_t off = 0;
                            if (tgt && tgt != dyn
                                && !base_subobject_offset(module_->target, dyn, tgt, off))
                                boom("internal: a dynamic_cast of a placed host-cell `"
                                     + std::string(dyn ? dyn->name : "?") + "` object to `"
                                     + std::string(tgt->name) + "`, reached through a "
                                     "virtual base (a class with a virtual base is bytes "
                                     "since #2300 T7d-3)");
                            g.addr = wrap_addr(g.addr - in + static_cast<std::uint64_t>(off));
                            reg_ = gptr_val(dn.type, g);
                            break;
                        }
                    }
                    Value out_v;
                    out_v.type = dn.type;
                    out_v.payload = ok ? ptr : static_cast<Value*>(nullptr);
                    reg_ = out_v;
                    break;
                }
                case Ctrl::KTypeId: {
                    // #626 runtime form — reg_ holds a pointer to the
                    // polymorphic glvalue; identity is its DYNAMIC
                    // class's name. typeid on a null glvalue is
                    // std::bad_typeid ([expr.typeid]/3) — loud abort
                    // until #568's throw machinery is std-complete.
                    const IrNode& dn = *c.node;
                    // #2300 T7d-2b — [expr.typeid]/3: `typeid(*p)` of a null
                    // `p` throws the constructed std::bad_typeid the
                    // lowering attached; any other null glvalue traps.
                    auto* np = std::get_if<Value*>(&reg_.payload);
                    if (np && !*np) {
                        if (dn.children.size() >= 2 && dn.children[1]) {
                            push(ev(dn.children[1].get()));
                            break;
                        }
                        boom("typeid of null glvalue (std::bad_typeid)");
                    }
                    const Class* dyn = nullptr;
                    if (byte_object(reg_)) {
                        const Class* sc = dn.children.empty() || !dn.children[0]
                                              ? nullptr
                                              : pointee_class_of(dn.children[0]->type);
                        dyn = dynamic_of(std::get<GuestAddr>(reg_.payload), sc,
                                         "typeid").complete;
                    } else {
                        dyn = dynamic_class_of(cell_of_receiver(reg_));
                    }
                    if (!dyn) boom("typeid: receiver isn't a class object");
                    reg_ = gptr_val(dn.type, rtti_object(dyn->name, dn.class_ref));
                    break;
                }
                case Ctrl::KLToR: {
                    CPPLET_REJECT_ONE_PAST(reg_place_, "read");
                    if (reg_place_.bytes) {   // #2300 T7a
                        if (reg_place_.bit_width   // #2300 T7c — a bit-field
                            || !gmem().load_scalar_fast(reg_place_.btype(),
                                                        reg_place_.gaddr(), reg_)) {
                            reg_ = load_from(reg_place_, c.node);
                            // #2300 T7c-2c — the w61 relocating read: the
                            // image IS the slot's object, which its
                            // consumer's object must be (a lent slot).
                            if (c.node && c.node->kind == IrKind::VarRef
                                && c.node->var_ref
                                && c.node->var_ref->relocated_by_read)
                                if (ObjectImage* img = get_image_if(&reg_.payload)) {
                                    img->built_at = reg_place_.gaddr().addr;
                                }
                        }
                        if (c.type && c.type->kind == TypeKind::Pointer
                            && (is_gptr(reg_)
                                || std::holds_alternative<Value*>(reg_.payload))) {
                            check_relabel(reg_, c.type);   // #2065
                            reg_.type = c.type;
                        }
                        break;
                    }
                    // w61 — the one read of a funnel slot whose object
                    // the consumer takes (`Variable::relocated_by_read`)
                    // MOVES it out: a `ValueList` move keeps the cells a
                    // class's pointers into its own storage name; every
                    // hop to the consumer's field moves too.
                    if (c.node && c.node->kind == IrKind::VarRef
                        && c.node->var_ref
                        && c.node->var_ref->relocated_by_read
                        && reg_place_.slot && !reg_place_.view
                        && !reg_place_.slot->is_indeterminate()
                        && holds_list(
                               reg_place_.slot->payload)) {
                        Value* s = reg_place_.slot;
                        reg_ = std::move(*s);
                        s->payload = ValueList{};
                        break;
                    }
                    reg_ = read_through(c.node, reg_place_.slot);
                    // #685 — reading a union member reinterprets the
                    // storage the last write left: same object, other
                    // member's type. Scalar↔scalar only; the shared
                    // slot holds ONE member's shape, so reading a
                    // class-typed member after a scalar was stored
                    // (or vice versa) has nothing to reinterpret —
                    // that read is undefined anyway ([class.union]/1)
                    // and the raw slot is the least surprising answer.
                    if (reg_place_.view)
                        reg_ = union_view(reg_, reg_place_.view);
                    // #645 — the value copied out of a slot carries the
                    // SLOT's type, i.e. the variable's declared type. A
                    // pointer-to-pointer cast (`(char*)p`) is lowered as
                    // a pure type-restamp on this LValueToRValue node —
                    // no `Convert` — so for a pointer read the node's
                    // static type is the authority on what the value now
                    // points at, and pointer arithmetic has to step in
                    // THAT type's units.
                    if (c.type && c.type->kind == TypeKind::Pointer
                        && (std::holds_alternative<Value*>(reg_.payload)
                            || is_gptr(reg_))) {
                        check_relabel(reg_, c.type);   // #2065
                        reg_.type = c.type;
                    }
                    break;
                }
                case Ctrl::KAddrOf:
                    // #645 — `&x` is where a place's byte position
                    // becomes a pointer's (#2300 T7a: or the place IS an
                    // address).
                    if (reg_place_.bytes && reg_place_.btype()
                        && reg_place_.btype()->kind == TypeKind::Struct) {
                        const Class* pc = pointee_class_of(c.type);
                        if (pc && pc != reg_place_.btype()->class_def)
                            check_class_relabel(reg_place_.btype()->class_def, pc);
                    }
                    if (reg_place_.bit_width)   // #2300 T7c — [expr.unary.op]/5
                        boom("internal: the address of a bit-field was taken "
                             "(it has none; a lowering that needs the object "
                             "once must hold the containing object's)");
                    reg_ = addr_of(reg_place_, c.type);
                    break;
                case Ctrl::KDeref: {
                    if (is_gptr(reg_)) {   // #2300 T7a
                        Place pl;
                        place_of_ptr(reg_, c.type, pl);
                        reg_ = load_from(pl, nullptr);
                        break;
                    }
                    // #2300 T7d-4 review r1 S1 — a function pointer never
                    // reaches the VALUE dereference: the lowering yields
                    // `*fp` as a place (the function lvalue, `KDerefPlace`),
                    // and every value use of it decays back there. (Stage
                    // 0d's arm here survived every test and probe.)
                    if (std::holds_alternative<Function*>(reg_.payload))
                        boom("internal: a function pointer dereferenced as a"
                             " data value (#2300 T7d-4; report the program)");
                    auto* p = std::get_if<Value*>(&reg_.payload);
                    if (!p || !*p) boom("null pointer deref");
                    refuse_char_view_of_cell(reg_, *p, fail);   // #2300 T7c
                    reg_ = **p; break;
                }
                case Ctrl::KFieldBase:
                    enter_field_place(*c.node, c.node->field_index);
                    break;
                case Ctrl::KMemPtrIdx: {
                    // #611 — the member-pointer operand has been
                    // evaluated (its offset, #2300 T7c-2a); now evaluate
                    // the object as a place and enter the member.
                    Ctrl kb = mk(Ctrl::KMemPtrBase);
                    kb.node = c.node; kb.held = reg_;
                    push(std::move(kb));
                    push(evp(c.node->children[0].get()));
                    break;
                }
                case Ctrl::KMemPtrBase: {
                    // #2300 T7c-2a — the member a pointer to data member
                    // designates is at its byte offset in the object of
                    // the class the pointer's type names (the operand's
                    // own type: the offset is relative to it; the access's
                    // `class_ref` when the operand is untyped). A null one
                    // is undefined to apply ([expr.mptr.oper]/4).
                    const IrNode& mn = *c.node;
                    TypePtr pmt = mn.children.size() > 1 && mn.children[1]
                                      ? mn.children[1]->type : nullptr;
                    while (pmt && pmt->kind == TypeKind::Reference) pmt = pmt->pointee;
                    const Class* pmc = pmt && pmt->member_of ? pmt->member_of
                                                             : mn.class_ref;
                    const MemberPtr m = member_ptr_value(c.held, pmt);
                    if (m.is_null())
                        boom("access through a null pointer to member");
                    TypePtr mt = mn.type;
                    while (mt && mt->kind == TypeKind::Reference) mt = mt->pointee;
                    CPPLET_REJECT_ONE_PAST(reg_place_, "member access");
                    if (reg_place_.bytes) {
                        // The object is converted to the pointer's class
                        // first (a member pointer of a base applied to a
                        // derived object: the base subobject).
                        GuestAddr g = reg_place_.gaddr();
                        TypePtr ot = reg_place_.btype();
                        while (ot && ot->kind == TypeKind::Reference) ot = ot->pointee;
                        // #2300 T7d-3 — through a virtual base too.
                        if (pmc && ot && ot->kind == TypeKind::Struct
                            && ot->class_def != pmc && up_path(ot->class_def, pmc).found)
                            g = upcast(g, ot->class_def, pmc, "a pointer-to-member access");
                        gmem().check_arith(g, m.delta, 1, "pointer-to-member access",
                                           fail);
                        g.addr = wrap_addr(g.addr + static_cast<std::uint64_t>(m.delta));
                        reg_place_ = byte_place(g, mt);
                        break;
                    }
                    enter_member_at_offset(mn, pmc, m.delta, mt);
                    break;
                }
                case Ctrl::KSubIndex: {
                    const IrNode& sn = *c.node;
                    const IrNode& base_n = *sn.children[0];
                    TypePtr bp = base_n.type;
                    if (bp && bp->kind == TypeKind::Reference && bp->pointee)
                        bp = bp->pointee;
                    bool is_array = (bp && bp->kind == TypeKind::Array);
                    Ctrl sb = mk(Ctrl::KSubBase); sb.held = reg_; sb.flag = is_array;
                    sb.aux = &sn;   // #2300 T7a — the element type
                    push(std::move(sb));
                    if (is_array) push(evp(&base_n)); else push(ev(&base_n));
                    break;
                }
                case Ctrl::KSubBase: {
                    std::int64_t idx = to_int(c.held);
                    if (c.flag && reg_place_.bytes) {
                        // #2300 T7a — an array in bytes: element `idx` is
                        // `idx * sizeof(elem)` bytes in; `idx == N` is the
                        // one-past-the-end place ([expr.add]/4, #921).
                        const Place base_pl = reg_place_;
                        TypePtr at = base_pl.btype();
                        if (!at || at->kind != TypeKind::Array)
                            boom("Subscript base isn't an array value");
                        if (idx < 0 || static_cast<std::uint64_t>(idx) > at->array.size)
                            boom("Subscript index out of range");
                        const std::int64_t es =
                            type_byte_size(module_->target, at->array.elem);
                        GuestAddr e = base_pl.gaddr();
                        e.addr += static_cast<std::uint64_t>(idx * es);
                        reg_place_ = byte_place(e, at->array.elem);
                        reg_place_.one_past =
                            static_cast<std::uint64_t>(idx) == at->array.size;
                        break;
                    }
                    if (!c.flag && is_gptr(reg_)) {
                        // #2300 T7a — `p[i]` through a byte address is
                        // `*(p + i)`: the step is checked against the
                        // allocation ([expr.add]/4), the access by the
                        // place's consumer.
                        TypePtr et = c.aux ? c.aux->type : nullptr;
                        while (et && et->kind == TypeKind::Reference) et = et->pointee;
                        if (!et) et = pointee_of(reg_.type);
                        const std::int64_t es = type_byte_size(module_->target, et);
                        if (es <= 0) boom("Subscript through a pointer to an incomplete type");
                        GuestAddr g = std::get<GuestAddr>(reg_.payload);
                        gmem().check_arith(g, idx, es, "Subscript", fail);
                        g.addr = wrap_addr(g.addr + static_cast<std::uint64_t>(idx * es));
                        Value ep = gptr_val(reg_.type, g);
                        place_of_ptr(ep, et, reg_place_);
                        break;
                    }
                    if (c.flag) {
                        const Place base_pl = reg_place_;
                        auto* elems = get_list_if(&base_pl.slot->payload);
                        if (!elems) boom("Subscript base isn't an array value");
                        // #921 — `idx == size` is the one-past-the-end
                        // position, and [expr.add]/4 makes FORMING it
                        // well-defined: `&a[N]` is how `end()` is
                        // spelled, and without it no container over a
                        // raw array can express its own end. Reading or
                        // writing through it still traps — see
                        // `Place::one_past` and the guards at every
                        // consumer other than `KAddrOf`. The pointer
                        // branch below has always allowed the same
                        // position (`check_ptr_bounds` accepts
                        // `off + idx == count`); this makes the array
                        // branch agree.
                        if (idx < 0 || static_cast<std::size_t>(idx) > elems->size())
                            boom("Subscript index out of range");
                        const bool past_end =
                            static_cast<std::size_t>(idx) == elems->size();
                        // `&(*elems)[size]` would be undefined in the
                        // HOST; `data() + size` is the well-defined
                        // one-past-the-end pointer.
                        Value* cell =
                            elems->data() + static_cast<std::size_t>(idx);
                        reg_place_ = Place{cell, nullptr, 0};
                        reg_place_.one_past = past_end;
                        // #645 — `a[i]` is `i * sizeof(elem)` bytes into
                        // the array's own position.
                        const Type* at = base_pl.slot->type;
                        const std::int64_t es =
                            (at && at->kind == TypeKind::Array)
                                ? type_byte_size(module_->target, at->array.elem) : -1;
                        if (es > 0) {
                            reg_place_.root = anchor_root(base_pl);
                            reg_place_.off = anchor_off(base_pl) + idx * es;
                        }
                        // #2300 T7d-1 review r4 — an element is a
                        // most-derived object: of a dynamic class type,
                        // the anchor proves its class (`prove_complete`).
                        if (!past_end && at && at->kind == TypeKind::Array)
                            prove_complete(reg_place_, at->array.elem);
                    } else {
                        auto* tgt = std::get_if<Value*>(&reg_.payload);
                        if (!tgt || !*tgt) boom("Subscript on null pointer");
                        // #452 — `p[i]` off the end used to index straight
                        // off the host `Value*`, walking past the block's
                        // buffer into unrelated interpreter state.
                        check_ptr_bounds(reg_, *tgt, idx, "Subscript", fail);
                        reg_place_ = place_at(*tgt + idx, reg_);
                        if (idx != 0) reg_place_.cls = nullptr;   // another element
                        const std::int64_t es = ptr_elem_bytes(module_->target, reg_.type);
                        if (reg_place_.root && es > 0) reg_place_.off += idx * es;
                        else reg_place_ = Place{*tgt + idx, nullptr, 0};
                        prove_deref_place(reg_place_, pointee_of(reg_.type));
                    }
                    break;
                }
                case Ctrl::KMaterialize: {
                    drop_result_lends(c.lend_mark);   // #2300 T7c-2c
                    const IrNode& mn = *c.node;
                    Value v = std::move(reg_);  // #1941 — see KVarBind
                    check_relabel(v, mn.type);   // #2065
                    if (mn.type) v.type = mn.type;
                    // #2175 — a temporary a namespace-scope REFERENCE's
                    // initialiser binds has static storage
                    // ([class.temporary]/6): its slot is the stable
                    // Shared cell `construct_slot` / `var_slot` use for
                    // the same flag, not the nested evaluation's env.
                    // So has one a function-scope static / thread_local
                    // reference binds (`wrap_static_local_once`), and
                    // `var_slot`'s order decides the cell: per thread
                    // first, then per process.
                    // #2300 T7b — a temporary of byte-representable type is
                    // a local of the frame (or of its static / thread-local
                    // block): `&temp` is an address in the caller's frame.
                    Place bp;
                    if (!(mn.type && mn.type->kind == TypeKind::Function)
                        && var_bytes(mn.var_ref, bp)) {
                        store_var_bytes(bp, std::move(v));
                        note_byte_live(mn.var_ref);   // #2300 T7c-2c
                        arm_ctor_progress(mn);
                        reg_place_ = bp;
                        break;
                    }
                    Value* cell = nullptr;
                    if (mn.type && mn.type->kind == TypeKind::Function) {
                        auto* fn = std::get_if<Function*>(&v.payload);
                        if (!fn || !*fn) boom("binding a null function reference");
                        auto& stable = shared_->function_designators[*fn];
                        if (!stable) stable = std::make_unique<Value>(std::move(v));
                        cell = stable.get();
                    } else if (mn.var_ref && (mn.var_ref->is_static
                                              || mn.var_ref->is_thread_local)) {
                        cell = var_slot(mn.var_ref);
                        *cell = std::move(v);
                    } else {
                        auto [it, _] = envs_.back().vars.insert_or_assign(
                            mn.var_ref, std::move(v));
                        cell = &it->second;
                    }
                    // #1184 — the store COMPLETES the temporary, so it
                    // arms the slot exactly as a returning ctor does:
                    // a `Materialize` is the other route that fills a
                    // full-expression slot, and a mixed conditional
                    // (#1000) reaches ONE slot through both.
                    arm_ctor_progress(mn);
                    reg_place_ = Place{cell, cell, 0};
                    break;
                }
                case Ctrl::KDerefPlace: {
                    if (is_gptr(reg_)) {   // #2300 T7a
                        place_of_ptr(reg_, c.type, reg_place_);
                        break;
                    }
                    // #2300 T7d-4 — `*fp`: the function lvalue (its place
                    // is its code address, `function_place`).
                    if (auto* f = std::get_if<Function*>(&reg_.payload)) {
                        if (!*f || !place_of_ptr(reg_, pointee_of(reg_.type), reg_place_))
                            boom("null pointer deref");
                        break;
                    }
                    auto* p = std::get_if<Value*>(&reg_.payload);
                    if (!p || !*p) boom("null pointer deref");
                    refuse_char_view_of_cell(reg_, *p, fail);   // #2300 T7c
                    // An array and its first element have the same
                    // address, but distinct interpreter cells. Casting
                    // the decayed element pointer back to that array
                    // must recover its object cell before subscripting.
                    Value* root = reg_.obj_root();
                    if (c.type && c.type->kind == TypeKind::Array
                        && root && root->type == c.type && reg_.obj_off() == 0) {
                        auto* elems = get_list_if(&root->payload);
                        if (elems && elems->data() == *p) {
                            reg_place_ = Place{root, root, 0};
                            break;
                        }
                    }
                    reg_place_ = place_at(*p, reg_);
                    prove_deref_place(reg_place_, c.type);
                    break;
                }
                case Ctrl::KReadPlace:
                    CPPLET_REJECT_ONE_PAST(reg_place_, "read");
                    reg_ = load_from(reg_place_, c.node);
                    break;
                case Ctrl::KConstructArg: {
                    c.args.push_back(std::move(reg_));  // w61 — see KLToR
                    if (c.idx + 1 < construct_arg_count(*c.node)) {
                        std::size_t next = c.idx + 1;
                        const IrNode* cn = c.node;
                        std::vector<Value> acc = std::move(c.args);
                        Ctrl k = mk(Ctrl::KConstructArg); k.node = cn;
                        k.idx = next; k.args = std::move(acc);
                        push(std::move(k));
                        push(ev(construct_arg(*cn, next)));
                    } else {
                        construct_enter(*c.node, c.args);
                    }
                    break;
                }
                case Ctrl::KConstructFinish:
                    // Ctor returned (void); yield the constructed temp.
                    // #1184 — the object now EXISTS, so arm its slot's
                    // "constructed" bit ([class.dtor]: only a fully
                    // constructed object is destroyed). Unwinding past
                    // this continuation — a ctor that threw — is exactly
                    // the case that must NOT arm it, and a scope-exit
                    // dtor stamped `ctor_progress_guard` for the same
                    // slot is then skipped. The same set #696 fills for
                    // named locals and array elements; only a slot the
                    // lowerer stamped is tracked, so an untracked
                    // temporary costs nothing here.
                    arm_ctor_progress(*c.node);
                    // #2175 — the temp lives where `construct_slot`
                    // built it: a static / thread_local one (a
                    // function-static reference's temporary) in its
                    // stable cell, never in the call frame's env; a
                    // placement's lent temp (#2097) in the storage.
                    if (Place bp; !c.place.slot && var_bytes(c.node->var_ref, bp)) {
                        reg_ = load_from(bp, nullptr);   // #2300 T7c
                        // #2300 T7d-2b — the image names the object the
                        // constructor built (`ObjectImage::built_at`): an
                        // object carrying a vptr may only become that same
                        // object (Q8, `store_class`), never a copy of it.
                        if (ObjectImage* img = get_image_if(&reg_.payload))
                            if (reg_.type && reg_.type->kind == TypeKind::Struct
                                && carries_vptr(reg_.type->class_def))
                                img->built_at = bp.gaddr().addr;
                    } else if (c.place.slot) {
                        reg_ = *c.place.slot;
                    } else if (c.node->var_ref->is_thread_local
                        || c.node->var_ref->is_static) {
                        reg_ = *var_slot(c.node->var_ref);
                    } else {
                        reg_ = envs_.back().vars[c.node->var_ref];
                    }
                    break;
                case Ctrl::KNewArrayPlace: {
                    Ctrl k = mk(Ctrl::KNewAlloc);
                    k.node = c.node; k.idx = 1; k.flag = true;
                    k.held = std::move(reg_);
                    push(std::move(k));
                    push(ev(c.node->children[0].get()));
                    break;
                }
                case Ctrl::KNewAlloc: {
                    const IrNode& nn = *c.node;
                    if (c.idx == 1) {   // new T[count]
                        std::int64_t cnt = to_int(reg_);
                        if (cnt < 0) boom("new[]: negative element count");
                        // #704 — same condition as the per-element
                        // ctor loop below: when it runs, every
                        // element's sibling NSDMIs are re-evaluated.
                        // #1047 — the leading elements a braced
                        // initializer covers are stored WHOLESALE by
                        // the lowerer, so neither the per-element
                        // default ctor below nor the storage build
                        // here may initialise them. The count can be a
                        // runtime value, so clamp.
                        std::int64_t skip =
                            static_cast<std::int64_t>(nn.new_array_init_count);
                        if (skip > cnt) skip = cnt;
                        TypePtr pe = nn.type->pointee;
                        if (!c.flag && byte_repr(pe)) {
                            // #2300 T7a — `new T[n]` of a scalar is a
                            // block of bytes. Default-initialised elements
                            // are indeterminate ([dcl.init]/7.3), so their
                            // bytes start uninitialised; any initializer
                            // (`()`, `{...}`: the lowerer stamps the New)
                            // value-initialises what it does not cover.
                            // #2300 T7d-2b review r1 B2 — an array of a
                            // class with no default constructor is
                            // ill-formed and diagnosed by the lowering
                            // (`deferred_error_sites`); std/memory's
                            // `allocate` is raw storage since #1144, so
                            // nothing reaches here with one.
                            if (pe->kind == TypeKind::Struct
                                && class_lacks_default_ctor(pe->class_def)
                                && nn.new_array_init_count < static_cast<std::uint64_t>(cnt))
                                boom("internal: an array new-expression of `"
                                     + render_type_or_unknown(pe) + "`, which has no "
                                     "default constructor, reached the executor "
                                     "(the lowering diagnoses it)");
                            reg_ = alloc_bytes(nn.type, pe,
                                               static_cast<std::uint64_t>(cnt),
                                               /*array=*/true,
                                               nn.bool_value,
                                               array_cookie_of(pe));   // #2300 T7c-2d
                            // #2300 T7c — class elements: their default
                            // member initialisers, then the per-element
                            // constructor. The leading elements a braced
                            // initializer covers (`skip`, #1047) are left
                            // to its stores.
                            if (pe->kind == TypeKind::Struct
                                || pe->kind == TypeKind::Array) {
                                const GuestAddr g = std::get<GuestAddr>(reg_.payload);
                                const std::int64_t es = type_byte_size(module_->target, pe);
                                const bool ctor = nn.callee && nn.callee->body;
                                for (std::int64_t j = skip; j < cnt; ++j) {
                                    GuestAddr e = g;
                                    e.addr += static_cast<std::uint64_t>(j * es);
                                    init_bytes_nsdmi(e, pe, ctor ? NsdmiMode::CtorOwned
                                                                 : NsdmiMode::Eager);
                                }
                                if (ctor && cnt > skip) {
                                    Ctrl k = mk(Ctrl::KNewArrayCtor); k.node = c.node;
                                    k.held = reg_;
                                    k.idx = static_cast<std::size_t>(skip);
                                    k.base_idx = static_cast<std::size_t>(cnt);
                                    k.flag = true;   // owns the allocation (S1)
                                    push(std::move(k));
                                }
                            }
                            break;
                        }
                        if (c.flag && is_gptr(c.held)) {
                            // #2300 T7a — placement array new into byte
                            // storage: a scalar element is default-
                            // initialised in place (its bytes stay as they
                            // are: indeterminate unless the initializer
                            // writes them); a class element is a T7a
                            // overlay cell at its address.
                            const GuestAddr g = std::get<GuestAddr>(c.held.payload);
                            const std::int64_t es = type_byte_size(module_->target, pe);
                            if (es <= 0) boom("placement new[]: incomplete element type");
                            const bool scalar = byte_repr(pe)
                                                && pe->kind != TypeKind::Struct;
                            // #2300 T7c — a byte class element is a new
                            // object in the storage ([basic.life]/1.5):
                            // indeterminate (zero when value-initialised)
                            // but for its default member initialisers.
                            const bool bclass = !scalar && byte_repr(pe);
                            for (std::int64_t j = 0; j < cnt; ++j) {
                                GuestAddr e = g;
                                e.addr += static_cast<std::uint64_t>(j * es);
                                if (bclass) {
                                    gmem().check_access(e, static_cast<std::uint64_t>(es),
                                        static_cast<std::uint64_t>(type_byte_align(module_->target, pe)),
                                        fail);
                                    gmem().retire_overlays_at(
                                        e, static_cast<std::uint64_t>(es), fail);
                                    default_init_bytes(
                                        e, pe,
                                        j < skip ? NsdmiMode::None
                                        : (nn.callee && nn.callee->body)
                                            ? NsdmiMode::CtorOwned : NsdmiMode::Eager,
                                        nn.bool_value);
                                } else if (scalar) {
                                    if (nn.bool_value) gmem().zero(pe, e, fail);
                                    else gmem().check_access(e, static_cast<std::uint64_t>(es),
                                        static_cast<std::uint64_t>(type_byte_align(module_->target, pe)),
                                        fail);
                                } else {
                                    gmem().overlay_install(e, pe,
                                        default_value(pe, j < skip || (nn.callee && nn.callee->body)),
                                        fail);
                                }
                            }
                            if (!scalar && nn.callee && nn.callee->body && cnt > skip) {
                                Ctrl k = mk(Ctrl::KNewArrayCtor); k.node = c.node;
                                k.held = c.held;
                                k.idx = static_cast<std::size_t>(skip);
                                k.base_idx = static_cast<std::size_t>(cnt);
                                push(std::move(k));   // placement: no allocation of its own
                                break;
                            }
                            reg_ = gptr_val(nn.type, g);
                            break;
                        }
                        Value* base = nullptr;
                        if (c.flag) {
                            auto* ptr = std::get_if<Value*>(&c.held.payload);
                            if (!ptr || !*ptr) boom("placement-new: null place pointer");
                            base = *ptr;
                            for (std::int64_t j = 0; j < cnt; ++j) {
                                construct_in_place(base[j],
                                    default_value(nn.type->pointee,
                                        j < skip || (nn.callee && nn.callee->body)),
                                    shared_->placement_park);
                            }
                        } else {
                            base = alloc_block(nn.type->pointee,
                                static_cast<std::size_t>(cnt),
                                nn.callee && nn.callee->body && cnt > skip,
                                static_cast<std::size_t>(skip));
                            shared_->heap_array_count[base] = static_cast<std::size_t>(cnt);
                        }
                        // #426 — array-of-class with a user default
                        // ctor: run it per element (KNewArrayCtor
                        // loop), then yield the base pointer.
                        // #1047 — `skip` (above) is how many leading
                        // elements a braced initializer covers: the
                        // lowerer stores a copy/move-CONSTRUCTED value
                        // into each of them, so default-constructing
                        // them here would be a second construction that
                        // no destructor ever matches.
                        if (nn.callee && nn.callee->body && cnt > skip) {
                            Ctrl k = mk(Ctrl::KNewArrayCtor); k.node = c.node;
                            Value tv; tv.payload = base; k.held = tv;
                            k.idx = static_cast<std::size_t>(skip);
                            k.base_idx = static_cast<std::size_t>(cnt);
                            push(std::move(k));
                            break;
                        }
                        reg_ = ptr_val(nn.type, base);
                    } else if (byte_repr(nn.type->pointee)) {   // new T(init), #2300 T7a
                        Value iv = std::move(reg_);
                        check_relabel(iv, nn.type->pointee);   // #2065
                        drop_result_lends(c.lend_mark);
                        Value p = is_gptr(c.held)
                                      ? c.held
                                      : alloc_bytes(nn.type, nn.type->pointee, 1,
                                                    /*array=*/false, false);
                        store_object(nn.type->pointee, std::get<GuestAddr>(p.payload), iv);
                        reg_ = p;
                    } else {            // new T(init)
                        Value* base = alloc_block(nn.type->pointee, 1);
                        Value iv = cells_of(std::move(reg_));  // w61 — see KLToR
                        if (nn.type->pointee) iv.type = nn.type->pointee;
                        *base = std::move(iv);
                        reg_ = ptr_val(nn.type, base);
                    }
                    break;
                }
                case Ctrl::KNewCtorArg: {
                    c.args.push_back(reg_);
                    if (c.idx + 1 < construct_arg_count(*c.node)) {
                        Ctrl k = mk(Ctrl::KNewCtorArg); k.node = c.node;
                        k.idx = c.idx + 1; k.base_idx = c.base_idx;
                        k.place = c.place; k.held = c.held;
                        k.flag = c.flag;   // owns the allocation (R2-3)
                        k.args = std::move(c.args);
                        push(std::move(k));
                        push(ev(construct_arg(*c.node, c.idx + 1)));
                    } else {
                        Value* this_t = nullptr;
                        if (auto* p = std::get_if<Value*>(&c.held.payload)) this_t = *p;
                        std::vector<Value> args; args.reserve(1 + c.args.size());
                        if (is_gptr(c.held))   // #2300 T7c — a byte object
                            args.push_back(gptr_val(c.node->type,
                                                    std::get<GuestAddr>(c.held.payload)));
                        else
                            args.push_back(ptr_val(c.node->type, this_t));
                        for (auto& v : c.args) args.push_back(v);
                        Ctrl fin = mk(Ctrl::KNewFinish);
                        fin.place = c.place; fin.type = c.node->type;
                        fin.flag = c.flag;   // owns the allocation (R2-3)
                        push(std::move(fin));
                        enter_function(*c.node->callee, args);
                    }
                    break;
                }
                case Ctrl::KNewInitGuard:
                    break;   // the braced new[] completed: nothing to undo
                case Ctrl::KNewInitProgress:
                    if (c.base_idx < ctrl_.size()
                        && ctrl_[c.base_idx].tag == Ctrl::KNewInitGuard)
                        ctrl_[c.base_idx].idx = c.idx;
                    break;
                case Ctrl::KNewFinish:
                    // #2300 T7a — a placement into byte storage yields the
                    // storage's address, not the overlay cell's.
                    reg_ = c.place.bytes ? gptr_val(c.type, c.place.gaddr())
                                         : ptr_val(c.type, c.place.slot);
                    break;
                case Ctrl::KNewArrayCtor: {
                    // #426 — run the default ctor on element c.idx of
                    // a `new T[n]` block; re-arm for the next element
                    // until base_idx (= count) is reached, then yield
                    // the base pointer.
                    const IrNode& nn = *c.node;
                    if (is_gptr(c.held)) {   // #2300 T7a — overlay elements
                        const GuestAddr g = std::get<GuestAddr>(c.held.payload);
                        if (c.idx >= c.base_idx) {
                            reg_ = gptr_val(nn.type, g);
                            break;
                        }
                        Ctrl next = mk(Ctrl::KNewArrayCtor);
                        next.node = c.node; next.held = c.held;
                        next.idx = c.idx + 1; next.base_idx = c.base_idx;
                        next.flag = c.flag;
                        push(std::move(next));
                        GuestAddr e = g;
                        e.addr += static_cast<std::uint64_t>(
                            type_byte_size(module_->target, nn.type->pointee))
                            * c.idx;
                        std::vector<Value> args;
                        if (byte_repr(nn.type->pointee)) {
                            // #2300 T7c — the element IS its bytes.
                            args.push_back(gptr_val(nn.type, e));
                        } else {
                            Value* cell = overlay_cell(e, nn.type->pointee);
                            args.push_back(ptr_val(nn.type, cell));
                        }
                        enter_function(*nn.callee, args);
                        break;
                    }
                    Value* base = nullptr;
                    if (auto* p = std::get_if<Value*>(&c.held.payload)) {
                        base = *p;
                    }
                    if (!base || c.idx >= c.base_idx) {
                        reg_ = ptr_val(nn.type, base);
                        break;
                    }
                    Ctrl next = mk(Ctrl::KNewArrayCtor);
                    next.node = c.node; next.held = c.held;
                    next.idx = c.idx + 1; next.base_idx = c.base_idx;
                    push(std::move(next));
                    std::vector<Value> args;
                    args.push_back(ptr_val(nn.type, base + c.idx));
                    enter_function(*nn.callee, args);
                    break;
                }
                case Ctrl::KNewPlace: {
                    const IrNode& nn = *c.node;
                    if (is_gptr(reg_)) {
                        // #2300 T7a — placement new into byte storage. A
                        // scalar is default-initialised there (nothing to
                        // write); a class becomes an overlay cell at the
                        // address ([basic.life]/1.5 ends whatever lived
                        // there), constructed in place, and the
                        // new-expression yields the storage's address.
                        const GuestAddr g = std::get<GuestAddr>(reg_.payload);
                        TypePtr pe = nn.type->pointee;
                        if (byte_repr(pe)) {
                            // Storage reuse ends whatever class object
                            // lived there ([basic.life]/1.5).
                            gmem().retire_overlays_at(
                                g, static_cast<std::uint64_t>(
                                       type_byte_size(module_->target, pe)),
                                fail);
                            gmem().check_access(g, static_cast<std::uint64_t>(
                                       type_byte_size(module_->target, pe)),
                                static_cast<std::uint64_t>(
                                    type_byte_align(module_->target, pe)), fail);
                            if (pe->kind == TypeKind::Struct) {
                                // #2300 T7c — a byte class: a new object in
                                // the storage, default-initialised (its
                                // members indeterminate but for their
                                // default member initialisers), then its
                                // constructor on the storage's address.
                                default_init_bytes(g, pe,
                                                   nn.callee && nn.callee->body
                                                       ? NsdmiMode::CtorOwned
                                                       : NsdmiMode::Eager,
                                                   nn.bool_value);
                                start_new_ctor(nn, nullptr, nullptr, 1, &g);
                                break;
                            }
                            reg_ = gptr_val(nn.type, g);
                            break;
                        }
                        Value* cell = gmem().overlay_install(
                            g, pe,
                            default_value(pe, nn.callee && nn.callee->body),
                            fail);
                        start_new_ctor(nn, cell, cell, 1, &g);
                        break;
                    }
                    auto* tgt = std::get_if<Value*>(&reg_.payload);
                    if (!tgt || !*tgt) boom("placement-new: null place pointer");
                    Value* slot = *tgt;
                    // #2097 — re-initialise the storage IN PLACE: a
                    // pointer into an object that lived here names the
                    // new one ([basic.life]/8), so its cells must stay.
                    construct_in_place(*slot,
                                       default_value(nn.type->pointee,
                                           nn.callee && nn.callee->body),  // #704
                                       shared_->placement_park);
                    start_new_ctor(nn, slot, slot, 1);
                    break;
                }
                case Ctrl::KNewCopy: {
                    // CB-190 — class-implicit-copy New: heap-allocate
                    // a slot and copy the arg Value (which is now in
                    // `reg_`) into it. Mirrors the placement-new
                    // implicit-copy slot rewrite but allocates fresh
                    // storage. Used by the canonical
                    // `new decltype(closure)(closure)` shape in
                    // `std::thread`'s ctor body.
                    const IrNode& nn = *c.node;
                    if (byte_repr(nn.type->pointee)) {   // #2300 T7c
                        Value iv = std::move(reg_);
                        drop_result_lends(c.lend_mark);
                        Value p = is_gptr(c.held)
                                      ? c.held
                                      : alloc_bytes(nn.type, nn.type->pointee, 1,
                                                    /*array=*/false, false);
                        store_object(nn.type->pointee,
                                     std::get<GuestAddr>(p.payload), iv);
                        reg_ = p;
                        break;
                    }
                    Value* base = alloc_block(nn.type->pointee, 1);
                    *base = cells_of(std::move(reg_));  // w61 — see KLToR
                    reg_ = ptr_val(nn.type, base);
                    break;
                }
                case Ctrl::KDelete: {
                    Value voidv; voidv.type = c.type;
                    if (is_gptr(reg_)) {
                        // #2300 T7a — deleting a block of bytes: the
                        // pointer must be the block's base and the form
                        // (`delete` / `delete[]`) the one it was allocated
                        // with ([expr.delete]/2); the bytes are released
                        // and every pointer into them is dangling from
                        // here on (a later access traps as a use after
                        // free). Scalars have no destructor.
                        GuestAddr g = std::get<GuestAddr>(reg_.payload);
                        TypePtr pt = c.node && !c.node->children.empty()
                                         ? c.node->children[0]->type : nullptr;
                        while (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
                        TypePtr pe = pt && pt->kind == TypeKind::Pointer ? pt->pointee : nullptr;
                        // #2300 T7d-2b — [expr.delete]/3: through a base with
                        // a VIRTUAL destructor the object deleted is the
                        // most-derived one its vptr names (the deleting
                        // destructor of the dynamic class, Itanium 2.5.2),
                        // at offset-to-top from the operand; the class-scope
                        // `operator delete` is looked up in that class
                        // ([class.free]/4). Everything below then treats it
                        // as a delete of the dynamic class at its own address.
                        if (!c.flag && pe && pe->kind == TypeKind::Struct && pe->class_def
                            && byte_repr(pe) && has_virtual_destructor(pe->class_def)
                            && byte_object(reg_)) {
                            const GuestMemory::VTableRecord& r =
                                dynamic_of(g, pe->class_def, "delete");
                            if (r.complete != pe->class_def || r.offset != 0) {
                                g.addr = wrap_addr(g.addr - static_cast<std::uint64_t>(r.offset));
                                pe = struct_type_of(const_cast<Class*>(r.complete));
                            }
                        }
                        if (pe && pe->kind == TypeKind::Struct && byte_repr(pe)) {
                            // #2300 T7c — an object of a byte class. A
                            // class-scope `operator delete` ([class.free]/4)
                            // takes the storage after the destructor — it is
                            // the program's (an arena, #689) and is never
                            // released here; the global one's storage is
                            // released below. #2300 T7c-2c: the class is not
                            // polymorphic, so its static type IS its dynamic
                            // type ([expr.delete]/3) and names the destructor.
                            Function* dealloc = find_class_alloc_fn(
                                pe->class_def, c.flag ? "operator delete[]"
                                                      : "operator delete");
                            if (!dealloc && c.node && c.node->callee
                                && c.node->callee->owning_class)
                                dealloc = c.node->callee;
                            if (dealloc && dealloc->body) {
                                if (c.flag)
                                    boom("delete[] through a class-scope operator delete[] "
                                         "(an array new-expression never calls the "
                                         "class's operator new[])");
                                destroy_bytes(g, pe);
                                std::vector<Value> args;
                                args.push_back(gptr_val(pt, g));
                                Machine sub(*this, Nested{});
                                sub.run_entry(*dealloc, std::move(args));
                                reg_ = voidv;
                                break;
                            }
                        } else if (!c.flag && pe && pe->kind == TypeKind::Struct) {
                            // #689 / #709 — a class object whose class-scope
                            // `operator new` placed it in byte storage (an
                            // arena, a static or local buffer): destroyed,
                            // then its storage handed to the class's
                            // `operator delete` (looked up from the dynamic
                            // class, [class.free]/4) — never released here:
                            // the storage is the program's.
                            Value* cell = cell_target(reg_, pe);
                            Function* dealloc = c.node ? c.node->callee : nullptr;
                            if (cell && cell->type && cell->type->kind == TypeKind::Struct)
                                if (Function* dyn = find_class_alloc_fn(
                                        cell->type->class_def, "operator delete"))
                                    dealloc = dyn;
                            if (cell && (!dealloc || !dealloc->body)) {
                                // #2300 T7d-2b review r2 — placed in storage
                                // the global `operator new` returned, deleted
                                // through the global `operator delete`.
                                mem::Block* rb = gmem().block_for(g);
                                if (rb && rb->kind == mem::BlockKind::OperatorNew
                                    && rb->base == g.addr) {
                                    run_complete_destruction(cell);
                                    gmem().release(g);
                                    reg_ = voidv;
                                    break;
                                }
                            }
                            if (!cell || !dealloc || !dealloc->body)
                                boom("delete of a class object placed in byte storage "
                                     "(no new-expression of that type returned it)");
                            run_complete_destruction(cell);
                            std::vector<Value> args;
                            args.push_back(gptr_val(pt, g));
                            Machine sub(*this, Nested{});
                            sub.run_entry(*dealloc, std::move(args));
                            reg_ = voidv;
                            break;
                        }
                        mem::Block* b = gmem().block_for(g);
                        if (!b) {
                            if (g.prov && gmem().space().issued(g.prov))
                                boom("double delete: the allocation was already released");
                            boom("delete of a pointer no new-expression returned");
                        }
                        // #2300 T7c-2d review r1 — [expr.delete]/3: the
                        // static type of the operand must be the dynamic
                        // type of the object (an array's element type, in
                        // `delete[]`), or — `delete` only — a base class
                        // with a virtual destructor, which a class in bytes
                        // never has (it is not polymorphic).
                        if (pe && pe->kind == TypeKind::Struct && pe->class_def
                            && b->alloc_type && b->alloc_type->kind == TypeKind::Struct
                            && b->alloc_type->class_def
                            && b->alloc_type->class_def != pe->class_def
                            && (b->kind == mem::BlockKind::Heap
                                || b->kind == mem::BlockKind::HeapArray))
                            boom(std::string(c.flag ? "delete[]" : "delete") + " of "
                                 + (b->kind == mem::BlockKind::HeapArray
                                        ? "an array of `" : "an object of type `")
                                 + render_type_or_unknown(b->alloc_type) + "` through a `"
                                 + render_type_or_unknown(pe) + "*` ([expr.delete]/3: "
                                 + (c.flag ? "the static and dynamic element types differ)"
                                           : "a base class without a virtual destructor)"));
                        // #2300 T7c-2d — `delete[]` of an element type with
                        // an array cookie: the new-expression's address is
                        // the first element's, the cookie in front of it.
                        const ::target::CXXABI::ArrayCookie ck =
                            (pe && b->kind == mem::BlockKind::HeapArray)
                                ? array_cookie_of(pe) : ::target::CXXABI::ArrayCookie{};
                        if (ck.size != 0 && b->base + ck.size != g.addr)
                            boom(std::string(c.flag ? "delete[]" : "delete") + " of a pointer no new-expression returned"
                                 + std::string(b->base == g.addr
                                     ? " (the allocation's base: its array cookie "
                                       "precedes the elements)"
                                     : " (an interior pointer)"));
                        // #2300 T7d-2b review r2 — storage the global
                        // `operator new` returned (`OperatorNew`) is the
                        // storage of a (scalar) new-expression whose
                        // allocation function obtained it there — a class
                        // `operator new` that forwards, a placement new into
                        // it — and the global `operator delete` this
                        // delete-expression calls (no class one) is its
                        // matching deallocation function ([expr.delete]/10).
                        const bool raw_scalar = !c.flag && b->kind == mem::BlockKind::OperatorNew;
                        if ((ck.size == 0 && b->base != g.addr)
                            || (b->kind != mem::BlockKind::Heap
                                && b->kind != mem::BlockKind::HeapArray && !raw_scalar))
                            boom(std::string("delete of a pointer no new-expression returned")
                                 + (b->kind == mem::BlockKind::Literal
                                    || b->kind == mem::BlockKind::Static
                                        ? " (static storage)"
                                    : b->kind == mem::BlockKind::ThreadLocal
                                        ? " (thread storage)"
                                    : b->kind == mem::BlockKind::Frame
                                        ? " (automatic storage)"
                                    : b->kind == mem::BlockKind::Exception
                                        ? " (an exception object)"
                                    : b->kind == mem::BlockKind::OperatorNewArray
                                        ? " (storage from `operator new[]`, which this "
                                          "delete-expression would release through "
                                          "`operator delete`: the forms must match, "
                                          "[new.delete])"
                                    : b->kind == mem::BlockKind::OperatorNew
                                        ? " (storage from `operator new`, released by "
                                          "a scalar delete-expression or `operator delete` only)"
                                        : " (an interior pointer)"));
                        const bool arr = b->kind == mem::BlockKind::HeapArray;
                        if (arr != c.flag)
                            boom(arr ? "`delete` of an array allocated by `new[]` ([expr.delete]/2)"
                                     : "`delete[]` of an object allocated by `new` ([expr.delete]/2)");
                        if (pe && (pe->kind == TypeKind::Struct || pe->kind == TypeKind::Array)
                            && !byte_repr(pe))
                            boom("delete of a class object placed in byte storage "
                                 "(no new-expression of that type returned it)");
                        // #2300 T7c-2c — the destructors run first, the
                        // elements of an array in reverse order
                        // ([expr.delete]/6); #2300 T7c-2d — as many as the
                        // array cookie says, checked against the allocation
                        // (bytes overwritten there trap, never a wrong count
                        // of destructors).
                        if (pe && (pe->kind == TypeKind::Struct
                                   || pe->kind == TypeKind::Array)) {
                            const std::uint64_t es = static_cast<std::uint64_t>(
                                type_byte_size(module_->target, pe));
                            std::uint64_t cnt = arr ? (es ? b->size / es : 0) : 1;
                            if (ck.size != 0) {
                                GuestAddr ca;
                                ca.addr = b->base + ck.count_offset;
                                ca.prov = b->id;
                                if (!gmem().initialised(ca, int_rep_size_type(), boom_fail()))
                                    boom("delete[]: the array cookie in front of the "
                                         "elements was overwritten (uninitialised)");
                                const std::uint64_t n = static_cast<std::uint64_t>(
                                    to_wide(gmem().load(size_type(), ca, boom_fail())).lo);
                                if (es == 0 || n > (b->size - ck.size) / es
                                    || ck.size + n * es != b->size)
                                    boom("delete[]: the array cookie in front of the "
                                         "elements is corrupted (it counts "
                                         + std::to_string(n) + " elements of "
                                         + std::to_string(es) + " bytes in a "
                                         + std::to_string(b->size - ck.size)
                                         + "-byte array)");
                                cnt = n;
                            }
                            for (std::uint64_t i = cnt; i > 0; --i) {
                                GuestAddr e = g;
                                e.addr += (i - 1) * es;
                                destroy_bytes(e, pe);
                            }
                        }
                        Function* dealloc = c.node ? c.node->callee : nullptr;
                        if (dealloc && dealloc->body && c.node && !c.node->children.empty()) {
                            std::vector<Value> args;
                            args.push_back(gptr_val(c.node->children[0]->type, g));
                            Machine sub(*this, Nested{});
                            sub.run_entry(*dealloc, std::move(args));
                        }
                        GuestAddr base = g;
                        base.addr = b->base;
                        gmem().release(base);
                        reg_ = voidv;
                        break;
                    }
                    auto* tgt = std::get_if<Value*>(&reg_.payload);
                    if (!tgt || !*tgt) { reg_ = voidv; break; }
                    Value* base = *tgt;
                    std::size_t count = 1;
                    if (c.flag) {
                        auto it = shared_->heap_array_count.find(base);
                        if (it != shared_->heap_array_count.end()) count = it->second;
                    }
                    // #689 — a class-scope `operator delete` IS the
                    // deallocation function for `delete p`. The lowerer
                    // parks the one it can see on the node, but all it
                    // knows is the pointer's STATIC type; [class.free]/4
                    // selects the one found in the DYNAMIC type's scope
                    // (the standard only lets control reach here through
                    // a base pointer when the destructor is virtual, and
                    // static and dynamic agree otherwise). Re-do the
                    // lookup off the object's own class, before the
                    // destructors run. #709.
                    Function* dealloc = c.node ? c.node->callee : nullptr;
                    if (!c.flag && base->type
                        && base->type->kind == TypeKind::Struct) {
                        if (Function* dyn = find_class_alloc_fn(
                                base->type->class_def, "operator delete"))
                            dealloc = dyn;
                    }
                    if (c.flag) {
                        // #2102 — array delete destroys the static element
                        // type, in reverse order. A char buffer can contain
                        // a placement-new object without owning its lifetime.
                        TypePtr ptr_type = c.node && !c.node->children.empty()
                            ? c.node->children[0]->type : nullptr;
                        while (ptr_type && ptr_type->kind == TypeKind::Reference)
                            ptr_type = ptr_type->pointee;
                        TypePtr elem = ptr_type && ptr_type->kind == TypeKind::Pointer
                            ? ptr_type->pointee : nullptr;
                        for (std::size_t i = count; i > 0; --i)
                            run_complete_destruction(base + i - 1, elem);
                    } else {
                        run_complete_destruction(base);
                    }
                    // Hand the storage to it instead of reclaiming the
                    // block ourselves — whatever it does with the
                    // pointer is the program's business.
                    if (dealloc && dealloc->body
                        && c.node && !c.node->children.empty()) {
                        std::vector<Value> args;
                        args.push_back(ptr_val(c.node->children[0]->type,
                                               base));
                        Machine sub(*this, Nested{});
                        sub.run_entry(*dealloc, std::move(args));
                    }
                    // #709 — the deallocation function has returned, so
                    // the storage is dead on either route and the block
                    // must come back. Skipping this for a class with its
                    // own `operator delete` leaked every such block and,
                    // worse, left it un-poisoned: CPPLET_HEAP_POISON
                    // stopped catching use-after-free for exactly the
                    // classes that manage their own storage. A `base`
                    // that isn't a heap block base — what a class with
                    // its own `operator new` (arena storage) hands us —
                    // is ignored by `free_block`.
                    free_block(base);
                    reg_ = voidv;
                    break;
                }
                case Ctrl::KBinRhs: {
                    Ctrl comb = mk(Ctrl::KBinComb);
                    comb.binop = c.binop; comb.held = reg_; comb.type = c.type;
                    comb.aux = c.aux;    // the BinaryOp: its operands' types (not `node`: that is the step location)
                    push(std::move(comb));
                    push(ev(c.node));
                    break;
                }
                case Ctrl::KBinComb: {
                    // #2325 — the operation's conversions are decided by
                    // its operand NODES' static types, which lowering
                    // typed through the one [expr.arith.conv] rule.
                    const IrNode* bn = c.aux;
                    const TypePtr lt = bn && bn->children.size() == 2
                                           ? bn->children[0]->type : nullptr;
                    const TypePtr rt = bn && bn->children.size() == 2
                                           ? bn->children[1]->type : nullptr;
                    if (is_gptr(c.held) || is_gptr(reg_)) {   // #2300 T7a
                        reg_ = gptr_bin_op(c.binop, c.held, reg_, lt, rt, c.type);
                        break;
                    }
                    reg_ = apply_bin_op(module_->target, c.binop, c.held, reg_,
                                        lt, rt, c.type, eval_mode(), fail);
                    break;
                }
                case Ctrl::KAndRhs:
                    if (!to_bool(reg_)) reg_ = bool_val(false, c.type);
                    else { push(conv_bool(c.type)); push(ev(c.node)); }
                    break;
                case Ctrl::KOrRhs:
                    if (to_bool(reg_)) reg_ = bool_val(true, c.type);
                    else { push(conv_bool(c.type)); push(ev(c.node)); }
                    break;
                case Ctrl::KUnaryVal:
                    reg_ = apply_unary_op(tinfo(), c.unop, reg_, c.type,
                                          eval_mode(), fail);
                    break;
                case Ctrl::KIncDec:
                    CPPLET_REJECT_ONE_PAST(reg_place_, "increment/decrement");
                    reg_ = inc_dec(c.unop, reg_place_, c.type);
                    break;
                case Ctrl::KAssignLhs: {
                    // reg_ holds the rhs VALUE; park it in `held`, then
                    // evaluate the destination place and store. `c.type`
                    // is the destination's declared type, carried through
                    // to the store (#247).
                    Ctrl store = mk(Ctrl::KAssignStore);
                    store.held = std::move(reg_);  // w61 — see KLToR
                    store.type = c.type;
                    store.flag = c.flag;           // #2070 in place
                    drop_result_lends(c.lend_mark);   // #2300 T7c-2c
                    if (c.idx == 1 || c.idx == 2) {
                        // #2097 — a placement store: the destination
                        // was evaluated first (`KPlaceInit`); #2300
                        // T7c-2c — or a lent constructing store
                        // (`KAssignLend`, idx 2).
                        store.idx = c.idx;
                        store.aux = c.aux;
                        store.base_idx = c.base_idx;
                        reg_place_ = c.place;
                        push(std::move(store));
                        break;
                    }
                    // #2300 T7c-2c — a reference member bound by this
                    // store (a reference value into a reference member).
                    if (c.node && c.node->kind == IrKind::FieldAccess && c.node->type
                        && c.node->type->kind == TypeKind::Reference
                        && store.held.type
                        && store.held.type->kind == TypeKind::Reference)
                        ref_bind_node_ = c.node;
                    push(std::move(store));
                    push(evp(c.node));   // c.node is the lhs
                    break;
                }
                case Ctrl::KAssignLend: {
                    // #2300 T7c-2c — the destination of a constructing store
                    // is in `reg_place_`: lend it, then evaluate the
                    // initializer and store (`KAssignLhs`, place known).
                    const IrNode* rhs = c.node->children[1].get();
                    Ctrl lhs = mk(Ctrl::KAssignLhs);
                    lhs.lend_mark = lend_mark();
                    if (reg_place_.bytes && !reg_place_.bit_width
                        && reg_place_.btype() == c.type)
                        collect_lends(rhs, reg_place_.gaddr(), c.type);
                    lhs.node = c.node->children[0].get();
                    lhs.type = c.type;
                    lhs.idx = 2;               // place known, not a placement
                    lhs.place = reg_place_;
                    push(std::move(lhs));
                    push(ev(rhs));
                    break;
                }
                case Ctrl::KPlaceInit: {
                    // #2097 / #2264 — the placement's storage is in
                    // `reg_place_`; lend it to the slot an elided prvalue
                    // initializer is built in (`placement_lend_target`),
                    // then evaluate the initializer and store.
                    CPPLET_REJECT_ONE_PAST(reg_place_, "placement new");
                    const IrNode* rhs = c.node->children[1].get();
                    Ctrl lhs = mk(Ctrl::KAssignLhs);
                    lhs.node = c.node->children[0].get();
                    lhs.type = c.type;
                    lhs.idx = 1;               // placement, place known
                    lhs.place = reg_place_;
                    lhs.aux = rhs;             // the initializer
                    push(std::move(lhs));
                    // A lend whose store was unwound past is dead.
                    while (!lends_.empty() && !lend_live(lends_.back()))
                        lends_.pop_back();
                    // #2300 T7c-2c — byte storage: the placed object is the
                    // result object of the initializer's producer.
                    ctrl_.back().lend_mark = lend_mark();
                    if (reg_place_.bytes && !reg_place_.bit_width && rhs && c.type
                        && c.type->kind == TypeKind::Struct
                        && reg_place_.btype() == c.type)
                        collect_lends(rhs, reg_place_.gaddr(), c.type);
                    Value* dst = reg_place_.slot;
                    PlaceLend l;
                    if (dst && !reg_place_.view && rhs) {
                        auto* dl = get_list_if(&dst->payload);
                        if (dl && !dl->empty()
                            && placement_lend_target(*rhs, struct_class(c.type), l)) {
                            l.dst = dst;
                            l.mark = ctrl_.size();
                            l.serial = ++lend_serial_;
                            lends_.push_back(l);
                            ctrl_.back().base_idx = l.serial;
                        }
                    }
                    push(ev(rhs));
                    break;
                }
                case Ctrl::KAssignStore: {
                    CPPLET_REJECT_ONE_PAST(reg_place_, "assignment");
                    // The destination place arrives in reg_place_ (the lhs
                    // was evaluated last); keep the WHOLE place — its
                    // `view` drives the union-member punning below.
                    c.place = reg_place_;
                    Value v = std::move(c.held); Value* dst = c.place.slot;
                    check_relabel(v, c.type);   // #2065 — the store's type
                    if (c.place.bytes) {
                        // #2300 T7a — a store into bytes: converted to the
                        // destination's static type (the binding point,
                        // #247 / #2325) and encoded in target layout.
                        TypePtr dt = c.place.btype();
                        // #2300 T7c-2c — binding a reference member: its
                        // bytes take the referent's address.
                        if (dt && dt->kind == TypeKind::Reference) {
                            gmem().store(dt, c.place.gaddr(), v, fail);
                            reg_ = std::move(v);
                            break;
                        }
                        if (v.type && v.type->kind == TypeKind::Reference) {
                            Place rp;
                            if (place_of_ptr(v, pointee_of(v.type), rp))
                                v = load_from(rp, nullptr);
                        }
                        v = narrow_arith(std::move(v), dt);
                        // #2300 T7c-2c — an ASSIGNMENT copies its source
                        // (operator=): the object it was read from may be
                        // anywhere.
                        if (c.flag)
                            if (ObjectImage* img = get_image_if(&v.payload))
                                img->built_at = 0;
                        // A placement new's store (`c.idx == 1`) reuses
                        // the storage: whatever class object lived there
                        // ends ([basic.life]/1.5), live or not.
                        if (c.idx == 1)
                            gmem().retire_overlays_at(
                                c.place.gaddr(),
                                static_cast<std::uint64_t>(type_byte_size(module_->target, dt)),
                                fail);
                        if (c.place.bit_width) {   // #2300 T7c — a bit-field
                            store_place(c.place, v);
                            reg_ = load_from(c.place, nullptr);
                            break;
                        }
                        store_object(dt, c.place.gaddr(), v, true);
                        reg_ = std::move(v);
                        break;
                    }
                    // #2300 T7c — a class value read from bytes (an image)
                    // stored into a cell: its leaves.
                    if (needs_cells(v)) v = cells_of(std::move(v), !c.flag);
                    if (v.type && v.type->kind == TypeKind::Reference
                        && (!dst->type || dst->type->kind != TypeKind::Reference)) {
                        if (auto* t = std::get_if<Value*>(&v.payload); t && *t)
                            v = **t;
                        else if (is_gptr(v)) {   // #2300 T7a
                            Place rp;
                            if (place_of_ptr(v, pointee_of(v.type), rp))
                                v = load_from(rp, nullptr);
                        }
                        if (needs_cells(v)) v = cells_of(std::move(v), !c.flag);
                    }
                    // #2097 / #2264 — a placement store. When the
                    // initializer was built in the storage itself
                    // (`KPlaceInit`'s lend was taken), `v` is only its
                    // image: the object is already where it belongs.
                    // Otherwise the object is placed INTO the storage
                    // (`construct_in_place`), except an elided prvalue
                    // the lend could not reach: outside pointers may
                    // name its cells, so it is adopted and nothing it
                    // owns is freed (`escapes`).
                    bool place_escapes = false;
                    if (c.idx == 1) {
                        PlaceLend l;
                        // This store's lend, and every entry above it
                        // (nested placements, finished or unwound).
                        for (std::size_t k = lends_.size(); c.base_idx && k-- > 0; ) {
                            if (lends_[k].serial == c.base_idx) {
                                l = lends_[k];
                                lends_.resize(k);
                                break;
                            }
                        }
                        if (l.taken && l.dst == dst) {
                            reg_ = *dst;   // w61 — see KLToR
                            break;
                        }
                        place_escapes = c.aux
                            && placement_source_escapes(*c.aux);
                    }
                    // #642 — a class assignment is exactly as wide as the
                    // STATIC type of its left operand. `re = rd` on two
                    // `B&`s bound to `D` objects runs B's assignment
                    // operator, which touches only the B subobject
                    // ([class.copy.assign]); the whole-Value store below
                    // would copy the source's derived members over the
                    // target's (and retag the target as a D). Walk both
                    // sides down to their `c.type` subobject and store
                    // there. When neither walk moves — the ordinary
                    // static-type == dynamic-type case — nothing changes.
                    if (c.type && c.type->kind == TypeKind::Struct
                        && c.type->class_def) {
                        Value* dsub = subobject_slot(dst, c.type->class_def);
                        Value* ssub = subobject_slot(&v, c.type->class_def);
                        if (dsub && ssub && (dsub != dst || ssub != &v)) {
                            // #2070 — in place: the B subobject's cells
                            // stay where pointers into them point.
                            if (c.flag) assign_in_place(*dsub, std::move(*ssub));
                            else if (c.idx == 1)   // #2097
                                construct_in_place(*dsub, std::move(*ssub),
                                    shared_->placement_park, place_escapes);
                            else *dsub = std::move(*ssub);
                            dst->set_indeterminate(false);
                            reg_ = *dsub;
                            break;
                        }
                    }
                    // `c = <int expr>` on a narrow destination stores the
                    // value truncated to the destination's width: the sum in
                    // `signed char c = 127; c = c + 1;` is computed as `int`
                    // but must land as -128, not 128 (#247). The lowerer emits
                    // no Convert for a same-or-narrower assignment, so do it
                    // here, through the one owner of the mask/sign-extend
                    // rule. The width comes from the STATIC destination type,
                    // not `dst->type`: this store overwrites the slot's type
                    // with the stored value's, so a slot that was already
                    // assigned a wider value would otherwise claim the wider
                    // width forever.
                    // The guard is on the PAYLOAD, not on `v.type`: a value
                    // whose type is a stale `Reference(Int)` over a plain
                    // integer payload must narrow too (it also stops the
                    // bogus Reference type from being written into the
                    // referent's slot). Before #2103 the lowerer typed every
                    // arithmetic expression over a reference operand that
                    // way (`r = r + 1;` with `signed char& r`); the BinaryOp
                    // and unary arms now type it as the referent, so the
                    // payload guard is defence in depth. Pointers, references proper,
                    // structs and arrays never hold these payloads.
                    // #1834 — `narrow_arith` is that one owner, the
                    // `float` destination's single-precision rounding
                    // included.
                    v = narrow_arith(std::move(v), c.type);
                    // #685 — a store through a union member makes that
                    // member the active one, so the shared slot must
                    // end up holding the MEMBER's declared type: a read
                    // through a sibling reinterprets the object
                    // representation, and `float f` storing a value
                    // still typed `double` would offer 64 bits of it.
                    if (c.place.view && punnable(c.place.view)
                        && punnable(v.type))
                        v = convert(v, c.place.view);
                    // #2070 — an assignment (`c.flag`) writes the
                    // object's EXISTING cells (`assign_in_place`); a
                    // constructing store adopts its source whole (w61)
                    // — except a placement new's (`c.idx == 1`, #2097),
                    // which builds the object INTO the storage's cells.
                    if (c.flag) assign_in_place(*dst, std::move(v));
                    else if (c.idx == 1)
                        construct_in_place(*dst, std::move(v),
                                           shared_->placement_park, place_escapes);
                    else *dst = std::move(v);
                    reg_ = *dst;  // w61 — see KLToR
                    break;
                }
                case Ctrl::KTernary:
                    // #2325 — [expr.cond]/7: both arms are converted to
                    // the conditional's type, so an arithmetic result is
                    // a value OF that type whichever arm ran (the
                    // lowering leaves a same-category arm unconverted).
                    if (c.type) {
                        Ctrl k = mk(Ctrl::KNarrow); k.type = c.type;
                        push(std::move(k));
                    }
                    push(ev(to_bool(reg_) ? c.node : c.aux));
                    break;
                case Ctrl::KNarrow:
                    // A conditional is NOT a binding point (T5 review
                    // round 2, N6): an arm carrying the excess range and
                    // precision of the target's evaluation method (C
                    // 5.2.4.2.2/9 — an x87 payload under a `double` type
                    // on i386) keeps it; only a conversion to the
                    // conditional's type happens.
                    if (keeps_excess(reg_, c.type)) {
                        reg_.type = c.type;
                        break;
                    }
                    reg_ = narrow_arith(std::move(reg_), c.type);
                    break;
                case Ctrl::KTernaryPlace:
                    // [expr.cond]/4: with two lvalue operands of the same
                    // type the conditional IS an lvalue — only the chosen
                    // arm is evaluated, and it is evaluated as a place.
                    push(evp(to_bool(reg_) ? c.node : c.aux));
                    break;
                case Ctrl::KCallArg: kont_call_arg(std::move(c)); break;
                case Ctrl::KVCallThis: {
                    // reg_ = receiver pointer; resolve the dynamic override.
                    const IrNode& vn = *c.node;
                    // #2300 T7d-2b — a byte object: the entry at the callee's
                    // ABI slot of the vtable the receiver's vptr names
                    // (Q2 a). base_adjust converted the receiver to the
                    // callee's class (its `this` parameter).
                    if (byte_object(reg_) && vn.callee && vn.callee->owning_class) {
                        const Function* callee = vn.callee;
                        const std::string what = "a virtual call" + vcall_target(vn);
                        GuestAddr at = std::get<GuestAddr>(reg_.payload);
                        const GuestMemory::VTableRecord& r =
                            dynamic_of(at, callee->owning_class, what);
                        const std::int64_t off = virtual_member_offset(callee);
                        if (off < 0)
                            boom("internal: " + what + ": the callee has no vtable slot");
                        VEntry e = virtual_entry(r, static_cast<std::uint64_t>(off), what);
                        if (!e.fn->body) boom("pure virtual function called");
                        at = thunk_this(e, at, what);
                        Value this_v = gptr_val(e.fn->params.empty() || !e.fn->params[0]
                                                    ? reg_.type : e.fn->params[0]->type,
                                                at);
                        push_return_adjustment(e, vn.type);
                        if (construct_arg_count(vn) <= 1) {
                            if (!result_lends_.empty()) arm_result_lend(vn);
                            enter_function(*e.fn, {this_v});
                        } else {
                            Ctrl k = mk(Ctrl::KVCallArg); k.node = &vn;
                            k.callee = e.fn; k.idx = 1; k.held = this_v;
                            push(std::move(k));
                            push(ev(construct_arg(vn, 1)));
                        }
                        break;
                    }
                    cellify_this(reg_);   // #2300 T7a — an overlay receiver
                    auto* pp = std::get_if<Value*>(&reg_.payload);
                    Value* recv = pp ? *pp : nullptr;
                    if (!recv) boom("virtual-call: null receiver");
                    // #963 — same argument as #962: these three traps
                    // fire exactly when the receiver is not the object
                    // the call thinks it is, and the runtime class is
                    // the one fact that says which object it IS.
                    if (!recv->type || recv->type->kind != TypeKind::Struct)
                        boom("virtual-call: receiver isn't a struct, it is "
                             + render_type_or_unknown(recv->type)
                             + vcall_target(vn));
                    Class* dyn = dynamic_class_of(recv);
                    Function* actual = nullptr;
                    const std::uint32_t slot = vn.field_index;
                    if (dyn && slot < dyn->vtable.size() && dyn->vtable[slot]
                        && overrides_target(dyn->vtable[slot], vn.callee))
                        actual = dyn->vtable[slot];
                    if (!actual && vn.callee)
                        actual = dynamic_method_lookup(dyn, vn.callee);
                    if (!actual)
                        boom("virtual-call: method not found"
                             + vcall_target(vn)
                             + " on runtime class "
                             + std::string(dyn ? dyn->name : "<none>")
                             + " [vtable "
                             + std::to_string(dyn ? dyn->vtable.size() : 0)
                             + " slots]");
                    if (!actual->body)
                        boom("pure virtual function called");
                    // collect children[1..] args, this=recv pointer first.
                    Value this_v = reg_;
                    if (construct_arg_count(vn) <= 1) {
                        if (!result_lends_.empty()) arm_result_lend(vn);   // #2300 T7c-2c
                        enter_function(*actual, {this_v});
                    } else {
                        Ctrl k = mk(Ctrl::KVCallArg); k.node = &vn;
                        k.callee = actual; k.idx = 1; k.held = this_v;
                        push(std::move(k));
                        push(ev(construct_arg(vn, 1)));
                    }
                    break;
                }
                case Ctrl::KVCallArg: {
                    c.args.push_back(reg_);
                    if (c.idx + 1 < construct_arg_count(*c.node)) {
                        Ctrl k = mk(Ctrl::KVCallArg); k.node = c.node;
                        k.callee = c.callee; k.idx = c.idx + 1;
                        k.held = c.held; k.args = std::move(c.args);
                        push(std::move(k));
                        push(ev(construct_arg(*c.node, c.idx + 1)));
                    } else {
                        std::vector<Value> args; args.reserve(1 + c.args.size());
                        args.push_back(c.held);   // this
                        for (auto& v : c.args) args.push_back(v);
                        if (!result_lends_.empty() && c.node)
                            arm_result_lend(*c.node);   // #2300 T7c-2c
                        enter_function(*c.callee, args);
                    }
                    break;
                }
                case Ctrl::KCallPlace: {
                    // ref-returning call: reg_ holds a Value* — that's the place.
                    if (is_gptr(reg_)) {   // #2300 T7a — or a byte address
                        place_of_ptr(reg_, pointee_of(reg_.type), reg_place_);
                        break;
                    }
                    // #2300 T7d-4 — or a function (a `F&` return).
                    if (std::holds_alternative<Function*>(reg_.payload)
                        && place_of_ptr(reg_, pointee_of(reg_.type), reg_place_))
                        break;
                    auto* t = std::get_if<Value*>(&reg_.payload);
                    if (!t || !*t) boom("reference-returning call yielded null");
                    reg_place_ = place_at(*t, reg_);
                    break;
                }
                case Ctrl::KContract:
                    finish_contract(*c.node, to_bool(reg_), false);
                    break;
                case Ctrl::KCallTarget: {
                    const Function* callee = nullptr;
                    // #2300 T7c-2a — a call through a pointer to member
                    // function: `{function, this adjustment}`.
                    const bool via_pm = c.node && c.node->int_value == 1
                                        && c.node->children.size() > 0
                                        && c.node->children[0]
                                        && c.node->children[0]->type
                                        && c.node->children[0]->type->member_of;
                    MemberPtr pm;
                    if (via_pm) {
                        pm = member_ptr_value(reg_, c.node->children[0]->type);
                        if (pm.is_null())
                            boom("call through a null pointer to member function");
                        if (pm.word & 1) {
                            // #2300 T7d-1 — the Virtual form: the function is
                            // the entry at its vtable offset in the vtable of
                            // the object's subobject at `this + adj`, decided
                            // once the object is known (`kont_call_arg`).
                            std::vector<Value> seed;
                            start_call(*c.node, nullptr, std::move(seed), &pm);
                            break;
                        }
                        callee = gmem().function_at(pm.word);
                        if (!callee)
                            boom("call through an invalid pointer to member "
                                 "function: no function has the address "
                                 + hex_u64(pm.word));
                        std::vector<Value> seed;
                        start_call(*c.node, callee, std::move(seed), &pm);
                        break;
                    }
                    if (auto* g = std::get_if<GuestAddr>(&reg_.payload)) {
                        // #2300 T7a — a function pointer is an address in
                        // the code region; one that names no function (an
                        // integer cast to one, a mangled copy) is forged.
                        callee = gmem().function_at(g->addr);
                        if (!callee)
                            boom("call through an invalid function pointer: "
                                 "no function has the address "
                                 + hex_u64(g->addr));
                    } else {
                        if (std::holds_alternative<MemberPtr>(reg_.payload))
                            // `f(args...)` with `f` a pointer to member is
                            // ill-formed; std::invoke's [func.invoke] arms
                            // for one are #780's (std/functional).
                            boom("a pointer to member called as a function "
                                 "(std::invoke of a member pointer: #780)");
                        auto* fp = std::get_if<Function*>(&reg_.payload);
                        if (!fp || !*fp) boom("indirect call through null fn-ptr");
                        callee = *fp;
                    }
                    std::vector<Value> seed;
                    // #611 — a call through a pointer to member
                    // function supplies `this` itself (children[1]);
                    // seeding an empty one here would shift every
                    // argument by a slot.
                    if (c.node && c.node->int_value == 1) {
                        start_call(*c.node, callee, std::move(seed));
                        break;
                    }
                    if (callee->owning_class && !callee->params.empty()
                        && callee->params[0]
                        && callee->params[0]->name == "this")
                        seed.push_back(Value{});
                    start_call(*c.node, callee, std::move(seed));
                    break;
                }

                case Ctrl::KVarBind: {
                    drop_result_lends(c.lend_mark);   // #2300 T7c-2c
                    // #1050 B5 — an in-place initializer (`idx` set at the
                    // VarDecl gate) already built the object in the
                    // variable's own cell: no store, or a class pointing
                    // into its own storage would be re-bound from a COPY.
                    if (c.idx == 1) {
                        if (Place bp; var_bytes(c.node->var_ref, bp))
                            note_byte_live(c.node->var_ref);   // #2300 T7c-2c
                        break;
                    }
                    // #1941 — MOVED, not copied: a class value the
                    // initializer yields (a by-value return) keeps the
                    // cells its own pointers name.
                    Value val = std::move(reg_);
                    const Variable* v = c.node->var_ref;
                    // Reference-rvalue into a non-reference slot → deref.
                    if (val.type && val.type->kind == TypeKind::Reference
                        && v && v->type && v->type->kind != TypeKind::Reference) {
                        if (auto* t = std::get_if<Value*>(&val.payload); t && *t)
                            val = **t;
                        else if (is_gptr(val)) {   // #2300 T7a
                            Place rp;
                            if (place_of_ptr(val, pointee_of(val.type), rp))
                                val = load_from(rp, nullptr);
                        }
                    }
                    if (v && v->type) {
                        check_relabel(val, v->type);   // #2065
                        val = narrow_arith(std::move(val), v->type);
                        if (!keeps_class_type(val, v->type)) val.type = v->type;
                    }
                    if (Place bp; var_bytes(v, bp)) {   // #2300 T7b
                        store_var_bytes(bp, std::move(val), v && v->type);
                        note_byte_live(v);   // #2300 T7c-2c
                        break;
                    }
                    if (needs_cells(val)) val = cells_of(std::move(val));   // #2300 T7c
                    // `thread_local` locals' init writes to the per-
                    // Machine cell (allocated by `thread_local_slot`
                    // at the VarDecl gate above). Checked before
                    // `is_static` for the same reason as `var_slot`.
                    if (v && v->is_thread_local) {
                        *thread_local_slot(v) = std::move(val);
                    } else if (v && v->is_static) {
                        // CB-145 — static locals' init writes to the
                        // stable Shared cell, not the call-frame env.
                        *static_slot(v) = std::move(val);
                    } else {
                        envs_.back().vars[v] = std::move(val);
                    }
                    break;
                }
                case Ctrl::KRet:
                    drop_result_lends(c.lend_mark);   // #2300 T7c-2c
                    if (!envs_.empty() && envs_.back().fn)   // #2065
                        check_relabel(reg_, envs_.back().fn->return_type);
                    // #2300 T7c-2b — the return value's binding point: an
                    // indeterminate register only into a type that may
                    // hold one, diagnosed here (at the return) rather than
                    // after the frame is gone.
                    if (reg_.is_indeterminate() && !envs_.empty() && envs_.back().fn) {
                        TypePtr rt = envs_.back().fn->return_type;
                        if (!indeterminate_copyable(tinfo(), rt))
                            indeterminate_use("its conversion to `"
                                              + render_type_or_unknown(rt)
                                              + "` (a return value)");
                    }
                    // NRVO (#460): the Return IR node carries the
                    // returned block-local (when the operand was that
                    // bare local) — skip its dtor during this unwind.
                    // #1941 — the stamped slot IS the return object; it
                    // is relocated out of the frame at `FActivation`,
                    // AFTER the unwind's cleanups (a later local's
                    // destructor may still write it — [class.copy.
                    // elision]/1: under NRVO that write lands in the
                    // caller's object).
                    uw_ = Unwind{Unwind::Return, std::move(reg_), {}, nullptr,
                                 c.node ? c.node->var_ref : nullptr};
                    unwinding_ = true;
                    break;
                case Ctrl::KIfBranch:
                    if (to_bool(reg_)) push(xs(c.node));
                    else if (c.aux) push(xs(c.aux));
                    break;
                case Ctrl::KLoopHead: {
                    Ctrl chk = mk_node(Ctrl::KLoopCheck, c.node);
                    push(std::move(chk));
                    push(ev(loop_cond(c.node)));
                    break;
                }
                case Ctrl::KLoopCheck:
                    if (to_bool(reg_)) {
                        push_loop_advance(c.node);
                        push(xs(loop_body(c.node)));
                    }
                    // false: fall through; the FLoop marker pops next.
                    break;
                case Ctrl::KForStep: {
                    const IrNode* step = c.node->children[2].get();
                    if (step) {
                        if (step->kind == IrKind::Block) push(xs(step));
                        else push(ev(step));
                    }
                    break;
                }

                case Ctrl::FActivation:
                    // Body fell off the end with no `return`.
                    pop_activation();
                    reg_ = default_value(c.type);
                    if (ctrl_.empty()) result_ = reg_;
                    break;
                case Ctrl::FScope:
                    // Scope exited normally — run its RAII cleanup (dtors).
                    push_scope_cleanup(c.node);
                    break;
                case Ctrl::KResumeUnwind:
                    // Cleanup finished mid-unwind — restore the signal.
                    uw_ = Unwind{static_cast<Unwind::Kind>(c.idx),
                                 std::move(c.held),  // #1941
                                 c.label, c.type, c.nrvo, c.exc};
                    unwinding_ = true;
                    break;
                case Ctrl::KThrow:
                    if (is_gptr(c.held)) {   // #2300 T7c-2c review r1 F2
                        drop_result_lends(c.lend_mark);
                        TypePtr et = c.type;
                        while (et && et->kind == TypeKind::Reference) et = et->pointee;
                        const GuestAddr g = std::get<GuestAddr>(c.held.payload);
                        Value v = std::move(reg_);
                        if (v.type && v.type->kind == TypeKind::Reference) {
                            Place rp;
                            if (place_of_ptr(v, pointee_of(v.type), rp))
                                v = load_from(rp, nullptr);
                        }
                        // The operand of a byte class is read in its STATIC
                        // type (a reference's pointee is loaded as that
                        // type; a copy constructor the lowering emitted
                        // yields it), so another class here is a lowering
                        // the executor does not know: loud.
                        if (!v.type || v.type->kind != TypeKind::Struct
                            || v.type->class_def != et->class_def)
                            boom("internal: a thrown " + render_type_or_unknown(et)
                                 + " whose operand is a " + render_type_or_unknown(v.type)
                                 + " (#2300 T7c-2c)");
                        store_object(et, g, v);   // the bytes it was built in
                        ExcObject* o = new_exception_object(Value{}, et);
                        o->at = g;
                        uw_ = Unwind{Unwind::Throw, Value{}, {}, c.type};
                        uw_.exc = o;   // the unwind is its holder (refs = 1)
                        unwinding_ = true;
                        ++uncaught_count_;
                        break;
                    }
                    // #2300 T7c — the exception object is a host cell
                    // until T7d: a class value read from bytes is decoded.
                    if (needs_cells(reg_)) reg_ = cells_of(std::move(reg_));
                    // [except.throw]/3 — the exception object is copy-
                    // initialised from the operand with its STATIC type:
                    // `throw r` on an `A&` bound to an `E` (or `throw
                    // *this` in A's ctor, whose `this` is the whole
                    // object) throws an A, never the E image the glvalue
                    // read produced. It is a COPY-INITIALISATION, so it
                    // runs the static class's copy constructor on the
                    // operand (whose virtual bases live in the complete
                    // object, not in the subobject's dead per-path
                    // copy). Only a class with no copy-ctor body — a
                    // trivially copyable one, never one with a virtual
                    // base (`synthesize_implicit_constructors` always
                    // gives that one a body) — is copied as its bits.
                    if (c.type && c.type->kind == TypeKind::Struct
                        && c.type->class_def && reg_.type
                        && reg_.type->kind == TypeKind::Struct
                        && reg_.type->class_def != c.type->class_def) {
                        Class* sc = c.type->class_def;
                        const Function* cc = nullptr;
                        for (const Function* m : sc->methods) {
                            if (!m || m->owning_class != sc
                                || !m->is_constructor || !m->body
                                || m->params.size() != 2 || !m->params[1])
                                continue;
                            TypePtr pt = m->params[1]->type;
                            if (pt && pt->kind == TypeKind::Reference
                                && !pt->ref_is_rvalue && pt->pointee
                                && pt->pointee->kind == TypeKind::Struct
                                && pt->pointee->class_def == sc) {
                                cc = m;
                                break;
                            }
                        }
                        if (cc) {
                            Value src = std::move(reg_);
                            Value obj = default_value(c.type);
                            std::vector<Value> args;
                            args.push_back(ptr_val(cc->params[0]->type, &obj));
                            args.push_back(ptr_val(cc->params[1]->type, &src));
                            Machine sub(*this, Nested{});
                            sub.run_entry(*cc, std::move(args));
                            reg_ = std::move(obj);
                        } else if (Value* sub = subobject_slot(&reg_, sc)) {
                            // No copy-ctor body: every subobject copies
                            // trivially ([class.copy.ctor]/14 memberwise),
                            // so build the object from where each part
                            // REALLY lives — the class's own subobject,
                            // and each virtual base from the operand's
                            // complete object (the subobject only carries
                            // a dead per-path copy of it).
                            Value obj = *sub;
                            Class* srcc = reg_.type->class_def;
                            for (Class* vb : sc->virtual_subobjects) {
                                std::vector<std::size_t> dp, sp;
                                if (!vb || !find_subobject_path(sc, vb, dp)
                                    || !find_subobject_path(srcc, vb, sp))
                                    continue;
                                Value* d = &obj;
                                Value* s = &reg_;
                                for (std::size_t i : dp) {
                                    auto* f = get_list_if(&d->payload);
                                    d = (f && i < f->size()) ? &(*f)[i] : nullptr;
                                    if (!d) break;
                                }
                                for (std::size_t i : sp) {
                                    auto* f = s ? get_list_if(&s->payload) : nullptr;
                                    s = (f && i < f->size()) ? &(*f)[i] : nullptr;
                                    if (!s) break;
                                }
                                if (d && s) *d = *s;
                            }
                            reg_ = std::move(obj);
                        }
                    }
                    uw_ = Unwind{Unwind::Throw, reg_, {}, c.type};
                    unwinding_ = true;
                    ++uncaught_count_;
                    break;
                case Ctrl::KRestoreConstantEvaluation:
                    const_eval_ = c.flag;
                    break;
                case Ctrl::KZeroFill:
                    // The bytes no initialiser has written become zero;
                    // a cell object is zero already.
                    if (reg_place_.bytes && !reg_place_.bit_width && reg_place_.btype()) {
                        // #2300 T7d-3 — a BASE subobject of a class with
                        // virtual bases zeroes its non-virtual part only
                        // ([dcl.init]/6.2); a delegating constructor's
                        // `*this` is one unless it runs most-derived.
                        TypePtr zt = reg_place_.btype();
                        std::uint64_t n = gmem().data_size(zt);
                        const std::int64_t mode = c.node ? c.node->int_value : 0;
                        if (mode != 0 && zt->kind == TypeKind::Struct && zt->class_def
                            && !zt->class_def->layout.record.vbases.empty()) {
                            const Env* e = envs_.empty() ? nullptr : &envs_.back();
                            const bool complete =
                                mode == 2 && e && e->cctx_class == zt->class_def
                                && e->cctx_addr.addr == reg_place_.gaddr().addr;
                            if (!complete)
                                n = lifetime_size(zt);
                        }
                        // #2300 T7c-2a — a member pointer's zero is its null.
                        gmem().null_member_ptrs(reg_place_.gaddr(), zt, true, fail,
                                                n != gmem().data_size(zt));
                        gmem().zero_uninit(reg_place_.gaddr(), n, fail);
                    }
                    break;
                case Ctrl::KInitVPtrs:
                    // A byte object gets its vptrs; a host cell carries its
                    // dynamic type in `Value::type` / `this_cls` (since
                    // #2300 T7d-3 only a class with no valid byte layout, and
                    // a polymorphic base subobject of one): nothing to write.
                    if (byte_object(reg_))
                        init_vptrs(std::get<GuestAddr>(reg_.payload), c.node->class_ref);
                    break;
                case Ctrl::KRetAdjust:
                    // A thunk's covariant return (Itanium 2.5.3): the
                    // overrider's pointer / reference moved to the slot's
                    // return class. A null pointer stays null.
                    if (is_gptr(reg_)) {
                        GuestAddr g = std::get<GuestAddr>(reg_.payload);
                        if (c.flag) {
                            // #2300 T7d-3 — through a virtual base.
                            const auto* th = reinterpret_cast<const GuestMemory::ThunkRecord*>(
                                static_cast<std::uintptr_t>(to_wide(c.held).lo));
                            g = upcast(g, th->return_from, th->return_to,
                                       "a covariant return through a virtual base");
                        } else {
                            g.addr = wrap_addr(g.addr + static_cast<std::uint64_t>(
                                                            to_wide(c.held).lo));
                        }
                        reg_.payload = g;
                        if (c.type) reg_.type = c.type;
                    }
                    break;
                case Ctrl::KEndLifetime:
                    // #2300 T7c — the destructor returned: the object's
                    // value bytes are no longer an object's.
                    if (shared_->memory)
                        gmem().uninit(std::get<GuestAddr>(c.held.payload),
                                      static_cast<std::uint64_t>(c.idx), fail);
                    break;
                case Ctrl::KPopException:
                    // #1149 — the handler completed; the exception
                    // object dies with it ([except.throw]/4).
                    if (c.place.bytes) destroy_bytes(c.place.gaddr(), c.place.btype());
                    release_handler_temp(c.held);
                    pop_handler_exception();
                    break;
                case Ctrl::KCtorProgress:
                    // The constructor call completed normally — the
                    // object exists, so its scope-exit dtor may run
                    // (#696). Unwinding past this continuation is
                    // exactly the case where it may not.
                    envs_.back().constructed.insert(
                        {c.node->ctor_progress_var,
                         c.node->ctor_progress_index});
                    break;
                case Ctrl::KUnbindTemps:
                    // See push_scope_cleanup — the block's temp dtors have
                    // just run; drop their bindings so a re-evaluation of
                    // this frame starts from "unbound".
                    for (const auto& cl : c.node->cleanup) {
                        Variable* v = cleanup_target(cl.get());
                        if (v && v->is_temp) envs_.back().vars.erase(v);
                    }
                    break;
                case Ctrl::FLoop:
                    // Loop completed normally.
                    break;
                case Ctrl::FTry:
                    // Try body completed normally — no handler runs.
                    break;
                case Ctrl::FContract:
                    // Predicate completed normally — guard pops.
                    break;
            }
        }
    }

    void unwind_one() {
        Ctrl c = std::move(ctrl_.back());
        ctrl_.pop_back();
        // #2300 T7c-2c review r1 F3 — a constructing store that lent its
        // destination (`collect_lends`) and is unwound past — a throw out
        // of its initializer, a `return` / `break` / `goto` out of a
        // statement expression in it — never reaches its handler's
        // `drop_result_lends`: its lends die with it here, or a later
        // evaluation of the same call at the same depth that lends
        // nothing would build its return object in the dead destination.
        // (A coroutine resume runs in a machine of its own; its lends go
        // with that machine.)
        if (c.lend_mark != 0xffffffffu) drop_result_lends(c.lend_mark);
        // A thrown object's storage whose operand exited by an exception
        // of its own: no exception object was made of it.
        if (c.tag == Ctrl::KThrow && is_gptr(c.held))
            gmem().release(std::get<GuestAddr>(c.held.payload));
        // #2300 T7c-2c review r2 (R2-3) — [expr.new]/26: the storage a
        // new-expression allocated before its initializer
        // (`prealloc_new_result`) is deallocated when that initializer
        // exits by an exception.
        if (((c.tag == Ctrl::KNewAlloc && c.idx == 2) || c.tag == Ctrl::KNewCopy)
            && is_gptr(c.held))
            gmem().release(std::get<GuestAddr>(c.held.payload));
        if ((c.tag == Ctrl::KNewCtorArg || c.tag == Ctrl::KNewFinish) && c.flag
            && c.place.bytes)
            gmem().release(c.place.gaddr());
        // #2300 T7c-2c review r3 (S1, #2074) — an array new-expression whose
        // element initialization exits by an exception: the elements already
        // constructed are destroyed in reverse order and the storage (array
        // cookie included) is deallocated ([expr.new]/26, [except.ctor]/3).
        if (c.tag == Ctrl::KNewArrayCtor && is_gptr(c.held) && c.node
            && c.node->type && c.node->type->pointee
            && byte_repr(c.node->type->pointee)) {
            const GuestAddr g = std::get<GuestAddr>(c.held.payload);
            TypePtr pe = c.node->type->pointee;
            const std::uint64_t es = static_cast<std::uint64_t>(
                type_byte_size(module_->target, pe));
            // `c` is the continuation of element `c.idx - 1`, whose
            // constructor threw: [first, c.idx - 1) completed, `first` the
            // loop's first element — the braced prefix before it is built
            // later, and the push sites clamp it to the count (kept off
            // `Ctrl`: a field there costs every continuation, ~1 % Ir).
            const std::size_t first = std::min<std::size_t>(
                static_cast<std::size_t>(c.node->new_array_init_count), c.base_idx);
            for (std::size_t i = c.idx - 1; i > first; --i) {
                GuestAddr e = g;
                e.addr += (i - 1) * es;
                destroy_bytes(e, pe);
            }
            if (c.flag) release_array_block(g);
        }
        if (c.tag == Ctrl::KNewInitGuard && c.idx > 0 && c.node && c.node->var_ref)
            unwind_new_init(*c.node, c.idx);
        switch (c.tag) {
            case Ctrl::KVarBind: {
                // [stmt.dcl]/4 (#651) — the initializer of a
                // block-scope static exited by throwing, so the object
                // is NOT initialised and the next pass through the
                // declaration must try again. `static_inited` went up
                // before the initializer ran (that is what stops a
                // RECURSIVE re-entry from constructing twice); undo it
                // here, on the one path where a retry is required.
                // Class-typed statics take the IR once-guard route
                // instead — their ctor is a sibling statement, not this
                // VarDecl's operand.
                //
                // The same rule holds per THREAD for a `thread_local`
                // scalar (#664): its first-reach gate is the per-thread
                // `thread_local_inited_` set, raised on the same
                // "before the initializer" schedule. The two branches
                // mirror the entry gate's precedence — a variable that
                // is both `static` and `thread_local` went up on the
                // per-thread set only, so it must come down there.
                if (uw_.kind == Unwind::Throw && c.node
                    && c.node->kind == IrKind::VarDecl && c.node->var_ref) {
                    const Variable* v = c.node->var_ref;
                    if (v->is_thread_local) {
                        tls_host().thread_local_inited_.erase(v);
                    } else if (v->is_static) {
                        shared_->static_inited.erase(v);
                        auto& ord = shared_->static_init_order;
                        ord.erase(std::remove(ord.begin(), ord.end(), v),
                                  ord.end());
                    }
                }
                break;
            }
            case Ctrl::FScope: {
                // Goto targeting a Label in THIS block: resume there with no
                // cleanup (locals stay in scope — intra-block jump).
                // `push_goto_entry` also descends into a nested block
                // or loop body when the label is buried there (#587 —
                // a `goto` into an inner block, and the switch
                // dispatch chain's goto for Duff's device), pushing
                // the frames those enclosing statements would have
                // pushed. Labels are unique within a function, so a
                // descent can never steal a jump meant for an
                // enclosing scope: this block simply doesn't hold it.
                if (uw_.kind == Unwind::Goto) {
                    if (push_goto_entry(c.node, uw_.label)) {
                        unwinding_ = false;
                        break;
                    }
                }
                // Otherwise (Return/Break/Continue, or cross-block Goto): run
                // RAII cleanup, then resume the unwind. A KResumeUnwind below
                // the cleanup restores the signal (incl. the Goto label).
                {
                    const Variable* skip =
                        (uw_.kind == Unwind::Return) ? uw_.nrvo : nullptr;
                    if (scope_has_live_cleanup(c.node, skip)) {
                        Ctrl resume = mk(Ctrl::KResumeUnwind);
                        resume.idx = static_cast<std::size_t>(uw_.kind);
                        resume.held = std::move(uw_.value);  // #1941
                        resume.label = uw_.label;
                        resume.type = uw_.thrown_type;   // preserve a Throw's type
                        resume.nrvo = uw_.nrvo;          // preserve NRVO skip (#460)
                        resume.exc = uw_.exc;            // preserve the re-raised object (#1155)
                        uw_.exc = nullptr;
                        unwinding_ = false;
                        push(std::move(resume));
                        push_scope_cleanup(c.node, skip);
                    }
                }
                break;
            }
            case Ctrl::FLoop:
                if (uw_.kind == Unwind::Break) { unwinding_ = false; }
                else if (uw_.kind == Unwind::Continue) {
                    unwinding_ = false;
                    // Re-arm the loop marker so the *next* iteration's
                    // continue / break also lands here. The initial
                    // While/For entry pushes one FLoop; `unwind_one`
                    // already popped it for this iteration, so without
                    // re-pushing we'd run the next iteration with no
                    // loop guard and the second `continue` would
                    // escape past the function frame.
                    push(mk_node(Ctrl::FLoop, c.node));
                    push_loop_advance(c.node);
                }
                // Return: keep unwinding past the loop.
                break;
            case Ctrl::FTry: {
                if (uw_.kind != Unwind::Throw) break;   // pass other unwinds
                const IrNode& tn = *c.node;
                for (std::size_t i = 1; i < tn.children.size(); ++i) {
                    const IrNode* cc = tn.children[i].get();
                    if (!cc || cc->kind != IrKind::Catch) continue;
                    if (!catch_matches(uw_.thrown_type, *cc)) continue;
                    const bool by_ref = (cc->var_ref && cc->var_ref->type
                        && cc->var_ref->type->kind == TypeKind::Reference);
                    // #1149 — the exception object is a record of its
                    // own from here, whatever the handler's form: a
                    // reference binds to it, a by-value handler copies
                    // out of it, a `catch (...)` names it not at all,
                    // and all three release it the same way when the
                    // activation exits. It used to be allocated only
                    // for a by-reference handler, and as a COPY of the
                    // unwind register — so `catch (S& r) { r.v = 1;
                    // throw; }` rethrew the unmutated original. A
                    // RE-RAISE (a bare `throw;`, `rethrow_exception(p)`)
                    // hands the object over instead of building one:
                    // this activation, the handler it was rethrown
                    // from and `p` then hold the SAME object, and the
                    // unwind's own reference becomes this
                    // activation's ([except.throw]/4, #1155).
                    ExcObject* exc_rec = uw_.exc;
                    Place handler_object;   // a by-value handler's, in bytes
                    Value handler_temp;     // a `B* const&` handler's temporary
                    if (!exc_rec) exc_rec = new_exception_object(
                            uw_.value, uw_.thrown_type);
                    uw_.exc = nullptr;
                    Value* exc_obj = &exc_rec->value;
                    if (cc->var_ref && exc_rec->at.addr != 0) {
                        // #2300 T7c-2c review r1 F2 — the object is in
                        // bytes: a reference handler binds it (its base
                        // subobject for a base class handler), a by-value
                        // one is initialised from it.
                        TypePtr ht = cc->var_ref->type;
                        TypePtr hc = by_ref ? pointee_of(ht) : ht;
                        GuestAddr a = exc_rec->at;
                        // #2300 T7d-3 — through a virtual base too (`upcast`).
                        if (hc && hc->kind == TypeKind::Struct && hc->class_def
                            && exc_rec->type && exc_rec->type->class_def)
                            handler_upcast(a, exc_rec->type->class_def, hc->class_def);
                        Value hv;
                        Place bp;
                        const bool hb = var_bytes(cc->var_ref, bp) && !bp.bit_width;
                        // #2300 T7d-4 — a thrown POINTER to a class caught
                        // as a pointer to a base ([except.handle]/3.3): the
                        // handler's pointer is the converted one. By value
                        // it is initialised with it; a `B* const&` binds a
                        // TEMPORARY holding it ([dcl.init.ref]/5.4.2).
                        // #2300 T7d-4 review r1 S2 — its lifetime is the
                        // REFERENCE's ([class.temporary]/6): it dies when
                        // the handler exits (`KPopException` releases it),
                        // however long the exception object lives on (an
                        // `exception_ptr` from `current_exception()`).
                        TypePtr hp = hc && hc->kind == TypeKind::Pointer ? hc : nullptr;
                        const Class* tpc = pointee_class_of(exc_rec->type);
                        const Class* hpc = hp ? pointee_class_of(hp) : nullptr;
                        const bool ptr_conv = tpc && hpc && tpc != hpc
                                              && up_path(tpc, hpc).found;
                        Value conv;
                        if (ptr_conv) {
                            conv = load_object(exc_rec->type, a);
                            if (auto* g = std::get_if<GuestAddr>(&conv.payload)) {
                                GuestAddr pa = *g;
                                if (pa.addr != 0) handler_upcast(pa, tpc, hpc);
                                conv.payload = pa;
                            }
                            conv.type = hp;
                        }
                        if (by_ref && ptr_conv) {
                            GuestAddr t = gmem().allocate(
                                static_cast<std::uint64_t>(type_byte_size(module_->target, hp)),
                                static_cast<std::uint64_t>(type_byte_align(module_->target, hp)),
                                mem::BlockKind::Exception, hp);
                            store_object(hp, t, conv);
                            handler_temp = gptr_val(hp, t);
                            hv.type = ht;
                            hv.payload = t;
                        } else if (ptr_conv) {
                            hv = std::move(conv);
                        } else if (by_ref) {
                            hv.type = ht;
                            hv.payload = a;
                        } else if (hb && hc && hc->kind == TypeKind::Struct
                                   && copy_construct_bytes(hc, bp.gaddr(), a)) {
                            // [except.handle]/15: the handler's object is
                            // copy-initialised from the exception object —
                            // its copy constructor ran, in place.
                            note_byte_live(cc->var_ref);
                            hv = Value{};
                        } else {
                            hv = load_object(hc ? hc : exc_rec->type, a);
                        }
                        if (hv.type || hv.payload.index() != 0) {
                            if (hb) store_var_bytes(bp, std::move(hv));
                            else envs_.back().vars[cc->var_ref] = std::move(hv);
                        }
                        // The handler's own object dies when the handler
                        // exits, before the exception object ([except.
                        // handle]/15 — the lowering registers no cleanup
                        // for it): `KPopException` destroys it.
                        if (!by_ref && hb && hc && hc->kind == TypeKind::Struct)
                            handler_object = bp;
                    } else if (cc->var_ref) {
                        if (by_ref) {
                            Value* bound = exc_obj;
                            // `catch (B* const& e)` of a thrown `C*`: the
                            // reference binds a converted `B*`.
                            TypePtr hp = pointee_of(cc->var_ref->type);
                            const Class* tc = pointee_class_of(uw_.thrown_type);
                            const Class* hc = hp && hp->kind == TypeKind::Pointer
                                                  ? pointee_class_of(hp) : nullptr;
                            if (tc && hc && tc != hc && up_path(tc, hc).found) {
                                Value conv = *exc_obj;
                                if (auto* g = std::get_if<GuestAddr>(&conv.payload)) {
                                    GuestAddr a = *g;
                                    handler_upcast(a, tc, hc);
                                    conv.payload = a;
                                }
                                conv.type = hp;
                                exc_rec->converted.push_back(
                                    std::make_unique<Value>(std::move(conv)));
                                bound = exc_rec->converted.back().get();
                            }
                            Value rv; rv.type = cc->var_ref->type;
                            rv.payload = bound;
                            envs_.back().vars[cc->var_ref] = std::move(rv);
                        } else {
                            Value sliced = *exc_obj;
                            Class* derived = (uw_.thrown_type
                                && uw_.thrown_type->kind == TypeKind::Struct)
                                    ? uw_.thrown_type->class_def : nullptr;
                            Class* base = cc->class_ref;
                            if (derived && base && derived != base) {
                                std::vector<std::size_t> path;
                                if (find_subobject_path(derived, base, path)) {
                                    Value* cur = &sliced; bool ok = true;
                                    for (auto idx : path) {
                                        auto* f = get_list_if(&cur->payload);
                                        if (!f || idx >= f->size()) { ok = false; break; }
                                        cur = &(*f)[idx];
                                    }
                                    if (ok) { Value sc = *cur; sliced = std::move(sc); }
                                }
                            }
                            // #2300 T7c — [except.handle]/3: a handler of
                            // type `B*` catches a thrown `D*` through the
                            // derived-to-base POINTER conversion, which
                            // moves the address by the base's offset (a
                            // run-time conversion: no IR site to adjust).
                            {
                                const Class* tc = pointee_class_of(uw_.thrown_type);
                                const Class* hc = pointee_class_of(cc->var_ref->type);
                                if (tc && hc && tc != hc && up_path(tc, hc).found) {
                                    if (auto* g = std::get_if<GuestAddr>(&sliced.payload)) {
                                        GuestAddr a = *g;
                                        handler_upcast(a, tc, hc);
                                        sliced.payload = a;
                                    }
                                    sliced.type = cc->var_ref->type;
                                }
                            }
                            if (Place bp; var_bytes(cc->var_ref, bp))   // #2300 T7b
                                store_var_bytes(bp, std::move(sliced));
                            else
                                envs_.back().vars[cc->var_ref] = std::move(sliced);
                        }
                    }
                    active_exceptions_.push_back(exc_rec);
                    unwinding_ = false;
                    // Handler activated — the exception is no longer
                    // uncaught ([except.uncaught]/1).
                    if (uncaught_count_ > 0) --uncaught_count_;
                    {
                        Ctrl pop = mk(Ctrl::KPopException);
                        if (handler_object.bytes) pop.place = handler_object;
                        pop.held = std::move(handler_temp);
                        push(std::move(pop));
                    }
                    if (!cc->children.empty() && cc->children[0])
                        push(xs(cc->children[0].get()));
                    return;
                }
                break;   // no handler matched — keep unwinding
            }
            case Ctrl::FContract:
                // Predicate threw — catch and route to the handler with
                // det_tag=2 (evaluation_exception detection mode).
                if (uw_.kind == Unwind::Throw) {
                    unwinding_ = false;
                    // The contract guard swallows the throw the same
                    // way a handler does — keep the uncaught count
                    // balanced.
                    if (uncaught_count_ > 0) --uncaught_count_;
                    finish_contract(*c.node, false, true);
                }
                break;
            case Ctrl::FActivation:
                // #1941 — before the frame dies: the returned object is
                // the stamped slot itself, not the image read earlier.
                if (uw_.kind == Unwind::Return && uw_.nrvo
                    && !reread_return_object(*uw_.nrvo, uw_.value))
                    relocate_return_object(*uw_.nrvo, uw_.value);
                pop_activation();
                if (uw_.kind == Unwind::Return) {
                    // The returned value lands in the function's declared
                    // return type, narrowing when that type is narrower
                    // than the int64 the operand was computed in (#247).
                    reg_ = narrow_arith(std::move(uw_.value), c.type);  // #1941
                    unwinding_ = false;
                    if (ctrl_.empty()) result_ = reg_;
                } else if (uw_.kind == Unwind::Throw) {
                    // [except.spec]/9 — a throw escaping a noexcept function
                    // terminates (plain runtime_error → non-zero exit, no
                    // `cps-interp:` prefix so it's not miscounted as UNSUP).
                    if (c.flag) {
                        std::string fn = c.callee && c.callee->name.size()
                            ? std::string(c.callee->name) : std::string();
                        std::string msg = "terminate called: noexcept function";
                        if (!fn.empty()) msg += " '" + fn + "'";
                        msg += " threw an instance of '"
                            + render_type_or_unknown(uw_.thrown_type) + "'";
                        throw std::runtime_error(msg);
                    }
                    // else propagate to the caller's handler.
                } else {
                    boom("break/continue/goto escaped its function");
                }
                break;
            case Ctrl::KRestoreConstantEvaluation:
                const_eval_ = c.flag;
                if (uw_.kind == Unwind::Throw)
                    boom("constinit initializer is not a constant expression");
                break;
            case Ctrl::KPopException:
                // Leaving a handler abnormally — `return` out of a
                // catch block, or a throw from inside one. The pop is
                // an ordinary continuation, so discarding it (what the
                // default arm below used to do) left the exception on
                // `active_exceptions_` forever: a later bare `throw;`
                // would re-raise a stale exception, and
                // `current_exception()` outside any handler answered
                // non-null. #568 stage E.
                // #1149 — the object is destroyed here too: leaving a
                // handler by `return` or by a throw is still the last
                // handler for it exiting.
                if (c.place.bytes) destroy_bytes(c.place.gaddr(), c.place.btype());
                release_handler_temp(c.held);
                pop_handler_exception();
                break;
            default:
                // Any continuation being unwound past — discard.
                break;
        }
    }

    // --- small kont builders ---
    static Value bool_val(bool b, TypePtr t) { Value v; v.type = t; v.payload = b; return v; }
    static Ctrl conv_bool(TypePtr t) { Ctrl c; c.tag = Ctrl::KConvert; c.type = t; return c; }

    Value inc_dec(UnOp op, Place p, TypePtr resultType) {
        const std::int64_t delta =
            (op == UnOp::PreInc || op == UnOp::PostInc) ? 1 : -1;
        const bool is_pre = (op == UnOp::PreInc || op == UnOp::PreDec);
        if (p.bytes) {
            // #2300 T7a — the object in bytes: read it, step the value
            // through the one cell implementation, write it back.
            Value tmp = load_from(p, nullptr);   // #2300 T7c: a bit-field too
            tmp.type = p.btype();
            Place tp;
            tp.slot = &tmp;
            Value out = inc_dec(op, tp, resultType);
            store_place(p, tmp);
            return out;
        }
        if (auto* g = std::get_if<GuestAddr>(&p.slot->payload);
            g && p.slot->type && p.slot->type->kind == TypeKind::Pointer) {
            // #2300 T7a — `++p` on a byte address is `p += 1`: one element
            // of the pointee, checked against the allocation.
            const std::int64_t es = ptr_elem_bytes(module_->target, p.slot->type);
            if (es <= 0) boom("increment of a pointer to an incomplete type");
            const GuestAddr before = *g;
            gmem().check_arith(before, delta, es, "pointer arithmetic", boom_fail());
            GuestAddr after = before;
            after.addr = wrap_addr(after.addr + static_cast<std::uint64_t>(delta * es));
            p.slot->payload = after;
            Value out;
            out.type = resultType;
            out.payload = is_pre ? after : before;
            return out;
        }
        if (p.slot->type && p.slot->type->kind == TypeKind::Pointer) {
            auto* curr = std::get_if<Value*>(&p.slot->payload);
            if (!curr) boom("inc/dec of pointer cell with non-pointer payload");
            Value* before = *curr;
            // #525 — `++p` is pointer arithmetic like any other
            // ([expr.pre.incr]/1 defines it as `p += 1`), so it has to be
            // bounds-checked here too. Without this, a loop that steps
            // past the end never forms a `p + n` and the escape reached
            // the host silently: the earlier claim that the check at
            // `p + n` / `p[i]` covers observability is false for a pointer
            // that is only ever STEPPED. Stepping TO one-past-the-end
            // stays legal — check_ptr_bounds accepts offset == count —
            // so the ordinary `for (it = p; it != e; ++it)` walk is
            // untouched and only the step BEYOND that traps.
            const FailFn& fail = boom_fail();
            check_ptr_bounds(*p.slot, before, delta, "pointer arithmetic", fail);
            Value* after = before + delta;
            // #645 — the step moves one element, i.e. `sizeof(*p)`
            // bytes; the slot's own anchor advances with it. Unknown
            // element size drops the anchor rather than leaving a stale
            // offset behind (see `carry_ptr` in interp_ops.cpp).
            const std::int64_t es = ptr_elem_bytes(module_->target, p.slot->type);
            const std::int64_t off_before = p.slot->obj_off();
            Value* const root_before = p.slot->obj_root();
            if (root_before && es > 0)
                p.slot->set_anchor(root_before, off_before + delta * es);
            else p.slot->set_anchor(nullptr, 0);
            p.slot->payload = after;   // in-place: the slot keeps its provenance
            Value out; out.type = resultType;
            out.payload = is_pre ? after : before;
            // #452 — `++p` stays inside the same block, so the stepped
            // pointer inherits the slot's provenance.
            if (is_pre) {
                out.copy_ptr_meta_from(*p.slot);
            } else {
                // The post-step value: the slot's root (dropped with an
                // unknown element size, as the slot's is) at the offset
                // from BEFORE the step.
                out.set_ptr_meta(p.slot->prov_base(), p.slot->prov_count(),
                                 (root_before && es > 0) ? root_before
                                                         : nullptr,
                                 off_before);
            }
            return out;
        }
        // A floating slot must be stepped in floating point (#447) — and
        // in ITS format (#2300 T5): `++f` on a `float` is `f = f + 1.0f`,
        // rounded to binary32. The step is `apply_bin_op`'s, so a `++` and
        // a `+= 1` can never compute differently. The static type of the
        // expression (`resultType`, the operand's type) is the authority;
        // the payload decides only for an untyped slot.
        const FailFn& fail = boom_fail();
        TypePtr st = resultType;
        while (st && st->kind == TypeKind::Reference) st = st->pointee;
        if (!st || (st->kind != TypeKind::Int && st->kind != TypeKind::Float
                    && st->kind != TypeKind::Bool))
            st = p.slot->type;
        const bool is_float_slot =
            (st && st->kind == TypeKind::Float)
            || std::holds_alternative<double>(p.slot->payload)
            || std::holds_alternative<float>(p.slot->payload)
            || std::holds_alternative<SoftFloat>(p.slot->payload);
        if (is_float_slot && st && st->kind == TypeKind::Float) {
            const Value prev = narrow_arith(*p.slot, st);
            // `x + 1` through THE binary operation (T5 review N10): the
            // same format dispatch, evaluation method and constant-mode
            // rules as `x += 1`; then stored, i.e. rounded to x's type.
            Value one;
            one.payload = Wide::from_i64(delta);   // an untyped integer: signed
            const Value sum = apply_bin_op(module_->target, BinOp::Add, prev, one,
                                           st, nullptr, st, eval_mode(), fail);
            Value next = narrow_arith(sum, st);
            next.type = st;
            *p.slot = next;
            Value out; out.payload = (is_pre ? next : prev).payload;   // a fresh value: no slot bits
            out.type = resultType;
            return out;
        }
        // `++x` on an integer is `x = (T)(x + 1)`: the sum is computed in
        // the promoted type and stored back converted to T, so an
        // `unsigned char` at 255 wraps to 0 rather than growing to 256
        // (#246), and a `bool` saturates at true (`++b` is ill-formed
        // since C++17; `--b` always was). convert() owns the conversion.
        // `resultType` is the static type of the ++/-- expression, i.e.
        // the operand's own type, and is preferred over the slot's: a
        // plain `Assign` overwrites the slot's type with the RHS's (#247).
        TypePtr wt = (st && (st->kind == TypeKind::Int
                             || st->kind == TypeKind::Bool))
                         ? st : nullptr;
        if (!wt) boom("increment/decrement of a slot with no arithmetic type");
        const Value prev = narrow_arith(*p.slot, wt);
        // The sum in the PROMOTED type of the operand ([expr.pre.incr]/1:
        // `x += 1`), where a constant evaluation refuses signed overflow
        // (#2319), then converted back to the operand's type.
        const std::optional<::target::IntKind> pk =
            promoted_int_kind_of(tinfo(), wt);
        if (!pk) boom("increment/decrement of a non-integer slot");
        IntShape ps;
        ps.bits = tinfo().int_rep(*pk).width_bits;
        ps.sgn = tinfo().is_signed(*pk);
        const Wide a = wide_wrap(to_wide(prev), ps.bits, ps.sgn);
        const Wide exact = wide_add(a, Wide::from_i64(delta));
        const Wide sum = wide_wrap(exact, ps.bits, ps.sgn);
        if (const_eval_ && ps.sgn && sum != exact)
            boom("signed integer overflow in a constant expression: the "
                 "increment does not fit a " + std::to_string(ps.bits)
                 + "-bit signed integer ([expr.pre]/4, [expr.const]/5.8)");
        Value next;
        if (wt->kind == TypeKind::Int && !wt->int_.field_bits && *pk == wt->int_.kind) {
            // its own promotion: the sum is already a value of the type
            // (T5 review round 3, N3 — the hot `++i`)
            next.payload = sum;
            next.type = wt;
        } else {
            Value sv; sv.payload = sum;
            if (!convert_scalar(tinfo(), sv, nullptr, wt, next, fail))
                boom("increment/decrement: no conversion back to the operand");
        }
        Value stored = next;
        stored.type = p.slot->type ? p.slot->type : wt;
        // Keep the slot's provenance-free shape: a whole-value store.
        *p.slot = stored;
        Value out; out.payload = (is_pre ? next : prev).payload;   // a fresh value: no slot bits
        out.type = resultType;
        return out;
    }

    static const IrNode* loop_cond(const IrNode* loop) {
        return loop->kind == IrKind::For ? loop->children[1].get()
                                         : loop->children[0].get();
    }
    static const IrNode* loop_body(const IrNode* loop) {
        return loop->kind == IrKind::For ? loop->children[3].get()
                                         : loop->children[1].get();
    }

    // The lvalue of a class field: `fn.class_ref`-relative field
    // `index` of the object currently in `reg_place_`. Shared by
    // `IrKind::FieldAccess` (index fixed at lowering time) and
    // `IrKind::MemberPtrAccess` (index computed at run time from a
    // pointer-to-data-member value, #611) — the base-subobject
    // remap, reference-field auto-deref and #645 byte anchoring
    // below are identical for both and must stay that way.
    // [class.union]/1 — the members of a union all name the SAME
    // storage: "at most one of the non-static data members can be
    // active at any time". The lowerer gives every member its own
    // `field_index`, so route each of them onto the union's ONE
    // representative slot and remember the member's declared type as
    // the place's `view`, which `KLToR` uses to reinterpret whatever
    // the last write left there. Without this a write through one
    // member is invisible through every other one (#685).
    void enter_field_place(const IrNode& fn, std::size_t index) {
        // #921 — `a[N].f` names a member of an object that does not
        // exist; only the address of `a[N]` itself is well-defined.
        CPPLET_REJECT_ONE_PAST(reg_place_, "member access");
        if (reg_place_.bytes) {
            enter_field_bytes(fn, index);
            return;
        }
        TypePtr view = nullptr;
        if (Class* dc = fn.class_ref;
            dc && index < dc->field_union_rep.size()) {
            const int rep = dc->field_union_rep[index];
            if (rep >= 0) {
                view = dc->fields[index].type;
                index = static_cast<std::size_t>(rep);
            }
        }
        enter_field_slot(fn, index);
        // A reference member bound to bytes yields a byte place, whose
        // `view` is its object type (`Place::set_bytes`): keep it.
        if (!reg_place_.bytes) reg_place_.view = view;
    }

    // #2300 T7c-2a — the member of class `c` a pointer to data member of
    // byte offset `off` and member type `mt` designates, as a path of
    // field indices: an own member at exactly that offset and of that type
    // (a union's members share an offset: the type tells them apart), else
    // one inside the non-virtual base subobject whose bytes hold the
    // offset ([conv.mem]/2 moves a base member's offset into the derived
    // class). False when no member is there — bytes no `&C::m` made.
    bool member_path_at(const Class* c, std::int64_t off, TypePtr mt,
                        std::vector<std::size_t>& path) {
        if (!c) return false;
        const std::size_t nvb = c->virtual_subobjects.size();
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            const bool own = i >= c->field_origin.size() || c->field_origin[i] == c;
            if (!own || c->fields[i].bit_width >= 0 || c->fields[i].type != mt)
                continue;
            if (field_byte_offset(module_->target, c, i) == off) {
                path.push_back(i);
                return true;
            }
        }
        for (std::size_t i = nvb; i < c->fields.size(); ++i) {
            const bool own = i >= c->field_origin.size() || c->field_origin[i] == c;
            TypePtr ft = c->fields[i].type;
            if (own || !ft || ft->kind != TypeKind::Struct
                || ft->class_def != c->field_origin[i])
                continue;
            const std::int64_t fo = field_byte_offset(module_->target, c, i);
            const std::int64_t sz = type_byte_size(module_->target, ft);
            if (fo < 0 || off < fo || off >= fo + std::max<std::int64_t>(sz, 1))
                continue;
            path.push_back(i);
            if (member_path_at(ft->class_def, off - fo, mt, path)) return true;
            path.pop_back();
        }
        return false;
    }
    // The member a pointer to data member designates in the CELL object at
    // `reg_place_` (a class still held as cells, until T7c-2c / T7d): the
    // byte offset mapped back to its field path by the layout, then
    // entered field by field exactly as a FieldAccess would (the receiver's
    // base remap, a union's representative slot).
    void enter_member_at_offset(const IrNode& mn, const Class* pmc, std::int64_t off,
                                TypePtr mt) {
        std::vector<std::size_t> path;
        // A member pointer cast down to a base's type (`static_cast<int
        // B::*>(&D::d)`) designates a member OUTSIDE the base subobject,
        // valid when the object's dynamic type contains it
        // ([expr.mptr.oper]/4): the offset is resolved in the complete
        // object, the base's own offset in it added.
        if (pmc && !member_path_at(pmc, off, mt, path) && reg_place_.slot
            && reg_place_.slot->type && reg_place_.slot->type->kind == TypeKind::Struct
            && reg_place_.slot->type->class_def != pmc) {
            const Class* dyn = reg_place_.slot->type->class_def;
            std::int64_t boff = 0;
            path.clear();
            if (base_subobject_offset(module_->target, dyn, pmc, boff)
                && member_path_at(dyn, off + boff, mt, path))
                pmc = dyn;
            else
                path.clear();
        }
        if (!pmc || (path.empty() && !member_path_at(pmc, off, mt, path)))
            boom("access through an invalid pointer to member: no member of type `"
                 + render_type_or_unknown(mt) + "` at offset " + std::to_string(off)
                 + " of " + (pmc ? std::string(pmc->name) : std::string("<class>"))
                 + loc_suffix(mn));
        const Class* cur = pmc;
        for (std::size_t step : path) {
            IrNode fa;
            fa.kind = IrKind::FieldAccess;
            fa.class_ref = const_cast<Class*>(cur);
            fa.type = cur->fields[step].type;
            fa.start_loc = mn.start_loc;
            fa.tu_index = mn.tu_index;
            enter_field_place(fa, step);
            TypePtr ft = cur->fields[step].type;
            cur = ft && ft->kind == TypeKind::Struct ? ft->class_def : nullptr;
        }
    }

    // #2300 T7c — a member or base subobject of a class object in bytes:
    // `object + field_byte_offset` (docs/design/interp-byte-heap.md §1.7).
    // A union member sits at its own offset (the overlap is real, #2347);
    // a bit-field is a bit range of its allocation unit. The object's
    // static class is the place's type, which a base conversion adjusted
    // (`Convert` with a base offset, #2065): a FieldAccess of another
    // class names an unadjusted conversion, which traps rather than reads
    // the wrong bytes.
    void enter_field_bytes(const IrNode& fn, std::size_t index) {
        TypePtr ot = reg_place_.btype();
        while (ot && ot->kind == TypeKind::Reference) ot = ot->pointee;
        Class* c = fn.class_ref;
        if (!ot || ot->kind != TypeKind::Struct || !ot->class_def)
            boom("FieldAccess on a non-class object in byte storage"
                 + field_ident(fn, index) + loc_suffix(fn));
        if (!c) c = ot->class_def;
        // A zero-offset base (the first non-empty base, an empty base) is
        // at the object's own address: the lowering leaves that relabel
        // as it is, and so does the place.
        std::int64_t zoff = -1;
        if (ot->class_def != c
            && ((base_subobject_offset(module_->target, ot->class_def, c, zoff)
                 && zoff == 0)
                || (base_subobject_offset(module_->target, c, ot->class_def, zoff)
                    && zoff == 0)))
            zoff = 0;
        if (ot->class_def != c && zoff != 0)
            boom("internal: FieldAccess of " + std::string(c->name)
                 + " on an object of class " + std::string(ot->class_def->name)
                 + " in byte storage (a base conversion the lowering did not "
                   "adjust, #2065)" + loc_suffix(fn));
        // #2300 T7d-3 — a VIRTUAL base's slot (the first
        // `virtual_subobjects.size()` fields): its offset is the complete
        // object's, so a `c` that is a base subobject of a more derived
        // object has it elsewhere — read from the object's vtable
        // (`vbase_address`). A complete object the lowering proved
        // (`bool_value`) takes the layout's offset, checked against the
        // vtable while that serves it.
        if (index < c->virtual_subobjects.size()) {
            const GuestAddr obj = reg_place_.gaddr();
            TypePtr vt = c->fields[index].type;
            const Class* vb = vt && vt->kind == TypeKind::Struct ? vt->class_def : nullptr;
            if (!vb) boom("internal: a virtual base slot of no class" + loc_suffix(fn));
            if (fn.bool_value) {
                reg_place_ = field_place_bytes(obj, c, index, &fn);
                // Review r1 S1 — the stamp is a claim the vtable can refute:
                // whenever the vptr names a vtable serving `c`, the object
                // must BE a complete `c` (a base subobject's would place the
                // virtual base elsewhere). Uninitialised or another class's
                // vptr (Phase 1, a destructor's epilogue): nothing to check.
                int why = 0;
                const GuestMemory::VTableRecord* r = try_dynamic_of(obj, c, why);
                if (why == 0 && (r->true_complete != c || r->true_offset != 0))
                    boom("internal: the virtual base `" + std::string(vb->name)
                         + "` reached at the static offset of a COMPLETE `"
                         + std::string(c->name) + "` in a `" + std::string(c->name)
                         + "` that is a base subobject of a `"
                         + std::string(r->true_complete ? r->true_complete->name : "?")
                         + "` (#2300 T7d-3)" + loc_suffix(fn));
                return;
            }
            reg_place_ = byte_place(vbase_address(obj, c, vb,
                                                  "access to the virtual base `"
                                                      + std::string(vb->name) + "`"),
                                    vt);
            return;
        }
        reg_place_ = field_place_bytes(reg_place_.gaddr(), c, index, &fn);
        // #2300 T7c-2c — a REFERENCE member is a pointer in the object's
        // bytes. The store that binds it (`ref_bind_node_`: a mem-
        // initializer or aggregate element binding the member) writes that
        // pointer; every other use names the REFERENT.
        TypePtr ft = reg_place_.btype();
        if (ft && ft->kind == TypeKind::Reference) {
            if (&fn == ref_bind_node_) {
                ref_bind_node_ = nullptr;
                return;
            }
            const GuestAddr at = reg_place_.gaddr();
            if (!gmem().initialised(at, static_cast<std::uint64_t>(
                                            type_byte_size(module_->target, ft)),
                                    boom_fail()))
                boom("use of the reference member" + field_ident(fn, index)
                     + " before it is bound" + loc_suffix(fn));
            const Value pv = gmem().load(ft, at, boom_fail());
            Place rp;
            if (!place_of_ptr(pv, pointee_of(ft), rp))
                boom("a reference member bound to null" + field_ident(fn, index)
                     + loc_suffix(fn));
            reg_place_ = rp;
        }
    }
    // Member `index` of the object of class `c` at `obj`.
    Place field_place_bytes(GuestAddr obj, const Class* c, std::size_t index,
                            const IrNode* src) {
        // (The location is spelled only on a failure: this is every
        // member access's path.)
        auto at = [&]() { return src ? loc_suffix(*src) : std::string(); };
        if (index >= c->fields.size())
            boom("FieldAccess index out of range"
                 + (src ? field_ident(*src, index) : std::string()) + at());
        const std::int64_t fo = field_byte_offset(module_->target, c, index);
        if (fo < 0)
            boom("FieldAccess on a class with no layout"
                 + (src ? field_ident(*src, index) : std::string()) + at());
        const Field& f = c->fields[index];
        GuestAddr g = obj;
        g.addr += static_cast<std::uint64_t>(fo);
        Place pl = byte_place(g, f.type);
        if (f.bit_width >= 0) {
            if (f.bit_width == 0) boom("access to a zero-width bit-field" + at());
            pl.bit_shift = static_cast<std::uint8_t>(
                field_bit_shift(module_->target, c, index));
            pl.bit_width = static_cast<std::uint16_t>(f.bit_width);
        }
        return pl;
    }

    void enter_field_slot(const IrNode& fn, std::size_t index) {
        if (reg_place_.bytes) {
            enter_field_bytes(fn, index);
            return;
        }
        Value* parent = reg_place_.slot;
        if (!parent) boom("FieldAccess on null place" + loc_suffix(fn));
        // #645 — the subobject's byte position is the
        // parent's plus the field's offset in the parent's
        // layout. `sub_place` walks it one step at a time
        // so the runtime-remap path below (which may
        // descend several base subobjects) accumulates the
        // same way the direct path does.
        const Place parent_pl = reg_place_;
        auto sub_place = [this](const Place& base, std::size_t idx,
                                Value* cell) {
            Place out{cell, nullptr, 0};
            Class* bc = (base.slot && base.slot->type
                         && base.slot->type->kind
                                == TypeKind::Struct)
                            ? base.slot->type->class_def
                            : nullptr;
            const std::int64_t fo = field_byte_offset(module_->target, bc, idx);
            if (fo >= 0) {
                out.root = anchor_root(base);
                out.off = anchor_off(base) + fo;
            }
            return out;
        };
        auto* fields = get_list_if(&parent->payload);
        if (!fields) {
            // #962 — name the field being reached for. The parent's
            // own shape is what this message already states, so the
            // `value_shape` half would only contradict it.
            boom("FieldAccess parent is not a struct value"
                 + field_ident(fn, index)
                 + loc_suffix(fn));
        }
        
        Class* stat = fn.class_ref;
        Class* dyn = (parent->type
                      && parent->type->kind == TypeKind::Struct)
                         ? parent->type->class_def : nullptr;
        if (stat && dyn && stat != dyn
            && index < stat->fields.size()) {
            Class* origin = (index < stat->field_origin.size())
                                ? stat->field_origin[index]
                                : nullptr;
            std::vector<std::size_t> path; bool ok = false;
            // A virtual base subobject is SHARED: however
            // many paths reach it, the complete object owns
            // exactly ONE ([class.mi]/1). Every class along
            // a path still carries its own vbase slot, so
            // routing `stat`'s slot through `stat`'s own
            // subobject would land on a per-path copy —
            // `L::setx` and `R::getx` in a `D : L, R` with
            // `virtual V` would then touch different `V`s.
            // Go straight to the vbase slot the most-derived
            // class owns instead; `find_subobject_path`
            // already skips nested vbase slots, so it finds
            // exactly that one (#632).
            const bool shared_vbase =
                origin && is_vbase_slot(stat, index)
                && has_vbase(dyn, origin);
            if (shared_vbase) {
                ok = find_subobject_path(dyn, origin, path);
            } else {
                // Preferred route: walk down to the static
                // class's own subobject and index THERE —
                // `field_index` indexes `stat`'s flattened
                // layout, and a derived class may shadow the
                // field name, so a name lookup starting at
                // `dyn` would pick the derived member.
                ok = find_subobject_path(dyn, stat, path);
                if (ok) path.push_back(index);
                else if (origin == stat)
                    ok = find_field_path(
                        dyn, stat->fields[index].name,
                        path);
                else if (origin)
                    ok = find_subobject_path(dyn, origin, path);
            }
            if (ok) {
                Place cur_pl = parent_pl;
                for (std::size_t step : path) {
                    auto* f = get_list_if(
                        &cur_pl.slot->payload);
                    if (!f || step >= f->size())
                        // `step` indexes a SUBOBJECT PATH, not
                        // `stat`'s flattened field list, so it gets no
                        // field name — only the shape it landed on.
                        boom("FieldAccess: runtime path out of range"
                             " at step #" + std::to_string(step)
                             + value_shape(f ? f->size() : 0,
                                           cur_pl.slot)
                             + loc_suffix(fn));
                    cur_pl = sub_place(cur_pl, step, &(*f)[step]);
                }
                Value* cur = cur_pl.slot;
                if (fn.type && fn.type->kind == TypeKind::Reference) {
                    auto* t = std::get_if<Value*>(&cur->payload);
                    // Bound ref → deref; unbound (first
                    // write at mem-init) → slot itself.
                    if (t && *t) reg_place_ = place_at(*t, *cur);
                    else if (is_gptr(*cur))   // #2300 T7a
                        place_of_ptr(*cur, pointee_of(fn.type), reg_place_);
                    else reg_place_ = cur_pl;
                } else {
                    reg_place_ = cur_pl;
                    root_member_object(fn, index);
                }
                return;
            }
        }
        if (index >= fields->size())
            boom("FieldAccess index out of range"
                 + field_ident(fn, index)
                 + value_shape(fields->size(), parent)
                 + loc_suffix(fn));
        Value* slot = &(*fields)[index];
        const Place slot_pl =
            sub_place(parent_pl, index, slot);
        if (fn.type && fn.type->kind == TypeKind::Reference) {
            auto* tgt = std::get_if<Value*>(&slot->payload);
            // Auto-deref a bound reference field. An UNBOUND
            // ref field (null payload) — possible during
            // ctor mem-init for the first write — yields the
            // slot itself so the assign writes through to it.
            if (tgt && *tgt) reg_place_ = place_at(*tgt, *slot);
            else if (is_gptr(*slot))   // #2300 T7a
                place_of_ptr(*slot, pointee_of(fn.type), reg_place_);
            else reg_place_ = slot_pl;
        } else {
            reg_place_ = slot_pl;
            root_member_object(fn, index);
        }
        return;
    }
    // #2300 T7d-1 review r4 — a MEMBER (not a base subobject) is a
    // most-derived object of its declared type: of a dynamic class type,
    // the anchor proves its class (`prove_complete`).
    void root_member_object(const IrNode& fn, std::size_t index) {
        const Class* stat = fn.class_ref;
        if (!stat || index >= stat->fields.size()) return;
        TypePtr ft = stat->fields[index].type;
        if (!ft || ft->kind != TypeKind::Struct || !ft->class_def) return;
        const Class* origin = index < stat->field_origin.size() ? stat->field_origin[index]
                                                               : nullptr;
        if (origin && origin != stat && ft->class_def == origin) return;   // a base slot
        prove_complete(reg_place_, ft);
    }

    // #2300 T7d-3 — a constructor / destructor entered on a BASE subobject
    // (`ctor_subobject_call`) runs in the construction context of the
    // complete object (Q4 a): its caller's, the derived constructor /
    // destructor running it (since review r1 F1 a virtual base's
    // destructor too: the complete-object destructor calls it).
    void arm_subobject_context(const IrNode& n, const Function& callee,
                               const std::vector<Value>& args) {
        (void)n;
        (void)callee;
        if (args.empty() || !is_gptr(args[0])) return;
        if (envs_.empty() || !envs_.back().cctx_class) return;
        pending_cctx_class_ = envs_.back().cctx_class;
        pending_cctx_addr_ = envs_.back().cctx_addr;
    }

    // #2300 T7d-3 (#2268 item 3) — a delegating constructor's target runs
    // on the same object in the same construction: the caller's context
    // passes on, and it is most-derived exactly when the caller was (its
    // context names its own object). A caller with no context (an object
    // held as a host cell) keeps the old answer, most-derived.
    bool arm_delegated_context(const std::vector<Value>& args) {
        if (envs_.empty() || !envs_.back().cctx_class) return true;
        const Env& e = envs_.back();
        pending_cctx_class_ = e.cctx_class;
        pending_cctx_addr_ = e.cctx_addr;
        if (args.empty() || !is_gptr(args[0]) || !e.fn || !e.fn->owning_class) return true;
        return e.cctx_class == e.fn->owning_class
               && e.cctx_addr.addr == std::get<GuestAddr>(args[0].payload).addr;
    }

    // Begin a call with the resolved callee and any seed args (e.g. a null
    // `this` for captureless-lambda fn-ptrs). 0 real args → enter directly.
    // `pm`: the pointer to member function a `(o.*pf)(...)` calls
    // through (#2300 T7c-2a) — its `this` adjustment is applied to the
    // first argument, the object, once it is evaluated.
    void start_call(const IrNode& n, const Function* callee,
                    std::vector<Value> seed, const MemberPtr* pm = nullptr) {
        if (arg_count(n) == 0) {
            if (!lends_.empty()) arm_call_lend(n);   // #2097
            if (!result_lends_.empty()) arm_result_lend(n);   // #2300 T7c-2c
            if (n.ctor_subobject_call) arm_subobject_context(n, *callee, seed);
            enter_function(*callee, seed, !n.ctor_subobject_call);
            return;
        }
        Ctrl k = mk(Ctrl::KCallArg); k.node = &n; k.callee = callee;
        if (pm) k.held.payload = *pm;
        k.idx = 0; k.args = std::move(seed);
        push(std::move(k));
        push(ev(arg_node(n, 0)));
    }

    void kont_call_arg(Ctrl c) {
        if (c.idx == 0) {
            if (const MemberPtr* pm = std::get_if<MemberPtr>(&c.held.payload)) {
                if (pm->word & 1)   // #2300 T7d-1 — the Virtual form
                    c.callee = virtual_member_callee(
                        *pm, c.node->children[0]->type->member_of, reg_, c.node->type);
                // #2300 T7c-2a — `this` of a call through a pointer to
                // member function is the object's address plus the
                // pointer's adjustment (Itanium `adj`: the base subobject
                // the function's class is, [conv.mem]/2). A host-cell
                // object keeps its pointer: the cell's lazy base remap
                // finds the subobject (cells, until T7c-2c / T7d).
                if (auto* g = std::get_if<GuestAddr>(&reg_.payload)) {
                    GuestAddr a = *g;
                    gmem().check_arith(a, pm->delta, 1,
                                       "member function pointer adjustment",
                                       boom_fail());
                    a.addr = wrap_addr(a.addr + static_cast<std::uint64_t>(pm->delta));
                    reg_.payload = a;
                    // It is a pointer to the function's class now.
                    if (c.callee && !c.callee->params.empty() && c.callee->params[0]
                        && c.callee->params[0]->name == "this")
                        reg_.type = c.callee->params[0]->type;
                }
            }
        }
        c.args.push_back(reg_);
        if (c.idx + 1 < arg_count(*c.node)) {
            std::size_t next = c.idx + 1;
            const IrNode* call = c.node;
            const Function* callee = c.callee;
            std::vector<Value> acc = std::move(c.args);
            Ctrl k = mk(Ctrl::KCallArg); k.node = call; k.callee = callee;
            k.idx = next; k.args = std::move(acc);
            push(std::move(k));
            push(ev(arg_node(*call, next)));
        } else {
            // #2300 T7d-1 — a call through a pointer to member function no
            // longer re-resolves here by name (#611): a virtual function's
            // pointer is the Virtual form, resolved through the vtable once
            // the object was known (`virtual_member_callee`), and the
            // Function form names the function it calls.
            if (!c.callee->body && c.callee->is_virtual)
                boom("pure virtual function called");
            if (!lends_.empty() && c.node) arm_call_lend(*c.node);   // #2097
            if (!result_lends_.empty() && c.node) arm_result_lend(*c.node);   // #2300 T7c-2c
            if (c.node && c.node->ctor_subobject_call)
                arm_subobject_context(*c.node, *c.callee, c.args);
            bool most_derived = !(c.node && c.node->ctor_subobject_call);
            if (c.node && c.node->ctor_delegating_call)
                most_derived = arm_delegated_context(c.args);
            enter_function(*c.callee, c.args, most_derived);
        }
    }

    // Start an `IrKind::Throw`. Shared by the statement executor and
    // the rvalue descent: per [expr.throw]/1 a throw-expression is an
    // expression of type void, so the SAME structural IR node appears
    // in both positions (`throw x;` and `c ? v : throw x`) and must
    // behave identically. Either way the node completes abnormally —
    // nothing is ever written to `reg_` — so the pending expression
    // continuations are discarded by the unwinder.
    void begin_throw(const IrNode& n) {
        if (n.children.empty() || !n.children[0]) {
            if (active_exceptions_.empty())
                boom("`throw;` outside an active exception handler");
            ExcObject* o = active_exceptions_.back();
            uw_ = Unwind{Unwind::Throw, o ? o->value : Value{}, {},
                         o ? o->type : nullptr};
            // #1155 — [except.throw]/8: `throw;` re-raises THE
            // exception object, not a copy of its bits, so the whole
            // rethrow chain SHARES one record: the mutations a
            // `catch (S& r)` made are visible downstream, and the
            // object outlives the inner activation, because this
            // handler is still an active handler for it
            // ([except.throw]/4 — destruction after the LAST one
            // exits by any means other than rethrowing). The unwind
            // takes a holder's reference and hands it to the
            // activation that catches it.
            exc_addref(o);
            uw_.exc = o;
            unwinding_ = true;
            // A rethrown exception is uncaught again ([except.uncaught]/1).
            ++uncaught_count_;
        } else {
            Ctrl k = mk(Ctrl::KThrow); k.type = n.children[0]->type;
            // #2300 T7c-2c review r1 F2 — a thrown object of a class in
            // bytes is allocated first and its initializer's producer
            // builds it there: no relocation of an object that must stay
            // in place (a `std::map`'s header, which its nodes point back
            // to) into a host cell.
            TypePtr et = k.type;
            while (et && et->kind == TypeKind::Reference) et = et->pointee;
            // (Review r2, R2-1: for every byte class, not only one whose
            // operand has a producer — an operand assembled from values is
            // stored into the block too, never decoded into a cell around
            // its members' images.)
            if (et && et->kind == TypeKind::Struct && et->class_def && byte_repr(et)) {
                const GuestAddr g = gmem().allocate(
                    static_cast<std::uint64_t>(type_byte_size(module_->target, et)),
                    static_cast<std::uint64_t>(type_byte_align(module_->target, et)),
                    mem::BlockKind::Exception, nullptr);
                k.held = gptr_val(nullptr, g);
                k.lend_mark = lend_mark();
                collect_lends(n.children[0].get(), g, et);
            }
            push(std::move(k));
            push(ev(n.children[0].get()));
        }
    }

    // ---- statement executor (reified) ----
    // [except.ctor]/2 (#696) — a destruction statement the lowerer
    // paired with a constructor-call statement runs only if that
    // constructor completed in this activation.
    bool ctor_progress_blocks(const IrNode& n) const {
        if (!n.ctor_progress_guard || !n.ctor_progress_var) return false;
        const auto& done = envs_.back().constructed;
        return done.find({n.ctor_progress_var, n.ctor_progress_index})
               == done.end();
    }
    // #1184 — record that the slot `n` is stamped for is now CONSTRUCTED.
    // Called from the continuation that a completed fill reaches and an
    // exception out of the fill does not (`KCtorProgress` for a
    // statement, `KConstructFinish` / `KMaterialize` for a
    // full-expression temporary's own construction expression).
    void arm_ctor_progress(const IrNode& n) {
        if (!n.ctor_progress_var || n.ctor_progress_guard) return;
        envs_.back().constructed.insert(
            {n.ctor_progress_var, n.ctor_progress_index});
    }
    // Entering the scope that owns a cleanup list resets its slots, so
    // the second turn round a loop does not inherit the first's
    // progress. The array form nests one Block deep, hence the walk.
    void clear_ctor_progress(const IrNode& n) {
        if (n.ctor_progress_guard && n.ctor_progress_var) {
            envs_.back().constructed.erase(
                {n.ctor_progress_var, n.ctor_progress_index});
        }
        for (const auto& c : n.children) if (c) clear_ctor_progress(*c);
    }

    // #691 — an initializer the constant-evaluation sub-Machine can
    // run on its own: no reads of this frame's locals, no lvalue
    // machinery, no object construction. Whitelisted on purpose;
    // anything unlisted keeps the ordinary runtime descent.
    // `require_constexpr_callee` asks the stronger question "is this
    // initializer a CONSTANT EXPRESSION" (used to tell constant
    // initialization of a global from dynamic initialization); a
    // `constexpr` variable already answers that by declaration.
    static bool const_evaluable_init(const IrNode& n,
                                      bool require_constexpr_callee) {
        switch (n.kind) {
            case IrKind::IntConst:
            case IrKind::MemberOffsetConst:
            case IrKind::FloatConst:
            case IrKind::BoolConst:
            case IrKind::IsConstantEvaluated:
                break;
            case IrKind::Call:
                // Indirect calls (`callee == nullptr`) evaluate a
                // function-pointer operand — out of scope here. A
                // callee that isn't `constexpr` can't appear in a
                // constant expression at all, so its presence means
                // this initializer is not one.
                if (!n.callee) return false;
                if (require_constexpr_callee
                    && !n.callee->is_constexpr && !n.callee->is_consteval)
                    return false;
                break;
            case IrKind::BinaryOp:
            case IrKind::UnaryOp:
            case IrKind::Convert:
            case IrKind::Ternary:
                break;
            default:
                return false;
        }
        for (const auto& c : n.children)
            if (c && !const_evaluable_init(*c, require_constexpr_callee)) return false;
        return true;
    }
    // …and worth the detour only when a call is involved: pure
    // literal arithmetic answers the same either way.
    static bool init_has_call(const IrNode& n) {
        if (n.kind == IrKind::Call) return true;
        for (const auto& c : n.children)
            if (c && init_has_call(*c)) return true;
        return false;
    }
    // D2 (docs/design/by-value-param-ownership.md) — is this variable's
    // slot allowed to hold the ADDRESS of its object rather than the
    // object? Only a by-value parameter of a class the lowerer stamped
    // `passed_by_address` (the caller built the parameter object as a
    // full-expression temporary and passed `&temp`). The stamp is the
    // lowerer's; this side only reads it, and a slot that holds a
    // `ValueList` anyway (a local of that class, or an argument an
    // unmigrated site still passed as a value) keeps value semantics.
    static bool var_bound_by_address(const Variable& v) {
        return v.type && v.type->kind == TypeKind::Struct
            && v.type->class_def
            && v.type->class_def->passed_by_address == 1;
    }
    static bool is_scalar_type(TypePtr t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                     || t->kind == TypeKind::Float);
    }

    void exec_stmt(const IrNode& n) {
        if (ctor_progress_blocks(n)) return;
        if (n.requires_constant_init) {
            Ctrl restore = mk(Ctrl::KRestoreConstantEvaluation);
            restore.flag = const_eval_;
            push(std::move(restore));
            const_eval_ = true;
        }
        switch (n.kind) {
            case IrKind::Block: {
                for (const auto& c : n.cleanup) if (c) clear_ctor_progress(*c);
                push(mk_node(Ctrl::FScope, &n));
                for (auto it = n.children.rbegin(); it != n.children.rend(); ++it)
                    if (*it) push(xs(it->get()));
                break;
            }
            case IrKind::ExprStmt:
                if (!n.children.empty() && n.children[0]) {
                    if (n.ctor_progress_var && !n.ctor_progress_guard)
                        push(mk_node(Ctrl::KCtorProgress, &n));
                    push(ev(n.children[0].get()));
                }
                break;
            case IrKind::Return:
                if (!n.children.empty() && n.children[0]) {
                    // Node pointer travels with KRet so the NRVO
                    // stamp (var_ref, #460) is visible at unwind.
                    Ctrl ret = mk_node(Ctrl::KRet, &n);
                    ret.lend_mark = lend_mark();
                    // #2300 T7c-2c — the caller lent its destination: the
                    // return object's producer builds there.
                    if (const Env& e = envs_.back(); e.result_dst.addr != 0 && e.fn)
                        collect_lends(n.children[0].get(), e.result_dst,
                                      e.fn->return_type, n.var_ref);
                    push(std::move(ret));
                    push(ev(n.children[0].get()));
                } else {
                    uw_ = Unwind{Unwind::Return, scalar_default(nullptr),
                                 {}, nullptr, nullptr};
                    unwinding_ = true;
                }
                break;
            case IrKind::VarDecl: {
                // `thread_local T x [= init];` initialises exactly
                // once PER THREAD per Variable*. Subsequent
                // encounters in the same thread skip the init; other
                // threads run their own. Checked before `is_static`
                // since both flags can be set simultaneously and the
                // thread-local route is the per-thread one.
                if (n.var_ref && n.var_ref->is_thread_local) {
                    // Gate lives on the owning thread's Machine, like
                    // the cell itself (#450).
                    if (!tls_host().thread_local_inited_
                             .insert(n.var_ref).second) {
                        break;
                    }
                    if (Place bp; !var_bytes(n.var_ref, bp))   // #2300 T7b
                        (void)thread_local_slot(n.var_ref,
                                                n.ctor_init_storage);  // #704
                    else if (n.children.empty() || !n.children[0])
                        init_bytes_nsdmi(bp.gaddr(), bp.btype(),   // #2300 T7c
                                         n.ctor_init_storage ? NsdmiMode::CtorOwned
                                                             : NsdmiMode::Eager);
                    if (!n.children.empty() && n.children[0]) {
                        // The Ctrl is ALWAYS pushed: its unwind arm resets `static_inited` /
                        // `thread_local_inited_` when the initializer throws ([stmt.dcl]/4,
                        // #651); only its STORE is skipped for an in-place initializer (`idx`).
                        Ctrl bind = mk(Ctrl::KVarBind); bind.node = &n;
                        bind.idx = in_place_init_var(*n.children[0]) == n.var_ref;
                        bind.lend_mark = lend_mark();
                        if (bind.idx != 1)   // #2300 T7c-2c
                            lend_result_of(n.var_ref, n.children[0].get());
                        push(std::move(bind));
                        push(ev(n.children[0].get()));
                    }
                    break;
                }
                // CB-145 — `static T x [= init];` initialises exactly
                // once per Variable*. Subsequent encounters skip the
                // init expression and leave the existing static cell
                // alone.
                if (n.var_ref && n.var_ref->is_static) {
                    if (shared_->static_inited.count(n.var_ref)) {
                        break;
                    }
                    shared_->static_inited.insert(n.var_ref);
                    shared_->static_init_order.push_back(n.var_ref);
                    // Touch the slot so it exists before the init runs.
                    if (Place bp; !var_bytes(n.var_ref, bp))   // #2300 T7b
                        (void)static_slot(n.var_ref, n.ctor_init_storage);  // #704
                    else if (n.children.empty() || !n.children[0])
                        init_bytes_nsdmi(bp.gaddr(), bp.btype(),   // #2300 T7c
                                         n.ctor_init_storage ? NsdmiMode::CtorOwned
                                                             : NsdmiMode::Eager);
                    if (!n.children.empty() && n.children[0]) {
                        // The Ctrl is ALWAYS pushed: its unwind arm resets `static_inited` /
                        // `thread_local_inited_` when the initializer throws ([stmt.dcl]/4,
                        // #651); only its STORE is skipped for an in-place initializer (`idx`).
                        Ctrl bind = mk(Ctrl::KVarBind); bind.node = &n;
                        bind.idx = in_place_init_var(*n.children[0]) == n.var_ref;
                        bind.lend_mark = lend_mark();
                        if (bind.idx != 1)   // #2300 T7c-2c
                            lend_result_of(n.var_ref, n.children[0].get());
                        push(std::move(bind));
                        push(ev(n.children[0].get()));
                    }
                    break;
                }
                // [expr.const]/20 (#691) — the initializer of a
                // `constexpr` variable is manifestly constant-
                // evaluated, so `if consteval` inside anything it
                // calls must take the consteval arm. Run it in a
                // constant-evaluation sub-Machine and hand the value
                // to the ordinary bind kont. Only self-contained
                // scalar initializers qualify: the sub-Machine has no
                // view of this frame's locals, and a non-scalar result
                // would need the full by-value copy discipline the
                // normal descent already implements.
                if (n.var_ref && n.var_ref->is_constexpr
                    && !n.children.empty() && n.children[0]
                    && is_scalar_type(n.var_ref->type)
                    && const_evaluable_init(*n.children[0], false)
                    && init_has_call(*n.children[0])) {
                    bool ok = true;
                    Value v;
                    try {
                        Machine sub(*this, Nested{});
                        sub.set_constant_evaluation(true);
                        v = sub.eval_standalone(*n.children[0]);
                        // A guest exception escaping the sub-Machine
                        // does not propagate on its own (the throw
                        // state dies with it) — and an initializer
                        // that throws was never a constant expression
                        // anyway. Redo it the runtime way so the
                        // enclosing handler still sees the throw.
                        // …same for an evaluation that suspended
                        // (a coroutine / thread wait) instead of
                        // running to completion.
                        if (sub.terminated_by_throw()
                            || !sub.finished_ok()) ok = false;
                    } catch (const std::exception&) {
                        // Not actually a constant expression after all
                        // — fall back to the runtime descent, which
                        // reports whatever the real error is.
                        ok = false;
                    }
                    if (ok) {
                        reg_ = std::move(v);
                        Ctrl bind = mk(Ctrl::KVarBind); bind.node = &n;
                        push(std::move(bind));
                        break;
                    }
                }
                if (!n.children.empty() && n.children[0]) {
                    // #1050 B5 — [except.ctor]/2 for a declared object
                    // whose initializer IS its constructor (`VarDecl v
                    // (Construct ctor var_ref = v)`): record completion
                    // once the value is bound, exactly as `ExprStmt`
                    // does for the ctor-call route (#696).
                    if (n.ctor_progress_var && !n.ctor_progress_guard)
                        push(mk_node(Ctrl::KCtorProgress, &n));
                    // The Ctrl is ALWAYS pushed: its unwind arm resets `static_inited` /
                    // `thread_local_inited_` when the initializer throws ([stmt.dcl]/4,
                    // #651); only its STORE is skipped for an in-place initializer (`idx`).
                    Ctrl bind = mk(Ctrl::KVarBind); bind.node = &n;
                    bind.idx = in_place_init_var(*n.children[0]) == n.var_ref;
                    bind.lend_mark = lend_mark();
                    if (bind.idx != 1)   // #2300 T7c-2c
                        lend_result_of(n.var_ref, n.children[0].get());
                    push(std::move(bind));
                    push(ev(n.children[0].get()));
                } else if (Place bp; var_bytes(n.var_ref, bp)) {
                    // #2300 T7b — default-initialisation of a scalar
                    // object: its value is indeterminate ([dcl.init]/7.3,
                    // [basic.indet]/1), its bytes uninitialised. An
                    // EMPTY initializer (`int n{};`, lowered as a null
                    // child) value-initialises it: zero. An aggregate's
                    // brace list (`bool_value`: the element stores
                    // follow) zeroes its MEMBERS — the ones the list does
                    // not reach are value-initialised — and leaves the
                    // padding uninitialised (#2300 T7c review r1).
                    mark_indeterminate(bp);   // a new object (a loop's next pass)
                    note_byte_live(n.var_ref);
                    if (!n.children.empty()) {
                        gmem().zero(bp.btype(), bp.gaddr(), boom_fail());
                    } else if (n.bool_value) {
                        gmem().zero_members(bp.gaddr(), bp.btype(), boom_fail());
                    }
                    // #2300 T7c — a class object's default member
                    // initialisers (the rest of it stays indeterminate,
                    // or zero when value-initialised).
                    init_bytes_nsdmi(bp.gaddr(), bp.btype(),
                                     n.ctor_init_storage ? NsdmiMode::CtorOwned
                                                         : NsdmiMode::Eager);
                } else {
                    Value val = default_value(n.var_ref ? n.var_ref->type
                                                        : nullptr,
                                              n.ctor_init_storage);  // #704
                    if (n.var_ref && n.var_ref->is_indeterminate)
                        val.set_indeterminate(true);
                    envs_.back().vars[n.var_ref] = std::move(val);
                }
                break;
            }
            case IrKind::If: {
                Ctrl br = mk(Ctrl::KIfBranch);
                br.node = n.children[1].get();
                br.aux = (n.children.size() >= 3) ? n.children[2].get() : nullptr;
                push(std::move(br));
                push(ev(n.children[0].get()));
                break;
            }
            case IrKind::While:
                push(mk_node(Ctrl::FLoop, &n));
                push(mk_node(Ctrl::KLoopHead, &n));
                break;
            case IrKind::DoWhile:
                // Same machinery as While, minus the entry test: the
                // body runs once first, then KLoopHead evaluates the
                // condition and KLoopCheck re-arms the loop. `continue`
                // unwinds to FLoop, which calls push_loop_advance ->
                // KLoopHead, i.e. jumps to the condition — exactly
                // `do … while (c);` semantics (#464).
                push(mk_node(Ctrl::FLoop, &n));
                push(mk_node(Ctrl::KLoopHead, &n));
                push(xs(loop_body(&n)));
                break;
            case IrKind::For:
                push(mk_node(Ctrl::FLoop, &n));
                push(mk_node(Ctrl::KLoopHead, &n));
                if (n.children[0]) push(xs(n.children[0].get()));   // init
                break;
            case IrKind::Break:    uw_ = Unwind{Unwind::Break, {}, {}}; unwinding_ = true; break;
            case IrKind::Continue: uw_ = Unwind{Unwind::Continue, {}, {}}; unwinding_ = true; break;
            case IrKind::Goto:
                uw_ = Unwind{Unwind::Goto, {}, n.label_name, nullptr};
                unwinding_ = true;
                break;
            case IrKind::Label:
                if (!n.children.empty() && n.children[0])
                    push(xs(n.children[0].get()));
                break;
            case IrKind::Throw:
                begin_throw(n);
                break;
            case IrKind::Try:
                push(mk_node(Ctrl::FTry, &n));
                push(xs(n.children[0].get()));
                break;
            case IrKind::Catch:
                break;   // dispatched from FTry during unwind
            // #787 — apply ONE default member initializer to the
            // object under construction. Reached from a constructor
            // prologue at the member's declaration-order position,
            // after the base ctors have run, and only for a member
            // the mem-initializer list does not name. The initializer
            // is evaluated exactly the way the storage build would
            // have (nested Machine, `field_init_this` bound to the
            // object) — the difference is WHEN, and that the storage
            // build skipped it (`Class::nsdmi_ctor_owned`).
            case IrKind::InitVPtrs:
                // #2300 T7d-2b — [class.cdtor]/4's vptr stores (ir.h).
                if (n.children.empty() || !n.children[0] || !n.class_ref) break;
                push(mk_node(Ctrl::KInitVPtrs, &n));
                push(ev(n.children[0].get()));
                break;
            case IrKind::ZeroFill: {
                // #2300 T7c — value-initialisation's zero step (ir.h).
                if (n.children.empty() || !n.children[0]) break;
                push(mk_node(Ctrl::KZeroFill, &n));
                push(evp(n.children[0].get()));
                break;
            }
            case IrKind::NsdmiInit: {
                Class* c = n.class_ref;
                const std::size_t fi = n.field_index;
                if (!c || !n.var_ref) break;
                // The flag is the whole contract: when it is clear the
                // storage build already evaluated this initializer
                // eagerly and applying it again would double its side
                // effects. Synthesized ctor bodies are built before
                // the flag is computed, so their nodes go in
                // unconditionally and are inert here.
                if (!c->nsdmi_ctor_owned) break;
                if (fi >= c->field_init_ir.size() || !c->field_init_ir[fi]) {
                    break;
                }
                // #2300 T7b — the object pointer may be a frame slot.
                Value this_val;
                Value* thisv = nullptr;
                if (Place bp; var_bytes(n.var_ref, bp)) {
                    this_val = load_from(bp, nullptr);
                    thisv = &this_val;
                } else {
                    thisv = var_slot(n.var_ref);
                }
                if (thisv && is_gptr(*thisv)) {
                    // #2300 T7c — the object is in bytes: the member's
                    // own place (a union member's storage is the union's).
                    const GuestAddr g = std::get<GuestAddr>(thisv->payload);
                    const Place fpl = field_place_bytes(g, c, fi, &n);
                    const GuestAddr fat = fpl.gaddr();
                    Machine sub(*this, Nested{});
                    // #2300 T7c-2c review r1 F2 — the member is the result
                    // object of its initializer's producers.
                    Value fv = sub.eval_standalone(*c->field_init_ir[fi],
                                                   c->field_init_this, nullptr, &g,
                                                   fpl.bit_width ? nullptr : &fat,
                                                   c->fields[fi].type);
                    store_place(fpl, std::move(fv));
                    break;
                }
                auto* objp = thisv ? std::get_if<Value*>(&thisv->payload)
                                   : nullptr;
                if (!objp || !*objp) boom("NsdmiInit: null object");
                // A ctor of a class with virtual bases may run on the
                // WHOLE object (`whole_object_this`); `field_index` is
                // `c`'s own layout, so index `c`'s subobject — the same
                // static-class narrowing every class store does (#642).
                Value* objc = subobject_slot(*objp, c);
                Value& obj = objc ? *objc : **objp;
                auto* slots = get_list_if(&obj.payload);
                if (!slots || fi >= slots->size()) {
                    boom("NsdmiInit: object is not a struct value");
                }
                Machine sub(*this, Nested{});
                Value fv = sub.eval_standalone(
                    *c->field_init_ir[fi], c->field_init_this,
                    c->field_init_this ? &obj : nullptr);
                if (fi < c->fields.size() && c->fields[fi].type) {
                    fv.type = c->fields[fi].type;
                }
                // A union member's initializer initialises the shared
                // storage, so it lands in the group's representative
                // slot — the same remap `build_struct_fields` applies
                // after its eager pass (#685).
                std::size_t target = fi;
                if (fi < c->field_union_rep.size()
                    && c->field_union_rep[fi] >= 0) {
                    const std::size_t rep =
                        static_cast<std::size_t>(c->field_union_rep[fi]);
                    if (rep < slots->size()) target = rep;
                }
                (*slots)[target] = cells_of(std::move(fv));
                break;
            }
            case IrKind::ContractCheck: {
                const int sem = module_ ? module_->contracts_semantic : 2;
                if (sem == 0 || n.children.empty() || !n.children[0]) break;
                // FContract catches an Unwind::Throw from the predicate so
                // we can dispatch the "predicate threw" path (det_tag=2).
                push(mk_node(Ctrl::FContract, &n));
                Ctrl k = mk(Ctrl::KContract); k.node = &n;
                push(std::move(k)); push(ev(n.children[0].get()));
                break;
            }
            default:
                boom(unsupported_kind_msg(n, "statement"));
        }
    }

    // ---- rvalue descent (reified) ----
    void eval_rv(const IrNode& n) {
        switch (n.kind) {
            // A throw-expression: same node, same semantics as the
            // statement form ([expr.throw]/1). #568 stage C.
            case IrKind::Throw:      begin_throw(n); return;
            // #2300 T5 — a literal's bits as a value of its kind.
            case IrKind::MemberOffsetConst:
                // #2300 T7c-2a — `&C::m`: the data member's byte offset.
                if (!n.type || !n.type->member_of || n.type->kind != TypeKind::Int)
                    boom("internal: a member offset constant not of a pointer "
                         "to data member type");
                reg_.type = n.type;
                reg_.clear_meta();
                reg_.payload = MemberPtr{n.int_value, MemberPtr::kData};
                return;
            case IrKind::IntConst:
                if (n.type && n.type->member_of)
                    // #2300 T7c-2a — no integer constant is a member
                    // pointer: `&C::m` is a `MemberOffsetConst`, a zero
                    // (zero_init_const) or a null pointer constant
                    // (base_adjust) a `NullPtrConst`. A route that types
                    // one directly is a lowering bug, loud here rather
                    // than read as the member at that offset.
                    boom("internal: the integer constant "
                         + std::to_string(n.int_value)
                         + " typed as a pointer to member (#2300 T7c-2a)");
                if (n.type && (n.type->kind == TypeKind::Int
                               || n.type->kind == TypeKind::Bool)) {
                    reg_ = make_int_value(tinfo(), n.type,
                                          Wide::from_i64(n.int_value));
                } else {
                    reg_.clear_meta();
                    reg_.type = n.type;
                    reg_.payload = Wide::from_i64(n.int_value);
                }
                return;
            // A constant replaces the WHOLE register: a payload-only store
            // would keep the previous value's metadata (its provenance, or
            // the indeterminate bit of #2300 T7c-2b).
            case IrKind::BoolConst:
                reg_.clear_meta(); reg_.type = n.type; reg_.payload = n.bool_value; return;
            // C++23 P1938 — the answer depends on WHICH evaluation
            // this Machine is: a compile-time one (static_assert /
            // NTTP fold / manifestly-constant-evaluated initializer,
            // all of which come in through `evaluate_expr`) or the
            // `--execute` run.
            case IrKind::IsConstantEvaluated:
                reg_.clear_meta(); reg_.type = n.type; reg_.payload = const_eval_; return;
            // #2300 T5 — in the literal's format: a `float` literal is
            // binary32 (the lexer parsed it as one), a `long double`
            // one is refused until its format has an implementation.
            case IrKind::FloatConst:
                if (n.type && n.type->kind == TypeKind::Float) {
                    reg_ = float_const_value(n);
                    return;
                }
                if (n.type && n.type->kind == TypeKind::Float) {
                    reg_ = make_float_value(
                        tinfo(), n.type, n.float_value,
                        boom_fail());
                } else {
                    reg_.clear_meta();
                    reg_.type = n.type;
                    reg_.payload = n.float_value;
                }
                return;
            case IrKind::NullPtrConst:
                reg_.clear_meta(); reg_.type = n.type; reg_.payload = static_cast<Value*>(nullptr); return;
            case IrKind::VarRef: {
                // #2300 T7b — a scalar local of this activation (the hot
                // case): straight from its frame block.
                if (const Variable* v = n.var_ref; v && v->frame_offset >= 0) {
                    const Env& e = envs_.back();
                    if (e.fn == v->frame_owner && e.frame.addr != 0) {
                        GuestAddr g = e.frame;
                        g.addr += static_cast<std::uint64_t>(v->frame_offset);
                        if (gmem().load_scalar_fast(v->type, g, reg_)) return;
                    }
                }
                if (Place bp; var_bytes(n.var_ref, bp)) {   // #2300 T7b
                    reg_ = load_from(bp, &n);
                    return;
                }
                Value* slot = var_slot(n.var_ref);
                if (n.var_ref && n.var_ref->type
                    && (n.var_ref->type->kind == TypeKind::Reference
                        || var_bound_by_address(*n.var_ref))) {
                    auto* tgt = std::get_if<Value*>(&slot->payload);
                    if (tgt && *tgt) { reg_ = **tgt; return; }
                    if (is_gptr(*slot)) {   // #2300 T7a
                        Place pl;
                        place_of_ptr(*slot, pointee_of(n.var_ref->type), pl);
                        reg_ = load_from(pl, &n);
                        return;
                    }
                }
                reg_ = *slot; return;
            }
            case IrKind::GlobalRef: {
                if (Place bp; global_bytes(n.global_ref, bp)) {   // #2300 T7b
                    reg_ = load_from(bp, &n);
                    return;
                }
                // #2175 — a namespace-scope REFERENCE's cell holds the
                // referent's address, exactly like a reference local's
                // slot (the `VarRef` arm above): read the referent.
                Value* g = global_slot(n.global_ref);
                if (global_is_reference(n.global_ref)) {
                    auto* tgt = std::get_if<Value*>(&g->payload);
                    if (tgt && *tgt) { reg_ = **tgt; return; }
                    if (is_gptr(*g)) {   // #2300 T7a
                        Place pl;
                        place_of_ptr(*g, pointee_of(n.global_ref->type), pl);
                        reg_ = load_from(pl, &n);
                        return;
                    }
                }
                reg_ = *g; return;
            }
            case IrKind::FieldAccess:
            case IrKind::MemberPtrAccess:
            case IrKind::Subscript:
            case IrKind::Materialize: {
                Ctrl k = mk(Ctrl::KReadPlace); k.node = &n;
                push(std::move(k)); push(evp(&n)); return;
            }
            case IrKind::LValueToRValue: {
                Ctrl k = mk(Ctrl::KLToR); k.node = n.children[0].get();
                k.type = n.type;   // #645 — see KLToR
                push(std::move(k));
                push(evp(n.children[0].get()));
                return;
            }
            case IrKind::Convert: {
                Ctrl k = mk(Ctrl::KConvert); k.type = n.type;
                k.flag = (n.int_value == 1);
                k.aux = n.children[0].get();
                // #2300 T7c (#2065) — a derived <-> base adjustment
                // (base_adjust.cpp): 2 adds `field_index` bytes, 3
                // subtracts them.
                if (n.int_value == 2 || n.int_value == 3 || n.int_value == 6) {
                    k.idx = static_cast<std::size_t>(n.int_value);
                    k.base_idx = n.field_index;
                }
                push(std::move(k));
                push(ev(n.children[0].get()));
                return;
            }
            case IrKind::DynCast: {
                Ctrl k = mk(Ctrl::KDynCast); k.node = &n;
                push(std::move(k));
                push(ev(n.children[0].get()));
                return;
            }
            case IrKind::TypeId: {
                if (n.int_value != 1) {
                    // Static form: identity spelled at lowering.
                    reg_ = gptr_val(n.type, rtti_object(n.text, n.class_ref));
                    return;
                }
                Ctrl k = mk(Ctrl::KTypeId); k.node = &n;
                push(std::move(k));
                push(ev(n.children[0].get()));
                return;
            }
            case IrKind::BinaryOp: {
                if (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr) {
                    Ctrl k = mk(n.bin_op == BinOp::LogicalAnd ? Ctrl::KAndRhs
                                                              : Ctrl::KOrRhs);
                    k.node = n.children[1].get(); k.type = n.type;
                    push(std::move(k));
                    push(ev(n.children[0].get()));
                    return;
                }
                Ctrl k = mk(Ctrl::KBinRhs); k.binop = n.bin_op;
                k.type = n.type; k.node = n.children[1].get();
                k.aux = &n;
                push(std::move(k));
                push(ev(n.children[0].get()));
                return;
            }
            case IrKind::UnaryOp: {
                switch (n.un_op) {
                    case UnOp::Neg: case UnOp::BitNot: case UnOp::LogicalNot: {
                        Ctrl k = mk(Ctrl::KUnaryVal); k.unop = n.un_op; k.type = n.type;
                        push(std::move(k));
                        push(ev(n.children[0].get()));
                        return;
                    }
                    case UnOp::PreInc: case UnOp::PreDec:
                    case UnOp::PostInc: case UnOp::PostDec: {
                        Ctrl k = mk(Ctrl::KIncDec); k.unop = n.un_op; k.type = n.type;
                        push(std::move(k));
                        push(evp(n.children[0].get()));
                        return;
                    }
                    case UnOp::AddrOf: {
                        Ctrl k = mk(Ctrl::KAddrOf); k.type = n.type;
                        push(std::move(k));
                        push(evp(n.children[0].get()));
                        return;
                    }
                    case UnOp::Deref: {
                        Ctrl k = mk(Ctrl::KDeref); k.type = n.type;
                        push(std::move(k));
                        push(ev(n.children[0].get()));
                        return;
                    }
                    default:
                        boom("unary op not yet supported in cps slice 1");
                }
            }
            case IrKind::Assign: {
                // C++17 [expr.ass]/1: the RIGHT operand is sequenced
                // before the left. Eval rhs → (KAssignLhs captures the
                // value) → eval dest place → (KAssignStore writes). Before
                // #789 the dest place was evaluated first, so
                // `arr[f(1)] = f(2)` ran f(1) before f(2) — the
                // pre-C++17 unspecified order, and the wrong element for
                // the `v[i++] = g(i)` idiom. `node` carries the lhs.
                Ctrl lhs = mk(Ctrl::KAssignLhs);
                lhs.node = n.children[0].get();
                // Destination's declared type, for the narrowing store
                // (#247). A reference destination narrows to its referent.
                if (const IrNode* l = n.children[0].get()) {
                    TypePtr dt = l->type;
                    while (dt && dt->kind == TypeKind::Reference)
                        dt = dt->pointee;
                    lhs.type = dt;
                }
                // #2097 — a placement new's store: [expr.new]/19 sequences
                // the placement (the allocation) before the initializer,
                // and the storage must be known before the initializer
                // runs so an elided prvalue can be built IN it
                // (`KPlaceInit`).
                if (is_placement_store(n)) {
                    Ctrl k = mk(Ctrl::KPlaceInit);
                    k.node = &n;
                    k.type = lhs.type;
                    push(std::move(k));
                    push(evp(n.children[0].get()));
                    return;
                }
                // #2070 — an assignment stores in place; a constructing
                // store adopts its source object (`is_assignment_store`).
                lhs.flag = is_assignment_store(n);
                // #2300 T7c-2c — a CONSTRUCTING store of a class object whose
                // initializer has a producer (an elided prvalue, a by-value
                // call): the destination is evaluated first (it is the
                // result object, [dcl.init.general]/16.6.1 — and a pure
                // place, so the order is unobservable) and lent to the
                // producer (`KAssignLend`).
                if (!lhs.flag && lhs.type && lhs.type->kind == TypeKind::Struct
                    && n.children[0] && n.children[1]
                    && has_producer(n.children[1].get(), lhs.type)
                    && pure_place(*n.children[0])) {
                    Ctrl k = mk(Ctrl::KAssignLend);
                    k.node = &n;
                    k.type = lhs.type;
                    push(std::move(k));
                    push(evp(n.children[0].get()));
                    return;
                }
                push(std::move(lhs));
                push(ev(n.children[1].get()));
                return;
            }
            case IrKind::Ternary: {
                Ctrl k = mk(Ctrl::KTernary);
                k.node = n.children[1].get(); k.aux = n.children[2].get();
                if (n.type && (n.type->kind == TypeKind::Int
                               || n.type->kind == TypeKind::Bool
                               || n.type->kind == TypeKind::Float))
                    k.type = n.type;
                push(std::move(k));
                push(ev(n.children[0].get()));
                return;
            }
            case IrKind::Construct: {
                if (construct_arg_count(n) == 0) {
                    std::vector<Value> none;
                    construct_enter(n, none);
                    return;
                }
                Ctrl k = mk(Ctrl::KConstructArg); k.node = &n; k.idx = 0;
                push(std::move(k));
                push(ev(construct_arg(n, 0)));
                return;
            }
            case IrKind::New: {
                if (!n.type || n.type->kind != TypeKind::Pointer
                    || !n.type->pointee) boom("new: missing pointee type");
                const int mode = static_cast<int>(n.int_value);
                if (mode == 6) {   // placement array: address before count
                    Ctrl k = mk(Ctrl::KNewArrayPlace); k.node = &n;
                    push(std::move(k)); push(ev(n.children[1].get()));
                    return;
                }
                if (mode == 4) {   // placement
                    Ctrl k = mk(Ctrl::KNewPlace); k.node = &n;
                    push(std::move(k)); push(ev(n.children[0].get()));
                    return;
                }
                if (mode == 3) {   // class-with-ctor
                    if (byte_repr(n.type->pointee)) {
                        // #2300 T7c — a byte class: default-initialised
                        // bytes, then its constructor on their address.
                        // #1144 / #2437 — the default constructor of a
                        // class that has no usable one (std/list's sentinel
                        // node holding a T: see `class_lacks_default_ctor`):
                        // zero storage, the cell model's empty object.
                        TypePtr pt = n.type->pointee;
                        const bool no_default = construct_arg_count(n) == 0
                            && pt->kind == TypeKind::Struct
                            && class_lacks_default_ctor(pt->class_def);
                        Value p = alloc_bytes(n.type, n.type->pointee, 1,
                                              /*array=*/false, n.bool_value || no_default);
                        const GuestAddr g = std::get<GuestAddr>(p.payload);
                        init_bytes_nsdmi(g, n.type->pointee,
                                         n.callee && n.callee->body
                                             ? NsdmiMode::CtorOwned
                                             : NsdmiMode::Eager);
                        start_new_ctor(n, nullptr, nullptr, 0, &g, /*owns_alloc=*/true);
                        return;
                    }
                    // #704 — a body-less callee means start_new_ctor
                    // just yields the pointer, so only a real body
                    // licenses skipping the sibling-NSDMI evaluation.
                    Value* base = alloc_block(n.type->pointee, 1,
                                              n.callee && n.callee->body);
                    start_new_ctor(n, base, base, 0);
                    return;
                }
                if (mode == 5) {   // class-implicit-copy (CB-190)
                    Ctrl k = mk(Ctrl::KNewCopy); k.node = &n;
                    prealloc_new_result(n, k);   // #2300 T7c-2c review r1 F2
                    push(std::move(k));
                    push(ev(n.children[0].get()));
                    return;
                }
                if (mode == 2) {   // scalar-with-init `new T(v)`
                    Ctrl k = mk(Ctrl::KNewAlloc); k.node = &n; k.idx = 2;
                    prealloc_new_result(n, k);   // #2300 T7c-2c review r1 F2
                    push(std::move(k)); push(ev(n.children[0].get()));
                    return;
                }
                // mode 0/1: array iff a count child is present (matches
                // tree-interp — array-ness is "has count child", not a
                // specific int_value), else scalar default-init.
                if (!n.children.empty() && n.children[0]) {
                    Ctrl k = mk(Ctrl::KNewAlloc); k.node = &n; k.idx = 1;
                    push(std::move(k)); push(ev(n.children[0].get()));
                    return;
                }
                if (byte_repr(n.type->pointee)) {   // #2300 T7a: `new T`
                    // No #1144 bridge here: std/'s sentinels (`new Node`,
                    // `new __node`) name an explicitly defaulted default
                    // constructor and take mode 3 above, and a `new T` of
                    // a class with no usable default constructor that
                    // reaches this arm is ill-formed ([expr.new]/24).
                    reg_ = alloc_bytes(n.type, n.type->pointee, 1,
                                       /*array=*/false, n.bool_value);
                    // #2300 T7c — a class's default member initialisers.
                    init_bytes_nsdmi(std::get<GuestAddr>(reg_.payload),
                                     n.type->pointee, NsdmiMode::Eager);
                    return;
                }
                Value* base = alloc_block(n.type->pointee, 1);
                reg_ = ptr_val(n.type, base);
                return;
            }
            case IrKind::Delete: {
                Ctrl k = mk(Ctrl::KDelete); k.type = n.type;
                k.node = &n;   // #689 — carries the class `operator delete`
                k.flag = (n.int_value == 1);
                push(std::move(k)); push(ev(n.children[0].get()));
                return;
            }
            case IrKind::StringConst: reg_ = eval_string_const(n); return;
            case IrKind::FuncAddr:
                if (!n.callee) boom("FuncAddr with null callee");
                if (n.type && n.type->member_of) {
                    // #2300 T7c-2a — `&C::f`: the member function's code
                    // address, no `this` adjustment; #2300 T7d-1 — for a
                    // virtual `f` the Virtual form (its vtable slot).
                    reg_.type = n.type;
                    reg_.clear_meta();
                    reg_.payload = member_fn_value(n.callee);
                    return;
                }
                reg_.clear_meta(); reg_.type = n.type; reg_.payload = n.callee; return;
            case IrKind::VirtualCall: {
                if (!n.callee) boom("virtual-call with null static callee");
                if (n.children.empty()) boom("virtual-call missing this");
                Ctrl k = mk(Ctrl::KVCallThis); k.node = &n;
                push(std::move(k)); push(ev(n.children[0].get()));
                return;
            }
            case IrKind::ExprBlock: {
                if (n.children.empty()) boom("ExprBlock empty");
                if (n.new_array_init_block && n.var_ref) {
                    // #2300 T7c-2c review r3 (S1) — a braced `new T[n]{…}`:
                    // the allocation, then the covered elements' stores.
                    // A guard under them counts the statements completed
                    // so an exception out of one destroys the elements
                    // built and frees the storage ([expr.new]/26).
                    Ctrl g = mk(Ctrl::KNewInitGuard); g.node = &n; g.idx = 0;
                    const std::size_t gi = ctrl_.size();
                    push(std::move(g));
                    push(ev(n.children.back().get()));
                    for (std::size_t i = n.children.size() - 1; i > 0; ) {
                        --i;
                        Ctrl p = mk(Ctrl::KNewInitProgress);
                        p.base_idx = gi; p.idx = i + 1;
                        push(std::move(p));
                        if (n.children[i]) push(xs(n.children[i].get()));
                    }
                    return;
                }
                push(ev(n.children.back().get()));
                for (std::size_t i = n.children.size() - 1; i > 0; ) {
                    --i;
                    if (n.children[i]) push(xs(n.children[i].get()));
                }
                return;
            }
            case IrKind::Call: {
                if (n.callee == nullptr) {
                    Ctrl k = mk(Ctrl::KCallTarget); k.node = &n;
                    push(std::move(k)); push(ev(n.children[0].get()));
                    return;
                }
                start_call(n, n.callee, {});
                return;
            }
            default:
                boom(unsupported_kind_msg(n, "expression"));
        }
    }

    // #2300 T7d-1 review r4 — the place of a NAMED object of class type (a
    // variable or a global, not a reference) is its complete object: the
    // class its #645 anchor proves (`Place::cls`), whatever expression then
    // takes its address — `&v`, a reference binding, a cast's synthetic
    // `AddrOf`, `*&v`, a member call's object. Null for any other type.
    static const Class* named_object_class(const Value* slot, TypePtr declared) {
        if (!slot || !declared || declared->kind != TypeKind::Struct || !declared->class_def
            || !slot->type || slot->type->kind != TypeKind::Struct
            || slot->type->class_def != declared->class_def)
            return nullptr;
        return declared->class_def;
    }
    // #2300 T7d-1 review r4 — the place `pl` designates a MOST-DERIVED
    // object of type `declared` (a named object, a member, an array
    // element): when that is a class with a vtable and the place's anchor
    // stands at the object's own position, the anchor proves its class
    // (`Place::cls`, what `anchored_offset` requires). An unanchored place
    // anchors at its own cell (it had no byte position to keep). Only
    // dynamic classes: the proof serves only `resolve_subobject`.
    void prove_complete(Place& pl, TypePtr declared) const {
        if (pl.bytes || pl.one_past || !declared || declared->kind != TypeKind::Struct)
            return;
        const Class* c = declared->class_def;
        if (!c || !c->layout.record.valid || c->layout.record.vptr_offset < 0) return;
        if (!named_object_class(pl.slot, declared)) return;
        if (!pl.root) {
            pl.root = pl.slot;
            pl.off = 0;
        }
        pl.cls = c;
    }
    // #2300 T7d-1 review r4 — the byte offset (`at`) of the host cell `x`
    // in the complete object `root`, found by descending root's cells
    // along those that contain root's byte `off` (an array's element by
    // index, a class's fields by their target-layout ranges; a virtual
    // base slot, which has no static offset, is not entered). `complete`:
    // x is a most-derived object there — root itself, an array element,
    // or a member that is not a base subobject. False when the descent
    // does not reach x.
    // The descent from an anchor's root: an allocation's base cell
    // (`new T[n]`, `ptr_val`) anchors the whole block, a run of `n`
    // elements of its type, so a byte offset past the first element
    // names a later one.
    bool locate_in(const Value* root, std::int64_t off, const Value* x,
                   std::int64_t& at, bool& complete) const {
        auto it = shared_->block_extent.find(const_cast<Value*>(root));
        if (it != shared_->block_extent.end() && it->second > 1 && root->type
            && off >= 0) {
            const std::int64_t es = type_byte_size(module_->target, root->type);
            if (es <= 0) return false;
            const std::int64_t i = off / es;
            if (static_cast<std::size_t>(i) >= it->second) return false;
            return locate_cell(root + i, i * es, off, x, true, at, complete);
        }
        return locate_cell(root, 0, off, x, true, at, complete);
    }
    bool locate_cell(const Value* v, std::int64_t base, std::int64_t off,
                     const Value* x, bool complete_here, std::int64_t& at,
                     bool& complete, int depth = 0) const {
        if (v == x) {
            at = base;
            complete = complete_here;
            return true;
        }
        const ValueList* l = get_list_if(&v->payload);
        if (!l || !v->type || depth > 64 || off < base) return false;
        const ::target::Target& tg = module_->target;
        if (v->type->kind == TypeKind::Array) {
            const std::int64_t es = type_byte_size(tg, v->type->array.elem);
            if (es <= 0) return false;
            const std::int64_t i = (off - base) / es;
            if (i < 0 || static_cast<std::size_t>(i) >= l->size()) return false;
            return locate_cell(&(*l)[static_cast<std::size_t>(i)], base + i * es, off, x,
                               true, at, complete, depth + 1);
        }
        const Class* cls = v->type->kind == TypeKind::Struct ? v->type->class_def : nullptr;
        if (!cls) return false;
        for (std::size_t i = 0; i < l->size() && i < cls->fields.size(); ++i) {
            const std::int64_t fo = field_byte_offset(tg, cls, i);
            if (fo < 0) continue;
            TypePtr ft = cls->fields[i].type;
            const std::int64_t sz = type_byte_size(tg, ft);
            const Value* f = &(*l)[i];
            if (f != x && (sz <= 0 || off >= base + fo + sz || off < base + fo)) continue;
            const Class* origin = i < cls->field_origin.size() ? cls->field_origin[i] : nullptr;
            const bool member = !(origin && origin != cls && ft && ft->kind == TypeKind::Struct
                                  && ft->class_def == origin);
            if (locate_cell(f, base + fo, off, x, member, at, complete, depth + 1)) return true;
        }
        return false;
    }
    // #2300 T7d-1 review r4 — the class an anchor `{root, off}` proves for
    // the host cell `cell` reached through a static type `t` (a class, or
    // a pointer / reference to one): when the cell is a dynamic-class
    // object of exactly that class and the anchor stands at its position
    // as a most-derived object (`locate_cell`). The static type decides
    // it: a `C` lvalue of a complete `C` object is that object, never one
    // of its bases. Null otherwise.
    const Class* located_class(Value* root, std::int64_t off, const Value* cell,
                               TypePtr t) const {
        while (t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference))
            t = t->pointee;
        if (!root || !cell || !t || t->kind != TypeKind::Struct) return nullptr;
        const Class* c = t->class_def;
        if (!c || !c->layout.record.valid || c->layout.record.vptr_offset < 0) return nullptr;
        if (!named_object_class(cell, t)) return nullptr;
        std::int64_t at = -1;
        bool complete = false;
        if (locate_in(root, off, cell, at, complete) && complete && at == off)
            return c;
        return nullptr;
    }
    // The place of a dereference (`*p`, `p->`, `p[i]`) with pointee `t`.
    void prove_deref_place(Place& pl, TypePtr t) const {
        if (pl.cls || pl.bytes || pl.one_past) return;
        pl.cls = located_class(pl.root, pl.off, pl.slot, t);
    }
    // A cell pointer VALUE of static type `t`, before an explicit
    // derived <-> base `Convert` moves its anchor.
    void prove_pointer(Value& v, TypePtr t) const {
        Value* const* cp = std::get_if<Value*>(&v.payload);
        if (!cp || !*cp || v.obj_cls() || !v.obj_root()) return;
        if (const Class* c = located_class(v.obj_root(), v.obj_off(), *cp, t))
            v.set_anchor(v.obj_root(), v.obj_off(), c);
    }
    void eval_place(const IrNode& n) {
        switch (n.kind) {
            case IrKind::VarRef: {
                if (var_bytes(n.var_ref, reg_place_)) return;   // #2300 T7b
                Value* slot = var_slot(n.var_ref);
                if (n.var_ref && n.var_ref->type
                    && n.var_ref->type->kind == TypeKind::Reference) {
                    if (is_gptr(*slot) || std::holds_alternative<Function*>(slot->payload)) {   // #2300 T7a, T7d-4 (a function)
                        if (!place_of_ptr(*slot, pointee_of(n.var_ref->type), reg_place_)) boom("use of uninitialised reference");
                        return;
                    }
                    auto* tgt = std::get_if<Value*>(&slot->payload);
                    if (!tgt || !*tgt) boom("use of uninitialised reference");
                    // The reference cell holds the pointer Value that
                    // bound it, anchor and all — a reference to `s.b`
                    // keeps naming its position inside `s` (#645).
                    reg_place_ = place_at(*tgt, *slot); return;
                }
                // A by-value class PARAMETER of a class passed by
                // address (`Class::passed_by_address`, D2): the slot
                // holds the caller's temporary's address, so the place
                // is that object. A local of the same class — or a
                // parameter an old-style site still passed as a value
                // — holds a `ValueList` and stays a place of its own.
                if (var_bound_by_address(*n.var_ref)) {
                    if (auto* tgt = std::get_if<Value*>(&slot->payload);
                        tgt && *tgt) {
                        reg_place_ = place_at(*tgt, *slot); return;
                    }
                    // #2300 T7c-2c — the caller's temporary is a byte
                    // object: the register holds its frame address.
                    if (is_gptr(*slot)) {
                        place_of_ptr(*slot, n.var_ref->type, reg_place_);
                        return;
                    }
                }
                reg_place_ = Place{slot, slot, 0};
                reg_place_.cls = named_object_class(slot, n.var_ref->type);
                return;
            }
            case IrKind::GlobalRef: {
                if (global_bytes(n.global_ref, reg_place_)) return;   // #2300 T7b
                Value* g = global_slot(n.global_ref);
                // #2175 — the referent IS the place, as for a
                // reference local (`VarRef` above).
                if (global_is_reference(n.global_ref)) {
                    if (is_gptr(*g) || std::holds_alternative<Function*>(g->payload)) {   // #2300 T7a, T7d-4 (a function)
                        if (!place_of_ptr(*g, pointee_of(n.global_ref->type), reg_place_)) boom("use of uninitialised reference");
                        return;
                    }
                    auto* tgt = std::get_if<Value*>(&g->payload);
                    if (!tgt || !*tgt) boom("use of uninitialised reference");
                    reg_place_ = place_at(*tgt, *g); return;
                }
                reg_place_ = Place{g, g, 0};
                reg_place_.cls = named_object_class(g, n.global_ref->type);
                return;
            }
            case IrKind::StringConst: {
                // #1696 — a string literal is an lvalue array; only its
                // `Array`-typed form (from `bind_ref`) is a place.
                if (!n.type || n.type->kind != TypeKind::Array)
                    boom(unsupported_kind_msg(n, "lvalue"));
                GuestAddr g;
                if (string_const_bytes(n, n.type->array.elem, g)) {   // #2300 T7a
                    reg_place_ = byte_place(g, n.type);
                    return;
                }
                Value* arr = string_const_array(n);
                reg_place_ = Place{arr, arr, 0}; return;
            }
            case IrKind::FieldAccess: {
                Ctrl k = mk(Ctrl::KFieldBase); k.node = &n;
                push(std::move(k)); push(evp(n.children[0].get())); return;
            }
            case IrKind::MemberPtrAccess: {
                // #611 — the member pointer first (children[1]), the
                // object second, mirroring `Subscript`.
                Ctrl k = mk(Ctrl::KMemPtrIdx); k.node = &n;
                push(std::move(k)); push(ev(n.children[1].get())); return;
            }
            case IrKind::Subscript: {
                Ctrl k = mk(Ctrl::KSubIndex); k.node = &n;
                push(std::move(k)); push(ev(n.children[1].get())); return;
            }
            case IrKind::Materialize: {
                if (!n.var_ref) boom("materialize without temp slot");
                Ctrl k = mk(Ctrl::KMaterialize); k.node = &n;
                k.lend_mark = lend_mark();
                lend_result_of(n.var_ref, n.children[0].get());   // #2300 T7c-2c
                push(std::move(k)); push(ev(n.children[0].get())); return;
            }
            case IrKind::UnaryOp:
                if (n.un_op == UnOp::Deref) {
                    Ctrl k = mk(Ctrl::KDerefPlace);
                    k.type = n.type;
                    push(std::move(k)); push(ev(n.children[0].get())); return;
                }
                // A Reference-typed `AddrOf` is `bind_ref`'s synthetic
                // reference binding (`static_cast<T&>(x)` and friends),
                // not a user-written `&x` — which is Pointer-typed. Its
                // value IS a reference to the operand, so as a place it
                // is simply the operand's place. Without this,
                // `static_cast<A&>(a).v` (the CRTP
                // `static_cast<D&>(*this)` idiom) died here.
                if (n.un_op == UnOp::AddrOf && n.type
                    && n.type->kind == TypeKind::Reference
                    && n.children.size() == 1 && n.children[0]) {
                    push(evp(n.children[0].get())); return;
                }
                boom("lvalue unary op not supported in cps");
            case IrKind::Call:
            case IrKind::VirtualCall:
            // TypeId always, and DynCast in its reference form, yield
            // Reference-typed `Value*` payloads — same place shape as
            // a `T&`-returning call (`typeid(x).name()`,
            // `dynamic_cast<D&>(b).member`). #624/#626.
            case IrKind::TypeId:
            case IrKind::DynCast: {
                // A call returning `T&` yields a `Value*` — usable as lvalue.
                if (!n.type || n.type->kind != TypeKind::Reference)
                    boom("non-reference call used as lvalue");
                Ctrl k = mk(Ctrl::KCallPlace);
                push(std::move(k)); push(ev(&n));
                return;
            }
            case IrKind::Convert:
                // #2300 T7c (#2065) — an adjusted reference (`B& r = d`
                // through a non-first base): its value is the address.
                if (n.type && n.type->kind == TypeKind::Reference) {
                    Ctrl k = mk(Ctrl::KCallPlace);
                    push(std::move(k)); push(ev(&n));
                    return;
                }
                boom(unsupported_kind_msg(n, "lvalue"));
            case IrKind::Ternary: {
                if (n.children.size() < 3 || !n.children[1] || !n.children[2])
                    boom("ternary lvalue: missing arm");
                Ctrl k = mk(Ctrl::KTernaryPlace);
                k.node = n.children[1].get(); k.aux = n.children[2].get();
                push(std::move(k));
                push(ev(n.children[0].get()));
                return;
            }
            case IrKind::ExprBlock: {
                if (n.children.empty()) boom("ExprBlock empty (lvalue)");
                push(evp(n.children.back().get()));
                for (std::size_t i = n.children.size() - 1; i > 0; ) {
                    --i;
                    if (n.children[i]) push(xs(n.children[i].get()));
                }
                return;
            }
            default:
                boom(unsupported_kind_msg(n, "lvalue"));
        }
    }
};

// Cooperative round-robin scheduler over multiple Machines (one per
// thread). Each Machine has its own per-thread state (envs / ctrl / reg /
// mode / active_exceptions) but they share one `Shared` (heap / globals /
// string-pool) — the §3 Process/Thread partition realised. Sync intrinsics
// (`__cpplet_thread_yield`, `__cpplet_thread_join`) flip a Machine's
// `suspended_` flag; the scheduler picks up the next runnable thread.
class Scheduler {
public:
    Scheduler(const Module* m, const SymbolTable* st,
              RuntimeHost* host)
        : module_(m), symbols_(st), shared_(std::make_unique<Shared>()) {
        shared_->runtime_host = host;
    }

    // Run dynamic initialisation for all namespace-scope globals before
    // any guest thread starts (#483). It runs on an ALREADY-SPAWNED
    // thread's Machine (the caller passes tid 0, i.e. main) rather than
    // a throwaway one: global initialisers may write `thread_local`s,
    // whose cells live on the Machine, so a throwaway host would drop
    // them the moment it died (the #450 landmine).
    void init_globals_on(int tid) {
        if (tid < 0 || tid >= static_cast<int>(threads_.size())) return;
        threads_[tid]->machine->init_globals_eagerly();
    }

    // [basic.start.term]/1 (#640) — mirror of the above at the other
    // end of the program: run the static-local destructors on main's
    // Machine once every thread has finished.
    void run_static_local_dtors_on(int tid) {
        if (tid < 0 || tid >= static_cast<int>(threads_.size())) return;
        threads_[tid]->machine->run_static_local_dtors();
    }

    int spawn(const Function& fn, const std::vector<Value>& args) {
        auto t = std::make_unique<Thread>();
        t->machine = std::make_unique<Machine>(
            module_, symbols_, shared_.get(), this);
        const int tid = static_cast<int>(threads_.size());
        t->machine->set_self_tid(tid);
        t->machine->prepare(fn, args);
        threads_.push_back(std::move(t));
        return tid;
    }

    void run() {
        // Cooperative round-robin. Stops when all threads finish or no
        // runnable thread made progress in a full pass (deadlock).
        // Iteration is INDEX-BASED, not range-for over `threads_` —
        // `m->resume()` may invoke `__cpplet_thread_spawn`, which
        // calls `sched_spawn` → `threads_.push_back`. A reallocation
        // would invalidate a `for (auto& t : threads_)` iterator
        // (the `t` reference dangles after the vector grows). The
        // index walks until the current `size()` only, so newly-
        // spawned threads are picked up on the next outer pass.
        while (true) {
            bool any_progress = false;
            bool any_alive = false;
            const std::size_t snap = threads_.size();
            for (std::size_t i = 0; i < snap; ++i) {
                auto& t = threads_[i];
                if (t->done) continue;
                any_alive = true;
                Machine* m = t->machine.get();
                const int wid = m->wait_tid();
                if (wid >= 0) {
                    if (thread_done_id(wid)) m->clear_wait();
                    else continue;   // still waiting on tid
                }
                if (m->waits_on_mutex()) {
                    if (m->mutex_word_free()) m->acquire_mutex();   // free → take
                    else continue;                                  // still held
                }
                m->resume();
                any_progress = true;
                // `m->resume()` may have grown `threads_` — refresh
                // the reference before touching it again.
                auto& t_after = threads_[i];
                if (m->terminated_by_throw()) {
                    // Uncaught throw in this thread → terminate program
                    // (std::terminate semantics).
                    throw std::runtime_error(
                        "terminate called after throwing an instance of '"
                        + render_type_or_unknown(m->uncaught_throw_type())
                        + "'");
                }
                if (m->finished_ok()) {
                    t_after->done = true;
                    t_after->result = m->result_value();
                    // #2300 T7b — a spawned thread's thread_locals end
                    // with it ([basic.stc.thread]/1): a pointer to one
                    // used afterwards is a use after free. (Main's live
                    // until the static destructors have run.)
                    if (i != 0) m->end_thread();
                }
            }
            if (!any_alive) break;
            if (!any_progress)
                throw std::runtime_error("deadlock: all threads blocked");
        }
    }

    Value main_result() const {
        return threads_.empty() ? Value{} : threads_[0]->result;
    }
    // Process-level memory (heap / string pool / globals). Exposed so
    // the entry-point argv marshalling (#843) can build guest cells in
    // the storage this run owns BEFORE `spawn` pushes main's frame.
    Shared& shared() { return *shared_; }
    bool thread_done_id(int tid) const {
        return tid >= 0 && tid < static_cast<int>(threads_.size())
               && threads_[tid]->done;
    }

private:
    struct Thread {
        std::unique_ptr<Machine> machine;
        Value result;
        bool done = false;
    };
    const Module* module_;
    const SymbolTable* symbols_;
    std::unique_ptr<Shared> shared_;
    std::vector<std::unique_ptr<Thread>> threads_;
};

// Machine ↔ Scheduler bridge — defined out-of-line so the Machine class can
// stay above Scheduler in the file.
inline int  Machine::sched_spawn(const Function& fn,
                                 const std::vector<Value>& args) {
    return sched_->spawn(fn, args);
}
inline bool Machine::sched_thread_done(int tid) const {
    return sched_->thread_done_id(tid);
}

// --- #843: guest (argc, argv) marshalling ----------------------------------
// Mint a pointer Value at the base of a freshly registered block. This is
// `Machine::ptr_val` restricted to the case that always holds here: `base`
// IS a block base, so provenance (#452) and the subobject anchor (#645) are
// known outright and need no map lookup.
Value block_ptr(TypePtr t, Value* base, std::size_t count) {
    Value v;
    v.type = t;
    v.payload = base;
    v.set_ptr_meta(base, count, base, 0);
    return v;
}

// Build `(argc, argv)` for an `int main(int, char**)` inside `sh`.
//
// Storage model: the interpreter gives every scalar its own `Value` cell,
// so a guest `char*` is a pointer to a run of Int cells, one per byte —
// exactly what `eval_string_const` builds for a string literal and what
// `dispatch_fs_intrinsic`'s `read_str` walks. Reusing that encoding is what
// lets `std::strcmp(argv[1], "alpha")` compare a marshalled argument with a
// literal at all.
//
// Two levels of block, both registered in `block_extent` so pointers into
// them are bounds-checked:
//   * one `len + 1` char block per argument (the NUL is part of the object,
//     so walking to the terminator stays in bounds), and
//   * one `argc + 1` pointer block, whose final element is the null pointer
//     [basic.start.main]/2 requires at `argv[argc]`.
// They go in the string pool rather than the `new`/`delete` heap: same
// program-long lifetime and stable base addresses (`unique_ptr<vector<Value>>`
// never moves its buffer), but no chance of a guest `delete` recycling them.
std::vector<Value> build_guest_argv(Shared& sh,
                                    const ::target::Target& tg,
                                    const Function& fn,
                                    const std::vector<std::string>& args) {
    const ::target::TargetInfo& ti = tg.info;
    const TypePtr argc_t = fn.params[0] ? fn.params[0]->type : nullptr;
    const TypePtr argv_t = fn.params[1] ? fn.params[1]->type : nullptr;
    const TypePtr charp_t =
        (argv_t && argv_t->kind == TypeKind::Pointer) ? argv_t->pointee : nullptr;
    const TypePtr char_t =
        (charp_t && charp_t->kind == TypeKind::Pointer) ? charp_t->pointee
                                                        : nullptr;
    if (!argc_t || argc_t->kind != TypeKind::Int || !char_t)
        throw std::runtime_error(
            "main's second parameter must be `char**` to receive program "
            "arguments");

    // #2300 T7a — argv in bytes: each string a static block of `char`
    // with its NUL, and the `argc + 1` pointer array (writable, as C++
    // allows) whose last element is the null pointer [basic.start.main]/2
    // requires.
    if (GuestMemory::byte_repr(tg, char_t) && GuestMemory::byte_repr(tg, charp_t)) {
        if (!sh.memory) sh.memory.reset(new GuestMemory(tg));
        GuestMemory& gm = *sh.memory;
        const FailFn& fail = boom_fail();
        std::vector<GuestAddr> strs;
        for (const std::string& s : args) {
            GuestAddr g = gm.allocate(s.size() + 1, 1, mem::BlockKind::Literal, char_t);
            for (std::size_t i = 0; i <= s.size(); ++i) {
                GuestAddr e = g;
                e.addr += i;
                const std::uint64_t u = i < s.size() ? static_cast<std::uint8_t>(s[i]) : 0;
                gm.store(char_t, e, char_cell(ti, char_t, u), fail);
            }
            strs.push_back(g);
        }
        const std::uint64_t ps = static_cast<std::uint64_t>(type_byte_size(tg, charp_t));
        GuestAddr table = gm.allocate(ps * (args.size() + 1),
                                      static_cast<std::uint64_t>(type_byte_align(tg, charp_t)),
                                      mem::BlockKind::Literal, charp_t);
        for (std::size_t i = 0; i <= strs.size(); ++i) {
            GuestAddr e = table;
            e.addr += ps * i;
            Value pv;
            pv.type = charp_t;
            if (i < strs.size()) pv.payload = strs[i];
            else pv.payload = static_cast<Value*>(nullptr);
            gm.store(charp_t, e, pv, fail);
        }
        std::vector<Value> out;
        Value argc;
        argc.type = argc_t;
        argc = make_int_value(ti, argc_t, Wide::from_i64(static_cast<std::int64_t>(args.size())));
        out.push_back(std::move(argc));
        Value argv;
        argv.type = argv_t;
        argv.payload = table;
        out.push_back(std::move(argv));
        return out;
    }

    std::vector<Value> ptrs;
    ptrs.reserve(args.size() + 1);
    for (const std::string& s : args) {
        auto cells = std::make_unique<std::vector<Value>>();
        cells->reserve(s.size() + 1);
        for (char ch : s) {
            // Same reading as `eval_string_const`: the byte, as a value
            // of the character type (#2300 T5 — `char` is signed on the
            // target or not; the cell holds the kind's value).
            cells->push_back(char_cell(ti, char_t,
                                       static_cast<std::uint8_t>(ch)));
        }
        Value term;
        term.type = char_t;
        term.payload = Wide::from_i64(0);
        cells->push_back(std::move(term));
        Value* base = cells->data();
        const std::size_t extent = s.size() + 1;
        sh.block_extent[base] = extent;
        sh.string_pool.push_back(std::move(cells));
        ptrs.push_back(block_ptr(charp_t, base, extent));
    }
    // argv[argc] == nullptr.
    Value sentinel;
    sentinel.type = charp_t;
    sentinel.payload = static_cast<Value*>(nullptr);
    ptrs.push_back(std::move(sentinel));

    auto table = std::make_unique<std::vector<Value>>(std::move(ptrs));
    Value* table_base = table->data();
    const std::size_t table_extent = args.size() + 1;
    sh.block_extent[table_base] = table_extent;
    sh.string_pool.push_back(std::move(table));

    std::vector<Value> out;
    out.reserve(2);
    Value argc;
    argc.type = argc_t;
    argc.payload = Wide::from_i64(static_cast<std::int64_t>(args.size()));
    if (argc_t && argc_t->kind == TypeKind::Int)
        argc = make_int_value(ti, argc_t, to_wide(argc));
    out.push_back(std::move(argc));
    out.push_back(block_ptr(argv_t, table_base, table_extent));
    return out;
}

// The shared tail of `evaluate` / `evaluate_main`: main is already
// spawned as tid 0 on `sched`; run the program and latch its result.
Value run_spawned_program(Scheduler& sched, int main_tid,
                          ExecutionLiveness& live) {
    // [basic.start.dynamic] (#483) — `spawn` only pushes main's entry
    // activation, it does not run it, so this still happens before the
    // first statement of main.
    sched.init_globals_on(main_tid);
    // #906 — the baseline is taken AFTER global initialisation precisely
    // because that already ran on main's Machine: `entered_main` must mean
    // "the program body ran", not "some machine stepped".
    const std::uint64_t before = sched.shared().transitions;
    // Latched in a destructor so a trap or a deadlock — both of which
    // leave `run()` by exception — still reports that the program ran up
    // to the point it died. "Ran, then trapped" and "never ran" are
    // different verdicts and the harness must be able to tell them apart.
    struct Latch {
        Scheduler& sched;
        std::uint64_t before;
        ExecutionLiveness& live;
        ~Latch() {
            live.transitions = sched.shared().transitions;
            live.entered_main = live.transitions > before;
        }
    } latch{sched, before, live};
    // #2048 — the CPPLET_HEAP_STATS teardown census, printed on every
    // way out (a trap leaves by exception) while the heap still exists.
    struct HeapCensusAtExit {
        Scheduler& sched;
        ~HeapCensusAtExit() {
            if (heap_stats_enabled()) print_heap_census(sched.shared());
        }
    } heap_census_at_exit{sched};
    // Pessimistic, corrected on the success path below: every way out of
    // here that is not the final `return` leaves by exception.
    live.completion = ExecutionLiveness::Completion::Trapped;
    sched.run();
    Value result = sched.main_result();
    // [basic.start.term]/1 (#640) — main's return value is already
    // latched, so a static's destructor cannot change it; it runs
    // only when the program ends normally (an uncaught throw or a
    // deadlock leaves `run()` via exception, which is `std::terminate`
    // territory — no destruction).
    sched.run_static_local_dtors_on(main_tid);
    live.completion = ExecutionLiveness::Completion::Returned;
    return result;
}

}  // namespace

void CpsInterpBackend::compile_module(const Module& m) {
    module_ = &m;
    layout_frames(m);   // #2300 T7b
    // #951 — `boom` / `loc_suffix` are free functions with no path to
    // interpreter state, so the module they resolve `tu_index` against
    // is parked here alongside `module_`.
    g_loc_module = &m;
}

Value CpsInterpBackend::evaluate(const Function& fn,
                                 const std::vector<Value>& args) {
    Scheduler sched(module_, symbols_, runtime_host_);
    const int main_tid = sched.spawn(fn, args);   // main thread = tid 0
    return run_spawned_program(sched, main_tid, liveness_);
}

// #843 — same run, but `main`'s two parameters are bound to a guest argv
// built inside this Scheduler's memory first. Header has the contract.
Value CpsInterpBackend::evaluate_main(const Function& fn,
                                      const std::vector<std::string>& args) {
    if (fn.params.size() != 2)
        throw std::runtime_error(
            "cps-interp: evaluate_main needs an `int main(int, char**)` entry");
    Scheduler sched(module_, symbols_, runtime_host_);
    // Must precede `spawn`: the pointers below have to name cells that
    // already exist when main's frame binds its parameters.
    std::vector<Value> argv = build_guest_argv(sched.shared(), module_->target, fn, args);
    const int main_tid = sched.spawn(fn, argv);   // main thread = tid 0
    return run_spawned_program(sched, main_tid, liveness_);
}

Value CpsInterpBackend::evaluate_expr(const IrNode& expr) {
    if (!module_) throw std::runtime_error("cps-interp: compile_module not called");
    Machine machine(module_, symbols_);
    // Everything that reaches `evaluate_expr` is a compile-time
    // evaluation — static_assert conditions, NTTP folding, constexpr
    // initializers (#691 / P1938).
    machine.set_constant_evaluation(true);
    try {
        return machine.eval_standalone(expr);
    } catch (const std::exception& e) {
        // Surface as a plain runtime_error (no `cps-interp:` prefix — the
        // harness uses that prefix for UNSUP gating, not for real errors).
        throw std::runtime_error(e.what());
    }
}

// C14 / P2741 — the message of a failed static_assert: the message
// expression is `__cpplet_static_assert_message(M.data(), M.size())`
// (#2300 T7d-1, desugar_static_assert_messages), which copies the
// characters while `M` is alive. No class is read by member name.
std::optional<std::string>
CpsInterpBackend::evaluate_to_string(const IrNode& expr) {
    if (!module_) return std::nullopt;
    Machine machine(module_, symbols_);
    machine.set_constant_evaluation(true);
    try {
        (void)machine.eval_standalone(expr);
    } catch (const std::exception& e) {
        // #2300 T7d-1 review r1 N1 — not swallowed: the caller reports
        // that the message is not a constant expression.
        throw std::runtime_error(e.what());
    }
    if (!machine.have_static_assert_message_) return std::nullopt;
    return machine.static_assert_message_;
}

}  // namespace ir
