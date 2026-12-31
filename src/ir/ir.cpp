#include "ir/ir.h"

#include "parser/ast.h"   // `Module::synth_ast_nodes` destroys `::Node`s
#include "ir/softfloat.h"
#include "target/target.h"

#include <cstdlib>
#include <functional>
#include <iostream>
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
        if (t->kind == TypeKind::Bool && !t->enum_of) return t.get();
    }
    return fresh_type(owned_, TypeKind::Bool);
}

namespace {

// The ONE interning of an integer type: a kind plus its two source
// decorations (ir.h `IntPayload`).
TypePtr intern_int(std::vector<std::unique_ptr<Type>>& owned,
                   ::target::IntKind k, std::uint8_t field_bits,
                   bool has_promo, ::target::IntKind promo,
                   const void* enum_tag = nullptr, bool std_byte = false) {
    for (const auto& t : owned) {
        if (t->kind == TypeKind::Int && t->int_.kind == k
            && t->int_.field_bits == field_bits
            && t->int_.has_enum_promotion == has_promo
            && (!has_promo || t->int_.enum_promotion == promo)
            && !t->member_of && t->enum_of == enum_tag) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned, TypeKind::Int);
    t->int_.kind = k;
    t->int_.field_bits = field_bits;
    t->int_.has_enum_promotion = has_promo;
    t->int_.enum_promotion = has_promo ? promo : k;
    t->enum_of = enum_tag;
    t->enum_is_std_byte = enum_tag && std_byte;
    return t;
}

}  // namespace

TypePtr TypeArena::int_t(::target::IntKind k) {
    if (k == ::target::IntKind::Bool) return bool_t();
    return intern_int(owned_, k, 0, false, k);
}

TypePtr TypeArena::bit_field_t(::target::IntKind k, std::uint8_t bits) {
    if (k == ::target::IntKind::Bool || bits == 0) return int_t(k);
    return intern_int(owned_, k, bits, false, k);
}

TypePtr TypeArena::enum_bit_field_t(::target::IntKind k, std::uint8_t bits,
                                    ::target::IntKind promoted, const void* tag) {
    if (k == ::target::IntKind::Bool) return int_t(k);
    return intern_int(owned_, k, bits, true, promoted, tag);
}

TypePtr TypeArena::unfixed_enum_t(::target::IntKind storage,
                                  ::target::IntKind promoted) {
    if (storage == promoted) return int_t(storage);
    return intern_int(owned_, storage, 0, true, promoted);
}

TypePtr TypeArena::enum_t(::target::IntKind storage, bool has_promo,
                          ::target::IntKind promoted, const void* tag,
                          bool std_byte) {
    if (!tag) {
        return has_promo ? unfixed_enum_t(storage, promoted) : int_t(storage);
    }
    // An enumeration over `bool`: a `Bool` record of its own per tag
    // (the `Bool` kind has no payload, so the tag is its only datum).
    if (storage == ::target::IntKind::Bool) {
        for (const auto& t : owned_) {
            if (t->kind == TypeKind::Bool && t->enum_of == tag) return t.get();
        }
        Type* t = fresh_type(owned_, TypeKind::Bool);
        t->enum_of = tag;
        return t;
    }
    if (has_promo && promoted == storage) has_promo = false;
    // Whether it is std::byte is a fact of the tag (every request asks
    // `Lowerer::enum_ir_type`), so the first request's flag is the record's.
    return intern_int(owned_, storage, 0, has_promo,
                      has_promo ? promoted : storage, tag, std_byte);
}

TypePtr TypeArena::float_t(::target::FloatKind k) {
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Float && t->float_.kind == k) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Float);
    t->float_.kind = k;
    return t;
}

unsigned int_value_bits(const ::target::TargetInfo& ti, TypePtr t) {
    if (!t) return 0;
    if (t->kind == TypeKind::Bool) return 1;
    if (t->kind != TypeKind::Int) return 0;
    if (t->int_.field_bits) return t->int_.field_bits;
    return ti.int_rep(t->int_.kind).width_bits;
}

bool int_value_signed(const ::target::TargetInfo& ti, TypePtr t) {
    return t && t->kind == TypeKind::Int && ti.is_signed(t->int_.kind);
}

bool same_int_rep(const ::target::TargetInfo& ti, TypePtr a, TypePtr b) {
    return int_value_bits(ti, a) == int_value_bits(ti, b)
           && int_value_signed(ti, a) == int_value_signed(ti, b);
}

::target::FloatFormat float_format_of(const ::target::TargetInfo& ti,
                                      TypePtr t) {
    return ti.float_format(t->float_.kind);
}

bool is_single_precision(const ::target::TargetInfo& ti, TypePtr t) {
    return t && t->kind == TypeKind::Float
           && ti.float_format(t->float_.kind)
                  == ::target::FloatFormat::IEEESingle;
}

bool same_int_kind_identity(TypePtr a, TypePtr b) {
    if (a == b) return true;
    if (!a || !b || a->kind != TypeKind::Int || b->kind != TypeKind::Int)
        return false;
    if (a->int_.kind != b->int_.kind) return false;
    if (a->int_.has_enum_promotion != b->int_.has_enum_promotion)
        return false;
    return !a->int_.has_enum_promotion
           || a->int_.enum_promotion == b->int_.enum_promotion;
}

const char* scalar_kind_spelling(TypePtr t) {
    if (!t) return nullptr;
    if (t->kind == TypeKind::Bool) return "bool";
    if (t->kind == TypeKind::Int) return ::target::spelling(t->int_.kind);
    if (t->kind == TypeKind::Float)
        return ::target::float_spelling(t->float_.kind);
    return nullptr;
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
        std::cerr << "TypeArena::pointer_to: null pointee — C2 "
                     "(#1283) forbids the `(Pointer ?)` half-type; "
                     "the caller must propagate the null\n";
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
        std::cerr << "TypeArena::reference_to: null pointee — C2 "
                     "(#1283) forbids the `(Reference ?)` half-type; "
                     "the declaration must refuse instead\n";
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

TypePtr TypeArena::member_function_pointer_to(TypePtr fn, const Class* cls) {
    if (!fn || !cls) {
        std::cerr << "TypeArena::member_function_pointer_to: null function "
                     "type or class\n";
        std::abort();
    }
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Pointer && t->pointee == fn
            && t->member_of == cls) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Pointer);
    t->pointee = fn;
    t->member_of = cls;
    return t;
}

TypePtr TypeArena::data_member_pointer_t(::target::IntKind carrier,
                                         const Class* cls, TypePtr member) {
    if (!cls || !member) {
        std::cerr << "TypeArena::data_member_pointer_t: null class or "
                     "member type\n";
        std::abort();
    }
    for (const auto& t : owned_) {
        if (t->kind == TypeKind::Int && t->int_.kind == carrier
            && t->member_of == cls && t->member_type == member) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned_, TypeKind::Int);
    t->int_.kind = carrier;
    t->int_.field_bits = 0;
    t->int_.has_enum_promotion = false;
    t->int_.enum_promotion = carrier;
    t->member_of = cls;
    t->member_type = member;
    return t;
}

TypePtr TypeArena::exception_nullptr_t() {
    // Not interned through `pointer_index_`: `pointer_to(void_t())` must
    // keep answering the carrier, and this record must never be it.
    for (const auto& t : owned_) {
        if (t->is_nullptr_t) return t.get();
    }
    TypePtr v = void_t();
    Type* t = fresh_type(owned_, TypeKind::Pointer);
    t->pointee = v;
    t->is_nullptr_t = true;
    return t;
}

TypePtr TypeArena::exception_cv_pointer(TypePtr carrier, std::uint32_t cv) {
    if (!carrier || cv == 0) return carrier;
    if (carrier->exc_cv_of) carrier = carrier->exc_cv_of;
    // Rare (a thrown or caught pointer to cv-qualified), so a linear
    // search over the arena keeps `pointer_to` and its index untouched.
    for (const auto& t : owned_) {
        if (t->exc_cv_of == carrier && t->exc_cv == cv) return t.get();
    }
    Type* t = fresh_type(owned_, TypeKind::Pointer);
    t->pointee = carrier->pointee;
    t->member_of = carrier->member_of;
    t->member_type = carrier->member_type;
    t->exc_cv_of = carrier;
    t->exc_cv = cv;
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

const std::vector<Function*>& FunctionsByName::find(const std::vector<std::unique_ptr<Function>>& all,
                                                    const Class* of, std::string_view name) {
    if (read_ > all.size() || (read_ != 0 && all[read_ - 1].get() != last_)) {
        lists_.clear();
        read_ = 0;
    }
    for (; read_ < all.size(); ++read_) {
        last_ = all[read_].get();
        if (last_) lists_[{last_->owning_class, last_->name}].push_back(all[read_].get());
    }
    static const std::vector<Function*> none;   // no function has the name
    auto it = lists_.find({of, name});
    return it == lists_.end() ? none : it->second;
}

void FunctionsByName::drop_last(const std::vector<std::unique_ptr<Function>>& all) {
    if (read_ != all.size() || !last_) return;   // not read yet, or read anew
    lists_[{last_->owning_class, last_->name}].pop_back();
    --read_;
    last_ = read_ == 0 ? nullptr : all[read_ - 1].get();
}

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
bool function_pointer_type_compatible(TypePtr from, TypePtr to) {
    if (!from || !to || from->kind != TypeKind::Function
        || to->kind != TypeKind::Function) return false;
    if (from->return_type != to->return_type || from->param_types != to->param_types) {
        return false;
    }
    return from->fn_quals == to->fn_quals
        || ((from->fn_quals & kFnQualNoexcept)
            && (from->fn_quals & ~kFnQualNoexcept) == to->fn_quals);
}

bool function_pointers_ordered(TypePtr a, TypePtr b) {
    return a == b
        || (a->return_type == b->return_type && a->param_types == b->param_types
            && (a->fn_quals & ~kFnQualNoexcept) == (b->fn_quals & ~kFnQualNoexcept));
}

TypePtr function_type_of(TypeArena& a, const Function& fn) {
    std::vector<TypePtr> params;
    params.reserve(fn.params.size());
    for (const auto& pv : fn.params) {
        if (pv) params.push_back(pv->type);
    }
    std::uint8_t quals = fn.is_noexcept ? kFnQualNoexcept : 0;
    if (fn.owning_class && !fn.is_static) {
        if (fn.is_const_method) quals |= kFnQualConst;
        if (fn.ref_qualifier == Function::RefQualifier::Lvalue)
            quals |= kFnQualLRef;
        else if (fn.ref_qualifier == Function::RefQualifier::Rvalue)
            quals |= kFnQualRRef;
    }
    return a.function_of(fn.return_type, std::move(params), quals);
}

// #2300 T7e — the payload's misuses: loud, never undefined behaviour.
void Payload::destroy_image() {
    std::launder(reinterpret_cast<ImageBox*>(raw_))->~ImageBox();
}

void bad_payload_access(std::size_t held, unsigned wanted) {
    throw std::runtime_error("internal: a register value holding payload alternative "
                             + std::to_string(held) + " read as alternative "
                             + std::to_string(wanted) + " (report the program)");
}
void Value::TypeField::misaligned_type() {
    throw std::runtime_error("internal: an IR type record that is not 32-byte "
                             "aligned (`Type` is `alignas(32)`: report the build)");
}

bool value_truth(const Value& v) {
    if (auto* b = ir::get_if<bool>(&v.payload))         return *b;
    if (auto* i = ir::get_if<Wide>(&v.payload))         return !i->is_zero();
    if (auto* d = ir::get_if<double>(&v.payload))       return *d != 0.0;
    if (auto* f = ir::get_if<float>(&v.payload))        return *f != 0.0f;
    SoftFloat sx;
    if (payload_soft(v.payload, sx))                    return !soft_is_zero(sx);
    if (auto* fp = ir::get_if<Function*>(&v.payload))   return *fp != nullptr;
    // #2300 T7e — a byte address is null at address 0 only.
    if (auto* g = ir::get_if<GuestAddr>(&v.payload))    return !g->is_null();
    // #2300 T7c-2a — a null member pointer is false.
    if (auto* m = ir::get_if<MemberPtr>(&v.payload))    return !m->is_null();
    return false;
}

AllocFnForm alloc_fn_form(const Function& fn) {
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
        else if (p && p->type && p->type->kind == TypeKind::Int) f.size = true;
        else f.other = true;
    }
    return f;
}

// A (de)allocation function the program DEFINES: its body, or a definition
// the lowering has not reached yet — one out of line below its first use
// (`has_pending_definition`) or a namespace-scope definition (`FuncDef`).
static bool alloc_fn_defined(const Function& f) {
    return f.body || f.has_pending_definition
        || (f.ast_back && f.ast_back->kind == NodeKind::FuncDef);
}

void class_alloc_overloads(const Class* cls, std::string_view want,
                           std::vector<const Function*>& out) {
    cls = allocation_scope(cls);
    if (!cls) return;
    for (const Function* m : cls->methods)
        if (m && m->name == want && m->owning_class == cls && !m->is_template_instance)
            out.push_back(m);
    for (const Class* b : cls->bases) {
        if (!out.empty()) return;
        class_alloc_overloads(b, want, out);
    }
}

const Function* find_usual_class_dealloc_fn(const Class* cls, std::string_view want,
                                            bool* sized, bool extended_align,
                                            bool* aligned) {
    std::vector<const Function*> fs;
    class_alloc_overloads(cls, want, fs);
    // pick[a][z]: the first usual one with (a) an alignment, (z) a size.
    const Function* pick[2][2] = {{nullptr, nullptr}, {nullptr, nullptr}};
    for (const Function* f : fs) {
        if (!alloc_fn_defined(*f)) continue;
        if (f->params.size() == 1) {
            if (!pick[0][0]) pick[0][0] = f;
            continue;
        }
        const AllocFnForm form = alloc_fn_form(*f);
        if (form.nothrow || form.other) continue;
        if (f->params.size() != 1u + (form.size ? 1u : 0u) + (form.align ? 1u : 0u)) continue;
        const Function*& slot = pick[form.align ? 1 : 0][form.size ? 1 : 0];
        if (!slot) slot = f;
    }
    const bool any_aligned = pick[1][0] || pick[1][1];
    const bool any_plain = pick[0][0] || pick[0][1];
    // [expr.delete]/10.2: the preferred kind eliminates the other, when any
    // preferred one is found.
    const int a = extended_align ? (any_aligned ? 1 : 0) : (any_plain ? 0 : 1);
    // [dcl.fct.def.coroutine]/12: the state of a coroutine goes to the one
    // with a size, when there are both.
    const bool sized_first = allocation_scope(cls) != cls;
    const Function* r = pick[a][sized_first] ? pick[a][sized_first] : pick[a][!sized_first];
    if (sized) *sized = r && r == pick[a][1];
    if (aligned) *aligned = r && a == 1;
    return r;
}

const Function* find_usual_class_alloc_fn(const Class* cls, std::string_view want,
                                          bool extended_align, bool* aligned) {
    std::vector<const Function*> fs;
    class_alloc_overloads(cls, want, fs);
    const Function* plain = nullptr;
    const Function* with_align = nullptr;
    for (const Function* f : fs) {
        if (!alloc_fn_defined(*f)) continue;
        if (f->params.size() == 1) {
            if (!plain) plain = f;
            continue;
        }
        if (f->params.size() != 2) continue;
        const AllocFnForm form = alloc_fn_form(*f);
        if (form.align && !form.size && !form.nothrow && !form.other && !with_align)
            with_align = f;
    }
    if (extended_align && with_align) {
        if (aligned) *aligned = true;
        return with_align;
    }
    if (aligned) *aligned = false;
    return plain;
}

ReplacedAllocFns find_replaced_global_alloc_fns(const Module& m) {
    ReplacedAllocFns r;
    const auto take = [&](const Function* f, bool is_new, bool array) {
        if (f->params.empty()) return;
        // A DEFINITION of the program's: a body, or one still queued (a
        // definition below its first use).
        if (!alloc_fn_defined(*f)) return;
        const AllocFnForm form = alloc_fn_form(*f);
        if (form.nothrow || form.other) return;   // not a usual one
        const std::size_t want_params =
            1u + (form.size ? 1u : 0u) + (form.align ? 1u : 0u);
        if (f->params.size() != want_params) return;
        if (is_new) {
            if (form.size) return;   // `(std::size_t, std::size_t)`: not usual
            const Function*& slot = r.alloc[array][form.align];
            if (!slot) slot = f;
        } else {
            const Function*& slot = r.dealloc[array][form.align][form.size];
            if (!slot) slot = f;
        }
        r.any = true;
    };
    for (const Function* f : m.functions_named(nullptr, "operator new")) take(f, true, false);
    for (const Function* f : m.functions_named(nullptr, "operator new[]")) take(f, true, true);
    for (const Function* f : m.functions_named(nullptr, "operator delete")) take(f, false, false);
    for (const Function* f : m.functions_named(nullptr, "operator delete[]")) take(f, false, true);
    return r;
}

}  // namespace ir
