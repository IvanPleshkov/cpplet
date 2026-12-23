#pragma once
// Which allocation and deallocation function a new- or delete-expression
// calls, and what an array allocation stores in front of its elements: one
// answer for the executor and the LIR builder. A null function: the
// implementation's own.

#include <cstdint>

#include "ir/ir.h"

namespace ir {

struct Deallocation {
    const Function* fn = nullptr;
    bool sized = false;       // it takes the size
    bool aligned = false;     // it takes the alignment
};

class AllocationRules {
public:
    AllocationRules(const ::target::Target& tg, const ReplacedAllocFns& replaced)
        : tg_(tg), replaced_(replaced) {}

    // The class of an array's elements ([expr.new]/12: looked up in the
    // scope of `T` when the element type is `T` or an array of it).
    static const Class* element_class(TypePtr t);
    // #2978 — [basic.align]/3: `t` has new-extended alignment, so the
    // `std::align_val_t` forms are selected.
    bool extended_align(TypePtr t) const;
    // Does lookup of `want` in the element class of `t` find a declaration
    // (then the global scope is not searched)?
    static bool class_declares(TypePtr t, std::string_view want);

    // #2300 T7c-2d — the cookie of `new T[n]` ([expr.new]/16).
    ::target::CXXABI::ArrayCookie array_cookie(TypePtr t) const;
    // The usual `operator new[]` of a non-placement `new T[n]`: the
    // class's, else the program's replacement (#2419).
    const Function* array_new(TypePtr t, bool* aligned = nullptr) const;
    // The usual `operator delete[]` ([expr.delete]/10), the same way.
    Deallocation array_delete(TypePtr t) const;
    // The `operator delete` of `delete p` for an object of type `t` (its
    // dynamic type). `named`: the class one the lowering recorded.
    Deallocation object_delete(TypePtr t, const Function* named) const;
    // The one of `::delete p` ([expr.delete]/9): no class scope is searched.
    // `size_known`: the object's size is `t`'s (no virtual destructor).
    Deallocation global_object_delete(TypePtr t, bool size_known) const;

private:
    Deallocation class_array_delete(TypePtr t) const;

    const ::target::Target& tg_;
    const ReplacedAllocFns& replaced_;
};

// #2419 — [new.delete.single], [new.delete.array]: the DEFAULT behaviour of
// a replaceable form calls another one:
//   `operator new(size[, al], nothrow)`      -> `operator new(size[, al])`
//   `operator new[](size[, al], nothrow)`    -> `operator new[](size[, al])`
//   `operator new[](size[, al])`             -> `operator new(size[, al])`
//   `operator delete(p, size[, al])`         -> `operator delete(p[, al])`
//   `operator delete(p[, al], nothrow)`      -> `operator delete(p[, al])`
//   `operator delete[](p, size[, al])`       -> `operator delete[](p[, al])`
//   `operator delete[](p[, al], nothrow)`    -> `operator delete[](p[, al])`
//   `operator delete[](p[, al])`             -> `operator delete(p[, al])`
// so a call of the implementation's `fn` is a call of the first replacement
// down that chain, with argument 0 and, when `align_arg` is not 0, that
// argument. Null: none, `fn` itself runs.
const Function* forwarded_alloc_fn(const Function& fn, const ReplacedAllocFns& replaced,
                                   std::size_t& align_arg);

}  // namespace ir
