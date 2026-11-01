#pragma once

#include <cstdint>

#include "parser/ast.h"

class SymbolTable;
struct Scope;
struct Declaration;

// #2300 T4 — record layout in the AST, through the target C++ ABI
// (docs/design/target-abi.md §4, §5).
//
// The front end folds `sizeof` / `alignof` before there is an IR — in a
// `requires` / concept atom (constraint.cpp) and in `__builtin_offsetof`
// (intrinsics.cpp). It does NOT compute a layout: it describes the class
// to the ONE engine, `CXXABI::layout` (src/target/itanium_cxx_abi.cpp),
// exactly as the IR's lowering does from IR types (lower_type.cpp
// `class_layout`) — the same `target::RecordShape`, built here from the
// class's AST (its bases, its non-static data members with their
// `alignas`, `[[no_unique_address]]` and bit-field widths, each anonymous
// struct / union member as a member record of its own) — so a concept
// atom and a `static_assert` agree by construction on every target.
//
// One-sided: anything the description cannot state exactly — a member
// whose type does not resolve to a complete type, a class template's
// primary, a member written in a template parameter, an `alignas` or a
// bit-field width that does not fold — answers -1 (unknown), never a
// guess. Shapes and layouts are cached per class Declaration on the
// SymbolTable (`SymbolTable::ast_layout_cache`), which belongs to one
// target.
namespace semantics {

class AstLayoutCache;

// [expr.sizeof] / [expr.alignof] of a type node, in bytes: a reference is
// sized and aligned as the referenced type (/2, /3), cv is peeled, an
// array aligns as its element. `scope` is where the names in `type` are
// looked up when they are not already pinned.
std::int64_t ast_sizeof(const Node& type, SymbolTable& st, const Scope* scope);
std::int64_t ast_alignof(const Node& type, SymbolTable& st, const Scope* scope);

// [support.types.layout]/1 — `__builtin_offsetof(type, designator)`: the
// byte offset of the member the designator names (`m`, `m.n`, `a[2]`,
// `a[1].m`, through anonymous members and non-virtual bases). -1 when the
// layout or the designator is not known, the member is a bit-field, or it
// lies in a virtual base.
std::int64_t ast_offsetof(const Node& type, const Node& designator,
                          SymbolTable& st, const Scope* scope);

// Chase a class Declaration to one that carries a body scope (a forward
// declaration shares the definition's `by_name` bucket with
// `introduced_scope == nullptr`).
const Declaration* canonical_class_decl(const Declaration* d);

// #1909 review — true when `n`, or any TemplateId nested in it, is a
// specialization of a class template with a PLACEHOLDER non-type
// parameter (`auto`, `decltype(auto)`, `C auto`), or one whose primary
// cannot be found: such an argument's identity is its value AND its type
// ([temp.type]/1.3), which the instance key does not keep apart yet, so
// a layout question about it is not decided.
bool names_placeholder_nttp_template(const Node& n, int depth = 0);

}  // namespace semantics
