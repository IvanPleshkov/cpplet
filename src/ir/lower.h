#pragma once

#include <memory>
#include <string_view>

struct Node;
class SymbolTable;
class InstanceRegistry;
class Diagnostics;
namespace target {
struct Target;
}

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
//   - `input_path`: the TU path the pipeline's intrinsic folds use
//             (`__builtin_FILE()`); an instance born DURING lowering
//             (`Lowerer::instantiate_member_template_late`) is folded
//             against it too (#2124).
//   - `tgt`:  the compilation's target (#2300), stamped on the Module
//             as `Module::target`. Null only for an embedder that names
//             none (the self-interp probes); the driver always passes one.
std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     Diagnostics& diag,
                                     InstanceRegistry& reg,
                                     std::string_view input_path = {},
                                     const target::Target* tgt = nullptr);

// [temp.inst]/3 (#1398) — "the specialization of the member is
// implicitly instantiated when the specialization is referenced in a
// context that requires the member definition to exist". cpplet
// materialises EVERY member of a class-template instance eagerly, so
// bodies a conforming compiler never instantiates — the copy
// constructor of an `optional<move-only>`, `vector<T>::push_back(
// const T&)` for a move-only `T` — are lowered, Placeholder the uses
// that are ill-formed for that `T`, and are counted as debt. This
// pass is that boundary, applied at the one point the whole module is
// known: an instance body (`Function::on_use`, the explicit origin of
// docs/design/on-use-units.md) that no reachable IR can name is moved out of `Module::functions` into
// `Module::dropped_functions`, so no backend runs it and no dump
// prints it.
//
// Conservative in the direction that matters — it keeps every body it
// cannot prove unnameable. ROOTS: every non-candidate function's body
// (whether or not that function is itself live — the question is "can
// a body still be NAMED?", never "is it live?"), every vtable slot,
// every NSDMI, every global initializer, every static-assert
// condition and message, every static-local destructor. NEVER
// candidates: destructors, virtuals, the `__…` coroutine / contract
// helpers, `unhandled_exception` and the class allocation functions —
// the five families cps_interp.cpp reaches BY NAME instead of through
// a `callee` edge.
//
// The DRIVER calls it (compiler.cpp), not `lower_to_ir`, and only
// after the backend-aware fold wave: `fold_template_arg_constants_
// with_backend` / `enforce_consteval_calls` map an AST callee onto an
// `ir::Function` by scanning `Module::functions`
// (`find_function_by_ast`), and a body dropped before them would
// silently stop folding.
void drop_unreferenced_instance_bodies(Module& m);

}  // namespace ir
