#pragma once

#include <memory>

struct Node;
class SymbolTable;
class InstanceRegistry;

namespace ir {

struct Module;

// Lower a resolved AST into a Tree IR Module. Phase 3 fills in actual
// coverage; today this is a stub returning an empty Module so the
// downstream plumbing (dump, --dump-tree-ir CLI, future backends)
// can be exercised against real input.
//
// Inputs (after the standard semantic prelude):
//   - `root`: parser AST after instantiate_all + resolve_overloads.
//   - `st`:   SymbolTable with resolved Declarations.
//   - `reg`:  InstanceRegistry with concrete template instances.
//
// Unsupported constructs become `IrKind::Placeholder` nodes; the
// caller still gets a Module that backends can walk (and fail
// gracefully on Placeholder reach).
std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     InstanceRegistry& reg);

}  // namespace ir
