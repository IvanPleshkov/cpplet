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
    if (auto it = pointer_index_.find(pointee); it != pointer_index_.end()) {
        return it->second;
    }
    Type* t = fresh_type(owned_, TypeKind::Pointer);
    t->pointee = pointee;
    pointer_index_.emplace(pointee, t);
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
    auto& index = want_rvalue ? rref_index_ : lref_index_;
    if (auto it = index.find(pointee); it != index.end()) return it->second;
    Type* t = fresh_type(owned_, TypeKind::Reference);
    t->pointee = pointee;
    t->ref_is_rvalue = want_rvalue;
    index.emplace(pointee, t);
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
    if (auto it = struct_index_.find(cls); it != struct_index_.end()) {
        return it->second;
    }
    Type* t = fresh_type(owned_, TypeKind::Struct);
    t->class_def = cls;
    struct_index_.emplace(cls, t);
    return t;
}

// Out of line so `Module::synth_ast_nodes` can hold `::Node`s that are
// only forward-declared in ir.h (see the field's comment: they must
// outlive the Lowerer, because `Function::ast_back` points into them).
Module::~Module() = default;

TypePtr TypeArena::function_of(TypePtr ret, std::vector<TypePtr> params,
                               std::uint8_t fn_quals) {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Function
            && t->return_type == ret
            && t->param_types == params
            && t->fn_quals == fn_quals) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Function);
    t->return_type = ret;
    t->param_types = std::move(params);
    t->fn_quals = fn_quals;
    return t;
}

// #1983 — THE function type of `fn` as its address names it: return
// type, every parameter (a member's implicit `this` included), and for
// a non-static member its cv- / ref-qualifier. Every FuncAddr site and
// the [over.over] comparison build it here, so the target type a
// member-pointer declarator spells and the candidate's type agree.
TypePtr function_type_of(TypeArena& a, const Function& fn) {
    std::vector<TypePtr> params;
    params.reserve(fn.params.size());
    for (const auto& pv : fn.params) {
        if (pv) params.push_back(pv->type);
    }
    std::uint8_t quals = 0;
    if (fn.owning_class && !fn.is_static) {
        if (fn.is_const_method) quals |= kFnQualConst;
        if (fn.ref_qualifier == Function::RefQualifier::Lvalue)
            quals |= kFnQualLRef;
        else if (fn.ref_qualifier == Function::RefQualifier::Rvalue)
            quals |= kFnQualRRef;
    }
    return a.function_of(fn.return_type, std::move(params), quals);
}

}  // namespace ir
