#include <algorithm>
#include <cstdint>
#include <functional>
#include <unordered_set>

#include "ir/lower_internal.h"
#include "semantics/ast_helpers.h"
#include "semantics/ast_layout.h"
#include "semantics/default_args.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/value_category.h"

// Type lowering — converts AST type-spec nodes into ir::Type
// instances. The bulk is `Lowerer::lower_type`, a single recursive
// walk that handles all type shapes the compiler supports
// (BuiltinType, ReferenceType, PointerType, QualifiedType, ArrayType,
// FunctionType, NameRef / QualifiedName / TemplateId resolving to a
// class, and `decltype` chains).
//
// Companion helpers:
//   - `canonicalize_template_id*` /
//     `spell_arg`: produce a stable canonical text spelling for a
//     TemplateId, used as the lookup key for class-instance lookups.
//   - `resolve_class_decl`: NameRef / QualifiedName → class
//     Declaration with the right preference rules (body-bearing
//     redecl over forward decl; class type wins over a same-name
//     ctor decl in class scope).
//   - `sizeof_of_type`: size in bytes of an IR Type — needed by
//     `sizeof(T)` constexpr folds.

namespace ir {

// #785 / #2300 T4 — THE layout of the IR is the target C++ ABI's
// (`CXXABI::layout`, src/target/itanium_cxx_abi.cpp — the ONE engine; the
// AST's `requires` / `__builtin_offsetof` folds ask it too). This file
// only DESCRIBES a class to it: `class_layout` builds the class's
// `target::RecordShape` from its IR types (its direct bases, its own
// members — a scalar by kind, a pointer, a member pointer, an array, a
// class by its own cached shape and layout) and maps the answer back onto
// the flattened `Class::fields` (the shared virtual-base slots first,
// then one slot per direct non-virtual base, then the members). Every
// scalar's size and alignment is the module target's (`TargetInfo`), a
// pointer to member's the ABI's (`member_pointer_rep`, #2291).
//
// Free functions rather than `Lowerer` members (they read nothing but
// the type) because the interpreter needs the very same numbers to
// answer member address arithmetic — `(char*)&s.c - (char*)&s` must
// agree with `sizeof(S)`, and it can only do that if both come from
// one layout rule (#645). `type_byte_size`, `type_byte_align` and
// `field_byte_offset` are the only questions; all three read
// `class_layout` for a class.
//
// An anonymous struct / union member is described as the member record
// it is ([class.union.anon]; `Class::anon_records`), so its members get
// their real offsets — the one-Value-per-member storage model still keeps
// an anonymous struct's members in slots of their own (#685). Refused —
// the class gets NO layout, never a guess: an unresolvable base (a null
// `Class::bases` entry), a member whose alignment cannot be stated, a GNU
// layout attribute the engine does not model.
namespace {

struct SizeAlign {
    std::int64_t size = -1;
    std::int64_t align = -1;
};

SizeAlign type_layout(const ::target::Target& tg, TypePtr t);

bool class_is_dynamic(const Class* cls) {
    return !cls->vtable.empty() || !cls->virtual_subobjects.empty()
        || cls->declared_dynamic;
}

// A `fields` entry that is a (virtual or non-virtual) BASE subobject
// slot rather than a data member: `flatten_class_fields` files a base
// slot with the base itself as its origin, and a class can never have
// a data member of its own type, so "struct-typed, origin is that
// struct, origin is not this class" names exactly the base slots.
const Class* base_slot_class(const Class* cls, std::size_t i) {
    const Field& f = cls->fields[i];
    if (!f.type || f.type->kind != TypeKind::Struct || !f.type->class_def)
        return nullptr;
    if (i >= cls->field_origin.size()) return nullptr;
    const Class* origin = cls->field_origin[i];
    if (origin != f.type->class_def || origin == cls) return nullptr;
    return origin;
}

const Class::Layout& class_layout(const ::target::Target& tg, const Class* cls);

// The engine's description of a member's IR type. False when the type
// has no layout (void, an incomplete or self-containing class).
bool type_shape_of(const ::target::Target& tg, TypePtr t,
                   ::target::TypeShape& out) {
    using K = ::target::TypeShape::Kind;
    out = ::target::TypeShape{};
    std::uint64_t count = 1;
    while (t && t->kind == TypeKind::Array) {
        count *= t->array.size;
        out.is_array = true;
        t = t->array.elem;
    }
    if (!t) return false;
    out.array_count = out.is_array ? count : 0;
    switch (t->kind) {
        case TypeKind::Void:
        case TypeKind::Array:
            return false;
        case TypeKind::Bool:
            out.kind = K::Int;
            out.int_kind = ::target::IntKind::Bool;
            return true;
        case TypeKind::Int:
            if (t->member_of) {
                out.kind = K::MemberPointer;
                out.member_kind = ::target::MemberKind::Data;
                return true;
            }
            out.kind = K::Int;
            out.int_kind = t->int_.kind;
            return true;
        case TypeKind::Float:
            out.kind = K::Float;
            out.float_kind = t->float_.kind;
            return true;
        case TypeKind::Pointer:
            if (t->member_of) {
                out.kind = K::MemberPointer;
                out.member_kind = ::target::MemberKind::Function;
                return true;
            }
            out.kind = K::Pointer;
            out.space = t->pointee && t->pointee->kind == TypeKind::Function
                            ? ::target::AddressSpace::Code
                            : ::target::AddressSpace::Data;
            return true;
        case TypeKind::Reference:
            // A reference member occupies a data pointer.
            out.kind = K::Pointer;
            out.space = ::target::AddressSpace::Data;
            return true;
        case TypeKind::Function:
            // A member of function type is ill-formed; the IR's
            // `sizeof` of a function type answers a code pointer (below).
            out.kind = K::Pointer;
            out.space = ::target::AddressSpace::Code;
            return true;
        case TypeKind::Struct: {
            if (!t->class_def) return false;
            const Class::Layout& l = class_layout(tg, t->class_def);
            if (!l.valid || !l.record.valid) return false;
            out.kind = K::Record;
            out.record = &l.shape;
            out.record_layout = &l.record;
            return true;
        }
    }
    return false;
}

bool field_shape_of(const ::target::Target& tg, const Field& f,
                    ::target::FieldShape& out) {
    out = ::target::FieldShape{};
    // A bit-field's allocation unit is its DECLARED type (`bit_unit`;
    // `type` is narrowed to the width, #625).
    TypePtr t = f.bit_width >= 0 && f.bit_unit ? f.bit_unit : f.type;
    if (!type_shape_of(tg, t, out.type)) return false;
    out.bit_width = f.bit_width;
    out.unnamed_bit_field = f.bit_unnamed;
    out.no_unique_address = f.no_unique_address;
    // -1: the member's alignment cannot be stated (lower_collect.cpp) —
    // no layout.
    if (f.align_req < 0) return false;
    out.align_req = static_cast<std::uint64_t>(f.align_req);
    out.packed = f.packed;
    if (f.bit_width >= 0 && f.align_req > 0) return false;   // GNU's `aligned` on a bit-field
    return true;
}

// Which part of the engine's answer a `fields` slot reads.
struct SlotMap {
    enum Kind { None, VBase, Base, Field, Group } kind = None;
    std::size_t index = 0;          // into shape.bases / shape.fields /
                                    // the group's fields
    int group = -1;                 // Group: the anonymous member record
    const Class* vbase = nullptr;   // VBase
};

const Class::Layout& class_layout(const ::target::Target& tg, const Class* cls) {
    Class::Layout& L = cls->layout;
    const bool dynamic = class_is_dynamic(cls);
    if (L.valid && L.nfields == cls->fields.size() && L.dynamic == dynamic
        && L.flattened == cls->flattened)
        return L;
    if (L.computing) {              // a class containing itself: no layout
        static const Class::Layout unknown{};
        return unknown;
    }
    L.computing = true;
    const std::size_t n = cls->fields.size();
    std::size_t nvb = cls->virtual_subobjects.size();
    if (nvb > n) nvb = n;
    const bool is_union = cls->ast_back
                          && cls->ast_back->keyword_id == KeywordId::Union;
    ::target::RecordShape shape;
    shape.is_union = is_union;
    shape.is_dynamic = dynamic;
    shape.packed = cls->ast_back && cls->ast_back->gnu_packed;
    shape.decl = cls->decl_facts;
    shape.align_req = cls->align_req > 0
                          ? static_cast<std::uint64_t>(cls->align_req) : 0;
    std::vector<std::unique_ptr<Class::AnonLayout>> groups;
    std::vector<SlotMap> slots(n);
    // -1: the class's alignment cannot be stated (an `alignas` that does
    // not evaluate, a layout attribute the engine does not model) — no
    // layout, never one that ignores it.
    // An UNFLATTENED class has no layout either (re-review N1): its empty
    // `fields` is not yet known, not "no members" — never lay it out as
    // an empty class.
    bool ok = cls->flattened && cls->align_req >= 0 && !cls->incomplete;
    // The direct bases, in declaration order. A null entry is a base that
    // did not resolve (flattening gave it no slot): the class has no
    // layout, never one without that base (review N5).
    std::vector<const Class*> nv_bases;
    std::vector<std::size_t> nv_index;      // their index in shape.bases
    for (std::size_t k = 0; ok && k < cls->bases.size(); ++k) {
        const Class* b = cls->bases[k];
        if (!b) { ok = false; break; }
        const Class::Layout& bl = class_layout(tg, b);
        if (!bl.valid || !bl.record.valid) { ok = false; break; }
        const bool virt = k < cls->base_is_virtual.size()
                          && cls->base_is_virtual[k];
        if (!virt) {
            nv_bases.push_back(b);
            nv_index.push_back(shape.bases.size());
        }
        shape.bases.push_back(::target::BaseShape{&bl.shape, &bl.record, virt});
    }
    std::size_t next_nv = 0;
    // The anonymous struct / union members (`Class::anon_records`), each
    // a member record of its own: `groups[g]` is described in place of its
    // first member, inside its parent record (`group_parent[g]`, -1: the
    // class) at field index `group_slot[g]`.
    std::vector<const Node*> group_anchor;
    std::vector<int> group_parent;
    std::vector<std::size_t> group_slot;
    std::function<int(const Node*)> group_for = [&](const Node* anchor) -> int {
        for (std::size_t g = 0; g < group_anchor.size(); ++g)
            if (group_anchor[g] == anchor) return static_cast<int>(g);
        const Class::AnonRecord* r = nullptr;
        for (const Class::AnonRecord& a : cls->anon_records)
            if (a.anchor == anchor) r = &a;
        if (!r) return -1;
        const int parent = r->parent ? group_for(r->parent) : -1;
        if (r->parent && parent < 0) return -1;
        ::target::RecordShape& into =
            parent < 0 ? shape : groups[static_cast<std::size_t>(parent)]->shape;
        group_slot.push_back(into.fields.size());
        into.fields.emplace_back();
        groups.push_back(std::make_unique<Class::AnonLayout>());
        groups.back()->shape.is_union = r->is_union;
        groups.back()->shape.packed = anchor->gnu_packed;
        group_anchor.push_back(anchor);
        group_parent.push_back(parent);
        return static_cast<int>(groups.size() - 1);
    };
    for (std::size_t i = 0; ok && i < n; ++i) {
        if (i < nvb) {
            slots[i].kind = SlotMap::VBase;
            slots[i].vbase = base_slot_class(cls, i);
            if (!slots[i].vbase) ok = false;
            continue;
        }
        if (const Class* b = base_slot_class(cls, i)) {
            // The next direct non-virtual base, in declaration order.
            if (next_nv >= nv_bases.size() || nv_bases[next_nv] != b) {
                ok = false;
                break;
            }
            slots[i].kind = SlotMap::Base;
            slots[i].index = nv_index[next_nv++];
            continue;
        }
        const Field& f = cls->fields[i];
        ::target::FieldShape fs;
        if (!field_shape_of(tg, f, fs)) { ok = false; break; }
        if (f.anon_anchor) {
            // [class.union.anon]: a member of an anonymous union (or
            // struct) is a member of the class, at its place in that
            // anonymous member record.
            const int g = group_for(f.anon_anchor);
            if (g < 0) { ok = false; break; }
            ::target::RecordShape& gs = groups[static_cast<std::size_t>(g)]->shape;
            slots[i].kind = SlotMap::Group;
            slots[i].group = g;
            slots[i].index = gs.fields.size();
            gs.fields.push_back(fs);
            continue;
        }
        slots[i].kind = SlotMap::Field;
        slots[i].index = shape.fields.size();
        shape.fields.push_back(fs);
    }
    if (ok && next_nv != nv_bases.size()) ok = false;
    // Lay out each anonymous member record, innermost first (a record is
    // created before the records nested in it), then hang it in its slot.
    // It is an ordinary member (never potentially-overlapping), so only its
    // size, alignment and empty subobjects are read: it is described as a
    // POD.
    for (std::size_t q = groups.size(); ok && q-- > 0;) {
        Class::AnonLayout& g = *groups[q];
        g.layout = tg.cxx_abi().layout(g.shape);
        if (!g.layout.valid) { ok = false; break; }
        ::target::RecordShape& into =
            group_parent[q] < 0
                ? shape
                : groups[static_cast<std::size_t>(group_parent[q])]->shape;
        ::target::FieldShape& fs = into.fields[group_slot[q]];
        fs.type.kind = ::target::TypeShape::Kind::Record;
        fs.type.record = &g.shape;
        fs.type.record_layout = &g.layout;
    }
    ::target::RecordLayout rec;
    if (ok) rec = tg.cxx_abi().layout(shape);
    std::vector<std::int64_t> off(n, -1);
    std::vector<std::int64_t> bits(n, 0);
    if (rec.valid) {
        for (std::size_t i = 0; i < n; ++i) {
            const SlotMap& m = slots[i];
            switch (m.kind) {
                case SlotMap::None:
                    break;
                case SlotMap::VBase: {
                    const Class::Layout& vl = class_layout(tg, m.vbase);
                    for (const ::target::VirtualBaseOffset& v : rec.vbases)
                        if (v.record == &vl.shape) off[i] = v.offset;
                    break;
                }
                case SlotMap::Base:
                    off[i] = rec.base_offsets[m.index];
                    break;
                case SlotMap::Field:
                    off[i] = rec.field_offsets[m.index];
                    bits[i] = rec.field_bit_offsets[m.index] - 8 * off[i];
                    break;
                case SlotMap::Group: {
                    // Its offset in its record, plus that record's offset
                    // in ITS parent, up to the class.
                    int g = m.group;
                    std::int64_t at =
                        groups[static_cast<std::size_t>(g)]->layout
                            .field_offsets[m.index];
                    bits[i] = groups[static_cast<std::size_t>(g)]->layout
                                  .field_bit_offsets[m.index] - 8 * at;
                    while (g >= 0) {
                        const std::size_t gs = static_cast<std::size_t>(g);
                        const int p = group_parent[gs];
                        at += p < 0 ? rec.field_offsets[group_slot[gs]]
                                    : groups[static_cast<std::size_t>(p)]
                                          ->layout.field_offsets[group_slot[gs]];
                        g = p;
                    }
                    off[i] = at;
                    break;
                }
            }
        }
    }
    L.shape = std::move(shape);
    L.groups = std::move(groups);
    L.record = std::move(rec);
    L.offsets = std::move(off);
    L.bit_shifts = std::move(bits);
    L.nfields = n;
    L.dynamic = dynamic;
    L.flattened = cls->flattened;
    L.valid = true;
    L.computing = false;
    return L;
}

SizeAlign type_layout(const ::target::Target& tg, TypePtr t) {
    if (!t) return {};
    const ::target::TargetInfo& ti = tg.info;
    switch (t->kind) {
        case TypeKind::Void:      return {};
        // #2300 T3 — every scalar is the TARGET's: an integer or floating
        // kind's `sizeof` / `alignof` (`int_rep` / `float_rep` — x87
        // `long double` is 16/16 on x86_64 and 12/4 on i386), a pointer's
        // the data address space's. A bit-field's type answers its
        // DECLARED kind's (the allocation unit, #785); `bool` is the
        // `Bool` kind's. T4 — a pointer to member is the ABI's (#2291).
        case TypeKind::Bool: {
            const ::target::ScalarRep r = ti.int_rep(::target::IntKind::Bool);
            return {r.size, r.align};
        }
        case TypeKind::Int: {
            if (t->member_of) {
                const ::target::ScalarRep r = tg.cxx_abi().member_pointer_rep(
                    ::target::MemberKind::Data);
                return {r.size, r.align};
            }
            const ::target::ScalarRep r = ti.int_rep(t->int_.kind);
            if (r.size == 0) return {};     // the kind does not exist here
            return {r.size, r.align};
        }
        case TypeKind::Float: {
            const ::target::ScalarRep r = ti.float_rep(t->float_.kind);
            if (r.size == 0) return {};
            return {r.size, r.align};
        }
        case TypeKind::Pointer:
            if (t->member_of) {
                const ::target::ScalarRep r = tg.cxx_abi().member_pointer_rep(
                    ::target::MemberKind::Function);
                return {r.size, r.align};
            }
            [[fallthrough]];
        case TypeKind::Reference: {
            const ::target::ScalarRep r =
                ti.pointer_rep(::target::AddressSpace::Data);
            return {r.size, r.align};
        }
        case TypeKind::Array: {
            if (!t->array.elem) return {};
            const SizeAlign e = type_layout(tg, t->array.elem);
            if (e.size < 0) return {};
            return {e.size * static_cast<std::int64_t>(t->array.size),
                    e.align};
        }
        case TypeKind::Struct: {
            if (!t->class_def) return {};
            const Class::Layout& l = class_layout(tg, t->class_def);
            if (!l.record.valid) return {};
            return {l.record.size, l.record.align};
        }
        case TypeKind::Function: {            // fn-ptr-sized
            const ::target::ScalarRep r =
                ti.pointer_rep(::target::AddressSpace::Code);
            return {r.size, r.align};
        }
    }
    return {};
}

}  // namespace

bool has_packed_class(const Module& module) {
    return std::any_of(module.classes.begin(), module.classes.end(), [](const auto& c) {
        return (c->ast_back && c->ast_back->gnu_packed)
            || std::any_of(c->fields.begin(), c->fields.end(), [](const Field& f) { return f.packed || (f.anon_anchor && f.anon_anchor->gnu_packed); });
    });
}

std::int64_t type_byte_size(const ::target::Target& tg, TypePtr t) {
    return type_layout(tg, t).size;
}

std::int64_t type_byte_align(const ::target::Target& tg, TypePtr t) {
    return type_layout(tg, t).align;
}

// Byte offset of `cls->fields[index]` in the class's own layout. A
// base subobject occupies one `fields` entry of its own struct type,
// so this answers bases and own members alike. -1 when the layout up
// to that field is unknown.
std::int64_t field_byte_offset(const ::target::Target& tg,
                               const Class* cls, std::size_t index) {
    if (!cls || index >= cls->fields.size()) return -1;
    const Class::Layout& l = class_layout(tg, cls);
    return index < l.offsets.size() ? l.offsets[index] : -1;
}

std::int64_t field_bit_shift(const ::target::Target& tg,
                             const Class* cls, std::size_t index) {
    if (!cls || index >= cls->fields.size()) return -1;
    const Class::Layout& l = class_layout(tg, cls);
    if (index >= l.offsets.size() || l.offsets[index] < 0) return -1;
    return index < l.bit_shifts.size() ? l.bit_shifts[index] : 0;
}

std::int64_t class_data_size(const ::target::Target& tg, const Class* cls) {
    if (!cls) return -1;
    const Class::Layout& l = class_layout(tg, cls);
    return l.record.valid ? l.record.dsize : -1;
}

void precompute_class_layouts(
        const ::target::Target& tg,
        const std::vector<std::unique_ptr<Class>>& classes) {
    for (const auto& c : classes) {
        if (c) (void)class_layout(tg, c.get());
    }
}

// #1974 — [class.member.lookup] for a QUALIFIED type name `C::name`
// once the class scope `cs` of `C` is known: the class's own
// declarations, and on a miss the ones its (transitive) bases
// contribute, through the ONE base walk every other member lookup uses
// (`collect_class_base_members`, lookup.cpp: virtual bases once, a
// base declaring the name hides its own bases', a class-template base
// as its instance). Returns the hit bucket (`storage` holds an
// inherited one), or null on a miss. Two base paths contributing
// distinct declarations are AMBIGUOUS: null, never a guess — the name
// then has no type, which the untyped census makes loud.
static const std::vector<Declaration*>* class_member_type_hit(
        const Scope* cs, std::string_view name,
        std::vector<Declaration*>& storage) {
    if (!cs) return nullptr;
    const std::vector<Declaration*>* hit = cs->find_direct(name);
    if (hit && !hit->empty()) return hit;
    if (cs->kind != ScopeKind::Class || !cs->owning_decl) return hit;
    bool ambiguous = false;
    storage.clear();
    collect_class_base_members(cs->owning_decl, name, storage, ambiguous);
    if (ambiguous || storage.empty()) return hit;
    return &storage;
}

namespace detail {

// #2430 — is `ed` the definition of `std::byte` ([cstddef.syn]: `enum
// class byte : unsigned char {};` in namespace std)? Asked by name in the
// global `std` namespace scope, so a user `byte` elsewhere is not it.
bool Lowerer::is_std_byte_enum(const Node& ed) const {
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(ed);
    if (!parts.name || !parts.base || parts.name->text != "byte") return false;
    const auto* namespaces = st_.root().find_direct("std");
    if (!namespaces) return false;
    for (const Declaration* ns : *namespaces) {
        if (!ns || ns->kind != DeclKind::Namespace || !ns->introduced_scope)
            continue;
        const auto* hit = ns->introduced_scope->find_direct("byte");
        if (!hit) continue;
        for (const Declaration* d : *hit)
            if (d && d->ast_node == &ed) return true;
    }
    return false;
}

TypePtr Lowerer::enum_ir_type(const Node& ed) {
    NodePtr storage;
    const Node* under =
        semantics::enum_underlying_type(ed, storage, module_->target.info);
    if (!under) return nullptr;
    TypePtr ut = lower_type(*under);
    // An enumeration over `bool` (`enum Bo : bool`) is a tagged `Bool`
    // record: fixed, so no promotion decoration.
    if (ut && ut->kind == TypeKind::Bool)
        return module_->types.enum_t(target::IntKind::Bool, false,
                                     target::IntKind::Bool, &ed);
    if (!ut || ut->kind != TypeKind::Int) return ut;
    // #2548 — the enumeration's own type: its storage kind (and below its
    // [conv.prom]/3 decoration) tagged with the enumeration, so it is not
    // its underlying type ([dcl.enum]/1, [dcl.init.ref]/4).
    const target::IntKind storage_kind = ut->int_.kind;
    if (ast_helpers::enum_decl_parts(ed).base)   // fixed: /4
        return module_->types.enum_t(storage_kind, false, storage_kind, &ed,
                                     is_std_byte_enum(ed));
    NodePtr promo_storage;
    const Node* pn =
        semantics::enum_promotion_type(ed, promo_storage, module_->target.info);
    std::optional<target::IntKind> pk;
    if (pn) pk = semantics::int_kind_of(*pn);   // scoped: no promotion
    return module_->types.enum_t(storage_kind, pk.has_value(),
                                 pk ? *pk : storage_kind, &ed);
}

std::int64_t Lowerer::sizeof_of_type(TypePtr t) const {
    // [expr.sizeof]/2: "When applied to a reference type, the result
    // is the size of the referenced type." That is NOT the layout
    // question `type_byte_size` answers — a reference occupies a
    // pointer slot inside a class, which is what field offsets need —
    // so the peel lives here, in the `sizeof` operator's helper, and
    // not in `type_byte_size` (#586). Loop rather than a single peel:
    // an IR type is never Reference-of-Reference today, but the peel
    // stays right if one ever shows up.
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    // [expr.sizeof]/1: `sizeof` of an INCOMPLETE class is ill-formed.
    // A class that is only forward-declared (`struct W;`, or #1825's
    // `int get(struct W* w)` that declares it) has an ir::Class whose
    // ClassDecl has no body; `type_byte_size` would call it 1 byte.
    if (t && t->kind == TypeKind::Struct && t->class_def
        && t->class_def->ast_back
        && t->class_def->ast_back->kind == NodeKind::ClassDecl) {
        bool has_body = false;
        for (const auto& c : t->class_def->ast_back->children) {
            if (c && c->kind == NodeKind::ClassBody) { has_body = true; break; }
        }
        if (!has_body) return -1;
    }
    return type_byte_size(module_->target, t);
}

void Lowerer::mark_lower_type_cache_eligible(const Node& n) {
    // Iterative DFS to avoid blowing the stack on deeply nested
    // AST shapes (long `using`-alias chains in `<memory>` /
    // `<chrono>` / `<ranges>` headers can recurse hundreds of
    // levels).
    std::vector<const Node*> stack;
    stack.push_back(&n);
    while (!stack.empty()) {
        const Node* cur = stack.back();
        stack.pop_back();
        if (!cur) continue;
        if (!lower_type_cache_eligible_.insert(NodeKey{cur}).second) continue;
        for (const auto& c : cur->children) {
            if (c) stack.push_back(c.get());
        }
    }
}

// A call that is evaluated: `A::template has<H>()`, not `decltype(f())` or `int(3)`.
static bool asks_for_the_value_of_a_call(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::SizeofExpr || n.kind == NodeKind::NoexceptExpr
        || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::TypeidExpr) return false;
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
        && n.children[0]->kind != NodeKind::BuiltinType) return true;
    return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && asks_for_the_value_of_a_call(*c); });
}

// #1283 gap 4a — see the declaration in lower_internal.h.
TypePtr Lowerer::member_alias_through_bases(const Node& spec_class_decl,
                                            const SubstitutionMap& mapping,
                                            const SubstitutionPackMap& packs,
                                            std::string_view leaf) {
    if (spec_class_decl.kind != NodeKind::ClassDecl) return nullptr;
    if (qn_base_chase_depth_ >= 16) return nullptr;
    ++qn_base_chase_depth_;
    struct DepthGuard {
        int* d;
        ~DepthGuard() { --*d; }
    } depth_guard{&qn_base_chase_depth_};

    // `: B` parses as a single BaseSpec child; `: B, C` as a
    // BaseSpecList of them.
    std::vector<const Node*> bases;
    for (const auto& c : spec_class_decl.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) {
            bases.push_back(c.get());
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) {
                if (b && b->kind == NodeKind::BaseSpec) bases.push_back(b.get());
            }
        }
    }
    TypePtr found = nullptr;
    for (const Node* b : bases) {
        if (b->children.empty() || !b->children[0]) continue;
        SubstitutionResult sr = substitute(*b->children[0], mapping, packs, module_->target.info);
        if (!sr.ok || !sr.tree) continue;
        // #3500 — `F<Rest, std::conditional<A::template has<H>(), …>::type>` is no class before the call has its value; the
        // instantiator makes the class then, and the lookup above finds the member in it. Written out, `A` is three times
        // in the text, and each base of the chain would have three times that of the one before.
        if (asks_for_the_value_of_a_call(*sr.tree)) continue;
        // The base must name a class TEMPLATE for the leaf to be
        // reachable through the same arm: a plain NameRef base has no
        // member-alias chase to run (the instance-scope path above
        // already covers it).
        Node qn;
        qn.kind = NodeKind::QualifiedName;
        qn.start_loc = b->start_loc;
        qn.end_loc = b->end_loc;
        if (sr.tree->kind == NodeKind::TemplateId) {
            qn.children.push_back(std::move(sr.tree));
        } else if (sr.tree->kind == NodeKind::QualifiedName
                   && !sr.tree->children.empty()
                   && sr.tree->children.back()
                   && sr.tree->children.back()->kind == NodeKind::TemplateId) {
            // `ns::Base<args>` — keep the whole path, the arm only
            // reads the last two components.
            for (auto& c : sr.tree->children) qn.children.push_back(std::move(c));
        } else {
            continue;
        }
        auto leaf_node = std::make_unique<Node>();
        leaf_node->kind = NodeKind::NameRef;
        leaf_node->text = leaf;
        leaf_node->start_loc = b->start_loc;
        leaf_node->end_loc = b->end_loc;
        qn.children.push_back(std::move(leaf_node));
        // [class.member.lookup]/6 (the review's probe b): the member found
        // in TWO bases with DIFFERENT types is ambiguous — clang rejects —
        // so every base at this level is chased and a second, different
        // answer REFUSES (nullptr → the caller's loud path), never "the
        // first base wins". The arena interns, so pointer equality is
        // type identity.
        if (TypePtr r = lower_type(qn)) {
            if (found && found != r) return nullptr;
            found = r;
        }
    }
    return found;
}

// See the contract on the declaration (lower_internal.h): the ONE
// answer for a declarator whose `ArrayType` carries no bound.
TypePtr Lowerer::deduced_array_type(const Node& t, const Node* init) {
    if (t.kind != NodeKind::ArrayType) return nullptr;
    if (t.children.size() != 1 || !t.children[0]) return nullptr;
    TypePtr elem = lower_type(*t.children[0]);
    if (!elem) return nullptr;
    // #1205 — [dcl.init.string]/1 admits the BRACED spelling of the
    // string case (`char a[] = {"abc"}`), the same single-element
    // wrapper `string_lit_for_array_init` peels. Test it BEFORE the
    // brace-list arm, which would otherwise read the extent off the
    // LIST (one element) instead of the literal.
    const Node* lit = init;
    if (lit && lit->kind == NodeKind::InitList && lit->children.size() == 1
        && lit->children[0]) {
        lit = lit->children[0].get();
    }
    if (lit && lit->kind == NodeKind::StringLit
        && elem->kind == TypeKind::Int) {
        // Only a CHARACTER array takes its extent from the literal's
        // units: `const char* a[] = {"abc"}` is an array of ONE
        // pointer ([dcl.init.aggr]) and falls through to the list arm.
        return module_->types.array_of(
            elem, static_cast<std::uint32_t>(string_lit_units(module_->target.info, *lit) + 1));
    }
    if (init && init->kind == NodeKind::InitList) {
        // #2383 — with brace elision into a class element the clauses
        // are not the elements: `S a[] = {1, 2, 3, 4}` has two.
        if (std::size_t n = elided_array_extent(*init, elem))
            return module_->types.array_of(elem, static_cast<std::uint32_t>(n));
        return module_->types.array_of(
            elem, static_cast<std::uint32_t>(init->children.size()));
    }
    // No initialiser: an array of UNKNOWN bound. The element type is
    // what every subscript and `&a[i]` needs; the extent is not this
    // TU's to know.
    if (!init) return module_->types.array_of(elem, 0);
    return nullptr;
}

// What a pointer or a reference may refer to: also an array of unknown
// bound (`int (&r)[] = a;`), which no object has for its type.
TypePtr Lowerer::lower_referred_type(const Node& t) {
    if (TypePtr r = lower_type(t)) return r;
    const Node* array = callable_select::peel_type_alias_node(&t);
    while (array && array->kind == NodeKind::QualifiedType && !array->children.empty())
        array = callable_select::peel_type_alias_node(array->children[0].get());
    return array ? deduced_array_type(*array, nullptr) : nullptr;
}

TypePtr Lowerer::lower_type(const Node& t) {
    // Memoise (AST node, current_scope_) → Type. The chase loops
    // inside `lower_type_impl` recursively re-enter for shared
    // alias-body nodes (`typename allocator_traits<allocator<int>>::
    // pointer` is named by every `vector<int>::iterator` /
    // `::const_iterator` / `::pointer` use site). Without caching
    // wall-clock grows with chain-depth × use-site count on
    // `<memory>` / `<iterator>` heavy translation units (the
    // `move_iterator<vector<int>::iterator>` cppref shape).
    //
    // Cache only NON-NULL results: a null can mean "depth bound
    // hit on this particular branch", and a different path to the
    // same node might land at a different chase depth and succeed.
    //
    // Cache only nodes pre-registered as "cache-eligible" in
    // `lower_type_cache_eligible_`. The set is populated up-front
    // at the start of `lower()` with every node in the root AST
    // and every instance tree in the registry — i.e. every node
    // we know will outlive the Lowerer. Nodes produced LATER by
    // `substitute()` inside the alias-template inline expansion
    // path are transient: they're freed when the recursion
    // unwinds, and the AST allocator quickly reuses their
    // addresses for unrelated trees. A cache entry keyed under a
    // transient pointer would then be returned for the reuse,
    // silently corrupting types (we observed an `int*` argument
    // being lowered as if it were a class type with overloaded
    // operator chains, breaking `output_iterator_template_body`).
    const bool cacheable =
        lower_type_cache_eligible_.count(NodeKey{&t}) > 0;
    LowerTypeCacheKey key{&t, current_scope_};
    if (cacheable) {
        auto it = lower_type_cache_.find(key);
        if (it != lower_type_cache_.end()) return it->second;
        // Cut before at this depth or above: the other ways to the same type
        // would each walk the chain to the bound again, twice as often at
        // every level.
        auto cut = lower_type_cuts_.find(key);
        if (cut != lower_type_cuts_.end() && lower_type_depth_ >= cut->second) {
            ++lower_type_bound_hits_;
            return nullptr;
        }
    }
    // Occurs-check: if we're already in the middle of lowering this
    // exact (node, scope) pair, the chain must be cyclic. The
    // `using value_type = typename iterator_traits<T>::value_type;`
    // shape (move_iterator, sub_match) bounces between the bare
    // `value_type` NameRef and the qualified `iterator_traits<T>::
    // value_type` chain when T is dependent: the alias-chase loop
    // walks NameRef→QN→NameRef, and each leg branches into another
    // chase call without ever making progress. Bail with null so the
    // caller falls back to its non-chase path (resolve_class_decl /
    // typed-class lookup) instead of looping.
    if (!lower_type_in_progress_.insert(key).second) {
        return nullptr;
    }
    struct InProgressGuard {
        std::unordered_set<LowerTypeCacheKey, LowerTypeCacheKeyHash>* set;
        LowerTypeCacheKey key;
        ~InProgressGuard() { set->erase(key); }
    } guard{&lower_type_in_progress_, key};
    const long hits = lower_type_bound_hits_;
    TypePtr result = lower_type_impl(t);
    if (result && cacheable) {
        lower_type_cache_[key] = result;
    } else if (!result && cacheable && lower_type_bound_hits_ != hits) {
        const auto [cut, first] = lower_type_cuts_.emplace(key, lower_type_depth_);
        if (!first && lower_type_depth_ < cut->second) cut->second = lower_type_depth_;
    }
    if (lower_type_depth_ == 0) lower_type_cuts_.clear();
    return result;
}

TypePtr Lowerer::lower_type_impl(const Node& t) {
    // Recursion-depth guard against unbounded alias chains: `R<N>::type`
    // written as `typename R<N - 1>::type` takes one level each.
    constexpr int kMaxTypeDepth = 512;
    if (lower_type_depth_ >= kMaxTypeDepth) {
        ++lower_type_bound_hits_;
        return nullptr;
    }
    ++lower_type_depth_;
    struct DepthGuard {
        int* p;
        ~DepthGuard() { --*p; }
    } guard{&lower_type_depth_};
    auto& a = module_->types;
    switch (t.kind) {
        case NodeKind::BuiltinType: {
            // T2/T3 (#2300) — the ONE mapping (`semantics::int_kind_of` /
            // `float_kind_of`): the IR type IS the kind (`long` and `long
            // long` are two types on every target); its width and
            // signedness are the module target's, asked where needed.
            // `std::float32_t` / `std::float64_t` are kinds of their own
            // (#2571), so IR types of their own.
            if (const std::optional<target::IntKind> k =
                    semantics::int_kind_of(t)) {
                return module_->types.int_t(*k);
            }
            if (const std::optional<target::FloatKind> f =
                    semantics::float_kind_of(t, module_->target.info)) {
                return module_->types.float_t(*f);
            }
            switch (t.keyword_id) {
                case KeywordId::Void:    return a.void_t();
                // #1314 — `std::nullptr_t`, i.e. `decltype(nullptr)`.
                // The semantic side denotes it with the
                // `BuiltinType(Nullptr)` sentinel (deduce_expressions.cpp's
                // `infer_type` for `NullPtrLit`, overload_types.cpp's
                // `nullptr_t_builtin_node`), and every source spelling
                // funnels into that node: the `<cstddef>` alias
                // `using nullptr_t = decltype(nullptr);` and an inline
                // `decltype(nullptr)` both reach the `DecltypeExpr`
                // arm below, which asks `infer_decltype_type` and gets
                // the sentinel back. Without a leg here the switch fell
                // through to `default: return nullptr`, so EVERY
                // position that spells the type — parameter, local,
                // member, return type, template argument, `sizeof` —
                // got no IR type at all: `(Param n ?)` in
                // `--dump-tree-ir`, +8 `skipped untyped params` on
                // tests/unit/tree_interp/unique_ptr_nullptr_compare
                // once #1303 made std/memory's `nullptr_t` overloads
                // reachable, and `sizeof(std::nullptr_t)` a
                // `Placeholder "sizeof: type unresolved"`.
                //
                // The carrier is `Pointer(Void)` — the SAME type the
                // `nullptr` literal itself already carries
                // (lower_expr.cpp's `NullPtrLit` arm mints
                // `NullPtrConst` typed `Pointer(Void)`), so a value of
                // this type and the literal that initialises it agree,
                // `sizeof` answers the pointer size as [support.types]
                // requires, and the conversions to `T*` and to `bool`
                // are the pointer ones the backend already performs.
                // Overload/ctor selection is NOT affected: the
                // `nullptr_t` parameter arm of `ctor_param_score`
                // (callable_select.cpp) matches on the AST SHAPE of the
                // parameter and gates on `arg_is_null_constant`, not on
                // this type, so a real `void*` value still cannot bind
                // to a `nullptr_t` parameter.
                case KeywordId::Nullptr:
                    return a.pointer_to(a.void_t());
                default:                 return nullptr;
            }
        }
        case NodeKind::PointerType: {
            // C2 (docs/design/consolidation/untyped.md): a pointee
            // that did not lower is an honest null, never a `(Pointer
            // ?)` half-type.
            if (t.children.empty()) return nullptr;
            TypePtr inner = lower_referred_type(*t.children[0]);
            return inner ? a.pointer_to(inner) : nullptr;
        }
        case NodeKind::FunctionType: {
            // `R(Args...)` — mapped to a Function-kind type. The
            // typical containing shape is `Pointer(Function(...))`
            // for a function pointer (`int(*)(int)`) or
            // `Reference(Function(...))` for a function reference.
            if (t.children.size() < 2) return nullptr;
            TypePtr ret = lower_type(*t.children[0]);
            if (!ret) return nullptr;
            std::vector<TypePtr> params;
            const Node& pl = *t.children[1];
            if (pl.kind == NodeKind::ParamList) {
                for (const auto& pd : pl.children) {
                    if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                    if (pd->children.empty()) continue;
                    TypePtr pt = lower_param_type(*pd->children[0]);
                    if (!pt) return nullptr;
                    params.push_back(pt);
                }
            }
            // #3015 — a function type's cv- / ref-qualifier is part of it
            // ([dcl.fct]/1): `typedef int CFn(int) const;` names a type
            // other than `int(int)`, and `CFn S::*` points to a const
            // member function. The parser stamps them on the node as on
            // a member pointer's pointee (read the same way below).
            std::uint8_t quals = t.is_noexcept ? kFnQualNoexcept : 0;
            if (t.keyword_id == KeywordId::Const) quals |= kFnQualConst;
            if (t.punct_id == PunctuatorId::Amp) quals |= kFnQualLRef;
            else if (t.punct_id == PunctuatorId::LogicalAnd) quals |= kFnQualRRef;
            return a.function_of(ret, std::move(params), quals);
        }
        case NodeKind::MemberPointerType: {
            // `T C::*` — children = (pointee type, class qualifier).
            // Two carriers, because the two flavours have nothing in
            // common at run time (#611):
            //  * pointer to member FUNCTION → the same
            //    `Pointer(Function(...))` an ordinary function pointer
            //    uses, with the implicit `this` parameter spelled out
            //    first so `lower_call_args`' indirect param-type walk
            //    lines up with the `Function*` a `FuncAddr` yields;
            //  * pointer to DATA member → the target's `ptrdiff_t`
            //    kind; its value is the member's byte offset (#2300
            //    T7c-2a: a `MemberPtr`, `IrKind::MemberPtrAccess`
            //    consumes it).
            // Both carriers are DECORATED with the class (and a data
            // member pointer with the member's type): a pointer to member
            // is a type of its own, and its size and alignment are the
            // C++ ABI's `member_pointer_rep` — Itanium's `{ptr, adj}` is
            // two words (#2291), not one function pointer. The bytes are
            // the ABI's encoding (`CXXABI::encode_member_pointer`, #2300
            // T7c-2a).
            if (t.children.size() < 2) return nullptr;
            const Node& pointee = *t.children[0];
            Class* cls = class_for_qualifier(*t.children[1]);
            if (!cls) return nullptr;
            // #3015 — the flavour is the pointee's TYPE, not its spelling:
            // `typedef int Fn(int); Fn S::* pm` names a function type
            // through a typedef (a NameRef here), and is a pointer to
            // member function exactly as `int (S::*pm)(int)` is.
            TypePtr fn_t = lower_type(pointee);
            if (!fn_t) return nullptr;
            if (fn_t->kind != TypeKind::Function) {
                if (pointee.kind == NodeKind::FunctionType) return nullptr;
                return a.data_member_pointer_t(
                    module_->target.info.ptrdiff_type, cls, fn_t);
            }
            std::vector<TypePtr> params;
            params.reserve(fn_t->param_types.size() + 1);
            params.push_back(a.pointer_to(a.struct_of(cls)));
            for (TypePtr pt : fn_t->param_types) params.push_back(pt);
            // #1983 — the member function type's cv- / ref-qualifier,
            // stamped by the parser's member-pointer declarator rules
            // on the FuncDef carriers; the same bits
            // `function_type_of` reads off the candidate's Function.
            std::uint8_t quals = fn_t->fn_quals;
            if (pointee.keyword_id == KeywordId::Const)
                quals |= kFnQualConst;
            if (pointee.punct_id == PunctuatorId::Amp)
                quals |= kFnQualLRef;
            else if (pointee.punct_id == PunctuatorId::LogicalAnd)
                quals |= kFnQualRRef;
            return a.member_function_pointer_to(
                a.function_of(fn_t->return_type, std::move(params), quals),
                cls);
        }
        case NodeKind::ReferenceType:
            // THE translation site for the `&` / `&&` distinction: the
            // parser records it in `punct_id` (`LogicalAnd` is the
            // single token the lexer makes of the `&&` digraph) and
            // this is where it becomes part of the IR type's identity.
            // Every consumer that used to peek back at the ParamDecl
            // AST now reads the type instead.
            {
                // C2: same rule as PointerType — no `(Reference ?)`.
                if (t.children.empty()) return nullptr;
                TypePtr inner = lower_referred_type(*t.children[0]);
                if (!inner) return nullptr;
                return a.reference_to(inner,
                                      t.punct_id == PunctuatorId::LogicalAnd
                                          ? RefKind::RValue
                                          : RefKind::LValue);
            }
        case NodeKind::ArrayType: {
            if (t.children.size() < 2) return nullptr;
            TypePtr elem = lower_type(*t.children[0]);
            if (!elem) return nullptr;
            // Literal bound is the common case. Anything else —
            // `arr[N]` for a constexpr `N`, `arr[Count]` /
            // `arr[E::Count]` for an enumerator — goes through the
            // integral constexpr evaluator, which chases the name
            // to its constexpr Variable's init (or the
            // enumerator's payload). Without this the extent
            // silently stayed 0 and every subscript trapped
            // "Subscript index out of range" at run time. CB-239.
            // A bound that doesn't reduce to a positive integral
            // constant (true VLA / unresolved dependent extent)
            // keeps the old 0 fallback. A computed bound (`arr[N / 2]`,
            // `arr[sizeof(S)]`) reaches here too since the array-type
            // rule rejoined the main fixpoint and gets a retry once the
            // bracket contents have folded.
            std::uint32_t size = 0;
            if (t.children[1]->kind == NodeKind::IntegerLit) {
                size = static_cast<std::uint32_t>(t.children[1]->int_value);
            } else {
                std::unordered_map<std::string_view, std::int64_t> vars;
                std::unordered_set<const Node*> active_calls;
                auto v = eval_int_constexpr(*t.children[1], vars,
                                            active_calls);
                if (!v) {
                    // #2578 — the constant folder with the AST layout
                    // engine answering `sizeof` / `alignof` (the one the
                    // `static_assert`s and the key speller ask): `char
                    // buf[sizeof(object)]` for a constexpr object of class
                    // type, whose IR `sizeof` is not formed while classes
                    // are being laid out.
                    // #2711 / #1817 — a bound is a VALUE question (a size,
                    // never a key), asked as `reduce_bound_to_value` asks
                    // it: a constexpr call's parameters are bound to its
                    // arguments, so a call the resolver pinned only now
                    // (`count(x)` / `len("xy")` to their instances, a
                    // member call `lv.size()`) is evaluated too.
                    v = semantics::nttp_value(
                        *t.children[1], module_->target.info,
                        [this](const Node& q) {
                            return semantics::ast_sizeof_query(q, st_, current_scope_);
                        });
                }
                if (v && *v > 0 && *v <= 0xffffffffLL) {
                    size = static_cast<std::uint32_t>(*v);
                } else if (!v || *v < 0) {
                    // #2578 — a bound that is not a constant this lowering can
                    // evaluate (or a negative one) is NEVER a silent extent
                    // 0: `sizeof(char[f(2)])` read 0 and every element access
                    // trapped. An error in a body the program uses (a VLA's
                    // runtime extent is not modelled either; its object was
                    // refused only when it ran).
                    note_unread_constant(*t.children[1], v ? "array bound is negative"
                                                           : "array bound is not an integral constant expression"
                                                             " cpplet can evaluate", false);
                }
            }
            return a.array_of(elem, size);
        }
        case NodeKind::QualifiedType:
            // Phase 5: peel qualifiers — we don't model cv on
            // types at the IR level yet.
            return t.children.empty()
                ? nullptr
                : lower_type(*t.children[0]);
        case NodeKind::DecltypeExpr: {
            // #644 / #1203 — a `decltype(expr)` type slot denotes the
            // type of `expr` under [dcl.type.decltype]/1: an
            // unparenthesised id-expression or class member access
            // gives the DECLARED type, every other lvalue gives `T&`,
            // an xvalue `T&&`, a prvalue `T`.
            //
            // This used to handle the PARENTHESISED operand only, with
            // its own inline copy of the inference and the category
            // rule; every other shape fell through to the arms below
            // and answered null, so the declaration got NO IR type at
            // all. That is the other half of #1203: the registry KEY
            // and the IR TYPE must agree about what a `decltype`
            // spelling denotes, so both now ask the same authority
            // (`infer_decltype_type`, deduce_decltype.cpp) — the same one
            // `try_reduce_decltype_arg` asks when it spells the key.
            //
            // `decltype(sizeof(X))` and the other shape-specific arms
            // below still answer for operands the inference declines.
            if (NodePtr denoted = infer_decltype_type(t, st_,
                                                       current_scope_, &reg_)) {
                if (TypePtr it = lower_type(*denoted)) return it;
            }
            // `decltype(sizeof(X))` / `decltype(sizeof X)` lowers
            // to `unsigned long` (cpplet's `size_t`). The
            // canonical `using size_t = decltype(sizeof(0));` in
            // <cstddef> reaches here when the alias-chase steps
            // into the decltype body. Without this, `size_t`'s
            // ultimate type stays unknown and downstream casts
            // (`static_cast<size_t>(-1)`) can't emit a Convert.
            // CB-93.
            if (!t.children.empty()
                && t.children[0]
                && (t.children[0]->kind == NodeKind::SizeofExpr
                     || t.children[0]->kind == NodeKind::SizeofType)) {
                return size_t_ir_type();
            }
            // `decltype(true ? declval<T>() : declval<U>())` —
            // the canonical `common_type<T, U>::type` trait shape.
            // When both branches are `declval<X>()` calls and
            // their template args lower to the same type, return
            // that type. Without this the alias chain stalls at
            // `decay_t<decltype(...)>` and any `R(args)` functional
            // cast (where `R = std::common_type_t<M, N>`) reports
            // "call target unresolved". Unblocks `<numeric>::gcd`
            // / `lcm` style narrowing through `common_type_t`.
            // CB-29.
            if (!t.children.empty()
                && t.children[0]
                && t.children[0]->kind == NodeKind::TernaryExpr
                && t.children[0]->children.size() == 3
                && t.children[0]->children[1]
                && t.children[0]->children[2]) {
                auto declval_template_arg =
                    [](const Node& e) -> const Node* {
                    if (e.kind != NodeKind::CallExpr
                        || e.children.empty()
                        || !e.children[0]) return nullptr;
                    const Node& callee = *e.children[0];
                    if (callee.kind != NodeKind::TemplateId
                        || callee.children.size() < 2
                        || !callee.children[0]) return nullptr;
                    // Gate by the head NameRef's text — substitute
                    // doesn't propagate Function `resolved_decl`
                    // through, so the substituted body's TemplateId
                    // carries only the name. Text "declval" is a
                    // safe gate: user code with a custom `declval`
                    // would need to shadow the standard one, which
                    // is unusual enough that this heuristic stays
                    // sound for the common_type idiom.
                    const Node& head = *callee.children[0];
                    if (head.kind != NodeKind::NameRef) return nullptr;
                    if (head.text != "declval") return nullptr;
                    const Node& args = *callee.children[1];
                    if (args.kind != NodeKind::TemplateArgList
                        || args.children.empty()
                        || !args.children[0]) return nullptr;
                    return args.children[0].get();
                };
                const Node* lhs_arg =
                    declval_template_arg(*t.children[0]->children[1]);
                const Node* rhs_arg =
                    declval_template_arg(*t.children[0]->children[2]);
                if (lhs_arg && rhs_arg) {
                    TypePtr lt = lower_type(*lhs_arg);
                    TypePtr rt = lower_type(*rhs_arg);
                    // Same-type branches: `decltype(true ? T : T)`
                    // collapses to T (an outer `decay_t` will
                    // strip any reference qualifier — for our
                    // common_type usage that's the canonical path).
                    if (lt && rt && lt == rt) return lt;
                }
            }
            // CB-189(b) — `decltype(name)` where `name` is a local /
            // param / field with a known declared type. The closure-
            // type case is the load-bearing one: inside a templated
            // ctor, `auto closure = [f, args...]{ … };` binds a per-
            // instance closure-class type that the AST-level Type
            // lookup can't spell, but the VarDecl's declared type
            // slot (substituted at instantiation) carries it. Pull
            // the type out by walking the NameRef → Declaration →
            // ast_node's first child (the type slot for VarDecl /
            // ParamDecl / FieldDecl).
            if (!t.children.empty() && t.children[0]) {
                const Node& inner = *t.children[0];
                if (inner.kind == NodeKind::NameRef
                    && inner.resolved_decl
                    && inner.resolved_decl->kind == DeclKind::Variable
                    && inner.resolved_decl->ast_node) {
                    const Node& dn = *inner.resolved_decl->ast_node;
                    if ((dn.kind == NodeKind::VarDecl
                         || dn.kind == NodeKind::ParamDecl
                         || dn.kind == NodeKind::FieldDecl)
                        && !dn.children.empty()
                        && dn.children[0]) {
                        if (TypePtr inner_t = lower_type(*dn.children[0])) {
                            return inner_t;
                        }
                    }
                }
            }
            // CB-202(c) — `decltype(ranges::xxx(declval<T&>()))` for a
            // `std::ranges` CPO. Drives the `iterator_t<T>` /
            // `sentinel_t<T>` / `range_size_t<T>` / `range_value_t<T>`
            // / etc. alias-template-id family; without resolving the
            // call's return type the alias expansion stops at the
            // `decltype(...)` body and the variable's type slot keeps
            // the literal `iterator_t<T>` TemplateId. The IR then
            // can't recognise pointer / iterator arithmetic on
            // values of that type. Recognise the CPO by leaf name
            // (`begin` / `end` / `cbegin` / `cend` / `rbegin` /
            // `rend` / `size` / `data`) and synthesise the matching
            // member-call shape on the declval's template arg.
            if (!t.children.empty() && t.children[0]
                && t.children[0]->kind == NodeKind::CallExpr
                && t.children[0]->children.size() >= 2
                && t.children[0]->children[0]
                && t.children[0]->children[1]) {
                const Node& call = *t.children[0];
                const Node& callee = *call.children[0];
                const Node& args = *call.children[1];
                auto leaf_name = [&]() -> std::string_view {
                    if (callee.kind == NodeKind::NameRef) return callee.text;
                    if (callee.kind == NodeKind::QualifiedName
                        && !callee.children.empty()
                        && callee.children.back()
                        && callee.children.back()->kind == NodeKind::NameRef) {
                        return callee.children.back()->text;
                    }
                    return {};
                }();
                static constexpr std::string_view kCpoMethods[] = {
                    "begin", "end", "cbegin", "cend",
                    "rbegin", "rend", "size", "data",
                };
                bool is_cpo = false;
                for (const auto& m : kCpoMethods) {
                    if (leaf_name == m) { is_cpo = true; break; }
                }
                auto declval_arg_type =
                    [](const Node& e) -> const Node* {
                    if (e.kind != NodeKind::CallExpr
                        || e.children.empty()
                        || !e.children[0]) return nullptr;
                    const Node& c = *e.children[0];
                    if (c.kind != NodeKind::TemplateId
                        || c.children.size() < 2
                        || !c.children[0]) return nullptr;
                    const Node& h = *c.children[0];
                    if (h.kind != NodeKind::NameRef) return nullptr;
                    if (h.text != "declval") return nullptr;
                    const Node& a = *c.children[1];
                    if (a.kind != NodeKind::TemplateArgList
                        || a.children.empty()
                        || !a.children[0]) return nullptr;
                    return a.children[0].get();
                };
                if (is_cpo
                    && args.kind == NodeKind::ArgList
                    && args.children.size() == 1
                    && args.children[0]) {
                    if (const Node* recv_t =
                            declval_arg_type(*args.children[0])) {
                        // Peel one level of ReferenceType (`T&`) to
                        // get to the underlying class type for the
                        // member lookup.
                        const Node* base = recv_t;
                        if (base && base->kind == NodeKind::ReferenceType
                            && !base->children.empty()
                            && base->children[0]) {
                            base = base->children[0].get();
                        }
                        if (base) {
                            TypePtr base_ty = lower_type(*base);
                            if (base_ty
                                && base_ty->kind == TypeKind::Struct
                                && base_ty->class_def
                                && base_ty->class_def->ast_back) {
                                Scope* sc = st_.scope_for(
                                    base_ty->class_def->ast_back);
                                if (sc) {
                                    // Map CPO leaf to the member-
                                    // alias name the class exposes.
                                    std::string_view member;
                                    if (leaf_name == "begin"
                                        || leaf_name == "cbegin"
                                        || leaf_name == "rbegin") {
                                        member = "iterator";
                                    } else if (leaf_name == "end"
                                               || leaf_name == "cend"
                                               || leaf_name == "rend") {
                                        member = "iterator";
                                    } else if (leaf_name == "size") {
                                        member = "size_type";
                                    } else if (leaf_name == "data") {
                                        member = "pointer";
                                    }
                                    if (!member.empty()) {
                                        const auto* hit =
                                            sc->find_direct(member);
                                        if (hit && !hit->empty()) {
                                            for (Declaration* d : *hit) {
                                                if (!d || !d->ast_node) continue;
                                                if (d->kind != DeclKind::Type
                                                    && d->kind != DeclKind::TypeAlias) {
                                                    continue;
                                                }
                                                const Node& ad = *d->ast_node;
                                                // CB-209: re-anchor
                                                // current_scope_ so the
                                                // next class-scope alias
                                                // chase (e.g.
                                                // vector<int>::iterator
                                                // → pointer → T*) finds
                                                // the substituted
                                                // instance's aliases
                                                // instead of falling
                                                // back to the primary's
                                                // dependent resolved_decl.
                                                Scope* saved = current_scope_;
                                                current_scope_ = sc;
                                                TypePtr r = nullptr;
                                                if (ad.kind == NodeKind::UsingAliasDecl
                                                    && ad.children.size() >= 2) {
                                                    r = lower_type(*ad.children[1]);
                                                } else if (ad.kind == NodeKind::TypedefDecl
                                                           && ad.children.size() >= 2) {
                                                    r = lower_type(*ad.children[0]);
                                                }
                                                current_scope_ = saved;
                                                if (r) return r;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            // #688 — general fallback for every operand shape the
            // arms above don't special-case (`decltype(a + b)` on a
            // trailing return type is the load-bearing one). Ask
            // `infer_type` for the operand's type and lower that.
            // Without it the function's `return_type` stays null, the
            // Call node carries no type, and `(int)f(...)` degrades to
            // a no-op restamp — `(int)f(1, 2.5) * 10` then multiplies
            // BEFORE truncating and silently yields 35 instead of 30.
            // Guarded against re-entering this arm (`infer_type` can
            // hand back a decltype spelling it couldn't reduce) so the
            // recursion can't loop.
            if (!t.children.empty() && t.children[0]
                && !names_local_hidden_from(*t.children[0], st_, current_scope_)) {
                if (NodePtr inferred =
                        infer_type(*t.children[0], st_, current_scope_)) {
                    if (inferred->kind != NodeKind::DecltypeExpr) {
                        if (TypePtr it = lower_type(*inferred)) return it;
                    }
                }
            }
            return nullptr;
        }
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // `Cls<args>::member` — QualifiedName whose second-
            // to-last component is a TemplateId followed by a
            // NameRef leaf. Resolve the head via canonical-name
            // lookup against the instance registry, then look up
            // `member` in the instance's class scope. Member is
            // typically a using-alias whose target lower_type
            // recursively resolves. The TemplateId can be at the
            // front (`Cls<args>::leaf`) or after namespace
            // qualifiers (`std::iterator_traits<int*>::value_type`);
            // the resolution of the TemplateId itself is by
            // canonical name and ignores the namespace prefix.
            if (t.kind == NodeKind::QualifiedName
                && t.children.size() >= 2
                && t.children[t.children.size() - 2]
                && t.children[t.children.size() - 2]->kind == NodeKind::TemplateId
                && t.children.back()
                && t.children.back()->kind == NodeKind::NameRef) {
                const Node& written_tid =
                    *t.children[t.children.size() - 2];
                // The arguments a specialisation is matched on include the
                // defaulted ones ([temp.arg]/9).
                const NodePtr completed_tid =
                    complete_defaulted_template_args(written_tid, st_.target_info());
                const Node& head_tid = completed_tid ? *completed_tid : written_tid;
                TypePtr inner_t = lower_type(head_tid);
                if (inner_t
                    && inner_t->kind == TypeKind::Struct
                    && inner_t->class_def
                    && inner_t->class_def->ast_back) {
                    Scope* inst_scope =
                        st_.scope_for(inner_t->class_def->ast_back);
                    if (inst_scope) {
                        const std::string_view leaf =
                            t.children.back()->text;
                        // #1974 — the class's members AND its bases'.
                        std::vector<Declaration*> inherited;
                        const auto* hit = class_member_type_hit(
                            inst_scope, leaf, inherited);
                        if (hit && !hit->empty()) {
                            for (Declaration* dd : *hit) {
                                if (!dd || !dd->ast_node) continue;
                                if (dd->kind != DeclKind::Type
                                    && dd->kind != DeclKind::TypeAlias) {
                                    continue;
                                }
                                const Node& ad = *dd->ast_node;
                                // CB-209: re-anchor current_scope_
                                // before recursing — same reason as the
                                // CB-202(c) path above. An inherited
                                // member's target is written in ITS
                                // class's scope (#1974), not the
                                // derived instance's.
                                Scope* saved = current_scope_;
                                current_scope_ =
                                    (dd->owning_scope && hit == &inherited)
                                        ? dd->owning_scope
                                        : inst_scope;
                                TypePtr r = nullptr;
                                if (ad.kind == NodeKind::UsingAliasDecl
                                    && ad.children.size() >= 2) {
                                    r = lower_type(*ad.children[1]);
                                } else if (ad.kind == NodeKind::TypedefDecl
                                           && ad.children.size() >= 2) {
                                    r = lower_type(*ad.children[0]);
                                }
                                current_scope_ = saved;
                                if (r) return r;
                            }
                        }
                    }
                }
                // Primary-template / partial-spec fallback. Two
                // shapes land here when the inst_scope lookup above
                // missed:
                //   (a) `inner_t` is null — no class instance in
                //       `module_->classes`. CB-29's `CTBase<M, N>::
                //       type` trait shape.
                //   (b) `inner_t` is non-null but the leaf isn't in
                //       the instance's class scope — the instance
                //       was materialised from the primary's body
                //       (which lacks the member-alias the partial
                //       spec defines). Common when the primary is
                //       empty (`iterator_traits {}`) and a partial
                //       spec carries the actual `using value_type =
                //       …;` declaration. CB-97.
                // The fallback runs `select_specialization` over
                // the primary's partial specs (registered by
                // scope_builder once the defaulted-param arity gate
                // accepts the spec) and walks the matched spec's
                // body for the leaf. When no partial matches it
                // falls through to the legacy primary-body walk so
                // CB-29's trait-via-primary shape stays working.
                {
                    const Node& tid = head_tid;
                    // The TemplateId head's first child can be a
                    // bare NameRef (`CTBase<int, int>`) or a
                    // QualifiedName with namespace prefix
                    // (`std::iterator_traits<int*>`). Both carry
                    // `resolved_decl` pinned to the primary.
                    const Node* head_name = nullptr;
                    if (tid.children.size() >= 2 && tid.children[0]) {
                        if (tid.children[0]->kind == NodeKind::NameRef
                            && tid.children[0]->resolved_decl) {
                            head_name = tid.children[0].get();
                        } else if (tid.children[0]->kind
                                        == NodeKind::QualifiedName
                                    && !tid.children[0]->children.empty()
                                    && tid.children[0]->resolved_decl) {
                            head_name = tid.children[0].get();
                        }
                    }
                    if (head_name) {
                        const Declaration* primary =
                            head_name->resolved_decl;
                        // If `resolved_decl` already points at a
                        // partial spec (the resolver can pin
                        // either), climb to the primary.
                        if (primary && primary->specialization_of) {
                            primary = primary->specialization_of;
                        }
                        // Partial-spec picker: when the primary
                        // owns user-written partial specs (the
                        // SymbolTable populates this map once the
                        // scope_builder arity gate accepts the
                        // spec — CB-97), pick the most-specialised
                        // matching spec, walk its body for the
                        // member-alias leaf, and substitute its
                        // target with the picker's bindings.
                        if (primary
                            && !st_.specializations_of(primary).empty()
                            && tid.children.size() >= 2
                            && tid.children[1]
                            && tid.children[1]->kind
                                    == NodeKind::TemplateArgList) {
                            std::vector<const Node*> requested_args;
                            for (const auto& c : tid.children[1]->children) {
                                requested_args.push_back(c.get());
                            }
                            SpecMatch sm = select_specialization(
                                st_, *primary, requested_args);
                            // Partial specs with fewer args than
                            // the request can still match when the
                            // trailing primary params have defaults
                            // (the spec implicitly inherits them).
                            // `select_specialization` requires
                            // literal arity match, so retry with
                            // truncated requested_args. CB-97:
                            // `iterator_traits<int*>::value_type`
                            // canonicalises to args `<int*, void>`
                            // by the time it reaches us, but the
                            // pointer partial spec `<T*>` has 1
                            // spec arg.
                            if (!sm.spec && requested_args.size() > 1) {
                                std::size_t min_arity = SIZE_MAX;
                                for (Declaration* sp
                                        : st_.specializations_of(primary)) {
                                    if (!sp || !sp->specialization_args) continue;
                                    const std::size_t sz =
                                        sp->specialization_args->children.size();
                                    if (sz > 0 && sz < min_arity) {
                                        min_arity = sz;
                                    }
                                }
                                if (min_arity != SIZE_MAX
                                    && min_arity < requested_args.size()) {
                                    std::vector<const Node*> trunc(
                                        requested_args.begin(),
                                        requested_args.begin() + min_arity);
                                    sm = select_specialization(
                                        st_, *primary, trunc);
                                }
                            }
                            if (sm.spec && sm.spec->ast_node
                                && sm.spec->ast_node->kind
                                        == NodeKind::ClassDecl) {
                                const std::string_view leaf =
                                    t.children.back()->text;
                                const Node* sbody = nullptr;
                                for (const auto& c
                                        : sm.spec->ast_node->children) {
                                    if (c && c->kind == NodeKind::ClassBody) {
                                        sbody = c.get();
                                        break;
                                    }
                                }
                                bool own_leaf_found = false;
                                if (sbody) {
                                    for (const auto& m : sbody->children) {
                                        if (!m) continue;
                                        const Node* target = nullptr;
                                        if (m->kind == NodeKind::UsingAliasDecl
                                            && m->children.size() >= 2
                                            && m->children[0]
                                            && m->children[0]->kind
                                                    == NodeKind::NameRef
                                            && m->children[0]->text == leaf) {
                                            target = m->children[1].get();
                                        } else if (m->kind == NodeKind::TypedefDecl
                                                   && m->children.size() >= 2
                                                   && m->children[1]
                                                   && m->children[1]->kind
                                                            == NodeKind::NameRef
                                                   && m->children[1]->text == leaf) {
                                            target = m->children[0].get();
                                        }
                                        if (!target) continue;
                                        own_leaf_found = true;
                                        SubstitutionResult sr =
                                            substitute(*target,
                                                        sm.spec_mapping, module_->target.info);
                                        if (sr.ok && sr.tree) {
                                            if (TypePtr peeled = lower_type(*sr.tree)) {
                                                return peeled;
                                            }
                                        }
                                        break;
                                    }
                                }
                                // #1283 gap 4a — the spec may INHERIT
                                // the leaf instead of declaring it
                                // (`tuple_element<I, tuple<Head,
                                // Tail...>> : tuple_element<I - 1,
                                // tuple<Tail...>>`). Own members hide
                                // inherited ones, so this runs only
                                // when the spec's own body had none.
                                if (!own_leaf_found) {
                                    if (TypePtr inherited =
                                            member_alias_through_bases(
                                                *sm.spec->ast_node,
                                                sm.spec_mapping,
                                                sm.spec_pack_mapping,
                                                leaf)) {
                                        return inherited;
                                    }
                                }
                            }
                        }
                    }
                }
                if (!inner_t) {
                    const Node& tid = head_tid;
                    if (tid.children.size() >= 2
                        && tid.children[0]
                        && tid.children[0]->kind == NodeKind::NameRef) {
                        const Declaration* primary =
                            tid.children[0]->resolved_decl;
                        // Skip when the primary has partial
                        // specialisations AND one of them matches
                        // the requested args: matching the right
                        // partial spec for the given TemplateId
                        // args is the picker's job, and walking
                        // only the primary body would yield the
                        // wrong member-alias target (e.g.
                        // `remove_reference<int&>` would chase
                        // through the primary's `using type = T;`
                        // and return `int&` instead of letting
                        // the `<T&>` partial spec strip the ref).
                        // CB-206 follow-on: when NO partial spec
                        // matches, the primary IS the selected
                        // template per C++ rules — fall through to
                        // the primary-body walk so `conditional<true,
                        // const X, X>::type` reaches the primary's
                        // `using type = T;` (the `<false, T, F>`
                        // partial spec doesn't match `B = true`,
                        // so the primary's body is the canonical
                        // path).
                        bool primary_has_matching_spec = false;
                        if (primary
                            && !st_.specializations_of(primary).empty()
                            && tid.children.size() >= 2
                            && tid.children[1]
                            && tid.children[1]->kind
                                    == NodeKind::TemplateArgList) {
                            std::vector<const Node*> probe_args;
                            for (const auto& c
                                    : tid.children[1]->children) {
                                probe_args.push_back(c.get());
                            }
                            SpecMatch probe_sm = select_specialization(
                                st_, *primary, probe_args);
                            // Where an argument has no value yet, the primary would be a guess.
                            if (probe_sm.spec || probe_sm.undecided) {
                                primary_has_matching_spec = true;
                            } else if (probe_args.size() > 1) {
                                // Mirror the truncated-arity retry
                                // from the partial-spec picker above
                                // — a `T*` partial spec on a
                                // primary with trailing defaults
                                // still counts as matching even
                                // when probe_args includes the
                                // default-filled tail.
                                std::size_t min_arity = SIZE_MAX;
                                for (Declaration* sp
                                        : st_.specializations_of(primary)) {
                                    if (!sp || !sp->specialization_args) continue;
                                    const std::size_t sz =
                                        sp->specialization_args->children.size();
                                    if (sz > 0 && sz < min_arity) {
                                        min_arity = sz;
                                    }
                                }
                                if (min_arity != SIZE_MAX
                                    && min_arity < probe_args.size()) {
                                    std::vector<const Node*> trunc(
                                        probe_args.begin(),
                                        probe_args.begin() + min_arity);
                                    probe_sm = select_specialization(
                                        st_, *primary, trunc);
                                    if (probe_sm.spec) {
                                        primary_has_matching_spec = true;
                                    }
                                }
                            }
                        }
                        const bool primary_has_partial_specs =
                            primary_has_matching_spec;
                        if (primary && primary->ast_node
                            && primary->ast_node->kind
                                    == NodeKind::ClassDecl
                            && primary->template_decl_node
                            && !primary_has_partial_specs) {
                            const Node& tdecl =
                                *primary->template_decl_node;
                            if (tdecl.kind == NodeKind::TemplateDecl
                                && tdecl.children.size() >= 2) {
                                SubstitutionMap mapping;
                                const Node& cparams =
                                    *tdecl.children[0];
                                const Node& cargs =
                                    *tid.children[1];
                                if (cparams.kind == NodeKind::TemplateParamList
                                    && cargs.kind == NodeKind::TemplateArgList) {
                                    for (std::size_t k = 0;
                                         k < cparams.children.size()
                                            && k < cargs.children.size();
                                         ++k) {
                                        const Node& pn =
                                            *cparams.children[k];
                                        const Node* nm = nullptr;
                                        if (pn.kind == NodeKind::TemplateTypeParam
                                            && !pn.children.empty()
                                            && pn.children[0]
                                            && pn.children[0]->kind
                                                    == NodeKind::NameRef) {
                                            nm = pn.children[0].get();
                                        } else if (pn.kind == NodeKind::TemplateNonTypeParam
                                                   && pn.children.size() >= 2
                                                   && pn.children[1]
                                                   && pn.children[1]->kind
                                                            == NodeKind::NameRef) {
                                            nm = pn.children[1].get();
                                        }
                                        if (!nm) continue;
                                        mapping[nm->text] =
                                            cargs.children[k].get();
                                    }
                                }
                                // Walk the primary's ClassBody for
                                // a UsingAliasDecl / TypedefDecl
                                // whose leaf name matches.
                                const std::string_view leaf =
                                    t.children.back()->text;
                                const Node& cdecl =
                                    *primary->ast_node;
                                const Node* body = nullptr;
                                for (const auto& c : cdecl.children) {
                                    if (c && c->kind == NodeKind::ClassBody) {
                                        body = c.get();
                                        break;
                                    }
                                }
                                if (body) {
                                    for (const auto& m : body->children) {
                                        if (!m) continue;
                                        // CB-206 follow-on: the
                                        // previous identity-stub
                                        // gate (refusing to substitute
                                        // `using type = T;` when
                                        // the arg has ref/cv) was a
                                        // workaround that broke
                                        // `conditional<true, const X,
                                        // X>::type`. With the
                                        // outer `primary_has_matching_spec`
                                        // check, we only reach this
                                        // branch when no partial spec
                                        // matched, so the primary's
                                        // `using type = T;` IS the
                                        // canonical C++ answer
                                        // (verbatim T, including cv
                                        // qualifiers) — decay-style
                                        // traits handle their ref/cv
                                        // cases in partial specs, so
                                        // those don't reach here.
                                        if (m->kind == NodeKind::UsingAliasDecl
                                            && m->children.size() >= 2
                                            && m->children[0]
                                            && m->children[0]->kind
                                                    == NodeKind::NameRef
                                            && m->children[0]->text == leaf) {
                                            SubstitutionResult sr =
                                                substitute(*m->children[1], mapping, module_->target.info);
                                            if (sr.ok && sr.tree) {
                                                if (TypePtr peeled = lower_type(*sr.tree)) {
                                                    return peeled;
                                                }
                                            }
                                            break;
                                        }
                                        if (m->kind == NodeKind::TypedefDecl
                                            && m->children.size() >= 2
                                            && m->children[1]
                                            && m->children[1]->kind
                                                    == NodeKind::NameRef
                                            && m->children[1]->text == leaf) {
                                            SubstitutionResult sr =
                                                substitute(*m->children[0], mapping, module_->target.info);
                                            if (sr.ok && sr.tree) {
                                                if (TypePtr peeled = lower_type(*sr.tree)) {
                                                    return peeled;
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            // Alias chase: `using B = …;` or `typedef … B;`. The
            // lookup here does a direct lookup (not
            // resolve_class_decl, which only returns ClassDecl-
            // ast Declarations); aliases land on UsingAliasDecl /
            // TypedefDecl, then we re-enter `lower_type` on the
            // target type expression. Bounded depth-4 loop with
            // ast_node-identity cycle break.
            {
                // Follow `using` / `typedef` aliases at namespace
                // / function / block scope unconditionally. For
                // class-scope aliases (`using reference = T&;`
                // inside a primary template body) the chase is
                // gated on the target being non-dependent: in the
                // primary template body `T&` carries a dependent
                // NameRef and peeling would substitute the
                // alias's body before instantiation; in the
                // SUBSTITUTED instance the target is concrete
                // (`int&` after `T=int`) and the chase is safe.
                auto alias_scope_eligible =
                    [](const Declaration* dd) {
                    if (!dd || !dd->owning_scope) return false;
                    switch (dd->owning_scope->kind) {
                        case ScopeKind::Namespace:
                        case ScopeKind::Global:
                        case ScopeKind::Function:
                        case ScopeKind::Block:
                            return true;
                        case ScopeKind::Class: {
                            if (!dd->ast_node) return false;
                            const Node& ad = *dd->ast_node;
                            const Node* tgt = nullptr;
                            if (ad.kind == NodeKind::UsingAliasDecl
                                && ad.children.size() >= 2) {
                                tgt = ad.children[1].get();
                            } else if (ad.kind == NodeKind::TypedefDecl
                                       && ad.children.size() >= 2) {
                                tgt = ad.children[0].get();
                            }
                            return tgt
                                   && !tree_has_dependent_name_ref(*tgt);
                        }
                        default:
                            return false;
                    }
                };
                // #1624 — [basic.lookup]/[dcl.typedef]: the names in an
                // alias's target were bound where the alias was
                // DEFINED, never where it is USED. Every hop below
                // therefore resolves the target in the alias's own
                // scope (`alias_home`, the owning scope of the last
                // alias the chase stepped through) instead of
                // `current_scope_`, the use site: `struct Nest {
                // struct In {long l;}; using dur = In; }; Nest::dur x;`
                // with a global `struct In` re-bound `In` from `main`
                // and `x` took the global class (sizeof 1). Same rule
                // as the CB-209 re-anchor on the `Cls<args>::member`
                // route above.
                Scope* alias_home = nullptr;
                auto lower_in_alias_home = [&](const Node& n,
                                               Scope* home) -> TypePtr {
                    Scope* saved = current_scope_;
                    if (home) current_scope_ = home;
                    TypePtr r = lower_type(n);
                    current_scope_ = saved;
                    return r;
                };
                int chase = 0;
                const Node* cur = &t;
                while (chase < 4
                       && (cur->kind == NodeKind::NameRef
                            || cur->kind == NodeKind::QualifiedName)) {
                    // QualifiedName cur (`A::B::…`) — manual chain
                    // walk that follows using-alias / typedef
                    // targets at each step. The plain `walk_chain`
                    // lookup can't traverse using-alias bodies,
                    // so chains like
                    // `std::chrono::milliseconds::period::num`
                    // (where `milliseconds` is a using-alias to a
                    // duration TemplateId and `period` is itself a
                    // using-alias) need this manual walk to land
                    // on the underlying class instance. Each
                    // component: ordinary find_direct; if it's a
                    // using-alias / typedef, recursively
                    // `lower_type` the target to land on the
                    // class scope. CB-48 deeper half.
                    //
                    // Multi-step QualifiedName chains whose head
                    // is a using-alias to a TemplateId or whose
                    // head is itself a TemplateId / QualifiedName.
                    // For single-step `n::size_type` paths the
                    // existing flat-path lookup below handles
                    // them; we only fire the manual walk when
                    // the flat path can't (alias-of-alias chains
                    // and TemplateId-headed QNs).
                    bool need_manual_walk = false;
                    if (cur->kind == NodeKind::QualifiedName
                        && cur->children.size() >= 2
                        && cur->children[0]) {
                        if (cur->children[0]->kind != NodeKind::NameRef) {
                            need_manual_walk = true;
                        } else if (cur->children[0]->resolved_decl
                                    && cur->children[0]->resolved_decl
                                            ->ast_node) {
                            const NodeKind hk =
                                cur->children[0]->resolved_decl
                                    ->ast_node->kind;
                            if (hk == NodeKind::UsingAliasDecl
                                || hk == NodeKind::TypedefDecl) {
                                need_manual_walk = true;
                            }
                        }
                    }
                    if (need_manual_walk) {
                        // Bootstrap: when children[0] is a complex
                        // head shape (TemplateId / QualifiedName),
                        // recurse via lower_type to get its class
                        // scope; otherwise start from the current
                        // scope chain for the first NameRef walk.
                        const Scope* step_scope = nullptr;
                        std::size_t walk_start = 0;
                        if (cur->children[0]
                            && cur->children[0]->kind
                                    != NodeKind::NameRef) {
                            TypePtr h = lower_type(*cur->children[0]);
                            if (h && h->kind == TypeKind::Struct
                                && h->class_def
                                && h->class_def->ast_back) {
                                step_scope = st_.scope_for(
                                    h->class_def->ast_back);
                                if (step_scope
                                    && step_scope->kind != ScopeKind::Class) {
                                    for (const Scope* c
                                            : step_scope->children) {
                                        if (c && c->kind == ScopeKind::Class) {
                                            step_scope = c; break;
                                        }
                                    }
                                }
                                walk_start = 1;
                                // Single-component QualifiedName
                                // (children = [<head>, leaf]): the
                                // head is the class we wanted; the
                                // remaining loop iter looks up the
                                // leaf in that class scope.
                            } else {
                                break;
                            }
                        } else {
                            step_scope = alias_home ? alias_home
                                : current_scope_
                                ? current_scope_ : &st_.root();
                        }
                        bool ok = true;
                        std::vector<Declaration*> inherited_step;
                        for (std::size_t i = walk_start;
                             ok && i < cur->children.size(); ++i) {
                            if (!cur->children[i]
                                || cur->children[i]->kind
                                        != NodeKind::NameRef) {
                                ok = false; break;
                            }
                            const std::string_view nm =
                                cur->children[i]->text;
                            // For the first component, walk the
                            // scope chain upward to find any
                            // enclosing match (covers locals,
                            // params, then namespaces). For
                            // subsequent components stay in the
                            // accumulated step_scope.
                            const std::vector<Declaration*>* hit = nullptr;
                            // #1362 — the FIRST component of a
                            // substituted chain is bound by the
                            // RESOLVER, in the scope the argument was
                            // WRITTEN in, and that stamp wins over a
                            // by-name re-lookup here. Substitution
                            // copies the argument verbatim, so
                            // `duration_cast<duration>(d)` written
                            // inside `class system_clock` (where
                            // `duration` is the member alias
                            // `chrono::duration<rep, period>`) lands in
                            // the instance body — at NAMESPACE scope —
                            // as the bare `NameRef duration`. Re-asking
                            // for `duration` from THERE is two-phase
                            // lookup done twice: it finds the class
                            // TEMPLATE `chrono::duration` (whose
                            // `period` is still the dependent `Period`)
                            // and the chain dies, or in a translation
                            // unit without that name finds nothing at
                            // all — `ToPeriod::den` lowered to
                            // Placeholder "qualified-name: unresolved"
                            // (std/chrono:247, `tests/std/chrono/
                            // hh_mm_ss`). The stamp names the ONE
                            // declaration the resolver already chose;
                            // the by-name walk stays as the fallback
                            // for a component the resolver left
                            // unstamped (a dependent name, or a node
                            // built after resolution).
                            const Declaration* picked = nullptr;
                            if (i == 0 && walk_start == 0) {
                                const Declaration* stamp =
                                    cur->children[0]->resolved_decl;
                                if (stamp && stamp->ast_node) {
                                    const NodeKind sk = stamp->ast_node->kind;
                                    if (sk == NodeKind::UsingAliasDecl
                                        || sk == NodeKind::TypedefDecl
                                        || sk == NodeKind::ClassDecl
                                        || stamp->kind == DeclKind::Namespace) {
                                        picked = stamp;
                                    }
                                }
                                if (!picked) {
                                    for (const Scope* s = step_scope;
                                         s; s = s->parent) {
                                        if (auto* h = s->find_direct(nm)) {
                                            if (!h->empty()) {
                                                hit = h; break;
                                            }
                                        }
                                    }
                                }
                            } else {
                                // #1974 — `X::nm` with `X` a class:
                                // its members AND its bases'.
                                hit = class_member_type_hit(
                                    step_scope, nm, inherited_step);
                            }
                            if (!picked && (!hit || hit->empty())) {
                                ok = false; break;
                            }
                            if (!picked) {
                                for (const Declaration* dd : *hit) {
                                    if (!dd || !dd->ast_node) continue;
                                    const NodeKind pak = dd->ast_node->kind;
                                    if (pak == NodeKind::UsingAliasDecl
                                        || pak == NodeKind::TypedefDecl
                                        || pak == NodeKind::ClassDecl
                                        || dd->kind == DeclKind::Namespace) {
                                        picked = dd;
                                        break;
                                    }
                                }
                            }
                            if (!picked) { ok = false; break; }
                            const Node& ad = *picked->ast_node;
                            const NodeKind ak = ad.kind;
                            // Final component AND yields a Type
                            // — fall through, the surrounding
                            // chase loop deals with returning the
                            // Struct.
                            const bool is_last =
                                (i == cur->children.size() - 1);
                            if (ad.kind == NodeKind::ClassDecl) {
                                if (picked->introduced_scope) {
                                    const Scope* cs =
                                        picked->introduced_scope;
                                    if (cs->kind != ScopeKind::Class) {
                                        for (const Scope* c :
                                                cs->children) {
                                            if (c && c->kind
                                                    == ScopeKind::Class) {
                                                cs = c; break;
                                            }
                                        }
                                    }
                                    step_scope = cs;
                                } else {
                                    ok = false; break;
                                }
                                if (is_last) {
                                    // resolve_class_decl below
                                    // will pick up via the
                                    // class_ast_to_ir_ map.
                                    const Declaration* d2 = picked;
                                    if (!d2 || !d2->ast_node) {
                                        ok = false; break;
                                    }
                                    auto it2 = class_ast_to_ir_.find(NodeKey{d2->ast_node});
                                    if (it2 != class_ast_to_ir_.end()) {
                                        return a.struct_of(it2->second);
                                    }
                                    ok = false; break;
                                }
                            } else if (picked->kind == DeclKind::Namespace) {
                                if (picked->introduced_scope) {
                                    step_scope = picked->introduced_scope;
                                } else {
                                    ok = false; break;
                                }
                            } else if (ak == NodeKind::UsingAliasDecl
                                        || ak == NodeKind::TypedefDecl) {
                                const Node* alias_tgt = nullptr;
                                if (ak == NodeKind::UsingAliasDecl
                                    && ad.children.size() >= 2) {
                                    alias_tgt = ad.children[1].get();
                                } else if (ak == NodeKind::TypedefDecl
                                            && ad.children.size() >= 2) {
                                    alias_tgt = ad.children[0].get();
                                }
                                if (!alias_tgt) { ok = false; break; }
                                // #1624 — the target in the alias's own
                                // scope, not the use site's.
                                TypePtr alias_t = lower_in_alias_home(
                                    *alias_tgt, picked->owning_scope);
                                if (!alias_t) { ok = false; break; }
                                // Leaf alias resolving to a primitive
                                // type (`iterator_traits<int*>::value_type`
                                // → `int`): return the resolved scalar
                                // directly. The chain can't step deeper
                                // through a non-class, but the value-
                                // init / functional-cast path in
                                // `lower_call` needs the primitive type
                                // back to dispatch the `T()` form.
                                // CB-97.
                                if (is_last
                                    && alias_t->kind != TypeKind::Struct) {
                                    return alias_t;
                                }
                                if (alias_t->kind != TypeKind::Struct
                                    || !alias_t->class_def
                                    || !alias_t->class_def->ast_back) {
                                    // Non-class alias target mid-chain
                                    // — give up the walk.
                                    ok = false; break;
                                }
                                if (is_last) return alias_t;
                                step_scope = st_.scope_for(
                                    alias_t->class_def->ast_back);
                                if (!step_scope) {
                                    ok = false; break;
                                }
                            } else {
                                ok = false; break;
                            }
                        }
                        // Walk didn't return — fall through to the
                        // outer chase loop's remaining logic /
                        // resolve_class_decl. Break out of the
                        // chase loop since we've fully consumed
                        // `cur` here.
                        break;
                    }
                    // Shared filter for the three routes to an alias
                    // Declaration below: the ordinary lookup, the
                    // cross-class capture guard, and the pin fallback.
                    auto eligible_alias = [&](const Declaration* dd) {
                        if (!dd || !dd->ast_node) return false;
                        if (dd->kind != DeclKind::Type
                            && dd->kind != DeclKind::TypeAlias) return false;
                        const NodeKind ak = dd->ast_node->kind;
                        if (ak != NodeKind::UsingAliasDecl
                            && ak != NodeKind::TypedefDecl) return false;
                        // #991 — an alias TEMPLATE is not a type name.
                        // `cur` here is a bare NameRef / QualifiedName,
                        // i.e. a name written with NO template-argument
                        // list, and [temp.names]/2 says such a name can
                        // never denote `template<class I> using X = …`.
                        // Without this the ordinary lookup below, which
                        // walks OUT of the class body being lowered and
                        // up into namespace `std`, matched the C++23
                        // alias template `std::const_iterator<I>`
                        // (std/iterator:517) for the bare
                        // `const_iterator` that names
                        // `array<T,N>::const_iterator`, and beat the
                        // resolver's correct class-scope pin: the chase
                        // then peeled to `conditional_t<…, I,
                        // basic_const_iterator<I>>` with `I` unbound, so
                        // `reverse_iterator<const T*>::current` came out
                        // UNTYPED and `current -= n` became a
                        // "compound-assign: child didn't lower"
                        // Placeholder. The class-scope `iterator` twin
                        // had no namespace-scope namesake and was fine,
                        // which is why the two halves of the same class
                        // behaved differently.
                        if (dd->is_template) return false;
                        return alias_scope_eligible(dd);
                    };
                    std::vector<std::string_view> path;
                    bool path_ok = true;
                    if (cur->kind == NodeKind::NameRef) {
                        path.push_back(cur->text);
                    } else {
                        for (const auto& c : cur->children) {
                            if (c->kind != NodeKind::NameRef) {
                                path_ok = false; break;
                            }
                            path.push_back(c->text);
                        }
                    }
                    if (!path_ok) break;
                    LookupRequest req;
                    req.path = std::move(path);
                    req.from_scope = alias_home ? alias_home
                        : current_scope_ ? current_scope_ : &st_.root();
                    req.kind = LookupKind::Ordinary;
                    // #1312 — WHICH TU is asking. The unnamed
                    // namespaces of every TU of a `--program` build
                    // share ONE Scope (scope_builder.cpp, #763/#798),
                    // so two TUs that both write `namespace { using L
                    // = …; }` put both `L` aliases in one bucket and
                    // this walk, with no TU pinned, took the FIRST —
                    // TU A's — for TU B's instance too. `Box<L>` in
                    // TU B then got `(Field f (Struct __lambda_0))`
                    // and `f(x)` ran the OTHER TU's closure (silent
                    // wrong value). `req.tu` is the use site's own TU
                    // exactly as `bind_lookup_request_from_node` sets
                    // it; `decl_visible_in_tu` stands down whenever
                    // either side is 0, so a single-TU run and every
                    // non-TU-local alias are unchanged.
                    req.tu = cur->tu_index;
                    // #1270 — `using X = ::ns::A;` / a `::ns::A`
                    // written where an alias may stand: a request
                    // built from a name node asks the helper.
                    apply_global_qualifier(st_, *cur, req);
                    // #1861 — [basic.lookup.qual]/1: the FIRST component
                    // of `a::string::value_type` is looked up
                    // unqualified from where the name was WRITTEN, and
                    // the resolver already stamped that answer on it
                    // (`NameRef a -> b::a`). Substitution copies the
                    // argument verbatim into an instance body whose
                    // scope chain is the TEMPLATE's (here: global), so
                    // re-asking for `a` from `current_scope_` found the
                    // GLOBAL `::a` and typed `Val<int>`'s field through
                    // `::a::string` = Str<bool>. Start the walk in the
                    // scope that OWNS the stamped declaration — the
                    // same lookup then lands on that declaration by
                    // construction, and every later component is the
                    // qualified step. Same rule as #1362 (the manual
                    // walk above) and #1496 r2 (instantiate_keys.cpp's key
                    // walk). A `::`-qualified path keeps the root.
                    if (cur->kind == NodeKind::QualifiedName
                        && !cur->is_global_qualified
                        && cur->children.size() >= 2
                        && cur->children[0]
                        && cur->children[0]->kind == NodeKind::NameRef) {
                        const Declaration* stamp =
                            cur->children[0]->resolved_decl;
                        // ONE rule for every stamp kind (w18 r3): a
                        // namespace, a class, a local class, a member
                        // class, an alias or an enum names ONE entity
                        // for every instance, so the walk starts where
                        // that entity lives. The one exclusion is a
                        // stamp that is (inside) a TEMPLATE — a member
                        // of a class-template primary, a local class of
                        // a function template: each instance re-owns
                        // it, and the by-name walk from the instance
                        // body is what re-binds the primary's copy to
                        // the instance's (#535 / CB-214). That question
                        // is `scope_inside_template`, the predicate
                        // `substitute` already uses to refuse carrying
                        // such a pin across the template boundary.
                        if (stamp && stamp->owning_scope
                            && !scope_inside_template(stamp->owning_scope)) {
                            req.from_scope = stamp->owning_scope;
                        }
                    }
                    // [basic.scope.pdecl]/1 — the name means what is
                    // declared at the point it is WRITTEN: a same-named
                    // namespace member declared later does not exist
                    // there yet (`using str = R; namespace N { str v;
                    // using str = P; }` — `v` is an R). The resolver's
                    // pin asks the same predicate.
                    // A single name pinned to a type declared outside every
                    // template names that type in whatever body it was
                    // copied into: `W<A>` with a local `A` beside a global
                    // one.
                    const Declaration* pinned = cur->kind == NodeKind::NameRef
                        && !cur->is_global_qualified ? cur->resolved_decl : nullptr;
                    if (pinned && (pinned->is_template || !pinned->ast_node
                                   || (pinned->kind != DeclKind::Type
                                       && pinned->kind != DeclKind::TypeAlias)
                                   || !pinned->owning_scope
                                   || scope_inside_template(pinned->owning_scope)))
                        pinned = nullptr;
                    if (pinned && !eligible_alias(pinned)) break;
                    const Declaration* alias = pinned;
                    LookupResult res;
                    if (!alias) res = lookup_visible_at(st_, req, cur->tu_order);
                    if (res.found_any() && !res.is_ambiguous) {
                        for (const Declaration* dd : res.candidates) {
                            if (eligible_alias(dd)) { alias = dd; break; }
                        }
                    }
                    // Cross-class capture guard. `current_scope_` is
                    // whatever body we are lowering, and for a
                    // template instance that can be a different class
                    // than the one this name was WRITTEN in: deducing
                    // `InputIt` from a `vector<int>::iterator` call
                    // argument plants a bare `iterator` NameRef —
                    // pinned by the resolver to vector's alias — into
                    // `deque::insert`'s substituted body, and the
                    // lookup above re-binds it to `deque::iterator`.
                    // `first`/`last` then lower to `__deque_iterator`
                    // and `*it` dispatches to that class's
                    // `operator*` on an `int*`. When the lookup lands
                    // on a class-scope alias but the resolver pinned
                    // an eligible class-scope alias in an UNRELATED
                    // class, the pin is the binding. #535.
                    //
                    // "Unrelated" is load-bearing: a pin left on
                    // ANOTHER copy of the very alias the lookup just
                    // found — the primary's `using Parent = Outer;`
                    // against the instance's, inside a nested class
                    // template — is the stale one, and there the
                    // lookup wins. The two owners are compared by
                    // template name (the instance's decl name is the
                    // canonical `deque<int, allocator<int>>`, and it
                    // is NOT linked to the primary by
                    // `specialization_of` when the instantiator
                    // routes through an outer instance's local copy —
                    // CB-214).
                    auto owner_template_name =
                        [](const Declaration* d) -> std::string_view {
                        if (!d || !d->owning_scope) return {};
                        const Declaration* owner = d->owning_scope->owning_decl;
                        if (!owner) return {};
                        const std::string_view n = owner->name;
                        const std::size_t lt = n.find('<');
                        return lt == std::string_view::npos
                                   ? n : n.substr(0, lt);
                    };
                    if (alias && cur->kind == NodeKind::NameRef
                        && alias->owning_scope
                        && alias->owning_scope->kind == ScopeKind::Class
                        && cur->resolved_decl
                        && cur->resolved_decl != alias
                        && cur->resolved_decl->owning_scope
                        && cur->resolved_decl->owning_scope->kind
                                == ScopeKind::Class
                        && cur->resolved_decl->owning_scope
                                != alias->owning_scope
                        && !owner_template_name(alias).empty()
                        && !owner_template_name(cur->resolved_decl).empty()
                        && owner_template_name(alias)
                                != owner_template_name(cur->resolved_decl)
                        && eligible_alias(cur->resolved_decl)) {
                        alias = cur->resolved_decl;
                    }
                    // Fallback when name-based lookup misses
                    // (we may be lowering a substituted body
                    // whose current_scope_ doesn't reach the
                    // alias's namespace): use the resolver-
                    // pinned `resolved_decl` from phase-1
                    // lookup. The NameRef leaf of cur carries
                    // this binding for any non-dependent name.
                    if (!alias && cur->kind == NodeKind::NameRef
                        && eligible_alias(cur->resolved_decl)) {
                        alias = cur->resolved_decl;
                    }
                    if (!alias) break;
                    const Node& ad = *alias->ast_node;
                    const Node* tgt = nullptr;
                    if (ad.kind == NodeKind::UsingAliasDecl
                        && ad.children.size() >= 2) {
                        tgt = ad.children[1].get();
                    } else if (ad.kind == NodeKind::TypedefDecl
                               && ad.children.size() >= 2) {
                        tgt = ad.children[0].get();
                    }
                    if (!tgt) break;
                    if (alias->owning_scope) alias_home = alias->owning_scope;
                    if (tgt->kind != NodeKind::NameRef
                        && tgt->kind != NodeKind::QualifiedName) {
                        return lower_in_alias_home(*tgt, alias_home);
                    }
                    cur = tgt;
                    ++chase;
                }
                if (cur != &t) {
                    // Only consume the chase result when the
                    // resolved target actually lowers to a real
                    // type — otherwise fall through so callers
                    // that read class_def-bearing types (e.g.
                    // FieldAccess, the constexpr evaluator)
                    // see the same null they got before the
                    // chase landed.
                    if (TypePtr peeled = lower_in_alias_home(*cur, alias_home)) {
                        return peeled;
                    }
                }
            }
            // EnumDecl as a type name (`std::byte`, etc.). Pinned
            // via `resolved_decl` at phase-1 lookup; an unqualified
            // NameRef sometimes carries the pin directly, a
            // QualifiedName carries it on the leaf NameRef child.
            // Return the enumeration's own IR type (`enum_ir_type`):
            // its underlying type's representation, tagged with the
            // enumeration (`Type::enum_of`, #2548), so callers that
            // want the storage (functional-cast `byte{0x33}`, value
            // coercion, sizeof) read the right width. Defaults to
            // `int` when the values do not fold. CB-132.
            {
                const Declaration* edecl = nullptr;
                if (t.resolved_decl
                    && t.resolved_decl->ast_node
                    && t.resolved_decl->ast_node->kind
                        == NodeKind::EnumDecl) {
                    edecl = t.resolved_decl;
                } else if (t.kind == NodeKind::QualifiedName
                           && !t.children.empty()
                           && t.children.back()
                           && t.children.back()->resolved_decl
                           && t.children.back()->resolved_decl->ast_node
                           && t.children.back()->resolved_decl
                                  ->ast_node->kind
                                  == NodeKind::EnumDecl) {
                    edecl = t.children.back()->resolved_decl;
                }
                // `VC::S` with `using VC = V<char>;` is pinned to the member of the template, whose `enum class S : T`
                // has no underlying type: the member of the instance is meant.
                if (edecl && t.kind == NodeKind::QualifiedName && !enum_ir_type(*edecl->ast_node)) {
                    const Declaration* const of_instance = class_decl_for_type(t, st_, current_scope_, &reg_);
                    if (of_instance && of_instance->ast_node && of_instance->ast_node->kind == NodeKind::EnumDecl)
                        edecl = of_instance;
                }
                if (edecl) {
                    // The ONE answer to "what integral type is this
                    // enum" (fold_constants.h): the written enum-base
                    // (an alias `: u64` lowers through lower_type's own
                    // alias chase — the old loop here skipped every
                    // NameRef as if it were the enum's NAME and stored
                    // `enum A64 : u64` as int32), or for no fixed type
                    // the target ABI's choice — decorated with the
                    // [conv.prom]/3 range promotion where the two
                    // differ (`enum_ir_type`, #2314); deduce_operators.cpp's
                    // promotion asks the same semantics helpers. When
                    // the values do not fold there is no answer, and
                    // the IR keeps its pre-existing `int` storage
                    // (CB-132).
                    if (TypePtr ut = enum_ir_type(*edecl->ast_node)) return ut;
                    return module_->types.int_t(target::IntKind::Int);
                }
            }
            const Declaration* d = resolve_class_decl(t);
            if (!d || !d->ast_node) return nullptr;
            auto it = class_ast_to_ir_.find(NodeKey{d->ast_node});
            if (it == class_ast_to_ir_.end()) return nullptr;
            return a.struct_of(it->second);
        }
        case NodeKind::TemplateId: {
            // Inferred current-instance types carry the concrete class
            // declaration on the TemplateId itself (#2257). Its argument
            // spelling may still use member aliases; the pin already
            // identifies the collected class and must survive that spelling.
            const Declaration* instance = t.resolved_decl;
            if (instance && instance->kind == DeclKind::Type
                && !instance->is_template && instance->specialization_of
                && instance->ast_node
                && instance->ast_node->kind == NodeKind::ClassDecl) {
                const auto found = class_ast_to_ir_.find(NodeKey{instance->ast_node});
                if (found != class_ast_to_ir_.end() && found->second)
                    return a.struct_of(found->second);
            }

            if (!t.children.empty() && t.children[0]) {
                const Declaration* primary = class_template_primary(*t.children[0]);
                if (primary && primary->owning_scope
                    && primary->owning_scope->kind == ScopeKind::Class) {
                    if (const Declaration* concrete = class_template_instance_decl(t, primary)) {
                        const auto found = class_ast_to_ir_.find(NodeKey{concrete->ast_node});
                        if (found != class_ast_to_ir_.end() && found->second)
                            return a.struct_of(found->second);
                    }
                }
            }

            if (const Declaration* concrete = class_instance_with_default_values(t, st_, reg_)) {
                const auto found = class_ast_to_ir_.find(NodeKey{concrete->ast_node});
                if (found != class_ast_to_ir_.end() && found->second)
                    return a.struct_of(found->second);
            }

            // Alias expansion can produce a short class template-id,
            // e.g. vector<long> from Vec<long> (#2309). Complete its
            // defaults with the same substitutions as deduction before
            // looking up the registered class; spelling a raw default
            // would otherwise ask for allocator<T> instead of allocator<long>.
            if (NodePtr completed = complete_defaulted_template_args(t, st_.target_info())) {
                return lower_type(*completed);
            }
            // Constant-folded TemplateId post fold_template_arg_constants
            // looks like `TemplateId(NameRef Buf, TemplateArgList(IntegerLit 7))`.
            // Build the canonical spelling `Buf<7>` and match it to
            // the instance ir::Class collected from the registry.
            // When the canonical can't be spelled (e.g. a
            // `decltype(...)` arg produced by an inner
            // alias-template substitution), don't bail outright when
            // the head names an alias template — the inline-
            // expansion path below can still resolve the type by
            // substituting the alias body. Preserve the pre-CB-29
            // early-bail when the head is NOT an alias template, so
            // class-template TemplateIds whose canonical can't be
            // spelled return null as they did before. CB-29.
            auto is_alias_template_head = [&]() {
                if (t.children.size() < 2 || !t.children[0]) return false;
                const Node& head = *t.children[0];
                const Declaration* probe = nullptr;
                if (head.kind == NodeKind::NameRef) {
                    probe = head.resolved_decl;
                } else if (head.kind == NodeKind::QualifiedName
                           && !head.children.empty()
                           && head.children.back()
                           && head.children.back()->kind
                                   == NodeKind::NameRef) {
                    probe = head.children.back()->resolved_decl;
                    if (!probe) probe = head.resolved_decl;
                }
                return probe && probe->ast_node
                    && probe->ast_node->kind == NodeKind::UsingAliasDecl
                    && probe->template_decl_node;
            };
            // `rest::template front_t<int>`: no pin says that the member `front_t` of the class is an alias template.
            if (!is_alias_template_head() && member_alias_template_of_class_template(t, st_))
                if (NodePtr named = try_reduce_alias_template_id(t, st_); named && !tree_has_dependent_name_ref(*named))
                    if (TypePtr lowered = lower_type(*named)) return lowered;
            std::string canonical;
            const bool spell_ok = canonicalize_template_id(t, canonical);
            if (!spell_ok && !is_alias_template_head()) {
                return nullptr;
            }
            // An alias template names no class of its own: with a class
            // template `ptr` beside `struct H { template<class U> using ptr =
            // Box<U*>; }` the by-name probes below would answer `ptr<int>`
            // for `H::ptr<int>`.
            const auto class_has_the_name = [&] {
                const Node* leaf = t.children[0].get();
                if (leaf->kind == NodeKind::QualifiedName) leaf = leaf->children.back().get();
                const std::string head = std::string(leaf->text) + "<";
                return std::any_of(module_->classes.begin(), module_->classes.end(), [&](const auto& cls) {
                    if (!cls) return false;
                    const std::string_view name = cls->name;
                    return name.substr(0, head.size()) == head
                        || name.find("::" + head) != std::string_view::npos;
                });
            };
            if (is_alias_template_head() && class_has_the_name()) {
                if (NodePtr named = try_reduce_alias_template_id(t, st_);
                    named && !tree_has_dependent_name_ref(*named)) {
                    if (TypePtr lowered = lower_type(*named)) return lowered;
                }
            }
            auto qualified_retry = [&]() -> TypePtr {
                if (spell_ok && !t.children.empty() && t.children[0]
                    && t.children[0]->kind == NodeKind::QualifiedName
                    && t.children[0]->children.size() >= 2) {
                    // `OI::Box<char>` over `using OI = Outer<int>;` is
                    // `Outer<int>::Box<char>`.
                    const NodePtr behind = path_behind_alias(*t.children[0], st_);
                    const Node& head = behind ? *behind : *t.children[0];
                    // Every spelling here may carry a #657 owner prefix
                    // naming the PRIMARY (`Wrap::Iter<1>`, `A::B<char>`),
                    // because the leaf's pin points at the primary's
                    // nested template — and that prefix is exactly what
                    // the instance-keyed name replaces. So each component
                    // contributes its LEAF and the written qualifier
                    // supplies the rest.
                    auto leaf_of = [](const std::string& in) {
                        std::string_view v(in);
                        // A `::` INSIDE the argument list is not a
                        // qualification of the head: `A<B::C>` keeps it.
                        const std::size_t last =
                            v.substr(0, v.find('<')).rfind("::");
                        if (last == std::string_view::npos) return v;
                        return v.substr(last + 2);
                    };
                    // `A<int>::B<char>::C<long>` nests: the qualifier of
                    // the outermost TemplateId is ONE TemplateId whose own
                    // head is a QualifiedName. Flatten recursively, or a
                    // three-level shape contributes only its innermost
                    // component and spells `B<char>::C<long int>`.
                    std::vector<std::string> parts;
                    bool qual_ok = true;
                    std::function<void(const Node&)> push_parts =
                        [&](const Node& n) {
                            if (!qual_ok) return;
                            if (n.kind == NodeKind::NameRef) {
                                parts.emplace_back(n.text);
                                return;
                            }
                            if (n.kind != NodeKind::TemplateId
                                || n.children.empty() || !n.children[0]) {
                                qual_ok = false;
                                return;
                            }
                            const Node& h = *n.children[0];
                            if (h.kind == NodeKind::QualifiedName
                                && h.children.size() >= 2) {
                                for (std::size_t k = 0;
                                     k + 1 < h.children.size(); ++k) {
                                    if (!h.children[k]) { qual_ok = false; return; }
                                    push_parts(*h.children[k]);
                                }
                            } else if (h.kind != NodeKind::NameRef) {
                                qual_ok = false;
                                return;
                            }
                            std::string part;
                            if (!canonicalize_template_id(n, part)) {
                                qual_ok = false;
                                return;
                            }
                            parts.emplace_back(leaf_of(part));
                        };
                    for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
                        const Node* c = head.children[i].get();
                        if (!c) { qual_ok = false; break; }
                        push_parts(*c);
                        if (!qual_ok) break;
                    }
                    if (qual_ok && !parts.empty()) {
                        // In the namespace itself, `O<long>::M<char>` is written
                        // for the filed `c::O<long>::M<char>`: the pin of the
                        // first component tells the namespace.
                        const Node* first = head.children[0].get();
                        while ((first->kind == NodeKind::QualifiedName
                                || first->kind == NodeKind::TemplateId)
                               && !first->children.empty() && first->children[0]) {
                            first = first->children[0].get();
                        }
                        const Declaration* pin = first->resolved_decl;
                        if (pin && pin->kind == DeclKind::Type) {
                            for (const Scope* s = pin->owning_scope;
                                 s && s->kind == ScopeKind::Namespace && !s->name.empty();
                                 s = s->parent) {
                                parts.emplace(parts.begin(), s->name);
                            }
                        }
                        const std::string_view leaf = leaf_of(canonical);
                        // Longest qualifier first, then drop leading
                        // components. A NAMESPACE component is written at
                        // the use site (`N::Other::Box<int*>`) but the
                        // instantiator's owner walk spells only the
                        // enclosing CLASS chain, so the filed name is
                        // `Other::Box<int*>`; dropping from the front
                        // reaches it without guessing which components
                        // are namespaces.
                        for (std::size_t drop = 0; drop < parts.size(); ++drop) {
                            std::string qual;
                            for (std::size_t k = drop; k < parts.size(); ++k) {
                                qual += parts[k];
                                qual += "::";
                            }
                            qual.append(leaf.data(), leaf.size());
                            for (const auto& cls : module_->classes) {
                                if (cls && cls->name == qual) {
                                    return a.struct_of(cls.get());
                                }
                            }
                        }
                    }
                }
                return nullptr;
            };
            // #1624 — a MEMBER class template named through its class
            // (`Mtpl::M<int>`, the head pinned to the template declared
            // in `struct Mtpl`) is not the namespace-scope template the
            // bare spelling `M<int>` names: its instances are filed
            // under the owner-qualified name, so the written qualifier
            // is tried FIRST. With a global `template<class> struct M`
            // the bare probe below matched that other class and a
            // field of type `Mtpl::M<int>` took its layout (sizeof 1,
            // not 8). A head pinned to a namespace-scope template keeps
            // the old order.
            auto member_template_head = [&]() {
                if (t.children.empty() || !t.children[0]
                    || t.children[0]->kind != NodeKind::QualifiedName
                    || t.children[0]->children.empty()
                    || !t.children[0]->children.back()) return false;
                const Node& head = *t.children[0];
                const Declaration* pin = head.children.back()->resolved_decl;
                if (!pin) pin = head.resolved_decl;
                // `R::in<int>` for the `typename Q::template in<int>` of a parameter `Q`: only `R` has a pin.
                const Node* const before = !pin && head.children.size() > 1 ? head.children[head.children.size() - 2].get() : nullptr;
                if (before && (before->kind == NodeKind::TemplateId
                               || (before->resolved_decl && before->resolved_decl->kind == DeclKind::Type))) return true;
                return pin && pin->is_template && pin->owning_scope
                    && pin->owning_scope->kind == ScopeKind::Class;
            };
            if (member_template_head()) {
                if (TypePtr q = qualified_retry()) return q;
            }
            if (spell_ok) {
                for (const auto& cls : module_->classes) {
                    if (cls && cls->name == canonical) {
                        return a.struct_of(cls.get());
                    }
                }
            }
            // Default-arg fallback: `equal_to<>` style — the
            // TemplateArgList is empty (or shorter than the
            // primary's parameter list) but the template's
            // parameters carry defaults. Try rebuilding the
            // canonical name with those defaults filled in and
            // re-search the registry. Matches the instance the
            // batch instantiator created (it ran `build_mapping`
            // which already fills defaults).
            std::string canonical_with_defaults;
            if (canonicalize_template_id_with_defaults(
                    t, canonical_with_defaults)
                && canonical_with_defaults != canonical) {
                for (const auto& cls : module_->classes) {
                    if (cls && cls->name == canonical_with_defaults) {
                        return a.struct_of(cls.get());
                    }
                }
            }
            // Strip-defaults fallback (CB-167): when the regular
            // canonical carries a default-filled NESTED arg
            // (`queue<int, deque<int, allocator<int>>>`) but the
            // registry stored the instance with the bare nested form
            // (`queue<int, deque<int>>`), the two never match. This
            // asymmetry is a build_mapping timing artefact: the class
            // instance is spelled while its Container default
            // (`deque<int>`) is still bare, but the substituted
            // free-fn-template param's copy of that arg gets its own
            // defaults filled in before lower-type walks it. Re-spell
            // dropping the default-filled args and retry; the result is
            // mutation-independent and matches the registered name.
            std::string canonical_stripped;
            if (canonicalize_template_id_strip_filled(t, canonical_stripped)
                && canonical_stripped != canonical
                && canonical_stripped != canonical_with_defaults) {
                for (const auto& cls : module_->classes) {
                    if (cls && cls->name == canonical_stripped) {
                        return a.struct_of(cls.get());
                    }
                }
            }
            // #1175 round 2 — QUALIFIER-prefixed retry. Since the key
            // of a class template nested in a class-template INSTANCE
            // carries the outer instance (`Outer<int>::Box<int*>`, and
            // `qualify_class_names` puts the IR class on that same
            // string), a receiver whose declared type is WRITTEN
            // qualified must be spelled the same way or it cannot tell
            // `Outer<int>::Box<int*>` from `Outer<char>::Box<int*>` —
            // nor `Outer::Box<int*>` from `Other::Box<int*>` (#1176),
            // where the CB-206 suffix probe below matches BOTH and
            // gives up as ambiguous. The qualifier is right there in
            // the use site. Additive: every earlier probe has already
            // missed, so nothing that resolves today can move.
            if (TypePtr q = qualified_retry()) return q;
            // CB-206: outer-instance-prefixed retry. A nested
            // class template instantiated from an outer instance
            // body (e.g. `Iter<1>` inside `Wrap<int>`'s alias)
            // registers under the SUBSTITUTED-outer-prefix name
            // `Wrap<int>::Iter<1>`, while the TemplateId's
            // resolved_decl still points at the primary's nested
            // Iter, so `canonicalize_template_id` spells only the
            // bare `Iter<1>`. Walk `module_->classes` once and
            // accept any class whose name suffix matches the bare
            // canonical with a `::` join. Single-match wins;
            // ambiguity falls through. The check runs ONLY when
            // the bare canonical didn't already match — common
            // class lookups stay on the early-return fast path.
            if (spell_ok) {
                // CB-209: prefer the canonical joined with the
                // current scope's owning class. Disambiguates when
                // multiple outer instances share an inner member
                // (e.g. `vector<int>` and
                // `vector<int, allocator<int>>` both carry an
                // `iter<false>`) — the bare suffix-match below would
                // fall through as ambiguous.
                if (current_scope_) {
                    for (Scope* sc_walk = current_scope_;
                         sc_walk; sc_walk = sc_walk->parent) {
                        if (sc_walk->kind != ScopeKind::Class
                            || !sc_walk->ast_node) {
                            continue;
                        }
                        const Class* owner = nullptr;
                        for (const auto& cls : module_->classes) {
                            if (cls && cls->ast_back == sc_walk->ast_node) {
                                owner = cls.get();
                                break;
                            }
                        }
                        if (!owner) continue;
                        // #1037 — the instance the registry filed is
                        // keyed `Outer::Inner<args>` with a BARE owner
                        // (`Pos::Head` takes no #989 namespace
                        // prefix), while `owner->name` carries the
                        // full key since A6.
                        const std::string_view owner_leaf = owner->leaf;
                        std::string joined;
                        joined.reserve(owner_leaf.size() + 2 + canonical.size());
                        joined.append(owner_leaf);
                        joined.append("::");
                        joined.append(canonical);
                        for (const auto& cls : module_->classes) {
                            if (cls && cls->name == joined) {
                                return a.struct_of(cls.get());
                            }
                        }
                    }
                }
                const Class* suffix_hit = nullptr;
                bool suffix_ambig = false;
                std::string sep_canonical = "::" + canonical;
                for (const auto& cls : module_->classes) {
                    if (!cls) continue;
                    std::string_view nm = cls->name;
                    if (nm.size() <= sep_canonical.size()) continue;
                    if (nm.compare(nm.size() - sep_canonical.size(),
                                    sep_canonical.size(),
                                    sep_canonical) == 0) {
                        if (suffix_hit) {
                            suffix_ambig = true;
                            break;
                        }
                        suffix_hit = cls.get();
                    }
                }
                if (suffix_hit && !suffix_ambig) {
                    return a.struct_of(
                        const_cast<Class*>(suffix_hit));
                }
            }
            // Alias-peeled retry: when the canonical didn't
            // match, peel any NameRef/QualifiedName argument
            // through its resolver-pinned using-alias / typedef
            // (mirrors the spec-picker's alias hop) and retry
            // the lookup. Required for `numeric_limits<size_t>`
            // — the typedef `size_t = decltype(sizeof(0))`
            // standard-equivalent to `unsigned long`, and the
            // class registry holds `numeric_limits<unsigned
            // long int>`. Without the peel the lookup misses
            // and downstream calls (`numeric_limits<size_t>::
            // max()`) raise "method not found".
            if (t.children.size() >= 2 && t.children[1]
                && t.children[1]->kind == NodeKind::TemplateArgList) {
                auto peel_arg_alias =
                    [](const Node& n) -> const Node* {
                    const Declaration* d = n.resolved_decl;
                    if (!d && n.kind == NodeKind::QualifiedName
                        && !n.children.empty()
                        && n.children.back()) {
                        d = n.children.back()->resolved_decl;
                    }
                    if (!d || !d->ast_node) return nullptr;
                    const Node& ad = *d->ast_node;
                    if (ad.kind == NodeKind::UsingAliasDecl
                        && ad.children.size() >= 2
                        && ad.children[1]) {
                        return ad.children[1].get();
                    }
                    if (ad.kind == NodeKind::TypedefDecl
                        && ad.children.size() >= 2
                        && ad.children[0]) {
                        return ad.children[0].get();
                    }
                    return nullptr;
                };
                bool any_peeled = false;
                Node peeled_tid;
                peeled_tid.kind = NodeKind::TemplateId;
                peeled_tid.children.push_back(deep_copy(*t.children[0]));
                NodePtr peeled_args = std::make_unique<Node>();
                peeled_args->kind = NodeKind::TemplateArgList;
                for (const auto& arg : t.children[1]->children) {
                    if (!arg) continue;
                    const Node* peeled = nullptr;
                    if (arg->kind == NodeKind::NameRef
                        || arg->kind == NodeKind::QualifiedName) {
                        const Node* cur = arg.get();
                        for (int depth = 0; depth < 4; ++depth) {
                            const Node* next = peel_arg_alias(*cur);
                            if (!next || next == cur) break;
                            cur = next;
                            peeled = next;
                        }
                        // Decltype(sizeof(X)) → the target's size_t.
                        if (peeled
                            && peeled->kind == NodeKind::DecltypeExpr
                            && !peeled->children.empty()
                            && peeled->children[0]
                            && (peeled->children[0]->kind == NodeKind::SizeofExpr
                                 || peeled->children[0]->kind == NodeKind::SizeofType)) {
                            peeled_args->children.push_back(
                                semantics::size_t_type_node(
                                    *peeled, module_->target.info));
                            any_peeled = true;
                            continue;
                        }
                    }
                    if (peeled) {
                        peeled_args->children.push_back(deep_copy(*peeled));
                        any_peeled = true;
                    } else {
                        peeled_args->children.push_back(deep_copy(*arg));
                    }
                }
                if (any_peeled) {
                    peeled_tid.children.push_back(std::move(peeled_args));
                    std::string canonical_peeled;
                    if (canonicalize_template_id(peeled_tid, canonical_peeled)) {
                        for (const auto& cls : module_->classes) {
                            if (cls && cls->name == canonical_peeled) {
                                return a.struct_of(cls.get());
                            }
                        }
                        std::string canonical_peeled_def;
                        if (canonicalize_template_id_with_defaults(
                                peeled_tid, canonical_peeled_def)
                            && canonical_peeled_def != canonical_peeled) {
                            for (const auto& cls : module_->classes) {
                                if (cls && cls->name == canonical_peeled_def) {
                                    return a.struct_of(cls.get());
                                }
                            }
                        }
                    }
                }
            }
            // Alias-template inline expansion (NameRef- or
            // QualifiedName-headed): `remove_reference_t<int&>` or
            // `std::common_type_t<int, int>` — the head's resolved
            // declaration is a `UsingAliasDecl` with a template
            // decl. Substitute the alias body with the TemplateId's
            // args bound to the alias template's params and
            // recursively lower the result. Required for
            // `std::move`'s return type (`remove_reference_t<T>&&`)
            // and any other alias-template use site. The trailing
            // parameter pack form (`template<class... T> using
            // common_type_t = ...;`) routes the tail args through
            // `SubstitutionPackMap` so the body's `T...` expansions
            // see the correct pack contents. CB-29.
            const Declaration* leaf_alias_decl = nullptr;
            if (t.children.size() >= 2 && t.children[0]) {
                const Node& head = *t.children[0];
                const Declaration* probe = nullptr;
                if (head.kind == NodeKind::NameRef) {
                    probe = head.resolved_decl;
                } else if (head.kind == NodeKind::QualifiedName
                           && !head.children.empty()
                           && head.children.back()
                           && head.children.back()->kind
                                   == NodeKind::NameRef) {
                    probe = head.children.back()->resolved_decl;
                    if (!probe) probe = head.resolved_decl;
                }
                if (probe && probe->ast_node
                    && probe->ast_node->kind == NodeKind::UsingAliasDecl
                    && probe->template_decl_node) {
                    leaf_alias_decl = probe;
                }
            }
            if (leaf_alias_decl) {
                const Declaration* leaf_decl = leaf_alias_decl;
                const Node* tdecl_p =
                    leaf_decl->template_decl_node;
                if (tdecl_p->kind == NodeKind::TemplateDecl
                    && tdecl_p->children.size() >= 2) {
                    const Node& tdecl = *tdecl_p;
                    const Node& ad = *leaf_decl->ast_node;
                    if (ad.children.size() >= 2
                        && ad.children[1]) {
                        SubstitutionMap mapping;
                        SubstitutionPackMap pack_mapping;
                        std::vector<NodePtr> owned_defaults;
                        const Node& aparams = *tdecl.children[0];
                        const Node& aargs = *t.children[1];
                        if (aparams.kind == NodeKind::TemplateParamList
                            && aargs.kind == NodeKind::TemplateArgList) {
                            // Detect a trailing pack parameter
                            // (`template<class... T>`). The pack
                            // absorbs all args from its position to
                            // the end of the arg list — required
                            // for `common_type_t<T...>` whose body
                            // expands `T...` via PackExpansion in
                            // `typename common_type<T...>::type`.
                            std::size_t fixed = aparams.children.size();
                            const Node* pack_param = nullptr;
                            if (fixed > 0
                                && aparams.children.back()
                                && aparams.children.back()->is_pack) {
                                pack_param = aparams.children.back().get();
                                --fixed;
                            }
                            auto param_name = [](const Node& p) -> const Node* {
                                if (p.kind == NodeKind::TemplateTypeParam
                                    && !p.children.empty()
                                    && p.children[0]->kind == NodeKind::NameRef) {
                                    return p.children[0].get();
                                }
                                if (p.kind == NodeKind::TemplateNonTypeParam
                                    && p.children.size() >= 2
                                    && p.children[1]->kind == NodeKind::NameRef) {
                                    return p.children[1].get();
                                }
                                return nullptr;
                            };
                            for (std::size_t k = 0;
                                 k < fixed
                                    && k < aargs.children.size(); ++k) {
                                const Node* nm_node =
                                    param_name(*aparams.children[k]);
                                if (!nm_node) continue;
                                mapping[nm_node->text] =
                                    aargs.children[k].get();
                            }
                            // A parameter the use site leaves out takes
                            // its default, substituted with the bindings
                            // built so far ([temp.param]/15, the shared
                            // `fill_default_arg` core): `RT<T>` of
                            // `template<class T, class U = T> using RT =
                            // typename R<T, U>::type` is `R<T, T>`'s
                            // member, not `R<T, U>`'s with `U` unbound —
                            // in an instance (`RT<int>` as a function
                            // template's return type) that lowered to no
                            // type at all.
                            for (std::size_t k = aargs.children.size();
                                 k < fixed; ++k) {
                                const Node& p = *aparams.children[k];
                                const Node* nm_node = param_name(p);
                                const Node* dflt =
                                    ast_helpers::template_param_default(p);
                                if (!nm_node || !dflt) break;
                                NodePtr filled = fill_default_arg(
                                    *dflt, mapping, &pack_mapping, t,
                                    module_->target.info);
                                if (!filled) break;
                                mapping[nm_node->text] = filled.get();
                                owned_defaults.push_back(std::move(filled));
                            }
                            if (pack_param) {
                                const Node* pack_name = nullptr;
                                if (pack_param->kind == NodeKind::TemplateTypeParam
                                    && !pack_param->children.empty()) {
                                    pack_name = pack_param->children[0].get();
                                } else if (pack_param->kind == NodeKind::TemplateNonTypeParam
                                           && pack_param->children.size() >= 2) {
                                    pack_name = pack_param->children[1].get();
                                }
                                if (pack_name && pack_name->kind == NodeKind::NameRef) {
                                    auto& slot = pack_mapping[pack_name->text];
                                    for (std::size_t k = fixed;
                                         k < aargs.children.size(); ++k) {
                                        if (aargs.children[k]) {
                                            slot.push_back(aargs.children[k].get());
                                        }
                                    }
                                }
                            }
                        }
                        SubstitutionResult sr = substitute(
                            *ad.children[1], mapping, pack_mapping, module_->target.info);
                        // c6f4b r2 (R4a-b) — this is the THIRD
                        // alias-template expander (beside
                        // `try_reduce_alias_template_id` and
                        // `try_inline_alias_template`): its copy
                        // leaves the alias's definition context just
                        // the same, so it binds the same argument-less
                        // calls there (`declval<R&>()` in
                        // `decltype(rg::begin(declval<R&>()))`) —
                        // without it a member typed through the alias
                        // in a class-template INSTANCE lowered untyped
                        // while the same alias in `main` (reduced by
                        // the engine) was typed.
                        if (sr.ok && sr.tree && leaf_decl->owning_scope) {
                            bind_zero_arg_calls_at_definition(
                                *sr.tree, leaf_decl->owning_scope, st_);
                        }
                        // #2171 (N1) — keyed by the VALUES, as the
                        // engine's reduction and the request scan are.
                        if (sr.ok && sr.tree) {
                            semantics::evaluate_nttp_args_for_key_in(
                                *sr.tree, st_);
                        }
                        if (sr.ok && sr.tree) {
                            if (TypePtr peeled = lower_type(*sr.tree)) {
                                return peeled;
                            }
                        }
                        // `typename Rebind<A, U>::type`, a member of a specialization nobody made.
                        if (NodePtr named = try_reduce_alias_template_id(t, st_);
                            named && !tree_has_dependent_name_ref(*named)) {
                            if (TypePtr lowered = lower_type(*named)) return lowered;
                        }
                    }
                }
            }
            // Alias-template inline expansion at use site.
            // `Cls<X>::alias_template<U>` shape — when the
            // leaf names an alias template, substitute the
            // alias body with U bound from this TemplateId's
            // args AND any outer-class params bound from the
            // QualifiedName head's TemplateId args (the
            // alias body typically references the enclosing
            // class's params). Recursively lowers the
            // substituted target. Required for
            // `allocator_traits<A>::rebind_alloc<U>` and
            // similar member-alias-template use sites.
            if (t.children.size() >= 2
                && t.children[0]
                && t.children[0]->kind == NodeKind::QualifiedName) {
                const Node& head = *t.children[0];
                if (head.children.size() >= 2
                    && head.children.back()
                    && head.children.back()->kind == NodeKind::NameRef) {
                    const Node& leaf = *head.children.back();
                    const Declaration* leaf_decl = leaf.resolved_decl;
                    if (leaf_decl && leaf_decl->ast_node
                        && leaf_decl->ast_node->kind
                                == NodeKind::UsingAliasDecl
                        && leaf_decl->template_decl_node) {
                        const Node* tdecl_p =
                            leaf_decl->template_decl_node;
                        if (tdecl_p->kind == NodeKind::TemplateDecl
                            && tdecl_p->children.size() >= 2) {
                            const Node& tdecl = *tdecl_p;
                            const Node& ad = *leaf_decl->ast_node;
                            if (ad.children.size() >= 2
                                && ad.children[1]) {
                                SubstitutionMap mapping;
                                // Outer class-template
                                // substitution.
                                if (head.children.size() >= 2
                                    && head.children[0]->kind
                                            == NodeKind::TemplateId
                                    && head.children[0]->children.size() >= 2) {
                                    const Node& outer_tid =
                                        *head.children[0];
                                    const Node* outer_head =
                                        outer_tid.children[0].get();
                                    const Declaration* outer_primary = nullptr;
                                    if (outer_head) {
                                        if (outer_head->kind == NodeKind::NameRef) {
                                            outer_primary = outer_head->resolved_decl;
                                        } else if (outer_head->kind == NodeKind::QualifiedName) {
                                            outer_primary = outer_head->resolved_decl;
                                            if (!outer_primary
                                                && !outer_head->children.empty()
                                                && outer_head->children.back()) {
                                                outer_primary =
                                                    outer_head->children.back()->resolved_decl;
                                            }
                                        }
                                    }
                                    // Fallback: ordinary lookup
                                    // when the resolver didn't
                                    // pin. The outer_head names
                                    // a class template living in
                                    // some namespace scope.
                                    if (!outer_primary
                                        && outer_head
                                        && current_scope_) {
                                        std::vector<std::string_view> path;
                                        bool ok = true;
                                        if (outer_head->kind == NodeKind::NameRef) {
                                            path.push_back(outer_head->text);
                                        } else if (outer_head->kind == NodeKind::QualifiedName) {
                                            for (const auto& c : outer_head->children) {
                                                if (c->kind != NodeKind::NameRef) { ok = false; break; }
                                                path.push_back(c->text);
                                            }
                                        } else {
                                            ok = false;
                                        }
                                        if (ok && !path.empty()) {
                                            LookupRequest req;
                                            req.path = std::move(path);
                                            req.from_scope = current_scope_;
                                            req.kind = LookupKind::Ordinary;
                                            LookupResult res = lookup(st_, req);
                                            if (res.found_any()
                                                && !res.is_ambiguous) {
                                                for (const Declaration* dd : res.candidates) {
                                                    if (dd && dd->kind == DeclKind::Type
                                                        && dd->template_decl_node) {
                                                        outer_primary = dd;
                                                        break;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (outer_primary
                                        && outer_primary->template_decl_node) {
                                        const Node& otdecl =
                                            *outer_primary->template_decl_node;
                                        if (otdecl.kind == NodeKind::TemplateDecl
                                            && otdecl.children.size() >= 2) {
                                            const Node& oparams =
                                                *otdecl.children[0];
                                            const Node& oargs =
                                                *outer_tid.children[1];
                                            if (oparams.kind == NodeKind::TemplateParamList
                                                && oargs.kind == NodeKind::TemplateArgList) {
                                                for (std::size_t k = 0;
                                                     k < oparams.children.size()
                                                        && k < oargs.children.size(); ++k) {
                                                    const Node& p = *oparams.children[k];
                                                    const Node* nm_node = nullptr;
                                                    if (p.kind == NodeKind::TemplateTypeParam
                                                        && !p.children.empty()
                                                        && p.children[0]->kind == NodeKind::NameRef) {
                                                        nm_node = p.children[0].get();
                                                    } else if (p.kind == NodeKind::TemplateNonTypeParam
                                                               && p.children.size() >= 2
                                                               && p.children[1]->kind == NodeKind::NameRef) {
                                                        nm_node = p.children[1].get();
                                                    }
                                                    if (!nm_node) continue;
                                                    mapping[nm_node->text] =
                                                        oargs.children[k].get();
                                                }
                                            }
                                        }
                                    }
                                }
                                // Alias-template own params.
                                const Node& aparams = *tdecl.children[0];
                                const Node& aargs = *t.children[1];
                                if (aparams.kind == NodeKind::TemplateParamList
                                    && aargs.kind == NodeKind::TemplateArgList) {
                                    for (std::size_t k = 0;
                                         k < aparams.children.size()
                                            && k < aargs.children.size(); ++k) {
                                        const Node& p = *aparams.children[k];
                                        const Node* nm_node = nullptr;
                                        if (p.kind == NodeKind::TemplateTypeParam
                                            && !p.children.empty()
                                            && p.children[0]->kind == NodeKind::NameRef) {
                                            nm_node = p.children[0].get();
                                        } else if (p.kind == NodeKind::TemplateNonTypeParam
                                                   && p.children.size() >= 2
                                                   && p.children[1]->kind == NodeKind::NameRef) {
                                            nm_node = p.children[1].get();
                                        }
                                        if (!nm_node) continue;
                                        mapping[nm_node->text] =
                                            aargs.children[k].get();
                                    }
                                }
                                SubstitutionPackMap empty_packs;
                                SubstitutionResult sub =
                                    substitute(*ad.children[1],
                                                mapping, empty_packs, module_->target.info);
                                if (sub.ok && sub.tree) {
                                    return lower_type(*sub.tree);
                                }
                            }
                        }
                    }
                }
            }
            // CB-166 — class-template TemplateId with no matching
            // concrete instance in the registry (typically because
            // a dependent default-arg like
            // `typename traits<B>::value_type` couldn't be folded to
            // a stable canonical key). Fall back to the PRIMARY
            // template's IR Class so the surrounding code (var-decl
            // ctor-call dispatch, member-access lowering) at least
            // has a Struct type to work with. Fields stay `?`-typed
            // — same shape as the 1-arg case already in use across
            // class-template clients.
            if (t.children.size() >= 2 && t.children[0]) {
                const Node& head = *t.children[0];
                const Declaration* probe = nullptr;
                std::string_view head_text;
                if (head.kind == NodeKind::NameRef) {
                    probe = head.resolved_decl;
                    head_text = head.text;
                } else if (head.kind == NodeKind::QualifiedName
                           && !head.children.empty()
                           && head.children.back()
                           && head.children.back()->kind
                                   == NodeKind::NameRef) {
                    probe = head.children.back()->resolved_decl;
                    if (!probe) probe = head.resolved_decl;
                    head_text = head.children.back()->text;
                }
                if (probe && probe->ast_node
                    && probe->ast_node->kind == NodeKind::ClassDecl) {
                    // #1037 — the primary's Declaration is in hand, so
                    // ask `class_ast_to_ir_` (the IDENTITY map
                    // `collect_classes` filled) instead of re-finding
                    // the class by its name: since A6 the ir::Class
                    // carries the qualified registry key
                    // (`ch::time_point`) while `probe->name` is the
                    // bare identifier, and the old string compare
                    // silently stopped matching.
                    auto pit = class_ast_to_ir_.find(
                        NodeKey{probe->ast_node});
                    if (pit != class_ast_to_ir_.end() && pit->second) {
                        return a.struct_of(pit->second);
                    }
                    const std::string_view primary_name =
                        probe->name;
                    for (const auto& cls : module_->classes) {
                        if (cls && cls->leaf == primary_name) {
                            return a.struct_of(cls.get());
                        }
                    }
                }
                // CB-170 — resolver-pin missing on the TemplateId
                // head (typically in an instantiated ctor body
                // where the substitute pass copies the AST but
                // doesn't pin decls). Fall back to a by-name search
                // in `module_->classes` for any class whose name
                // matches the head text. Picks up the primary IR
                // Class (whose name is the bare template-head
                // identifier) when one exists.
                if (!head_text.empty()) {
                    for (const auto& cls : module_->classes) {
                        // #1037 — `head_text` is the bare identifier
                        // the AST spells; `Class::name` is the
                        // qualified key.
                        if (cls && cls->leaf == head_text) {
                            return a.struct_of(cls.get());
                        }
                    }
                }
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}

// Build a canonical "Name<arg, arg, …>" string for a TemplateId
// whose args have already been folded to literals (or NameRef
// type-name leaves). Returns false on a shape we don't recognise.
bool Lowerer::canonicalize_template_id_with_defaults(const Node& tid,
                                             std::string& out) {
    // #1049 A4 — the shared engine under `canonical::ir_fill()`. The
    // 62-line copy that lived here is gone; its deviations from the
    // registry key are `Contract` data: `Defaults::Fill` with
    // `FillGap::Exact` (walk the PRIMARY's parameter list, take the
    // arg or its default at every position, fail on more args than
    // parameters), `head_verbatim` +
    // `Path::LeafHead` (the head is the leaf's raw text, matching
    // `canonicalize_template_id`'s bare-leaf branch). This copy never
    // fell back (`Fallback::Fail`) and found its primary through the
    // old `template_decl_of_head` (`FillHead::LeafTypeDecl`: leaf
    // NameRef whose Declaration is a `DeclKind::Type`); A9e retired
    // BOTH data on a byte-identical capture A/B, so the engine's own
    // answers apply.
    // The copy also filled the TOP level only, handing its args to
    // the plain hooked `spell_arg`; that was `DefaultsAt::TopOnly`,
    // retired in A9b on a byte-identical capture A/B.
    // ENTRY `Pos::Head`, and it is REQUIRED, not incidental:
    // `Path::LeafHead` keys off `top == (pos == Pos::Head)`. The copy
    // had no non-TemplateId leg (it
    // returned false), and both call sites pass a TemplateId (A4
    // round 2 entry-position audit).
    return canonical::spell(tid, canonical::ir_fill(module_->target.info), out,
                            canonical::Pos::Head);
}

bool Lowerer::canonicalize_template_id(const Node& tid, std::string& out) {
    return canonicalize_template_id(tid, out, /*preserve_ns=*/false);
}

bool Lowerer::canonicalize_template_id(const Node& tid, std::string& out,
                               bool preserve_ns) {
    if (tid.children.size() < 2) return false;
    const Node& head = *tid.children[0];
    // #1347 — the key's own head carries its declaring NAMESPACE. This
    // is the one hand-rolled head frame left outside the engine, and it
    // has to spell the string `spell_canonical` filed or every IR-side
    // class lookup for a namespaced template misses: the field of
    // `Box<b::Tr<char>>` typed `(Struct Tr<char>)` was the OTHER
    // namespace's instance. The prefix is `canonical::`'s, so a
    // `::std` head and a class-NESTED one decline here exactly as they
    // decline at the key.
    const bool ns_prefixed = canonical::spell_head_ns_prefix(head, out);
    if (head.kind == NodeKind::NameRef) {
        out.append(head.text.data(), head.text.size());
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()->kind == NodeKind::NameRef) {
        // `Outer<args>::Inner` member-template use: spell the
        // qualifier's primary template name (`Outer::Inner`)
        // rather than the instance-mangled form. The
        // instantiator's member-template canonicalisation uses
        // the PRIMARY's enclosing class name as the prefix, so
        // the lookup names line up. Namespace-qualified shapes
        // (`std::less<int>`) keep spelling just the leaf —
        // EXCEPT when `preserve_ns` is on, which mirrors the
        // instantiator's spelling for nested TemplateId args:
        // `allocator_traits<std::allocator<int>>` is registered
        // with the `std::` prefix on the inner arg.
        if (head.children.size() >= 2
            && head.children[0]->kind == NodeKind::TemplateId
            && !head.children[0]->children.empty()
            && head.children[0]->children[0]
            && head.children[0]->children[0]->kind
                    == NodeKind::NameRef) {
            const Node& outer_name =
                *head.children[0]->children[0];
            out.append(outer_name.text.data(),
                        outer_name.text.size());
            out += "::";
        } else if (preserve_ns && !ns_prefixed) {
            // Walk all prefix NameRefs (the namespace
            // segments) before the leaf. #1347 — skipped when the
            // declaration already supplied the namespace path, which
            // would otherwise be spelled twice (`a::a::Tr`).
            for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
                const auto& c = head.children[i];
                if (!c || c->kind != NodeKind::NameRef) {
                    return false;
                }
                out.append(c->text.data(), c->text.size());
                out += "::";
            }
        }
        const Node& leaf = *head.children.back();
        out.append(leaf.text.data(), leaf.text.size());
    } else {
        return false;
    }
    const Node& args = *tid.children[1];
    if (args.kind != NodeKind::TemplateArgList) return false;
    const target::TargetInfo& ti = module_->target.info;
    out.push_back('<');
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        if (i > 0) out.append(", ");
        // As the registry spells it: `W<(int*)nullptr>` is `W<nullptr>`
        // where the parameter is a pointer.
        const auto of = canonical::parameter_of_argument(head, args, i);
        if (of.param && canonical::spell_nttp_argument(*args.children[i], *of.param, out, ti, of.type_binding))
            continue;
        const std::size_t pre = out.size();
        if (!spell_arg(*args.children[i], out)) return false;
        canonical::respell_enumerator_by_value(out, pre, of.param, of.type_binding, ti);
    }
    out.push_back('>');
    return true;
}

bool Lowerer::spell_arg(const Node& a, std::string& out) {
    // Thin wrapper over the shared `canonical::spell` helper (see
    // `semantics/canonical_name.h`). Nested TemplateId args
    // preserve namespace prefix naturally — `canonical::spell`
    // walks QualifiedName-headed TemplateIds child-by-child, so
    // `allocator_traits<std::allocator<int>>` keeps the inner
    // `std::`.
    //
    // The TOP-LEVEL `canonicalize_template_id` keeps its own
    // head-stripping logic (the registry buckets instances under
    // the bare leaf name), so this wrapper is only used for ARG
    // positions reached from `canonicalize_template_id`.
    //
    // CB-212: route through the same alias-template reduction
    // hook the instantiator's `spell_canonical` uses so the
    // lookup-side canonical (built here for `module_->classes`
    // matches) agrees with the registration-side canonical.
    // Without the hook, lookups for
    // `pair<decay_t<int>, decay_t<int>>` spell verbatim, miss
    // the registered `pair<int, int>`, and fall into the
    // primary's body — observed as a SEGV on every test that
    // uses `make_pair` with non-reference args.
    auto hook = alias_reduce_hook(st_);
    const std::size_t pre = out.size();
    if (NodePtr reduced = hook(a)) {
        if (canonical::spell(*reduced, out, module_->target.info) && out.size() > pre) {
            return true;
        }
        out.resize(pre);
    }
    return canonical::spell(a, out, module_->target.info);
}

// #1049 A4 — CB-167's strip-defaults canonical is the shared engine
// under `canonical::ir_strip()`. The two functions were ONE contract
// split in half (`_strip_filled` for the key's own TemplateId,
// `spell_arg_strip_filled` for everything below it). The split was
// `Contract::DefaultsAt::NestedOnly` — the TOP-level args all kept,
// the recursion dropping any nested argument the instantiator
// default-filled — and A9b retired that datum on a byte-identical
// 1492-unit + 230-std capture A/B: the strip now runs at every depth,
// top included. `head_verbatim` + `Path::LeafHead` is the two
// halves' head rule: the top head is the bare leaf the registry
// buckets under, a nested head keeps its whole `a::b::leaf` chain so
// namespaced inner args (`std::allocator<int>`) key the way they were
// registered. The pair's last asymmetry — an unspellable verbatim
// head failed the top-level call outright and fell back to the plain
// `canonical::spell` below it (`Fallback::FailAtHead`) — was A9e's
// third retirement: it rejoined two C++ functions that are ONE
// contract, which is a call shape, not a spelling.
bool Lowerer::spell_arg_strip_filled(const Node& a, std::string& out) {
    // ENTRY `Pos::Arg`: the copy's non-TemplateId leg was
    // `canonical::spell(a, out)`, i.e. `Pos::Arg`, and this half only
    // ever sees ARG nodes (A4 round 2 entry-position audit).
    return canonical::spell(a, canonical::ir_strip(module_->target.info), out,
                            canonical::Pos::Arg);
}

bool Lowerer::canonicalize_template_id_strip_filled(const Node& tid,
                                                    std::string& out) {
    // ENTRY `Pos::Head`, REQUIRED: `Path::LeafHead` truncates the
    // key's own head by testing `pos == Pos::Head` (A4 round 2
    // entry-position audit).
    return canonical::spell(tid, canonical::ir_strip(module_->target.info), out,
                            canonical::Pos::Head);
}

const Declaration* Lowerer::resolve_class_decl(const Node& name) {
    // Unqualified NameRef: walk the scope chain ourselves so a
    // class scope's ctor declarations (registered under the
    // class's own name by `register_ctor_or_dtor`) don't shadow
    // the class type itself living in the enclosing scope. The
    // method-body case is the trigger — `current_scope_` is the
    // method's Function scope, `walk_chain` stops at the inner
    // class scope on the ctor hit, and the type-filter then
    // finds nothing. Mirrors the injected-class-name lookup
    // semantics of [class.pre]/2 at the type-resolution layer
    // without registering a second Declaration in class_scope
    // (which would re-enter the template instantiator for self-
    // referential template bodies and never terminate).
    //
    // Forward + body redeclaration handling: when a class is
    // first forward-declared (`class S;`) and later defined
    // (`class S { … };`) in the same scope, both create
    // separate Declarations sharing the same name. Pick the
    // body-bearing one so downstream `Class::fields` /
    // `find_method` walks see the full member set. Without
    // this, friend bodies referencing class fields (`a.v` on
    // an `S` operand) fail field lookup when the forward Decl
    // (empty class scope) wins the find_direct bucket race.
    auto has_class_body = [](const Declaration* d) -> bool {
        if (!d || !d->ast_node) return false;
        if (d->ast_node->kind != NodeKind::ClassDecl) return false;
        for (const auto& c : d->ast_node->children) {
            if (c && c->kind == NodeKind::ClassBody) return true;
        }
        return false;
    };
    // #1026 — `tu` is the asking TU (`NodePayload::tu_index`, 0 in every
    // single-TU run). The unnamed namespaces of ALL the TUs of a
    // `--program` build share ONE Scope on purpose (scope_builder.cpp
    // :737, #763/#798), so this by-name walk sees BOTH TUs' `namespace {
    // struct Tok; }` in one bucket and, without the filter, hands every
    // TU the first one registered. Name lookup already refuses that
    // (lookup.cpp:71); this walk is the IR-side copy that did not, and
    // the #989 pin-vs-walk tie-break below cannot separate them either
    // because their `owning_scope` is literally the same object.
    // `decl_visible_in_tu` stands down whenever either side is 0, so a
    // single-TU run is unchanged.
    const std::uint32_t asking_tu = name.tu_index;
    auto pick_best_class = [&](const std::vector<Declaration*>& hits,
                               std::uint32_t tu) -> const Declaration* {
        const Declaration* fallback = nullptr;
        for (const Declaration* d : hits) {
            if (d->kind != DeclKind::Type
                || !d->ast_node
                || d->ast_node->kind != NodeKind::ClassDecl) continue;
            if (!decl_visible_in_tu(d, tu)) continue;
            if (has_class_body(d)) return d;
            if (!fallback) fallback = d;
        }
        return fallback;
    };
    // #1259 — [class.pre]/2, the INJECTED-CLASS-NAME of a class template
    // INSTANCE. Inside `C<int>`'s own members the bare template name `C`
    // denotes `C<int>`, but nothing in the instance's class scope is
    // registered under `C`: the instance Declaration is filed at
    // NAMESPACE scope under its full spelling (`Decl Type C<int>
    // specialization`), and the only `C` the class scope carries is the
    // constructor, which `pick_best_class` skips as a Function. The scope
    // walk below therefore left the class scope, reached namespace scope
    // and hit the PRIMARY template's ClassDecl — a Declaration with no
    // `ir::Class`, so `lower_type` returned null. `substitute()` masks
    // this for most type positions by rewriting the bare name to the
    // `C<int>` TemplateId, but only where its `parent_is_type_shape` /
    // decl-type-slot detectors fire, so the positions it misses fell
    // through: `new C(v)` (the NewExpr type slot is not in the list, and
    // the resolver then pins the name to the CTOR) and the return type
    // `C&` of a MEMBER-TEMPLATE instance (whose own substitution carries
    // only the member's parameters, not the enclosing class's injected
    // map, leaving the name pinned to the primary). Answering the
    // injected-class-name from the class scope itself fixes every type
    // position at once and needs no second copy of "which slots are type
    // slots".
    auto injected_class_name_of = [](std::string_view full,
                                     std::string_view nm) {
        // `C<int>` / `C<int, A<int>>` — the instance spelling is the
        // template name followed by the argument list. `full == nm`
        // (a plain class, or an explicit specialization filed under
        // the bare name) is already answered by `find_direct`.
        return full.size() > nm.size()
               && full.compare(0, nm.size(), nm) == 0
               && full[nm.size()] == '<';
    };
    if (name.kind == NodeKind::NameRef) {
        const std::string_view nm = name.text;
        const Declaration* walk_hit = nullptr;
        // The walk follows unqualified lookup's chain, closure edge
        // included: a lambda body naming `Node` inside `S<long>::run`
        // means `S<long>::Node`, not a same-named global the closure's
        // namespace-scope `parent` reaches first. The edge's three rules
        // — template stop, capture filter, and a declaration written
        // AFTER the lambda being invisible — are lookup's own
        // (`LambdaEdgeWalk`, lookup.h), shared with `walk_chain`: without
        // the third, `[]{ Node n; }` followed by a local `struct Node`
        // took the LATER local class. This walk cannot just ask
        // `walk_chain` for the name: it skips NON-type hits (a ctor
        // registered under its class's name, a same-named variable) and
        // coalesces a forward declaration with its definition
        // (`pick_best_class`), where lookup stops at the first bucket.
        LambdaEdgeWalk edge;
        std::vector<Declaration*> visible;
        for (const Scope* s = current_scope_ ? current_scope_ : &st_.root();
             s; s = edge.next(s)) {
            if (edge.skips(s)) continue;
            // The injected-class-name is a member of the class
            // ([class.pre]/2) and is checked BEFORE the by-name bucket:
            // a class may not declare a member with its own name, so
            // there is nothing at this scope for it to shadow.
            if (s->kind == ScopeKind::Class
                && s->owning_decl
                && s->owning_decl->kind == DeclKind::Type
                && s->owning_decl->ast_node
                && s->owning_decl->ast_node->kind == NodeKind::ClassDecl
                && injected_class_name_of(s->owning_decl->name, nm)) {
                walk_hit = s->owning_decl;
                break;
            }
            const auto* hit = s->find_direct(nm);
            if (!hit) continue;
            if (edge.filters(s)) {
                visible.clear();
                for (Declaration* d : *hit) {
                    if (!edge.hides(s, d)) visible.push_back(d);
                }
                hit = &visible;
            }
            if (const Declaration* d = pick_best_class(*hit, asking_tu)) {
                walk_hit = d;
                break;
            }
            // Non-type hit at this scope — keep walking upward.
        }
        // CB-205: when the NameRef carries a pinned `resolved_decl`
        // for a type alias / typedef, prefer it over the scope-
        // chain walk's hit. The walk shadows the pinned Decl with
        // any same-named class reachable from `current_scope_` —
        // catastrophic when an `auto`-deduced local's type slot
        // was pinned to (e.g.) `vector<int>::iterator` (a
        // member-typedef of vector) but a nested `iterator` class
        // lives in the enclosing class scope. Aliases are safe to
        // trust because their target type is chased recursively
        // below; for raw class hits the walk's result is still
        // preferred so the forward-vs-body coalescing logic in
        // `pick_best_class` keeps working.
        if (name.resolved_decl
            && name.resolved_decl->ast_node
            && (name.resolved_decl->ast_node->kind == NodeKind::UsingAliasDecl
                || name.resolved_decl->ast_node->kind == NodeKind::TypedefDecl)) {
            return name.resolved_decl;
        }
        // #989 — the walk above matches by NAME, and under
        // `--program` a template instance's body is re-rooted at the
        // GLOBAL scope: `current_scope_` there is the instance's own
        // class scope whose parent chain is global, so a field type
        // the resolver already pinned to `driver::Token` loses to a
        // `Token` some other TU declared at global scope, and the
        // instance silently takes the other class's fields. Trust the
        // pin whenever it names a class living in a DIFFERENT scope
        // from the walk's hit — two scopes means two entities. Same
        // scope is left to the walk on purpose: that is the
        // forward-declaration / definition pair `pick_best_class`
        // exists to coalesce, and the pin may be the body-less half.
        const auto pin_scope_is_trustworthy = [](const Scope* sc) {
            return sc && sc->kind != ScopeKind::Class;
        };
        if (walk_hit && name.resolved_decl
            && name.resolved_decl != walk_hit
            && name.resolved_decl->kind == DeclKind::Type
            && name.resolved_decl->owning_scope != walk_hit->owning_scope
            // A pin into a CLASS scope is a different animal and stays
            // with the walk: inside a template instance the resolver's
            // pin routinely points at the UN-instantiated template's
            // member (`vector<bool>`'s nested `class reference`,
            // std/vector:808) while the walk correctly finds the
            // INSTANCE's own copy, and preferring the pin there hands
            // back a Declaration with no ir::Class — the
            // `reference(_data + i)` call at std/vector:871 then fails
            // to lower. #1910 — a member class of a CONCRETE class is
            // no such copy: the pin is the one entity, and the walk's
            // by-name hit from a use site (`auto r = g.q();` in `main`
            // typed through `G::Q q();`'s bare `Q`) can be a
            // namespace-scope `::Q`.
            && (pin_scope_is_trustworthy(name.resolved_decl->owning_scope)
                || scope_pred::is_concrete_member_class(name.resolved_decl))
            && name.resolved_decl->ast_node
            && name.resolved_decl->ast_node->kind == NodeKind::ClassDecl) {
            // Re-run the forward-vs-body coalescing inside the pinned
            // declaration's OWN scope, so a pin that landed on
            // `struct Token;` still yields the defining declaration.
            if (const auto* sib =
                    name.resolved_decl->owning_scope->find_direct(nm)) {
                if (const Declaration* best = pick_best_class(*sib, asking_tu)) {
                    return best;
                }
            }
            return name.resolved_decl;
        }
        if (walk_hit) return walk_hit;
        // Scope-chain fallback when the name isn't reachable from
        // the current scope (e.g. `std::strong_ordering` NameRef
        // appearing as the deduced type of a local in `main`,
        // where unqualified `strong_ordering` doesn't resolve).
        // The resolver pinned `resolved_decl` at phase-1 lookup
        // through the original qualified-name expression — trust
        // it. Two flavours:
        //   * pinned at the class Type Decl → use as-is, but
        //     prefer the body-bearing sibling if forward.
        //   * pinned at a ctor Function whose `owning_scope` is
        //     a Class (the in-class ctor declaration). The
        //     resolver sometimes lands on a same-named ctor
        //     when both the class type and its ctor share the
        //     identifier. Step out to the owning class scope's
        //     owning_decl which IS the class Type Decl.
        if (name.resolved_decl
            && name.resolved_decl->ast_node) {
            const Declaration* d = name.resolved_decl;
            if (d->kind == DeclKind::Function
                && d->owning_scope
                && d->owning_scope->kind == ScopeKind::Class
                && d->owning_scope->owning_decl) {
                const Declaration* owner =
                    d->owning_scope->owning_decl;
                if (owner->kind == DeclKind::Type
                    && owner->ast_node
                    && owner->ast_node->kind
                        == NodeKind::ClassDecl) {
                    // Step out to the owning class ONLY when the pinned
                    // function is a CONSTRUCTOR — a ctor shares its
                    // class's name, so a NameRef pinned at it in a type
                    // context (`S` used as a type where lookup landed
                    // on `S::S`) denotes the class itself.
                    //
                    // CB-158: a regular member function whose name
                    // coincides with a TYPE in the enclosing namespace
                    // (`chrono::year year() const` inside
                    // `year_month_day`, declared in `namespace
                    // chrono`) must NOT collapse to the owning class.
                    // The resolver pins the bare param type `year` to
                    // the member function (it shadows the namespace
                    // type at class scope), but as a type it denotes
                    // `chrono::year`. Find that by walking the class's
                    // ENCLOSING scope chain for a same-named Type. With
                    // the old unconditional step-out, the
                    // `year_month_day(year, month, day)` ctor's params
                    // all lowered to `year_month_day`, so paren-init
                    // `ymd(y, m, d)` failed `pick_constructor`.
                    const bool fn_is_ctor = (d->name == owner->name);
                    if (fn_is_ctor) {
                        if (has_class_body(owner)) return owner;
                        if (owner->owning_scope) {
                            const auto* hit =
                                owner->owning_scope->find_direct(
                                    name.text);
                            if (hit) {
                                if (const Declaration* better =
                                        pick_best_class(*hit, asking_tu)) {
                                    return better;
                                }
                            }
                        }
                        return owner;
                    }
                    // Non-ctor member fn shadowing a type: resolve the
                    // type from the owning class's enclosing scope
                    // chain (skips the class scope where the member fn
                    // lives).
                    for (const Scope* s = owner->owning_scope; s;
                         s = s->parent) {
                        const auto* hit = s->find_direct(name.text);
                        if (!hit) continue;
                        if (const Declaration* better =
                                pick_best_class(*hit, asking_tu)) {
                            return better;
                        }
                    }
                    return nullptr;
                }
            }
            if (d->kind == DeclKind::Type
                && d->ast_node->kind == NodeKind::ClassDecl) {
                if (has_class_body(d)) return d;
                if (d->owning_scope) {
                    const auto* hit =
                        d->owning_scope->find_direct(name.text);
                    if (hit) {
                        if (const Declaration* better =
                                pick_best_class(*hit, asking_tu)) {
                            return better;
                        }
                    }
                }
                return d;
            }
        }
        return nullptr;
    }
    // CB-211: CRTP base shape `Derived : Base<Args>` — resolve the
    // TemplateId-shaped base by lowering it as a type, then walking
    // back from the resulting class to its Declaration via the
    // class scope's `owning_decl`. Without this branch the base
    // returned null and `Class::bases` lost the inheritance link,
    // so member calls (`d.hello()`) failed `find_method` and ADL
    // couldn't reach hidden friends on the base.
    if (name.kind == NodeKind::TemplateId) {
        TypePtr ty = lower_type(name);
        if (ty && ty->kind == TypeKind::Struct
            && ty->class_def && ty->class_def->ast_back) {
            const Scope* sc = st_.scope_for(ty->class_def->ast_back);
            if (sc && sc->owning_decl) return sc->owning_decl;
        }
        return nullptr;
    }
    std::vector<std::string_view> path;
    if (name.kind == NodeKind::QualifiedName) {
        for (const auto& c : name.children) {
            if (c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current_scope_ ? current_scope_ : &st_.root();
    req.kind = LookupKind::Ordinary;
    // #1270 — a MULTI-component `::ns::B` must start at the global
    // namespace, exactly like every other request built from a name
    // node (#1242's helper pair, #1253's eight builders). Without
    // this the walk starts at `current_scope_` and a nested
    // `O::ns::B` twin answers a base clause / member type that
    // `--dump-resolved-ast` already pins right. The helper leaves an
    // unstamped node completely alone and keeps `req.tu` at the name
    // node's own TU (#798), which is what `asking_tu` sets below —
    // hence the call comes FIRST and the `req.tu` line still wins.
    apply_global_qualifier(st_, name, req);
    // #1026 round 2 — tell lookup which TU is asking, the same datum
    // the NameRef walk above filters with. A qualified TU-local class
    // (`inner::Tok` inside `namespace { namespace inner { … } }`) lives
    // in a namespace scope every TU re-opened into ONE, so an unasked
    // lookup hands back whichever TU registered first and the filter
    // below then deletes it, leaving the field untyped.
    req.tu = asking_tu;
    // #1459 item 1 — the PIN is the fallback, as it already is on the
    // NameRef leg (#989 / CB-205). The walk above re-runs ORDINARY
    // lookup from `current_scope_`, and inside a template INSTANCE
    // that scope's parent chain is the namespace the instance was
    // PARKED in, not the one the argument was WRITTEN in: an argument
    // written `Inner::Match` inside `namespace out_a` substitutes into
    // `NBox<out_a::Inner::Match>`'s body verbatim, where `Inner` names
    // nothing, so the field lowered to `(Field val ?)` and every
    // `b.val.x` became `Placeholder "member-access on non-class
    // type"`. The resolver already stamped the whole path at phase 1
    // (`(QualifiedName -> Match@2:34 (NameRef Inner -> Inner@2:19)
    // …)`), so the answer is on the node.
    //
    // A strict WIDENING: it runs only where this function returned
    // NULL — a lookup that found nothing, an AMBIGUOUS one, or a
    // candidate set with no class in it — so every path that already
    // resolved keeps the walk's answer, pin or no pin. The
    // forward-vs-body coalescing is re-run in the pinned
    // declaration's own scope for the same reason the NameRef leg
    // does it: the pin may be the body-less half of a
    // forward-declaration pair.
    const auto pinned_class_of_path = [&]() -> const Declaration* {
        const Declaration* d = nullptr;
        if (!name.children.empty() && name.children.back()) {
            d = name.children.back()->resolved_decl;
        }
        if (!d) d = name.resolved_decl;
        if (!d || d->kind != DeclKind::Type || !d->ast_node
            || d->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
        if (!has_class_body(d) && d->owning_scope) {
            if (const auto* sib = d->owning_scope->find_direct(d->name)) {
                if (const Declaration* best =
                        pick_best_class(*sib, asking_tu)) {
                    return best;
                }
            }
        }
        return d;
    };
    LookupResult res = lookup(st_, req);
    if (!res.found_any() || res.is_ambiguous) {
        return pinned_class_of_path();
    }
    std::vector<Declaration*> hits;
    hits.reserve(res.candidates.size());
    for (const Declaration* d : res.candidates) {
        hits.push_back(const_cast<Declaration*>(d));
    }
    const Declaration* const best = pick_best_class(hits, asking_tu);
    const Declaration* const pin = pinned_class_of_path();
    if (!best) return pin;
    // `auto x = a::make();` in `namespace b`, with `detail::X make();` in `a` and a `detail::X` in
    // both: the class is that of the pin.
    const bool elsewhere = pin && !pin->is_template && !pin->is_dependent && pin->owning_scope != best->owning_scope
        && pin->owning_scope && pin->owning_scope->kind == ScopeKind::Namespace;
    return elsewhere ? pin : best;
}

}  // namespace detail
}  // namespace ir
