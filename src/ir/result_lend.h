#pragma once
// #2300 T7c-2c / T7d-2a — the static half of the result lend: which
// stores of a class object have a PRODUCER the executor builds AT the
// destination ([dcl.init]/17.6.1 — the result object of an elided
// prvalue, a by-value call, an aggregate's element producers), so the
// object is constructed in place and never relocated. One predicate,
// asked by the executor (cps_interp's `collect_lends` callers decide
// whether to lend) and by the T7d-2a construction census
// (`verify_dynamic_constructions`), so the census exempts exactly the
// stores the executor builds in place.

#include <cstddef>
#include <vector>

#include "ir/ir.h"

namespace ir::result_lend {

// A `Construct`'s non-null children, counted and indexed. Inline: the
// executor asks them on every call it builds.
inline std::size_t construct_arg_count(const IrNode& n) {
    std::size_t k = 0;
    for (auto& c : n.children) if (c) ++k;
    return k;
}
inline const IrNode* construct_arg(const IrNode& n, std::size_t k) {
    std::size_t seen = 0;
    for (auto& c : n.children) {
        if (!c) continue;
        if (seen == k) return c.get();
        ++seen;
    }
    return nullptr;
}

// The element slots an aggregate `Construct` fills from its children, in
// child order (bases then own members when it covers bases; a union is one
// element); -1 for a child no slot takes.
std::vector<int> aggregate_child_slots(const IrNode& n);

// Does the initializer `e` of an object of type `dt` have a producer the
// executor lends the destination to?
bool has_producer(const IrNode* e, TypePtr dt);

// #2300 T7d-4 review r1 B1 — does DEFAULT initialisation of an object of
// type `t` (a class, or an array of them: its own default member
// initializers, then — recursively — each member without one and each base
// subobject) evaluate a default member initializer that names `this`
// (`Class::field_init_this`)? Such an initializer reads or stores the
// address of the object under construction, so it runs on that object's
// BYTES, at its destination ([class.base.init]/9, [dcl.init.aggr]/5): an
// aggregate leaving such a member to its default is built in bytes
// (`assemble_construct`), and its initializer has a producer
// (`has_producer`), so it is lent its destination.
bool default_init_names_this(TypePtr t);
bool default_init_names_this(const Class* c);

// The ONE variable every `return` of `fn` hands back as its return object
// (`Return::var_ref`: an NRVO local, an elided prvalue's temporary, the
// slot a copy or move constructor built), of exactly the return type; null
// when the returns name different ones or some return names none. It IS the
// result object: a caller's destination is where it is built.
const Variable* return_slot(const Function& fn);

// Does this initialiser build its object IN the variable returned (null:
// no)? A constructor call or a `Materialize` on it, or an `ExprBlock` that
// declares it and yields it. Storing the yielded value over the object
// again would replace it by a copy: a class that points into its own
// storage must not be.
const Variable* in_place_init_var(const IrNode& init);

// A place expression with no side effect: evaluating it before the
// initializer is unobservable.
bool pure_place(const IrNode& n);

// #2070 — an `Assign` that ASSIGNS a live class object (`trivial_bitwise`
// 1 / 2 / 4 / 5), versus a CONSTRUCTING store (0, or 3 — a placement new).
// Inline: the executor asks it on every `Assign` it runs.
inline bool is_assignment_store(const IrNode& assign) {
    return assign.trivial_bitwise == 1 || assign.trivial_bitwise == 2
        || assign.trivial_bitwise == 4 || assign.trivial_bitwise == 5;
}
// #2097 — the store a class placement new builds its object with.
inline bool is_placement_store(const IrNode& assign) {
    return assign.trivial_bitwise == 3;
}

// The executor builds the destination of this constructing `Assign` in
// place: a placement store, or a constructing store with a pure place,
// whose initializer has a producer of the stored type.
bool assign_builds_in_place(const IrNode& assign);

}  // namespace ir::result_lend
