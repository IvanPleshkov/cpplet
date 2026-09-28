#include "aux_w60_ptr_ret_ref_ptr_param.h"
namespace ir {
namespace detail {
static Function g_fn{42};
static Class g_cls{7};
static Box<int> g_box{9};

Function* Lowerer::select(Class* cls, const Node& args,
                          const TypePtr* arg_types, Class*& out_cls) {
    out_cls = cls;
    if (arg_types) return nullptr;
    return args.v == 2 ? &g_fn : nullptr;
}

const Class& Lowerer::pick(Class*& out) { out = &g_cls; return g_cls; }

Class*& Lowerer::slot(Class*& p) { return p; }

Box<int> Lowerer::boxed(Class*& out) { out = &g_cls; return Box<int>{5}; }

Box<int>* Lowerer::boxed_ptr(Class*& out) { out = nullptr; return &g_box; }

Class const* Lowerer::east(Class*& out) { out = &g_cls; return &g_cls; }
}  // namespace detail
}  // namespace ir
