#include "ir/exception_rules.h"

#include <vector>

namespace ir {

namespace {

// Every `to` subobject below a `c` that is `acc` bytes from the virtual
// base `vb` (null: from the object itself). A virtual base is one
// subobject however many ways lead to it.
void base_paths(const Class* c, const Class* to, const Class* vb, std::int64_t acc,
                std::vector<BasePath>& out, int depth = 0) {
    if (!c || depth > 64) return;
    if (c == to) {
        for (const BasePath& p : out)
            if (p.vbase == vb && p.rest == acc) return;
        out.push_back({true, vb, acc});
        return;
    }
    const std::vector<std::int64_t>& offsets = c->layout.record.base_offsets;
    std::size_t j = 0;
    for (std::size_t i = 0; i < c->bases.size(); ++i) {
        const Class* b = c->bases[i];
        if (!b) continue;
        const std::int64_t at = j < offsets.size() ? offsets[j] : -1;
        ++j;
        if (i < c->base_is_virtual.size() && c->base_is_virtual[i]) base_paths(b, to, b, 0, out, depth + 1);
        else if (at >= 0) base_paths(b, to, vb, acc + at, out, depth + 1);
    }
}

// Through public bases only: a public base of a private one is not
// accessible from the derived class either.
bool is_public_base_of(const Class* base, const Class* derived) {
    if (!base || !derived) return false;
    if (base == derived) return true;
    for (std::size_t i = 0; i < derived->bases.size(); ++i) {
        // (a class without access data: public)
        const bool pub = i >= derived->base_is_public.size() || derived->base_is_public[i];
        if (pub && is_public_base_of(base, derived->bases[i])) return true;
    }
    return false;
}

// "a public unambiguous base"; a class without a layout has no paths.
bool converts_to_base(const Class* from, const Class* to) {
    if (from == to) return true;
    if (!is_public_base_of(to, from)) return false;
    std::vector<BasePath> all;
    base_paths(from, to, nullptr, 0, all);
    return all.size() < 2;
}

// May a thrown pointer whose pointee levels carry the cv bits `t`
// (`Type::exc_cv`) reach a handler whose levels carry `h`? Through a
// qualification conversion ([conv.qual]/3) when `deep`: no level loses a
// qualifier, and a level that gains one has const at every level before it
// (`int**` reaches `const int* const*`, never `const int**`). Only level 0
// counts when a conversion to a base or to `void*` replaced the pointee. An
// unread chain checks nothing.
bool pointee_cv_reaches(std::uint32_t t, std::uint32_t h, bool deep) {
    if (t == kExcCvUnknown || h == kExcCvUnknown) return true;
    for (unsigned k = 0; k < 16; ++k) {
        const std::uint32_t tk = (t >> (2 * k)) & 3u, hk = (h >> (2 * k)) & 3u;
        if (tk & ~hk) return false;
        if (!deep) return true;
        if (tk != hk)
            for (unsigned j = 0; j < k; ++j)
                if (!((h >> (2 * j)) & 1u)) return false;
    }
    return true;
}

TypePtr carrier(TypePtr t) { return t && t->exc_cv_of ? t->exc_cv_of : t; }

bool is_object_pointer(TypePtr t) {
    return t && t->kind == TypeKind::Pointer && !t->member_of && t->pointee && t->pointee->kind != TypeKind::Function;
}
const Class* pointed_class(TypePtr t) {
    return is_object_pointer(t) && t->pointee->kind == TypeKind::Struct ? t->pointee->class_def : nullptr;
}

}  // namespace

BasePath base_path(const Class* from, const Class* to) {
    std::vector<BasePath> all;
    base_paths(from, to, nullptr, 0, all);
    return all.size() == 1 ? all[0] : BasePath{};
}

bool handler_catches(TypePtr thrown, const IrNode& handler) {
    if (!handler.type) return true;   // `catch (...)`
    if (!thrown) return false;
    const std::uint32_t tcv = thrown->exc_cv_of ? thrown->exc_cv : 0;
    const std::uint32_t hcv = handler.type->exc_cv_of ? handler.type->exc_cv : 0;
    const TypePtr t = carrier(thrown), h = carrier(handler.type);
    // The pointee cv as for a handler of type `cv T`, also for a `T*&` one:
    // the Itanium ABI matches a reference handler as its referred type, so
    // `catch (const P*&)` takes a thrown `P*` with g++ and clang.
    if (h == t) return pointee_cv_reaches(tcv, hcv, true);
    // /3.3: only a handler of type `cv T` or `const T&` takes a pointer
    // conversion, and `bool_value` marks a `T*&`.
    if (handler.bool_value) return false;
    // /3.4: a thrown `nullptr` reaches any pointer or pointer to member. A
    // `std::nullptr_t` handler takes nothing but one.
    if (t->is_nullptr_t) return h->kind == TypeKind::Pointer || h->member_of;
    if (h->is_nullptr_t) return false;
    if (is_object_pointer(h) && h->pointee->kind == TypeKind::Void && is_object_pointer(t))
        return pointee_cv_reaches(tcv, hcv, false);
    // (`class_ref` is the class behind the type, any pointer peeled)
    if (!handler.class_ref) return false;
    if (h->kind == TypeKind::Struct)
        return t->kind == TypeKind::Struct && converts_to_base(t->class_def, handler.class_ref);
    const Class* from = pointed_class(t);
    return h->kind == TypeKind::Pointer && from && converts_to_base(from, handler.class_ref)
           && pointee_cv_reaches(tcv, hcv, false);
}

HandlerValue handler_value(TypePtr thrown, const IrNode& handler) {
    HandlerValue v;
    const TypePtr t = carrier(thrown), h = carrier(handler.type);
    if (!t || !h || t == h) return v;
    if (t->is_nullptr_t) {
        v.kind = HandlerValue::Null;
        return v;
    }
    if (const Class *from = pointed_class(t), *to = pointed_class(h); from && to) {
        v.path = from == to ? BasePath{} : base_path(from, to);
        if (v.path.found) v.kind = HandlerValue::Pointer;
    } else if (t->kind == TypeKind::Struct && h->kind == TypeKind::Struct && t->class_def != h->class_def) {
        v.path = base_path(t->class_def, h->class_def);
    }
    return v;
}

const Function* handler_copy_constructor(const IrNode& handler) {
    if (handler.callee) return handler.callee;
    const TypePtr t = handler.var_ref ? handler.var_ref->type : nullptr;
    const Class* c = t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
    if (!c) return nullptr;
    for (const Function* m : c->methods) {
        if (!m || m->owning_class != c || !m->is_constructor || m->is_template_instance || !m->body
            || m->params.size() != 2 || !m->params[1])
            continue;
        const TypePtr p = m->params[1]->type;
        if (p && p->kind == TypeKind::Reference && !p->ref_is_rvalue && p->pointee
            && p->pointee->kind == TypeKind::Struct && p->pointee->class_def == c)
            return m;
    }
    return nullptr;
}

std::string type_name(TypePtr t) {
    if (!t) return "<unknown>";
    const auto of = [](TypePtr x) { return x ? type_name(x) : std::string("?"); };
    switch (t->kind) {
        case TypeKind::Void: return "void";
        case TypeKind::Bool: return "bool";
        case TypeKind::Int:
        case TypeKind::Float:
            if (t->member_of) return of(t->member_type) + " " + std::string(t->member_of->name) + "::*";
            return scalar_kind_spelling(t);
        case TypeKind::Pointer:
            if (t->member_of) return of(t->pointee) + " " + std::string(t->member_of->name) + "::*";
            if (t->is_nullptr_t) return "std::nullptr_t";
            return of(t->pointee) + "*";
        case TypeKind::Reference: return of(t->pointee) + "&";
        case TypeKind::Array: return of(t->array.elem) + "[" + std::to_string(t->array.size) + "]";
        case TypeKind::Struct: return t->class_def ? std::string(t->class_def->name) : "<struct>";
        default: return "<unknown>";
    }
}

}  // namespace ir
