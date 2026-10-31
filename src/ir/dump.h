#pragma once

#include <iosfwd>

namespace ir {

struct Module;
struct Type;
struct IrNode;
struct Function;
struct Class;
struct GlobalVar;
enum class IrKind;

// Name of an IR node kind (e.g. `FieldAccess`). Exposed for diagnostics.
const char* ir_kind_name(IrKind k);

// Print a Tree IR Module as an indented S-expression, matching the
// style of parser/ast.cpp's `print_ast`. Used by `--dump-tree-ir`
// and by golden tests. Output ends with a trailing newline.
//
// Format conventions:
//   - Every node opens with `(KindName ...)`. Children indent by 2.
//   - Types print as `(Int int)`, `(Pointer (Int unsigned long))`,
//     `(Float long double)` — the KIND, never a width (#2300 T3),
//     `(Struct ClassName)`, etc.
//   - Expression nodes don't carry their type by default — keeps
//     dumps compact. Add a flag later if needed.
//   - Function / Variable / Field names print bare; pointer
//     references (VarRef, Call callee, FieldAccess class) resolve
//     to the referent's name.
void dump_module(std::ostream& out, const Module& m);

// Lower-level helpers — exposed for unit-tests and ad-hoc debugging.
//
// `m` is optional and only ever used to turn a node's `tu_index` into a
// file name (#951): pass it and a location prints `file:line:col`, omit
// it (or pass a Module with no `tu_paths`) and it prints the bare
// `line:col` these dumps have always carried.
void dump_type(std::ostream& out, const Type& t);
void dump_node(std::ostream& out, const IrNode& n, int indent,
               const Module* m = nullptr);
void dump_function(std::ostream& out, const Function& f, int indent,
                   const Module* m = nullptr);
void dump_class(std::ostream& out, const Class& c, int indent);
void dump_global(std::ostream& out, const GlobalVar& g, int indent,
                 const Module* m = nullptr);

}  // namespace ir
