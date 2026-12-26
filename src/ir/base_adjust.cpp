// #2300 T7c (#2065) — derived <-> base pointer conversions made EXPLICIT.
//
// The lowering spells a derived-to-base conversion of a pointer or a
// reference ([conv.ptr]/3, [dcl.init.ref]/5) — and the inverse
// `static_cast` ([expr.static.cast]/11) — as a bare RELABEL: the node's
// static type says `B*` while the value it computes is the `D*` it was
// given (`B* pb = &d` is `AddrOf(VarRef d)` typed `B*`; `up(pd)` returns
// the `D*` typed `B*`). The cell model never needed the address to move:
// a pointer kept naming the whole object and `enter_field_slot` remapped
// the static class onto it lazily. An object in BYTES has no such remap —
// a base subobject is `base_offsets[i]` bytes into its derived object
// (docs/design/interp-byte-heap.md §1.7), and a pointer to it must say so.
//
// This pass runs once, at the end of lowering, over every IR root. Where
// a value's static class pointer type changes between a node and what it
// feeds — a relabelling node (`AddrOf`, `LValueToRValue`), an existing
// `Convert`, or an edge whose consumer states its type (a variable's
// initializer, an assignment, a `return`, a call argument, a conditional
// arm, a pointer comparison) — and the two classes are a derived class
// and one of its bases at a NON-ZERO offset, the value goes through a
// `Convert` stamped with that offset: `int_value` 2 adds `field_index`
// bytes (derived -> base), 3 subtracts them (base -> derived). A
// zero-offset conversion stays a relabel: the address is the same. An
// ambiguous path is left alone. A derived -> base path through a VIRTUAL
// base is a `Convert` 6 (#2300 T7d-1 r3): its offset is read from the
// object's vtable at run time (#2300 T7d-3, the executor's `upcast`), and
// every gate below that asks whether a conversion moves the address asks
// `moves`, the static and the virtual case alike. The executor applies
// the offset to a byte address, keeps a null pointer null, and relabels a
// host-cell pointer as before. The offsets are the module's target's (`field_byte_offset`), so
// the IR stays exact per target, as every folded layout number is.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/lower_internal.h"
#include "target/target.h"

namespace ir {

namespace {
void collect_base(const ::target::Target& tg, const Class* cls, const Class* to,
                  std::int64_t acc, int& hits, std::int64_t& found,
                  bool& via_virtual) {
    if (!cls || hits > 1) return;
    const std::size_t nvb = cls->virtual_subobjects.size();
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i >= cls->field_origin.size() || cls->field_origin[i] == cls)
            continue;
        const Class* sub = cls->field_origin[i];
        TypePtr ft = cls->fields[i].type;
        if (!sub || !ft || ft->kind != TypeKind::Struct || ft->class_def != sub)
            continue;   // not a base slot
        const bool vslot = i < nvb;
        const std::int64_t fo = field_byte_offset(tg, cls, i);
        if (sub == to) {
            ++hits;
            found = acc + fo;
            if (vslot || fo < 0) via_virtual = true;
            continue;
        }
        if (vslot) {
            // A virtual base on the way: any hit below it is dynamic.
            int h = 0;
            std::int64_t f = 0;
            bool v = false;
            collect_base(tg, sub, to, 0, h, f, v);
            if (h) {
                hits += h;
                via_virtual = true;
            }
            continue;
        }
        if (fo < 0) continue;
        collect_base(tg, sub, to, acc + fo, hits, found, via_virtual);
    }
}
// #2300 T7d-1 review r3 — the distinct `to` subobjects of a `from` object:
// a non-virtual one by its path of base indices, one inside a virtual base
// by that virtual base (shared, [class.mi]/4) and the path below it.
struct SubobjectKey {
    const Class* vbase = nullptr;   // the virtual base the path ends in, if any
    std::string path;               // base indices below it (or from `from`)
};
void collect_subobject_keys(const Class* cls, const Class* to, const SubobjectKey& key,
                            std::vector<SubobjectKey>& out) {
    if (!cls) return;
    for (std::size_t i = 0; i < cls->bases.size(); ++i) {
        const Class* b = cls->bases[i];
        if (!b) continue;
        const bool virt = i < cls->base_is_virtual.size() && cls->base_is_virtual[i];
        SubobjectKey k;
        if (virt) {
            k.vbase = b;
        } else {
            k.vbase = key.vbase;
            k.path = key.path + "/" + std::to_string(i);
        }
        if (b == to) {
            bool seen = false;
            for (const SubobjectKey& o : out)
                if (o.vbase == k.vbase && o.path == k.path) seen = true;
            if (!seen) out.push_back(k);
            continue;
        }
        collect_subobject_keys(b, to, k, out);
    }
}
}  // namespace

bool virtual_base_conversion(const Class* from, const Class* to) {
    if (!from || !to || from == to) return false;
    std::vector<SubobjectKey> keys;
    collect_subobject_keys(from, to, SubobjectKey{}, keys);
    return keys.size() == 1 && keys[0].vbase != nullptr;
}

bool base_subobject_offset(const ::target::Target& tg, const Class* from,
                           const Class* to, std::int64_t& out) {
    if (!from || !to || from == to) return false;
    int hits = 0;
    std::int64_t found = 0;
    bool via_virtual = false;
    collect_base(tg, from, to, 0, hits, found, via_virtual);
    if (hits != 1 || via_virtual) return false;
    out = found;
    return true;
}

// #2300 T7d-1 — the vtable-slot answers (ir.h).
Function* abi_virtual_function(const ::target::VirtualFunctionRef& r) {
    if (!r.set || !r.set->tag) return nullptr;
    const Class* c = static_cast<const Class*>(r.set->tag);
    return r.index < c->abi_virtual_fns.size() ? c->abi_virtual_fns[r.index] : nullptr;
}

std::int64_t virtual_member_offset(const Function* f) {
    if (!f || !f->is_virtual || !f->owning_class) return -1;
    const Class* c = f->owning_class;
    const ::target::VTableLayout& vt = c->abi_vtables;
    if (!vt.valid) return -1;
    // Which slot `&C::f` names is the ABI's policy (`method_offsets`).
    for (std::size_t i = 0; i < c->abi_virtual_fns.size(); ++i)
        if (c->abi_virtual_fns[i] == f)
            return i < vt.method_offsets.size() ? vt.method_offsets[i] : -1;
    return -1;
}

namespace {

class BaseAdjuster {
public:
    using Select = std::function<void(IrNodePtr&, TypePtr)>;
    BaseAdjuster(Module& m, const Select& select) : m_(m), select_(select) {}

    void run() {
        for (auto& f : m_.functions) {
            if (!f) continue;
            fn_ = f.get();
            if (f->body) walk(f->body);
        }
        fn_ = nullptr;
        for (auto& c : m_.classes) {
            if (!c) continue;
            // A default member initializer is the member's initializer:
            // its value is converted to the member's type (`B* p =
            // getC();` in a class body).
            for (std::size_t i = 0; i < c->field_init_ir.size(); ++i) {
                IrNodePtr& init = c->field_init_ir[i];
                if (!init) continue;
                walk(init);
                if (i < c->fields.size()) adjust_to(init, c->fields[i].type);
            }
            for (auto& cl : c->field_init_cleanup)
                if (cl) walk(cl);
        }
        for (auto& g : m_.globals) {
            if (!g || !g->init) continue;
            walk(g->init);
            adjust_to(g->init, g->type);
            if (g->init_cleanup) walk(g->init_cleanup);
        }
        for (auto& d : m_.static_local_dtors)
            if (d.stmt) walk(d.stmt);
        for (auto& sa : m_.static_asserts) {
            if (sa.cond) walk(sa.cond);
            if (sa.message_expr) walk(sa.message_expr);
        }
    }

private:
    static TypePtr peel_ref(TypePtr t) {
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t;
    }
    static const Class* class_of(TypePtr t) {
        t = peel_ref(t);
        return (t && t->kind == TypeKind::Struct) ? t->class_def : nullptr;
    }
    // The pointee class of a pointer or reference type (never a pointer
    // to member).
    static const Class* pointee_class(TypePtr t) {
        if (!t || t->member_of) return nullptr;
        if (t->kind != TypeKind::Pointer && t->kind != TypeKind::Reference)
            return nullptr;
        return class_of(t->pointee);
    }
    // The class a POINTER value points to, seen through one reference
    // (`C*&`, a forwarded `C*&&`: a glvalue whose value is a `C*`). Null
    // for anything else. Every arm that asks "which class does this
    // pointer operand name" asks this, never `pointee_class` (which
    // reads `Reference(Pointer C)` as a reference to a non-class).
    static const Class* ptr_value_class(TypePtr t) {
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || t->kind != TypeKind::Pointer || t->member_of) return nullptr;
        return class_of(t->pointee);
    }
    // Read a `Reference(Pointer X)` operand to its pointer value
    // ([conv.lval]); anything else is left as it is.
    static void read_pointer_glvalue(IrNodePtr& e) {
        if (e && e->type && e->type->kind == TypeKind::Reference && e->type->pointee
            && e->type->pointee->kind == TypeKind::Pointer)
            e = detail::referent_value(std::move(e));
    }
    bool base_offset(const Class* from, const Class* to, std::int64_t& out) {
        return base_subobject_offset(m_.target, from, to, out);
    }
    // The signed adjustment that turns a pointer to `from` into a pointer
    // to `to`: +offset derived -> base, -offset base -> derived. False
    // when the two are not so related (or the offset is not static).
    bool delta(const Class* from, const Class* to, std::int64_t& d) {
        if (!from || !to || from == to) return false;
        std::int64_t off = 0;
        if (base_offset(from, to, off)) { d = off; return true; }
        if (base_offset(to, from, off)) { d = -off; return true; }
        return false;
    }
    // #2300 T7c-2a — the signed adjustment that turns a pointer to member
    // of `from` into one of `to`: [conv.mem]/2 (`T B::*` -> `T D::*`) adds
    // B's offset in D, its static_cast inverse ([expr.static.cast]/12)
    // subtracts it — the class pointer's direction reversed.
    bool member_delta(const Class* from, const Class* to, std::int64_t& d) {
        return delta(to, from, d);
    }
    // A pointer-to-member value `e` made a value of the pointer-to-member
    // type `want` (same kind: data or function), through an adjusting
    // `Convert` when the classes are a base and a derived one at a non-zero
    // offset. A glvalue of one (`Reference(int B::*)`) is read first.
    // [conv.mem]/1 — an integer literal 0 (a null pointer constant: `int
    // C::* p = 0;`, `NULL`, `return 0;`) converted to a pointer to member
    // is its null value. The lowering hands it over as the integer
    // constant it spells (the #611 carrier read 0 as null by accident);
    // the executor's member pointer is a `MemberPtr`, so the constant
    // becomes the null pointer constant node, of the member pointer type.
    // A cast of the literal (`(int C::*)0`) included. True when replaced.
    static bool null_member_pointer_constant(IrNodePtr& e, TypePtr want) {
        IrNode* lit = e.get();
        while (lit && lit->kind == IrKind::Convert && lit->int_value != 1
               && lit->children.size() == 1)
            lit = lit->children[0].get();
        if (!lit || lit->kind != IrKind::IntConst || lit->int_value != 0 || !lit->type
            || lit->type->member_of || lit->type->kind != TypeKind::Int)
            return false;
        auto np = std::make_unique<IrNode>();
        np->kind = IrKind::NullPtrConst;
        np->start_loc = e->start_loc;
        np->tu_index = e->tu_index;
        np->ast_back = e->ast_back;
        np->type = want;
        e = std::move(np);
        return true;
    }
    void adjust_member_pointer(IrNodePtr& e, TypePtr want) {
        if (null_member_pointer_constant(e, want)) return;
        TypePtr have = e->type;
        if (have && have->kind == TypeKind::Reference && have->pointee
            && have->pointee->member_of && have->pointee->kind == want->kind) {
            std::int64_t d = 0;
            if (!member_delta(have->pointee->member_of, want->member_of, d) || d == 0)
                return;
            e = detail::referent_value(std::move(e));
            have = e->type;
        }
        if (!have || !have->member_of || have->kind != want->kind) return;
        std::int64_t d = 0;
        if (!member_delta(have->member_of, want->member_of, d) || d == 0) return;
        auto cv = std::make_unique<IrNode>();
        cv->kind = IrKind::Convert;
        cv->start_loc = e->start_loc;
        cv->tu_index = e->tu_index;
        cv->ast_back = e->ast_back;
        cv->type = want;
        stamp(*cv, d);
        cv->children.push_back(std::move(e));
        e = std::move(cv);
    }
    // #2300 T7d-1 review r3 — a derived -> base conversion through a
    // VIRTUAL base (one subobject, its offset dynamic): `int_value` 6. The
    // executor moves a host-cell pointer's #645 anchor to the base's
    // subobject in the dynamic class's layout; since T7d-3 a byte address
    // moves by the vbase offset read from the object's vtable (`upcast`).
    bool virtual_up(const Class* from, const Class* to) {
        return virtual_base_conversion(from, to);
    }
    // #2300 T7d-3 — does a pointer to `from` change its address when it
    // becomes a pointer to `to`: a base at a non-zero offset either way, or
    // a base reached through a virtual base (every gate below that used to
    // ask only the static `delta` asks this, so no edge skips the virtual
    // step).
    bool moves(const Class* from, const Class* to) {
        std::int64_t d = 0;
        return (delta(from, to, d) && d != 0) || virtual_up(from, to);
    }
    static void stamp_virtual(IrNode& cv) {
        cv.int_value = 6;
        cv.field_index = 0;
    }
    static void stamp(IrNode& cv, std::int64_t d) {
        cv.int_value = d > 0 ? 2 : 3;
        cv.field_index = static_cast<std::uint32_t>(d > 0 ? d : -d);
    }
    // A node naming an object: its reference type says what it names, not
    // that its value is an address (`lir::reads_object`).
    static bool names_object(const IrNode& n) {
        switch (n.kind) {
            case IrKind::VarRef: case IrKind::GlobalRef: case IrKind::FieldAccess:
            case IrKind::Subscript: case IrKind::MemberPtrAccess: case IrKind::Materialize:
                return true;
            case IrKind::UnaryOp: return n.un_op == UnOp::Deref;
            default: return false;
        }
    }
    // Make the pointer / reference value `e` (whose own type is the one it
    // computes) a value of type `want`, through an adjusting `Convert` when
    // the address changes.
    void adjust_to(IrNodePtr& e, TypePtr want) {
        if (!e || !want) return;
        if (e->overload_set != 0) select_(e, want);
        if (!e->type) return;
        // #2300 T7c-2a — a reference to a pointer to member of one class
        // bound to a member-pointer lvalue of another (`int C::* const& r =
        // pb;`, an `int C::* const&` parameter): not reference-compatible,
        // so it binds a temporary holding the converted value
        // ([dcl.init.ref]/5.4.2), as a reference to a class pointer does.
        if (want->kind == TypeKind::Reference && want->pointee
            && want->pointee->member_of && e->type->kind == TypeKind::Reference
            && e->type->pointee && e->type->pointee->member_of
            && e->type->pointee->kind == want->pointee->kind) {
            std::int64_t d = 0;
            if (member_delta(e->type->pointee->member_of, want->pointee->member_of, d)
                && d != 0)
                bind_converted_temporary(e, want);
            return;
        }
        if (want->member_of) {
            adjust_member_pointer(e, want);
            return;
        }
        // A GLVALUE of a class pointer type (`Reference(Pointer C)`: a
        // forwarded `U&&` with `U = C*`, `std::forward`, a reference to a
        // pointer) feeding a POINTER destination is read first
        // ([conv.lval]), then converted: the conversion applies to the
        // pointer VALUE, never to the reference's bound address (review
        // r2: `make_pair(&c, 1)` into `pair<B*, int>` kept the `C*`).
        if (want->kind == TypeKind::Pointer && !want->member_of
            && e->type->kind == TypeKind::Reference && e->type->pointee
            && e->type->pointee->kind == TypeKind::Pointer
            && !e->type->pointee->member_of) {
            if (moves(pointee_class(e->type->pointee), pointee_class(want)))
                e = detail::referent_value(std::move(e));
        }
        // A reference to a POINTER of one class bound to a pointer of
        // another (`B* const& r = pc;`, `f(B* const&)` called with a `C*`
        // lvalue or a forwarded `C*&&`): the two are not
        // reference-compatible, so the reference binds a TEMPORARY of the
        // destination pointer type holding the converted value
        // ([dcl.init.ref]/5.4.2). Moving the bound address would point
        // into the middle of the `C*` object.
        if (e->type->kind == TypeKind::Reference && want->kind == TypeKind::Reference
            && e->type->pointee && want->pointee
            && e->type->pointee->kind == TypeKind::Pointer
            && want->pointee->kind == TypeKind::Pointer
            && !e->type->pointee->member_of && !want->pointee->member_of) {
            if (moves(pointee_class(e->type->pointee), pointee_class(want->pointee)))
                bind_converted_temporary(e, want);
            return;
        }
        TypePtr have = e->type;
        const bool ptrs = have->kind == TypeKind::Pointer && want->kind == TypeKind::Pointer;
        const bool refs = have->kind == TypeKind::Reference
                          && want->kind == TypeKind::Reference;
        if (!ptrs && !refs) return;
        std::int64_t d = 0;
        const bool virt = virtual_up(pointee_class(have), pointee_class(want));
        if (!virt && (!delta(pointee_class(have), pointee_class(want), d) || d == 0))
            return;
        auto cv = std::make_unique<IrNode>();
        cv->kind = IrKind::Convert;
        cv->start_loc = e->start_loc;
        cv->tu_index = e->tu_index;
        cv->ast_back = e->ast_back;
        cv->type = want;
        if (virt) stamp_virtual(*cv);
        else stamp(*cv, d);
        cv->children.push_back(std::move(e));
        e = std::move(cv);
    }
    // `AddrOf(Materialize(Convert(value of e)))`: a temporary of the
    // pointer type `want` refers to, initialised from the value `e`'s
    // reference reads. Only inside a function (the temporary is one of
    // its locals; a pointer needs no destructor); elsewhere the edge is
    // left as it is and the executor's `check_relabel` stays the net.
    void bind_converted_temporary(IrNodePtr& e, TypePtr want) {
        if (!fn_) return;
        TypePtr ptr_t = want->pointee;
        IrNodePtr val = detail::referent_value(std::move(e));
        adjust_to(val, ptr_t);
        auto v = std::make_unique<Variable>();
        v->name = "__adj_tmp";
        v->type = ptr_t;
        v->start_loc = val->start_loc;
        v->ast_back = val->ast_back;
        v->is_temp = true;
        Variable* vp = v.get();
        fn_->locals.push_back(std::move(v));
        auto mat = std::make_unique<IrNode>();
        mat->kind = IrKind::Materialize;
        mat->type = ptr_t;
        mat->var_ref = vp;
        mat->start_loc = val->start_loc;
        mat->tu_index = val->tu_index;
        mat->ast_back = val->ast_back;
        auto addr = std::make_unique<IrNode>();
        addr->kind = IrKind::UnaryOp;
        addr->un_op = UnOp::AddrOf;
        addr->type = want;
        addr->start_loc = val->start_loc;
        addr->tu_index = val->tu_index;
        addr->ast_back = val->ast_back;
        mat->children.push_back(std::move(val));
        addr->children.push_back(std::move(mat));
        e = std::move(addr);
    }
    // A relabelling node typed `T*` over a value of another class pointer
    // type: retype the node to what it computes, then adjust.
    void unrelabel(IrNodePtr& n, TypePtr computed) {
        TypePtr labelled = n->type;
        if (!computed || !labelled || computed == labelled) return;
        std::int64_t d = 0;
        if (!virtual_up(pointee_class(computed), pointee_class(labelled))
            && (!delta(pointee_class(computed), pointee_class(labelled), d) || d == 0))
            return;
        n->type = computed;
        adjust_to(n, labelled);
    }
    // The object that a store changes. `static_cast<B&>(d)` is the address of `d`
    // with the type of the reference, and the place of an address is its operand,
    // `d` with its own type. The base at offset zero is `*(B*)&d`; one at another
    // offset is an adjusted pointer already.
    void name_object_of_cast(IrNodePtr& n) {
        if (!n || n->children.empty()) return;
        if (n->kind == IrKind::Ternary) {
            for (std::size_t i = 1; i < n->children.size(); ++i) name_object_of_cast(n->children[i]);
            return;
        }
        if (n->kind == IrKind::ExprBlock) return name_object_of_cast(n->children.back());
        if (n->kind != IrKind::UnaryOp || n->un_op != UnOp::AddrOf || !n->children[0]
            || !n->type || n->type->kind != TypeKind::Reference) return;
        const TypePtr named = n->type->pointee;
        const TypePtr operand = peel_ref(n->children[0]->type);
        if (!named || !operand || named == operand) return;
        n->type = m_.types.pointer_to(named);
        n->int_value = 0;
        auto object = std::make_unique<IrNode>();
        object->kind = IrKind::UnaryOp;
        object->un_op = UnOp::Deref;
        object->type = named;
        object->start_loc = n->start_loc;
        object->tu_index = n->tu_index;
        object->ast_back = n->ast_back;
        object->children.push_back(std::move(n));
        n = std::move(object);
    }
    void unrelabel_ref_to_pointer(IrNodePtr& n, TypePtr computed) {
        TypePtr labelled = n->type;
        if (!computed || !labelled || computed == labelled) return;
        if (!moves(pointee_class(computed->pointee), pointee_class(labelled->pointee)))
            return;
        n->type = computed;
        adjust_to(n, labelled);
    }
    TypePtr retyped(TypePtr like, TypePtr pointee) {
        if (!like || !pointee) return nullptr;
        if (like->kind == TypeKind::Pointer) return m_.types.pointer_to(pointee);
        if (like->kind == TypeKind::Reference)
            return m_.types.reference_to(pointee, like->ref_is_rvalue ? RefKind::RValue
                                                                      : RefKind::LValue);
        return nullptr;
    }
    static TypePtr param_type(const Function* f, std::size_t i) {
        if (!f || i >= f->params.size() || !f->params[i]) return nullptr;
        return f->params[i]->type;
    }

    // A `Construct`'s children: a constructor's arguments convert to its
    // parameters (`this` is implicit, so child k is parameter k + 1); an
    // aggregate's elements to the members they initialise, mapped as the
    // executor's `assemble_construct` maps them (`construct_covers_bases`:
    // bases first; a union's shadow members take none).
    void construct_edges(IrNode& x) {
        if (x.callee) {
            for (std::size_t i = 0; i < x.children.size(); ++i)
                adjust_to(x.children[i], param_type(x.callee, i + 1));
            return;
        }
        Class* cls = x.class_ref;
        if (!cls) {
            if (x.type && x.type->kind == TypeKind::Array)
                for (auto& c : x.children) {
                    element_value(c, x.type->array.elem);
                    adjust_to(c, x.type->array.elem);
                }
            return;
        }
        std::vector<std::size_t> order;
        auto own = [&](std::size_t i) {
            return !(i < cls->field_origin.size() && cls->field_origin[i] != cls);
        };
        if (x.construct_covers_bases)
            for (std::size_t i = 0; i < cls->fields.size(); ++i)
                if (!own(i)) order.push_back(i);
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (!own(i) || cls->is_element_gap(i)) continue;
            order.push_back(i);
        }
        for (std::size_t k = 0; k < x.children.size() && k < order.size(); ++k) {
            element_value(x.children[k], cls->fields[order[k]].type);
            adjust_to(x.children[k], cls->fields[order[k]].type);
        }
    }
    // An aggregate element is a VALUE stored into its member: a glvalue
    // of a scalar or pointer type (`T(static_cast<A&&>(a))` over
    // `struct W { int* p; }`, review r2's S8) is read first ([conv.lval])
    // — `assemble_construct` stores the element's payload as it is, so a
    // Reference-typed element put the bound ADDRESS into `p`.
    static void element_value(IrNodePtr& c, TypePtr ft) {
        if (!c || !c->type || c->type->kind != TypeKind::Reference || !ft) return;
        if (ft->kind != TypeKind::Pointer && ft->kind != TypeKind::Int
            && ft->kind != TypeKind::Bool && ft->kind != TypeKind::Float)
            return;
        c = detail::referent_value(std::move(c));
    }

    void walk(IrNodePtr& n) {
        if (!n) return;
        for (auto& c : n->children) walk(c);
        for (auto& c : n->cleanup) walk(c);
        IrNode& x = *n;
        switch (x.kind) {
            case IrKind::UnaryOp:
                // `*p` typed as a base of what `p` points at: the pointer
                // is converted first.
                if (x.un_op == UnOp::Deref && x.children.size() == 1
                    && x.children[0] && x.type) {
                    TypePtr obj = peel_ref(x.type);
                    TypePtr pt = peel_ref(x.children[0]->type);
                    if (obj && obj->kind == TypeKind::Struct && pt
                        && pt->kind == TypeKind::Pointer) {
                        // A pointer read typed as a reference to it (the
                        // value is the pointer all the same).
                        if (moves(pointee_class(pt), obj->class_def)) {
                            x.children[0]->type = pt;
                            adjust_to(x.children[0], m_.types.pointer_to(obj));
                        }
                    }
                }
                if (x.un_op == UnOp::AddrOf && x.children.size() == 1
                    && x.children[0] && x.children[0]->type) {
                    TypePtr obj = peel_ref(x.children[0]->type);
                    if (obj && obj->kind == TypeKind::Struct)
                        unrelabel(n, retyped(x.type, obj));
                    // `&pc` typed as a reference to a pointer of another
                    // class (a `C*` lvalue bound to `B* const&`).
                    // #2300 T7c-2a — `&pb` typed as a reference to a
                    // pointer to member of another class (an `int B::*`
                    // lvalue bound to `int C::* const&`).
                    else if (obj && obj->member_of && x.type
                             && x.type->kind == TypeKind::Reference
                             && x.type->pointee && x.type->pointee->member_of
                             && x.type->pointee != obj) {
                        std::int64_t d = 0;
                        if (obj->kind == x.type->pointee->kind
                            && member_delta(obj->member_of,
                                            x.type->pointee->member_of, d)
                            && d != 0) {
                            TypePtr labelled = x.type;
                            x.type = retyped(labelled, obj);
                            adjust_to(n, labelled);
                        }
                    }
                    else if (obj && obj->kind == TypeKind::Pointer && x.type
                             && x.type->kind == TypeKind::Reference
                             && x.type->pointee != obj)
                        unrelabel_ref_to_pointer(n, retyped(x.type, obj));
                }
                if ((x.un_op == UnOp::PreInc || x.un_op == UnOp::PreDec || x.un_op == UnOp::PostInc
                     || x.un_op == UnOp::PostDec) && !x.children.empty())
                    name_object_of_cast(x.children[0]);
                break;
            case IrKind::LValueToRValue:
                if (x.children.size() == 1 && x.children[0] && x.type
                    && x.type->kind == TypeKind::Pointer) {
                    TypePtr src = peel_ref(x.children[0]->type);
                    if (src && src->kind == TypeKind::Pointer) unrelabel(n, src);
                }
                break;
            case IrKind::Convert:
                if (x.type && x.type->member_of
                    && null_member_pointer_constant(n, x.type))
                    break;   // `(int C::*)0`
                // #2300 T7c-2a — a conversion to a pointer to member
                // converts a VALUE ([conv.lval] first): a glvalue operand
                // (`static_cast<U&&>(v)` with `U = nullptr_t` forwarded
                // into `obj = …`, a reference to a member pointer) is read.
                if (x.type && x.type->member_of && x.children.size() == 1
                    && x.children[0] && x.children[0]->type
                    && x.children[0]->type->kind == TypeKind::Reference)
                    x.children[0] = detail::referent_value(std::move(x.children[0]));
                if (x.int_value == 0 && x.children.size() == 1 && x.children[0]) {
                    std::int64_t d = 0;
                    TypePtr from = x.children[0]->type;
                    const bool same_kind =
                        from && x.type
                        && ((from->kind == TypeKind::Pointer && x.type->kind == TypeKind::Pointer)
                            || (from->kind == TypeKind::Reference
                                && x.type->kind == TypeKind::Reference));
                    if (same_kind
                        && delta(pointee_class(from), pointee_class(x.type), d) && d != 0) {
                        stamp(x, d);
                    } else if (same_kind
                               && virtual_up(pointee_class(from), pointee_class(x.type))) {
                        stamp_virtual(x);
                    }
                    // #2300 T7c-2a — `static_cast<T B::*>(pd)` (and an
                    // implicit conversion the lowering spelled as a cast).
                    if (from && x.type && from->member_of && x.type->member_of
                        && from->kind == x.type->kind
                        && member_delta(from->member_of, x.type->member_of, d) && d != 0)
                        stamp(x, d);
                }
                break;
            case IrKind::FieldAccess:
                // A member of a BASE named on a glvalue of the derived
                // class with no base step in between (`static_cast<B2&>(
                // getx(d)).acc` lowers to `FieldAccess B2.acc` over the
                // `X&` call): the object is the base subobject, through
                // an adjusted reference.
                if (x.class_ref && !x.children.empty() && x.children[0]) {
                    IrNodePtr& obj = x.children[0];
                    const Class* oc = class_of(obj->type);
                    std::int64_t off = 0;
                    if (oc && oc != x.class_ref
                        && ((base_offset(oc, x.class_ref, off) && off != 0)
                            || virtual_up(oc, x.class_ref))) {
                        TypePtr from_ref = m_.types.reference_to(
                            peel_ref(obj->type), RefKind::LValue);
                        if (!obj->type || obj->type->kind != TypeKind::Reference) {
                            auto addr = std::make_unique<IrNode>();
                            addr->kind = IrKind::UnaryOp;
                            addr->un_op = UnOp::AddrOf;
                            addr->start_loc = obj->start_loc;
                            addr->tu_index = obj->tu_index;
                            addr->ast_back = obj->ast_back;
                            addr->type = from_ref;
                            addr->children.push_back(std::move(obj));
                            obj = std::move(addr);
                        }
                        adjust_to(obj, m_.types.reference_to(
                                           m_.types.struct_of(x.class_ref),
                                           RefKind::LValue));
                    }
                }
                break;
            case IrKind::FuncAddr:
                // #2300 T7c-2a — `&B::f` restamped as a pointer to member of
                // another class (`static_cast<int (C::*)()>(&B::f)`, whose
                // overload set the cast's type resolved): its value is a
                // member pointer of the class whose `this` the function
                // takes, converted.
                if (x.type && x.type->member_of && x.type->kind == TypeKind::Pointer
                    && x.callee && takes_this(*x.callee) && x.type->pointee
                    && x.type->pointee->kind == TypeKind::Function) {
                    TypePtr tp = x.callee->params[0]->type;
                    const Class* own = tp && tp->kind == TypeKind::Pointer && tp->pointee
                                               && tp->pointee->kind == TypeKind::Struct
                                           ? tp->pointee->class_def : nullptr;
                    std::int64_t d = 0;
                    if (own && own != x.type->member_of
                        && member_delta(own, x.type->member_of, d) && d != 0) {
                        TypePtr ft = x.type->pointee;
                        std::vector<TypePtr> ps = ft->param_types;
                        if (!ps.empty())
                            ps[0] = m_.types.pointer_to(
                                m_.types.struct_of(const_cast<Class*>(own)));
                        TypePtr labelled = x.type;
                        x.type = m_.types.member_function_pointer_to(
                            m_.types.function_of(ft->return_type, std::move(ps),
                                                 ft->fn_quals),
                            own);
                        adjust_to(n, labelled);
                    }
                }
                break;
            case IrKind::VarDecl:
                if (x.var_ref && !x.children.empty())
                    adjust_to(x.children[0], x.var_ref->type);
                break;
            case IrKind::Return:
                if (fn_ && !x.children.empty()) adjust_to(x.children[0], fn_->return_type);
                break;
            case IrKind::Assign:
                if (x.children.size() == 2 && x.children[0]) {
                    // A reference member bound to what a call returns
                    // (`b(mk())` with `D& mk()`) stores the address. An
                    // assignment through one reads its operand (the rule
                    // of `lir::binds_member`).
                    const TypePtr to = x.children[0]->type;
                    const IrNode* r = x.children[1].get();
                    const bool binds = x.children[0]->kind == IrKind::FieldAccess
                        && to && to->kind == TypeKind::Reference
                        && r && r->type && r->type->kind == TypeKind::Reference
                        && r->kind != IrKind::LValueToRValue && !names_object(*r);
                    adjust_to(x.children[1], binds ? to : peel_ref(to));
                    if (!binds) name_object_of_cast(x.children[0]);
                }
                break;
            case IrKind::Ternary:
                if (x.children.size() >= 3 && x.type) {
                    adjust_to(x.children[1], x.type);
                    adjust_to(x.children[2], x.type);
                }
                break;
            case IrKind::Call:
            case IrKind::VirtualCall:
                // A call through a pointer to member function (`(d.*f)()`,
                // `int_value` 1: children[0] the pointer, [1] `this`): the
                // object is converted to the member's class.
                if (x.kind == IrKind::Call && x.int_value == 1 && x.children.size() >= 2
                    && x.children[0] && x.children[0]->type
                    && x.children[0]->type->member_of) {
                    const Class* mc = x.children[0]->type->member_of;
                    adjust_to(x.children[1],
                              m_.types.pointer_to(
                                  m_.types.struct_of(const_cast<Class*>(mc))));
                }
                // A call through a function POINTER (no callee): the
                // arguments convert to the pointer's parameter types.
                if (x.kind == IrKind::Call && !x.callee && x.int_value != 1
                    && !x.children.empty() && x.children[0]) {
                    TypePtr ft = peel_ref(x.children[0]->type);
                    if (ft && ft->kind == TypeKind::Pointer) ft = ft->pointee;
                    if (ft && ft->kind == TypeKind::Function && !ft->member_of) {
                        for (std::size_t i = 1; i < x.children.size(); ++i)
                            if (i - 1 < ft->param_types.size())
                                adjust_to(x.children[i], ft->param_types[i - 1]);
                    }
                }
                if (x.callee && !(x.kind == IrKind::Call && x.int_value == 1)) {
                    for (std::size_t i = 0; i < x.children.size(); ++i)
                        adjust_to(x.children[i], param_type(x.callee, i));
                    // A call relabelled as returning a base (`static_cast<
                    // B2&>(getx(d))` lowered onto the call node itself).
                    if (x.kind == IrKind::Call) unrelabel(n, x.callee->return_type);
                }
                break;
            case IrKind::Materialize:
                // A temporary of the target type initialised from a value
                // of another (`const B*& r = getC()`: the temporary is a
                // `B*`).
                if (!x.children.empty()) adjust_to(x.children[0], x.type);
                break;
            case IrKind::New:
                // `new B*(getC())` (mode 2: the pointee initialised from
                // the child); a constructor's arguments (mode 3, mode 4
                // after the placement address) to its parameters.
                if (x.int_value == 2 && !x.children.empty() && x.type
                    && x.type->kind == TypeKind::Pointer)
                    adjust_to(x.children[0], x.type->pointee);
                if ((x.int_value == 3 || x.int_value == 4) && x.callee) {
                    const std::size_t first = x.int_value == 4 ? 1 : 0;
                    for (std::size_t i = first; i < x.children.size(); ++i)
                        adjust_to(x.children[i], param_type(x.callee, i - first + 1));
                }
                break;
            case IrKind::Construct:
                construct_edges(x);
                break;
            case IrKind::BinaryOp:
                switch (x.bin_op) {
                    case BinOp::Eq: case BinOp::Ne: case BinOp::Lt:
                    case BinOp::Le: case BinOp::Gt: case BinOp::Ge:
                    case BinOp::Sub:
                        if (x.children.size() == 2 && x.children[0] && x.children[1]
                            && x.children[0]->type && x.children[1]->type) {
                            // Pointer operands, also read through a
                            // reference (`rb == rc` over `B*&` / `C*&`, a
                            // `const T&` template parameter, a lambda's
                            // by-reference capture — review r3).
                            // #2300 T7c-2a — two pointers to member of a
                            // base and of a derived class compare in the
                            // derived one's type ([expr.eq]/3).
                            {
                                TypePtr lt = peel_ref(x.children[0]->type);
                                TypePtr rt = peel_ref(x.children[1]->type);
                                // `pm == 0`: the literal is the null member
                                // pointer ([expr.eq]/3, [conv.mem]/1).
                                if (lt && lt->member_of && rt && !rt->member_of
                                    && null_member_pointer_constant(x.children[1], lt))
                                    break;
                                if (rt && rt->member_of && lt && !lt->member_of
                                    && null_member_pointer_constant(x.children[0], rt))
                                    break;
                                std::int64_t md = 0;
                                if (lt && rt && lt->member_of && rt->member_of
                                    && lt->kind == rt->kind
                                    && lt->member_of != rt->member_of) {
                                    if (member_delta(lt->member_of, rt->member_of, md)
                                        && md > 0)
                                        adjust_to(x.children[0], rt);
                                    else if (member_delta(rt->member_of, lt->member_of, md)
                                             && md > 0)
                                        adjust_to(x.children[1], lt);
                                    break;
                                }
                            }
                            const Class* a = ptr_value_class(x.children[0]->type);
                            const Class* b = ptr_value_class(x.children[1]->type);
                            std::int64_t off = 0;
                            // The composite pointer type is the base's
                            // (#2300 T7d-3: a virtual one's included).
                            if (a && b && a != b
                                && (base_offset(a, b, off) || base_offset(b, a, off)
                                    || virtual_up(a, b) || virtual_up(b, a))) {
                                read_pointer_glvalue(x.children[0]);
                                read_pointer_glvalue(x.children[1]);
                                if (base_offset(a, b, off) || virtual_up(a, b))
                                    adjust_to(x.children[0], x.children[1]->type);
                                else
                                    adjust_to(x.children[1], x.children[0]->type);
                            }
                        }
                        break;
                    default:
                        break;
                }
                break;
            default:
                break;
        }
    }

    Module& m_;
    const Select& select_;
    Function* fn_ = nullptr;
};

}  // namespace

void make_base_adjustments_explicit(
    Module& m, const std::function<void(IrNodePtr&, TypePtr)>& select) {
    BaseAdjuster(m, select).run();
}

}  // namespace ir
