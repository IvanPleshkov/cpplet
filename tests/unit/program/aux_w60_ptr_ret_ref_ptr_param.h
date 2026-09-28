// w60 — out-of-line member definitions whose RETURN TYPE is a pointer /
// reference / template-id and whose parameters include a `T*&`: the
// prefold `Type C::m(` silhouette tested the raw `*` / `&` / `>` in
// front of the qualifier and left the parameter list unmarked, so
// `Class*& out` folded as the expression `Class * &out` and the
// definition's body was dropped silently (`Lowerer::select_il_ctor`).
#pragma once
namespace ast { struct Node { int v; }; }
namespace ir {
struct Type { int k; };
using TypePtr = const Type*;
struct Class { int id; };
struct Function { int r; };
template <class T> struct Box { T v; };
namespace detail {
using ::ast::Node;
class Lowerer {
public:
    Function* select(Class* cls, const Node& args,
                     const TypePtr* arg_types, Class*& out_cls);
    const Class& pick(Class*& out);
    static Class*& slot(Class*& p);
    Box<int> boxed(Class*& out);
    Box<int>* boxed_ptr(Class*& out);
    Class const* east(Class*& out);
    int run(const Node& n);
};
}  // namespace detail
}  // namespace ir
