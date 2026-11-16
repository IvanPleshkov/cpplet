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
        if (t->kind == TypeKind::Bool) return t.get();
    }
    return fresh_type(owned_, TypeKind::Bool);
}

namespace {

// The ONE interning of an integer type: a kind plus its two source
// decorations (ir.h `IntPayload`).
TypePtr intern_int(std::vector<std::unique_ptr<Type>>& owned,
                   ::target::IntKind k, std::uint8_t field_bits,
                   bool has_promo, ::target::IntKind promo) {
    for (const auto& t : owned) {
        if (t->kind == TypeKind::Int && t->int_.kind == k
            && t->int_.field_bits == field_bits
            && t->int_.has_enum_promotion == has_promo
            && (!has_promo || t->int_.enum_promotion == promo)
            && !t->member_of) {
            return t.get();
        }
    }
    Type* t = fresh_type(owned, TypeKind::Int);
    t->int_.kind = k;
    t->int_.field_bits = field_bits;
    t->int_.has_enum_promotion = has_promo;
    t->int_.enum_promotion = has_promo ? promo : k;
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
                                    ::target::IntKind promoted) {
    if (k == ::target::IntKind::Bool) return int_t(k);
    return intern_int(owned_, k, bits, true, promoted);
}

TypePtr TypeArena::unfixed_enum_t(::target::IntKind storage,
                                  ::target::IntKind promoted) {
    if (storage == promoted) return int_t(storage);
    return intern_int(owned_, storage, 0, true, promoted);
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

// =============================================================================
// Issue #2048 — the interned pointer-metadata table (`PtrMeta`, ir.h).
// One process-wide table: `Value`s cross Machines, nested evaluations and
// the lowering's constant evaluator, so the id must mean the same record
// everywhere. Records are never freed (a `Value` holding an id outlives
// nothing the table could know about); id 0 is the all-null record.
// `CPPLET_DBG_PTR_META=1` prints the record count at exit — the growth
// measure of #2048.
// =============================================================================

namespace {

std::size_t ptr_meta_hash(const PtrMeta& m) {
    std::size_t h = std::hash<const void*>()(m.prov_base);
    h = h * 1000003u ^ std::hash<std::size_t>()(m.prov_count);
    h = h * 1000003u ^ std::hash<const void*>()(m.obj_root);
    h = h * 1000003u ^ std::hash<const void*>()(m.obj_cls);
    // Pointers are 16-byte aligned more often than not: fold the high
    // bits down so the low bits the probe masks with carry entropy.
    h ^= h >> 17;
    h *= 0x9e3779b97f4a7c15ull;
    h ^= h >> 29;
    return h;
}

bool ptr_meta_eq(const PtrMeta& a, const PtrMeta& b) {
    return a.prov_base == b.prov_base && a.prov_count == b.prov_count
        && a.obj_root == b.obj_root && a.obj_cls == b.obj_cls;
}

// The index is an open-addressing (linear probe) table of ids into
// `records`, 0 = empty slot (id 0, the all-null record, is never looked
// up). A record costs its 24 bytes plus <= 8 bytes of index at the <= 1/2
// load kept here — about a third of an `unordered_map` node per record,
// which matters because the table only grows.
struct PtrMetaTable {
    std::vector<PtrMeta> records;
    std::vector<std::uint32_t> slots;
    std::size_t mask = 0;
    // One-entry memo: the same triple is interned back to back far more
    // often than not (`&x` in a loop, every `ptr_val` of one block).
    PtrMeta last;
    std::uint32_t last_id = 0;
    PtrMetaTable() {
        records.push_back(PtrMeta{});
        slots.assign(1024, 0);
        mask = slots.size() - 1;
    }
    void grow() {
        std::vector<std::uint32_t> bigger(slots.size() * 2, 0);
        const std::size_t m = bigger.size() - 1;
        for (std::size_t i = 1; i < records.size(); ++i) {
            std::size_t at = ptr_meta_hash(records[i]) & m;
            while (bigger[at] != 0) at = (at + 1) & m;
            bigger[at] = static_cast<std::uint32_t>(i);
        }
        slots.swap(bigger);
        mask = m;
    }
};

void report_ptr_meta_table();

PtrMetaTable& ptr_meta_table() {
    static PtrMetaTable t;
    static const bool registered = [] {
        if (std::getenv("CPPLET_DBG_PTR_META"))
            std::atexit(report_ptr_meta_table);
        return true;
    }();
    (void)registered;
    return t;
}

void report_ptr_meta_table() {
    // By shape: a registered block's own pointer (`ptr_val` / `block_ptr`
    // stamp root == base), an anchor with no provenance (a stack slot, a
    // field, a `this`), and anything else (an interior pointer whose root
    // moved off its block's base, a dropped anchor with provenance kept).
    const PtrMetaTable& t = ptr_meta_table();
    std::size_t block = 0, anchor_only = 0, other = 0;
    for (std::size_t i = 1; i < t.records.size(); ++i) {
        const PtrMeta& m = t.records[i];
        if (m.prov_base && m.obj_root == m.prov_base) ++block;
        else if (!m.prov_base && m.obj_root) ++anchor_only;
        else ++other;
    }
    const std::size_t bytes = t.records.capacity() * sizeof(PtrMeta)
                            + t.slots.size() * sizeof(std::uint32_t);
    std::cerr << "[ptr-meta] " << t.records.size() << " records (block "
              << block << ", anchor-only " << anchor_only << ", other "
              << other << "), " << bytes << " bytes\n";
}

}  // namespace

std::uint32_t intern_ptr_meta(Value* prov_base, std::size_t prov_count,
                              Value* obj_root, const Class* obj_cls) {
    if (!obj_root) obj_cls = nullptr;
    if (!prov_base && prov_count == 0 && !obj_root) return 0;
    PtrMetaTable& t = ptr_meta_table();
    PtrMeta key;
    key.prov_base = prov_base;
    key.prov_count = prov_count;
    key.obj_root = obj_root;
    key.obj_cls = obj_cls;
    if (t.last_id != 0 && ptr_meta_eq(t.last, key)) return t.last_id;
    std::size_t at = ptr_meta_hash(key) & t.mask;
    std::uint32_t id = 0;
    while (t.slots[at] != 0) {
        if (ptr_meta_eq(t.records[t.slots[at]], key)) {
            id = t.slots[at];
            break;
        }
        at = (at + 1) & t.mask;
    }
    if (id == 0) {
        // 31 bits of id (bit 31 of `Value::meta_bits_` is the
        // indeterminate flag): 2^31 records is ~70 GB of table, so this
        // is a guard, never a limit a real run meets.
        if (t.records.size() >= 0x7fffffffu) {
            std::cerr << "cpplet: pointer-metadata table exhausted\n";
            std::abort();
        }
        id = static_cast<std::uint32_t>(t.records.size());
        t.records.push_back(key);
        t.slots[at] = id;
        if (t.records.size() * 2 > t.slots.size()) t.grow();
    }
    t.last = key;
    t.last_id = id;
    return id;
}

PtrMeta ptr_meta_at(std::uint32_t id) {
    return ptr_meta_table().records[id];
}

std::size_t ptr_meta_table_size() { return ptr_meta_table().records.size(); }

bool value_truth(const Value& v) {
    if (auto* b = std::get_if<bool>(&v.payload))         return *b;
    if (auto* i = std::get_if<Wide>(&v.payload))         return !i->is_zero();
    if (auto* d = std::get_if<double>(&v.payload))       return *d != 0.0;
    if (auto* f = std::get_if<float>(&v.payload))        return *f != 0.0f;
    if (auto* x = std::get_if<SoftFloat>(&v.payload))    return !soft_is_zero(*x);
    if (auto* p = std::get_if<Value*>(&v.payload))       return *p != nullptr;
    if (auto* fp = std::get_if<Function*>(&v.payload))   return *fp != nullptr;
    // #2300 T7a — a byte address (data or code) is never null: null is the
    // `Value*` one.
    if (std::holds_alternative<GuestAddr>(v.payload))    return true;
    // #2300 T7c-2a — a null member pointer is false.
    if (auto* m = std::get_if<MemberPtr>(&v.payload))    return !m->is_null();
    return false;
}

}  // namespace ir
