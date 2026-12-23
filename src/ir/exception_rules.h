#pragma once
// The rules of exception handling that the executor and the LIR builder must
// take alike (docs/design/codegen.md §4.1): which handler catches what, and
// how a class is converted to a base of it. How the stack is unwound is the
// consumer's.

#include <cstdint>
#include <string>

#include "ir/ir.h"

namespace ir {

// The conversion of a `from` object to its `to` subobject: to the last
// virtual base on the way (null: none), then `rest` bytes on. Not `found`:
// there is no such base, or more than one.
struct BasePath {
    bool found = false;
    const Class* vbase = nullptr;
    std::int64_t rest = 0;
};
BasePath base_path(const Class* from, const Class* to);

// [except.handle]/3: does the `Catch` node `handler` take an exception
// object of type `thrown`?
bool handler_catches(TypePtr thrown, const IrNode& handler);

// What a handler binds that caught `thrown`.
struct HandlerValue {
    enum Kind {
        Object,      // the exception object, or its `path` base
        Pointer,     // the thrown pointer, converted by `path`
        Null,        // a thrown `nullptr`: the null value of the handler's type
    } kind = Object;
    BasePath path;   // not `found`: no conversion
};
HandlerValue handler_value(TypePtr thrown, const IrNode& handler);

// The function `f(object, exception object)` that initialises the object of the
// by-value `handler`: the one the lowering named (`IrNode::callee`), else the
// class's copy constructor; null: its bytes are copied.
const Function* handler_copy_constructor(const IrNode& handler);

// A type as diagnostics spell it.
std::string type_name(TypePtr t);

}  // namespace ir
