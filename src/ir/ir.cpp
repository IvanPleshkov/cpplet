#include "ir/ir.h"

#include "parser/ast.h"   // `Module::synth_ast_nodes` destroys `::Node`s

#include <cstdio>
#include <cstdlib>
#include <utility>

// Phase 0: TypeArena methods are stubs that return canonical pointers
// via simple linear-search dedup. Phase 1 swaps in hash-map dedup once
// we have lowering pushing real volume through.

namespace ir {

namespace {

Type* fresh_type(std::vector<std::unique_ptr<Type>>& owned, TypeKind k) {
    auto t = std::make_unique<Type>();
    t->kind = k;
    Type* raw = t.get();
    owned.push_back(std::move(t));
    return raw;
}

}  // namespace

TypePtr TypeArena::void_t() {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Void) return t.get();
    }
    return fresh_type(owned_, TypeKind::Void);
}

TypePtr TypeArena::bool_t() {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Bool) return t.get();
    }
    return fresh_type(owned_, TypeKind::Bool);
}

TypePtr TypeArena::int_t(std::uint8_t bits, bool sgn) {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Int
            && t->int_.bits == bits
            && t->int_.sgn == sgn) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Int);
    t->int_.bits = bits;
    t->int_.sgn = sgn;
    return t;
}

TypePtr TypeArena::float_t(std::uint8_t bits) {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Float && t->float_.bits == bits) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Float);
    t->float_.bits = bits;
    return t;
}

TypePtr TypeArena::pointer_to(TypePtr pointee) {
    // Counted per REQUEST, not per fresh type: the arena interns, so
    // one `(Pointer ?)` serves every later caller and a per-mint count
    // would read 1 for a TU with hundreds of half-typed operands.
    // #1283 C2 (d) — an ARMED assertion. `lower_type`'s `PointerType`
    // arm returns an honest null for a pointee that did not lower
    // (C2 (c)), so nothing left in the compiler has a reason to ask
    // for `(Pointer ?)`; a request for one is an internal invariant
    // violation, not a user error, and silently interning the half-type
    // is what let a whole family of consumers read "unknown" as "not a
    // class" for months. The counter stays so the C2a census row
    // (`[untyped] arena half-types minted`) keeps printing — it now
    // reads 0 by construction.
    if (!pointee) {
        ++half_pointer_minted;
        std::fprintf(stderr, "TypeArena::pointer_to: null pointee — C2 "
                             "(#1283) forbids the `(Pointer ?)` half-type; "
                             "the caller must propagate the null\n");
        std::abort();
    }
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Pointer && t->pointee == pointee) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Pointer);
    t->pointee = pointee;
    return t;
}

TypePtr TypeArena::reference_to(TypePtr pointee, RefKind rk) {
    // [dcl.ref]/6 reference collapsing. Substitution can hand us
    // `T&&` with `T = U&`; the result must be `U&`, and only
    // rvalue-onto-rvalue stays an rvalue reference. Doing it here
    // rather than at each caller keeps the arena's "one canonical
    // pointer per type" contract true — an uncollapsed `Reference(
    // Reference(U))` would be a second, unequal spelling of `U&`.
    if (pointee && pointee->kind == TypeKind::Reference) {
        if (!pointee->ref_is_rvalue || rk == RefKind::LValue) {
            rk = RefKind::LValue;
        }
        pointee = pointee->pointee;
    }
    const bool want_rvalue = rk == RefKind::RValue;
    // #1283 C2 (d) — armed, for the same reason as `pointer_to` above.
    if (!pointee) {
        ++half_reference_minted;             // per request (see pointer_to)
        std::fprintf(stderr, "TypeArena::reference_to: null pointee — C2 "
                             "(#1283) forbids the `(Reference ?)` half-type; "
                             "the declaration must refuse instead\n");
        std::abort();
    }
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Reference && t->pointee == pointee
            && t->ref_is_rvalue == want_rvalue) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Reference);
    t->pointee = pointee;
    t->ref_is_rvalue = want_rvalue;
    return t;
}

TypePtr TypeArena::array_of(TypePtr elem, std::uint32_t size) {
    if (!elem) ++half_array_minted;          // per request (see pointer_to)
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Array
            && t->array.elem == elem
            && t->array.size == size) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Array);
    t->array.elem = elem;
    t->array.size = size;
    return t;
}

TypePtr TypeArena::struct_of(Class* cls) {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Struct && t->class_def == cls) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Struct);
    t->class_def = cls;
    return t;
}

// Out of line so `Module::synth_ast_nodes` can hold `::Node`s that are
// only forward-declared in ir.h (see the field's comment: they must
// outlive the Lowerer, because `Function::ast_back` points into them).
Module::~Module() = default;

TypePtr TypeArena::function_of(TypePtr ret, std::vector<TypePtr> params) {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Function
            && t->return_type == ret
            && t->param_types == params) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Function);
    t->return_type = ret;
    t->param_types = std::move(params);
    return t;
}

}  // namespace ir
