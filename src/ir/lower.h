#pragma once

#include <memory>

struct Node;
class SymbolTable;
class InstanceRegistry;
class Diagnostics;

namespace ir {

struct Module;

// Lower a resolved AST into a Tree IR Module.
//
// Inputs (after the standard semantic prelude):
//   - `root`: parser AST after instantiate_all + resolve_overloads.
//   - `st`:   SymbolTable with resolved Declarations.
//   - `diag`: receives diagnostics for genuine source errors caught
//             at lowering time (diamond member-access ambiguity, etc.).
//   - `reg`:  InstanceRegistry with concrete template instances.
//
// Unsupported constructs become `IrKind::Placeholder` nodes; the
// caller still gets a Module that backends can walk (and fail
// gracefully on Placeholder reach).
std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     Diagnostics& diag,
                                     InstanceRegistry& reg);

}  // namespace ir
