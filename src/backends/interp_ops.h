#pragma once

// Backend-agnostic leaf operations over `ir::Value`. Used by the one
// interpreter (`cps_interp`) that drives both compile-time constexpr and
// runtime `--execute` (plan/concurrency.md — the unified-interpreter
// property). Each helper is a pure value-on-value compute that the CEK
// trampoline calls once its inputs are settled.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ir/ir.h"

class SymbolTable;

namespace ir {

// `fail` must be [[noreturn]] (it throws). Callers wrap their own
// diagnostic-emitting throw.
using FailFn = std::function<void(const std::string&)>;

bool to_bool(const Value& v);
std::int64_t to_int(const Value& v);

// Pure binary-op compute over two already-evaluated operands. Handles
// the function-pointer equality shape, data-pointer arithmetic /
// comparison, the floating-point path, and the integer path (with
// signed/unsigned-aware division / comparison / shifts). `result_type`
// is stamped onto the produced Value.
// `tg`: the module's target — a pointer step is `sizeof` of the pointee,
// which for a class is the target C++ ABI's layout (#2300 T4).
Value apply_bin_op(const ::target::Target& tg, BinOp op, const Value& l,
                   const Value& r, TypePtr result_type, const FailFn& fail);

// Issue #452 — reject a guest pointer computation that would leave the
// block the pointer came from ([expr.add]/4). `carrier` is the pointer
// VALUE (it holds the provenance, see `Value::prov_base()`), `p` its
// current cell and `idx` the element offset about to be applied.
//
// Three deliberately permissive gaps, so a legal program can never
// trap: a carrier with no provenance is not checked at all; a pointer
// that has been mangled outside its own block (by a cast, say) is not
// checked either, since the offset would be meaningless; and
// one-past-the-end is accepted, because `&p[n]` / `p + n` are
// well-formed and the place formed by a Subscript may only ever be
// address-taken.
void check_ptr_bounds(const Value& carrier, Value* p, std::int64_t idx,
                      const char* what, const FailFn& fail);

// Issue #645 — byte size of what a pointer/reference type points at,
// -1 when `t` isn't one or the pointee has no computable layout
// (`void*`, an incomplete class). The step size for shifting a
// pointer's `Value::obj_off()` anchor.
std::int64_t ptr_elem_bytes(const ::target::Target& tg, TypePtr t);

// Pure unary-op compute for the VALUE-operand operators (`-`, `!`, `~`,
// unary `+`). Place-based unary ops (`++`/`--`/`&`/`*`) stay in each
// backend's lvalue path since they need slot access.
Value apply_unary_op(const ::target::TargetInfo& ti, UnOp op,
                     const Value& operand, TypePtr result_type,
                     const FailFn& fail);

// C14 / P2741 — runtime dispatch for `std::meta` consteval predicates
// when the AST fold path couldn't reduce the call (info stored in a
// variable / returned from a function survives as a bodyless `Call`).
// Returns true + fills `out` when handled; false to fall through to the
// caller's "no body" error.
bool try_dispatch_meta(const Function& fn, const std::vector<Value>& args,
                       const ::SymbolTable& symbols, Value& out);

}  // namespace ir
