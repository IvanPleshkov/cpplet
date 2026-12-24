// #2300 T7c-2c / T7d-2a — see result_lend.h. Moved verbatim out of the
// CPS executor (cps_interp.cpp), which still owns the dynamic half (the
// lent addresses, `collect_lends`).
#include "ir/result_lend.h"

namespace ir::result_lend {

std::vector<int> aggregate_child_slots(const IrNode& n) {
    std::vector<int> out;
    const Class* cls = n.class_ref;
    if (!cls) {
        const std::size_t kids = construct_arg_count(n);
        for (std::size_t k = 0; k < kids; ++k) out.push_back(static_cast<int>(k));
        return out;
    }
    std::vector<std::size_t> order;
    const auto own = [&](std::size_t i) {
        return i < cls->field_origin.size() && cls->field_origin[i] == cls;
    };
    if (n.construct_covers_bases)
        for (std::size_t i = 0; i < cls->fields.size(); ++i)
            if (i < cls->field_origin.size() && cls->field_origin[i] != cls)
                order.push_back(i);
    for (std::size_t i = 0; i < cls->fields.size(); ++i)
        if (own(i) && !cls->is_element_gap(i)) order.push_back(i);
    // #2431 — a NULL child is an element the list leaves out (a designated
    // list skipping a member: `P{.y = 4}` is `(Construct P (null) 4)`,
    // lower_class_construct): it consumes its element position but is no
    // argument, so the k-th NON-null child takes the element at its RAW
    // position — never the k-th element, which put `4` into `x`.
    std::size_t raw = 0;
    for (const auto& c : n.children) {
        if (c) out.push_back(raw < order.size() ? static_cast<int>(order[raw]) : -1);
        ++raw;
    }
    return out;
}

bool has_producer(const IrNode* e, TypePtr dt) {
    while (e) {
        if (e->kind == IrKind::LValueToRValue && e->children.size() == 1) {
            const IrNode* c = e->children[0].get();
            if (c && c->kind == IrKind::VarRef && c->var_ref
                && c->var_ref->relocated_by_read)
                return c->var_ref->type == dt;
            if (c && (c->kind == IrKind::Call || c->kind == IrKind::VirtualCall)) {
                e = c;
                continue;
            }
            return false;
        }
        if ((e->kind == IrKind::ExprBlock || e->kind == IrKind::Block)
            && !e->children.empty()) {
            e = e->children.back().get();
            continue;
        }
        if (e->kind == IrKind::Ternary && e->children.size() >= 3)
            return has_producer(e->children[1].get(), dt)
                   || has_producer(e->children[2].get(), dt);
        if (e->kind == IrKind::Call || e->kind == IrKind::VirtualCall)
            return e->type == dt;
        if (e->kind == IrKind::Construct && !e->callee && e->type == dt) {
            const std::vector<int> slots = aggregate_child_slots(*e);
            for (std::size_t k = 0; k < slots.size(); ++k) {
                if (slots[k] < 0) continue;
                TypePtr ft = nullptr;
                if (dt->kind == TypeKind::Array) ft = dt->array.elem;
                else if (e->class_ref
                         && static_cast<std::size_t>(slots[k]) < e->class_ref->fields.size())
                    ft = e->class_ref->fields[static_cast<std::size_t>(slots[k])].type;
                if (ft && has_producer(construct_arg(*e, k), ft)) return true;
            }
            // #2300 T7d-4 review r1 B1 — elements an array list leaves to a
            // default initialisation naming `this` are built in its bytes.
            if (dt->kind == TypeKind::Array
                && slots.size() < static_cast<std::size_t>(dt->array.size)
                && default_init_needs_place(dt->array.elem))
                return true;
            // A member the list leaves to its default member initializer
            // (`assemble_construct`'s own_init) is a producer's result
            // object too.
            if (const Class* c = e->class_ref) {
                std::vector<bool> taken(c->fields.size(), false);
                for (int sl : slots)
                    if (sl >= 0 && static_cast<std::size_t>(sl) < taken.size())
                        taken[static_cast<std::size_t>(sl)] = true;
                for (std::size_t i = 0; i < c->fields.size(); ++i) {
                    // #2300 T7d-4 review r1 B1 — a member (or base) the list
                    // leaves to its DEFAULT initialisation, whose class has a
                    // default member initializer naming `this`: built in
                    // bytes at the aggregate's destination
                    // (`assemble_construct`).
                    if (!taken[i] && !c->is_element_gap(i)
                        && (i >= c->field_init_ir.size() || !c->field_init_ir[i])
                        && default_init_needs_place(c->fields[i].type))
                        return true;
                    if (taken[i] || i >= c->field_init_ir.size() || !c->field_init_ir[i]
                        || i >= c->field_origin.size() || c->field_origin[i] != c)
                        continue;
                    const IrNode* init = c->field_init_ir[i].get();
                    if (has_producer(init, c->fields[i].type)) return true;
                    // #2300 T7d-4 — a default member initializer that may
                    // name `this` (the members before it) reads the object
                    // under construction, which is in bytes at the
                    // aggregate's destination (`assemble_construct`).
                    if (c->field_init_this) return true;
                    // #2300 T7d-2b review r1 B1 — a default member
                    // initializer that is a CONSTRUCTOR call (`E e{};`
                    // lowers to a bare `Construct E` with its ctor) builds
                    // its object at the member once the aggregate is lent
                    // a destination (`assemble_construct`'s `res_at`);
                    // without the lend it is built in a temporary and
                    // stored as an image — `b[0] = S1{}` refused by Q8.
                    if (init->kind == IrKind::Construct && init->callee
                        && init->type == c->fields[i].type)
                        return true;
                }
            }
            return false;
        }
        return e->kind == IrKind::Construct && e->callee && e->var_ref
               && e->var_ref->relocated_by_read && e->var_ref->type == dt;
    }
    return false;
}

bool default_init_needs_place(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    return t && t->kind == TypeKind::Struct && t->class_def
           && default_init_needs_place(t->class_def);
}

bool default_init_needs_place(const Class* c) {
    if (!c) return false;
    if (c->default_init_needs_place_memo >= 0) return c->default_init_needs_place_memo == 1;
    c->default_init_needs_place_memo = 0;   // a class does not contain itself
    bool yes = c->field_init_this != nullptr;
    for (std::size_t i = 0; !yes && i < c->fields.size(); ++i) {
        const bool own = i >= c->field_origin.size() || c->field_origin[i] == c;
        // An own member with a default member initializer is initialised
        // by it (asked above through `field_init_this`), not by its type's
        // default initialisation; a constructor call or another producer
        // there builds the member where it lives (#2464).
        if (own && i < c->field_init_ir.size() && c->field_init_ir[i]) {
            const IrNode* init = c->field_init_ir[i].get();
            yes = has_producer(init, c->fields[i].type)
                  || (init->kind == IrKind::Construct && init->callee
                      && init->type == c->fields[i].type);
            continue;
        }
        yes = default_init_needs_place(c->fields[i].type);
    }
    c->default_init_needs_place_memo = yes ? 1 : 0;
    return yes;
}

bool pure_place(const IrNode& n) {
    switch (n.kind) {
        case IrKind::Call: case IrKind::VirtualCall: case IrKind::Assign:
        case IrKind::ZeroFill: case IrKind::InitVPtrs: case IrKind::New: case IrKind::Delete:
        case IrKind::Construct: case IrKind::Materialize: case IrKind::Throw:
            return false;
        case IrKind::UnaryOp:
            if (n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec
                || n.un_op == UnOp::PostInc || n.un_op == UnOp::PostDec)
                return false;
            break;
        default:
            break;
    }
    for (const auto& c : n.children)
        if (c && !pure_place(*c)) return false;
    return true;
}

const Variable* return_slot(const Function& fn) {
    if (!fn.body || !fn.return_type || fn.return_type->kind != TypeKind::Struct) return nullptr;
    const Variable* v = nullptr;
    std::vector<const IrNode*> todo{fn.body.get()};
    while (!todo.empty()) {
        const IrNode* n = todo.back();
        todo.pop_back();
        if (n->kind == IrKind::Return) {
            const Variable* r = n->var_ref;
            if (!r || r->is_static || r->is_thread_local || r->type != fn.return_type || (v && v != r))
                return nullptr;
            v = r;
        }
        for (const auto& ch : n->children)
            if (ch) todo.push_back(ch.get());
    }
    return v;
}

const Variable* in_place_init_var(const IrNode& init) {
    const IrNode* c = &init;
    while (c && c->kind == IrKind::LValueToRValue && c->children.size() == 1) c = c->children[0].get();
    if (!c) return nullptr;
    if ((c->kind == IrKind::Construct && c->callee) || c->kind == IrKind::Materialize) return c->var_ref;
    // A prvalue conditional whose arms `elide_prvalue_into` retargeted at
    // the variable: in place when EVERY arm is.
    if (c->kind == IrKind::Ternary && c->children.size() >= 3) {
        const Variable* a = c->children[1] ? in_place_init_var(*c->children[1]) : nullptr;
        const Variable* b = c->children[2] ? in_place_init_var(*c->children[2]) : nullptr;
        return a && a == b ? a : nullptr;
    }
    if ((c->kind != IrKind::ExprBlock && c->kind != IrKind::Block) || c->children.empty()) return nullptr;
    const IrNode* tail = c->children.back().get();
    while (tail && tail->kind == IrKind::LValueToRValue && tail->children.size() == 1)
        tail = tail->children[0].get();
    if (tail && tail->kind == IrKind::VarRef && tail->var_ref)
        for (const auto& s : c->children)
            if (s && s->kind == IrKind::VarDecl && s->var_ref == tail->var_ref) return tail->var_ref;
    return nullptr;
}

bool assign_builds_in_place(const IrNode& assign) {
    if (assign.kind != IrKind::Assign || assign.children.size() < 2
        || !assign.children[0] || !assign.children[1])
        return false;
    TypePtr dt = assign.children[0]->type;
    while (dt && dt->kind == TypeKind::Reference) dt = dt->pointee;
    // An array as a whole is only ever initialised by a store ([expr.assign]/2).
    if (!dt || (dt->kind != TypeKind::Struct && dt->kind != TypeKind::Array)) return false;
    if (is_assignment_store(assign)) return false;
    if (!has_producer(assign.children[1].get(), dt)) return false;
    // A placement store lends its storage after evaluating the place
    // (`KPlaceInit`); any other constructing store only when the place
    // is pure (`KAssignLend`).
    return is_placement_store(assign) || pure_place(*assign.children[0]);
}

}  // namespace ir::result_lend
