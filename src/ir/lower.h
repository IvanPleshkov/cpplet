#pragma once

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

struct Node;
class SymbolTable;
class InstanceRegistry;
class Diagnostics;
namespace target {
class Target;
}

namespace ir {

struct IrNode;
struct Module;
struct Type;

// #2300 T7c (#2065) — every derived <-> base pointer / reference
// conversion whose address changes (a non-zero base offset) becomes an
// explicit `Convert` stamped with the offset (`int_value` 2: + `field_
// index` bytes, 3: - them); base_adjust.cpp. Run once by `lower_to_ir`,
// after the class layouts are computed.
// `select` is asked first at every edge whose value names several functions
// (`IrNode::overload_set`): it puts the one of the edge's type in its place.
void make_base_adjustments_explicit(
    Module& m, const std::function<void(std::unique_ptr<IrNode>&, const Type*)>& select);

// C variadic functions become ordinary ones: a function that reads its `...`
// gets the address of the arguments as a last parameter, and its calls store
// them into a block and pass it (c_varargs.cpp). Run once, before
// `stamp_module_facts`.
void pass_c_varargs(Module& m);

// Stamp on the finished module what its consumers may not work out for
// themselves (module_facts.cpp): which intrinsic a function is, whether it
// is deleted or defined by the compiler, the resume function of a coroutine
// frame, … A backend reads these and neither the AST nor a name. Run once,
// at the very end of lowering: every body is in place.
void stamp_module_facts(Module& m);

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
//   - `tgt`:  the compilation's target (#2300), which the Module
//             carries as `Module::target` — required, so a Module never
//             exists without one.
//   - `input_path`: the TU path the pipeline's intrinsic folds use
//             (`__builtin_FILE()`); an instance born DURING lowering
//             (`Lowerer::instantiate_member_template_late`) is folded
//             against it too (#2124).
//   - `only`: the root is wrong and is not lowered. The Module has the bodies
//             of these functions, by their `ast_back`, and of what they reach.
std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     Diagnostics& diag,
                                     InstanceRegistry& reg,
                                     const target::Target& tgt,
                                     std::string_view input_path = {},
                                     const std::vector<const Node*>* only = nullptr);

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
// the five families the interpreter reaches otherwise than through
// a `callee` edge.
//
// The DRIVER calls it (compiler.cpp), not `lower_to_ir`, and only
// after the backend-aware fold wave: `fold_template_arg_constants_
// with_backend` / `enforce_consteval_calls` map an AST callee onto an
// `ir::Function` by scanning `Module::functions`
// (`find_function_by_ast`), and a body dropped before them would
// silently stop folding.
void drop_unreferenced_instance_bodies(Module& m);
// #2300 T7d-2a/2b — CPPLET_DBG_DYNIMAGE=1: the census of whole-object image
// stores of vptr-carrying classes (lower_byval.cpp), over the bodies that
// survive `drop_unreferenced_instance_bodies`. Measurement only.
void report_dynamic_constructions(const Module& m);

}  // namespace ir
