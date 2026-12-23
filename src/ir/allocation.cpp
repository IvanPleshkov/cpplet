#include "ir/allocation.h"

#include "ir/object_init.h"

namespace ir {

const Class* AllocationRules::element_class(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
}

bool AllocationRules::extended_align(TypePtr t) const {
    return static_cast<std::uint64_t>(type_byte_align(tg_, t)) > tg_.info.default_new_align;
}

bool AllocationRules::class_declares(TypePtr t, std::string_view want) {
    std::vector<const Function*> fs;
    class_alloc_overloads(element_class(t), want, fs);
    return !fs.empty();
}

::target::CXXABI::ArrayCookie AllocationRules::array_cookie(TypePtr t) const {
    ::target::CXXABI::ArrayCookieFacts f;
    f.elem_align = static_cast<std::uint64_t>(type_byte_align(tg_, t));
    const Class* c = element_class(t);
    f.needs_dtor = c && !class_trivially_destructible(c);
    f.sized_dealloc = class_array_delete(t).sized;   // #2512
    return tg_.cxx_abi().array_cookie(f);
}

const Function* AllocationRules::array_new(TypePtr t, bool* aligned) const {
    bool al = false;
    const bool ext = extended_align(t);
    const Function* f = find_usual_class_alloc_fn(element_class(t), "operator new[]", ext, &al);
    if (!f && !class_declares(t, "operator new[]")) {
        f = replaced_.select_alloc(true, ext);
        al = f && ext;
    }
    if (aligned) *aligned = al;
    return f;
}

Deallocation AllocationRules::class_array_delete(TypePtr t) const {
    Deallocation d;
    d.fn = find_usual_class_dealloc_fn(element_class(t), "operator delete[]", &d.sized,
                                       extended_align(t), &d.aligned);
    return d;
}

Deallocation AllocationRules::array_delete(TypePtr t) const {
    Deallocation d = class_array_delete(t);
    if (d.fn) return d;
    d = {};
    if (class_declares(t, "operator delete[]")) return d;
    // The size is known only when the cookie records it.
    d.fn = replaced_.select_dealloc(true, extended_align(t), array_cookie(t).size != 0, &d.sized);
    d.sized = d.fn && d.sized;
    d.aligned = d.fn && extended_align(t);
    return d;
}

Deallocation AllocationRules::object_delete(TypePtr t, const Function* named) const {
    Deallocation d;
    const bool ext = extended_align(t);
    if (t && t->kind == TypeKind::Struct) {
        d.fn = find_usual_class_dealloc_fn(t->class_def, "operator delete", &d.sized, ext, &d.aligned);
        if (d.fn) return d;
        d = {};
        d.fn = find_class_alloc_fn(t->class_def, "operator delete");
        if (!d.fn && named && named->owning_class) d.fn = named;
        if (d.fn || class_declares(t, "operator delete")) return d;
    }
    d.fn = replaced_.select_dealloc(false, ext, true, &d.sized);
    d.aligned = d.fn && ext;
    return d;
}

Deallocation AllocationRules::global_object_delete(TypePtr t, bool size_known) const {
    Deallocation d;
    const bool ext = extended_align(t);
    d.fn = replaced_.select_dealloc(false, ext, size_known, &d.sized);
    d.sized = d.fn && d.sized;
    d.aligned = d.fn && ext;
    return d;
}

const Function* forwarded_alloc_fn(const Function& fn, const ReplacedAllocFns& r, std::size_t& align_arg) {
    align_arg = 0;
    const AllocFnForm form = alloc_fn_form(fn);
    if (form.other) return nullptr;
    const bool is_new = fn.intrinsic == Intrinsic::OperatorNew || fn.intrinsic == Intrinsic::OperatorNewArray;
    const bool array = fn.intrinsic == Intrinsic::OperatorNewArray
                       || fn.intrinsic == Intrinsic::OperatorDeleteArray;
    const bool al = form.align;
    const Function* to = nullptr;
    if (is_new) {
        if (form.size) return nullptr;
        if (form.nothrow) to = r.alloc[array][al];
        if (!to && array) to = r.alloc[0][al];
    } else {
        if (form.size && form.nothrow) return nullptr;
        if (form.size || form.nothrow) to = r.dealloc[array][al][0];
        if (!to && array) to = r.dealloc[0][al][0];
    }
    // After the size or the pointer, and after the size of a sized
    // deallocation function.
    if (to && al) align_arg = !is_new && form.size ? 2 : 1;
    return to;
}

}  // namespace ir
