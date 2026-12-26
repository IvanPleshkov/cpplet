#include "ir/object_init.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

#include "ir/result_lend.h"

namespace ir {

namespace {

const Class* class_of(TypePtr t) {
    return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
}
TypePtr element_of(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    return t;
}
bool own_field(const Class* c, std::size_t i) {
    return i < c->field_origin.size() && c->field_origin[i] == c;
}
bool has_initialiser(const Class* c, std::size_t i) {
    return i < c->field_init_ir.size() && c->field_init_ir[i];
}

}  // namespace

NsdmiMode declared_storage_mode(const IrNode& n) {
    if (n.bare_storage) return NsdmiMode::None;
    return n.ctor_init_storage ? NsdmiMode::CtorOwned : NsdmiMode::Eager;
}

MemberDefault member_default(const Class* c, std::size_t i, NsdmiMode mode) {
    MemberDefault d;
    d.mode = mode;
    if (mode == NsdmiMode::None) return d;
    const Field& f = c->fields[i];
    const bool own = own_field(c, i), init = has_initialiser(c, i);
    // A coroutine frame's member: the store that builds it initialises it all.
    if (own && f.constructed_by_owner) return d;
    if (own && mode == NsdmiMode::CtorOwned) {
        // #704 — the constructor re-evaluates it in place; #787 — its
        // `NsdmiInit` applies it.
        if (i < c->field_init_sibling.size() && c->field_init_sibling[i]) return d;
        if (c->nsdmi_ctor_owned && init) return d;
    }
    if (own && init) {
        d.kind = MemberDefault::Initialiser;
        return d;
    }
    // One with no IR is an EMPTY one (`T w{};`): value-initialisation, i.e.
    // zero for a member with no constructor to run.
    if (own && i < c->field_init_empty.size() && c->field_init_empty[i] && f.bit_width < 0) {
        d.kind = MemberDefault::Zero;
        return d;
    }
    // A union member without an initialiser of its own: its storage is the
    // union's, which no other initialiser reaches.
    if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0) return d;
    d.kind = MemberDefault::Type;
    if (!own) {
        d.as_base = true;
        return d;
    }
    const Class* mc = class_of(element_of(f.type));
    if (mc && mc->needs_initializer) {
        d.mode = NsdmiMode::CtorOwned;
        return d;
    }
    if (mode != NsdmiMode::CtorOwned) return d;
    // The enclosing constructor default-initialises a member only by calling
    // the member class's default constructor: one that was never
    // materialised applies nothing, and the member is built here, as are the
    // elements of an array whose constructor calls were not emitted.
    if (f.type && (f.type->kind == TypeKind::Array || mc)
        && (!member_ctor_owns_nsdmi(mc)
            || (f.type->kind == TypeKind::Array && !c->array_field_owned_by_ctor(i))))
        d.mode = NsdmiMode::Eager;
    return d;
}

std::vector<AggregatePart> aggregate_parts(const IrNode& n) {
    const Class* c = n.class_ref;
    std::vector<AggregatePart> out;
    // The child each slot takes (-1: none), through the one mapping of
    // children to slots (#2431): a union is one element, the bases come
    // first when the list covers them, and a null child keeps its position.
    std::vector<int> child_of(c->fields.size(), -1);
    const std::vector<int> slots = result_lend::aggregate_child_slots(n);
    for (std::size_t k = 0; k < slots.size(); ++k)
        if (slots[k] >= 0 && static_cast<std::size_t>(slots[k]) < child_of.size())
            child_of[static_cast<std::size_t>(slots[k])] = static_cast<int>(k);
    const auto in_group = [&](std::size_t j, std::size_t rep) {
        return j < c->field_union_rep.size() && c->field_union_rep[j] == static_cast<int>(rep);
    };
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        const bool own = own_field(c, i);
        // A member that shares a union's storage without owning its
        // representative slot takes no element (#675).
        if (own && c->is_element_gap(i)) continue;
        AggregatePart p;
        p.field = i;
        if (child_of[i] >= 0) {
            p.kind = AggregatePart::Child;
            p.child = static_cast<std::size_t>(child_of[i]);
            // The member of a union group a designator names; with none, the
            // group's first ([dcl.init.aggr]/16).
            const IrNode* e = result_lend::construct_arg(n, p.child);
            if (own && e && e->union_member >= 0) {
                p.field = static_cast<std::size_t>(e->union_member);
                if (!in_group(p.field, i) || !in_group(i, i))
                    throw std::runtime_error(
                        "internal: an aggregate element records union member "
                        + std::to_string(p.field) + ", which is not in the group of its slot (#2431)");
            }
        } else if (!own) {
            p.kind = AggregatePart::BaseValueInit;
        } else if (has_initialiser(c, i)) {
            p.kind = AggregatePart::Initialiser;
        } else if (in_group(i, i)) {
            // The initialiser of ANY member of a union initialises it, and
            // makes that member the active one ([class.union]/8: at most one).
            for (std::size_t j = i + 1; j < c->fields.size(); ++j)
                if (in_group(j, i) && has_initialiser(c, j)) {
                    p.kind = AggregatePart::Initialiser;
                    p.field = j;
                    break;
                }
        }
        out.push_back(p);
    }
    return out;
}

bool runs_member_initialisers(TypePtr t) {
    t = element_of(t);
    const Class* c = class_of(t);
    return c && runs_member_initialisers(c);
}

bool runs_member_initialisers(const Class* c) {
    if (c->member_initialisers_memo >= 0) return c->member_initialisers_memo == 1;
    c->member_initialisers_memo = 0;   // a class does not contain itself
    bool any = false;
    for (std::size_t i = 0; !any && i < c->fields.size(); ++i)
        any = has_initialiser(c, i) || runs_member_initialisers(c->fields[i].type);
    c->member_initialisers_memo = any ? 1 : 0;
    return any;
}

const IrNode* new_array_element_ctor(const IrNode& array_new) {
    return array_new.kind == IrKind::New && array_new.var_ref ? array_new.children.back().get() : nullptr;
}

Variable* cleanup_target(const IrNode* n) {
    while (n && n->kind != IrKind::VarRef && !n->children.empty()) n = n->children[0].get();
    return n && n->kind == IrKind::VarRef ? n->var_ref : nullptr;
}

BlockOrder block_order(const IrNode& block) {
    BlockOrder bo;
    std::unordered_set<const Variable*> targets;
    for (const auto& c : block.cleanup)
        if (const Variable* v = c ? cleanup_target(c.get()) : nullptr) targets.insert(v);
    // A pre-order walk is source order, and a `Label` comes before the
    // statement it labels (its child).
    std::uint32_t pos = 0;
    std::vector<const IrNode*> todo{&block};
    while (!todo.empty()) {
        const IrNode* n = todo.back();
        todo.pop_back();
        ++pos;
        if (n->kind == IrKind::Label) bo.labels.emplace(n->label_name, pos);
        if (n->var_ref && targets.count(n->var_ref)
            && (n->kind == IrKind::VarDecl || n->kind == IrKind::Materialize || n->kind == IrKind::Construct))
            bo.decls.emplace(n->var_ref, pos);   // the first one wins
        for (auto ch = n->children.rbegin(); ch != n->children.rend(); ++ch)
            if (*ch) todo.push_back(ch->get());
    }
    return bo;
}

bool evaluates_right_first(const IrNode& n) {
    return n.children.size() == 2
        && (n.right_operand_first
            || (n.kind == IrKind::Assign && n.trivial_bitwise != 3));   // (3: a placement `new`)
}

std::unordered_map<const Variable*, MadeAt> objects_made_in(const IrNode& n) {
    std::unordered_map<const Variable*, MadeAt> made;
    std::unordered_map<const Variable*, std::uint32_t> whole;
    std::uint32_t rank = 0;
    // (a node before its children and these from the last to the first: the
    // reverse of the order in which they are evaluated)
    std::vector<const IrNode*> todo{&n};
    while (!todo.empty()) {
        const IrNode* at = todo.back();
        todo.pop_back();
        if (at->ctor_progress_whole && at->ctor_progress_var) whole.emplace(at->ctor_progress_var, rank++);
        if (at->var_ref && (at->kind == IrKind::VarDecl || at->kind == IrKind::Materialize || at->kind == IrKind::Construct)
            && made.emplace(at->var_ref, MadeAt{rank, rank}).second) ++rank;
        const std::size_t first = todo.size();
        for (const auto& c : at->children)
            if (c) todo.push_back(c.get());
        if (evaluates_right_first(*at))
            std::reverse(todo.begin() + static_cast<std::ptrdiff_t>(first), todo.end());
    }
    for (const auto& [v, r] : whole)
        if (const auto it = made.find(v); it != made.end()) it->second.whole = r;
    return made;
}

std::unordered_map<const Variable*, std::uint32_t> reverse_order_of_completion(IrNode* const* first,
                                                                               IrNode* const* last) {
    std::unordered_map<const Variable*, std::uint32_t> built;
    std::unordered_map<const Variable*, std::uint32_t> named;
    std::uint32_t rank = 0;
    std::vector<const IrNode*> todo(first, last);
    while (!todo.empty()) {
        const IrNode* at = todo.back();
        todo.pop_back();
        if (!at) continue;
        const Variable* object = nullptr;
        if (at->kind == IrKind::Materialize || at->kind == IrKind::Construct
            || (at->kind == IrKind::VarDecl && !at->children.empty() && at->children[0])) {
            object = at->var_ref;
        } else if (at->kind == IrKind::VarRef) {
            named.emplace(at->var_ref, rank++);
        } else if (at->kind == IrKind::Call && at->callee && at->callee->is_constructor
                   && !at->children.empty() && at->children[0]) {
            const IrNode& self = *at->children[0];   // `v.T(args)`
            if (self.kind == IrKind::UnaryOp && self.un_op == UnOp::AddrOf && !self.children.empty()
                && self.children[0] && self.children[0]->kind == IrKind::VarRef)
                object = self.children[0]->var_ref;
        }
        if (object) built.emplace(object, rank++);
        const std::size_t children = todo.size();
        for (const auto& c : at->children) todo.push_back(c.get());
        if (evaluates_right_first(*at))
            std::reverse(todo.begin() + static_cast<std::ptrdiff_t>(children), todo.end());
    }
    for (const auto& [v, r] : named) built.emplace(v, r);
    return built;
}

bool marks_whole_array(const Variable& array, int index) {
    int elements = 1;
    for (TypePtr t = array.type; t && t->kind == TypeKind::Array; t = t->array.elem)
        elements *= static_cast<int>(t->array.size);
    return index >= elements;
}

bool class_trivially_destructible(const Class* c) {
    if (!c) return true;
    for (const Function* m : c->methods) {
        if (!m || !m->is_destructor || m->owning_class != c) continue;
        if (m->is_virtual || !m->is_compiler_defined) return false;
    }
    for (const Field& f : c->fields) {
        const Class* fc = class_of(element_of(f.type));
        if (fc && fc != c && !class_trivially_destructible(fc)) return false;
    }
    return true;
}

}  // namespace ir
