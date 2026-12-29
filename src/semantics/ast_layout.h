#pragma once

#include <cstdint>
#include <optional>
#include <string>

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
struct AstLayoutRefusal {
    enum Kind { None, Unsupported, Incomplete } kind = None;
    std::string reason;
};
// The type `sizeof` measures for the expression `operand` (`f(X())`, `a + b`), a
// reference peeled; null for a name, a type or an expression with no type.
NodePtr sizeof_expression_type(const Node& operand, SymbolTable& st, const Scope* scope);

// #2452 — a `sizeof` / `alignof` node (SizeofType / SizeofExpr) answered
// through `ast_sizeof` / `ast_alignof` — of a type-id or of an
// expression — for the constant folder's `SizeofQuery`; nullopt when unknown.
std::optional<std::int64_t> ast_sizeof_query(const Node& query, SymbolTable& st,
                                             const Scope* scope);
std::int64_t ast_sizeof(const Node& type, SymbolTable& st, const Scope* scope,
                        AstLayoutRefusal* refusal = nullptr);
std::int64_t ast_alignof(const Node& type, SymbolTable& st, const Scope* scope,
                         AstLayoutRefusal* refusal = nullptr);
// The alignment that `query` asks for of a scalar type of `size` with the alignment `align`, or of an array
// of it: `__alignof__(double)` is 8 on i386, where `alignof(double)` is 4.
std::int64_t asked_alignment(const Node& query, std::int64_t size, std::int64_t align);
// `ast_alignof` as `query` asks for it.
std::int64_t ast_alignof_asked(const Node& query, const Node& type, SymbolTable& st, const Scope* scope,
                               AstLayoutRefusal* refusal = nullptr);

// The record engine's empty-class property, when the type can be
// described exactly. Non-record / unavailable layouts return nullopt.
std::optional<bool> ast_record_is_empty(const Node& type, SymbolTable& st,
                                        const Scope* scope);

// #914 — [meta.unary.prop]/10's second half for a trivially copyable type:
// does every bit of its object representation take part in the value? False
// for a floating-point type, `std::nullptr_t`, padding anywhere, a vptr, an
// empty class, a union with a member smaller than it. Nullopt when the type
// cannot be described exactly.
std::optional<bool> ast_has_no_padding_bits(const Node& type, SymbolTable& st,
                                            const Scope* scope);


// [support.types.layout]/1 — `__builtin_offsetof(type, designator)`: the
// byte offset of the member the designator names (`m`, `m.n`, `a[2]`,
// `a[1].m`, through anonymous members and non-virtual bases). -1 when the
// layout or the designator is not known, or the member lies in a virtual
// base; when the designator is ILL-FORMED — it names a bit-field or
// reaches through a reference member — -1 too, with the reason in
// `ill_formed` (the caller reports it).
std::int64_t ast_offsetof(const Node& type, const Node& designator,
                          SymbolTable& st, const Scope* scope,
                          std::string* ill_formed = nullptr);

// [dcl.align] — THE reader of an `alignas(…)` argument list, for both
// layout describers (review B2: the AST and the IR used to read it each
// their own way, the IR answering 0 = "ignore" for what it could not
// evaluate — a pack). `paren` is the specifier's parenthesised list,
// already substituted (a pack expansion `alignas(Ts...)` is one operand
// per element). Each operand is a type-id (`alignof_type(t)`, -1 when its
// alignment is not known) or a constant expression (`constant_of(e)`,
// nullopt when it does not evaluate) — each describer answers those from
// its own representation, both through the one layout engine. Returns the
// strictest requirement, 0 when there is none ([dcl.align]/4: `alignas(0)`
// is ignored; an empty pack asks for nothing), and NULLOPT — no layout —
// when any operand cannot be evaluated, is still an unexpanded pack, or is
// not a valid alignment (a power of two, /2: the program is ill-formed).
bool alignas_operand_names_type(const Node& operand);

template <class AlignOfType, class ConstantOf>
std::optional<std::int64_t> read_alignas(const Node& paren,
                                         AlignOfType&& alignof_type,
                                         ConstantOf&& constant_of) {
    if (paren.kind != NodeKind::ParenExpr && paren.kind != NodeKind::ParenGroup)
        return std::nullopt;
    std::int64_t best = 0;
    for (const auto& op : paren.children) {
        if (!op || op->kind == NodeKind::PackExpansion) return std::nullopt;
        std::int64_t v = -1;
        if (alignas_operand_names_type(*op)) {
            v = alignof_type(*op);
        } else {
            const std::optional<std::int64_t> k = constant_of(*op);
            if (!k) return std::nullopt;
            v = *k;
        }
        if (v < 0) return std::nullopt;
        if (v == 0) continue;
        if ((v & (v - 1)) != 0) return std::nullopt;
        if (v > best) best = v;
    }
    return best;
}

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
