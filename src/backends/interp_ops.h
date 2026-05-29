#pragma once

// Backend-agnostic leaf operations over `ir::Value`. Shared by the
// recursive `tree_interp` backend and the explicit-stack `stack_interp`
// backend so both compute identical results from already-evaluated
// operands — only the CONTROL structure (host recursion vs. reified
// trampoline) differs between them. See plan/concurrency.md.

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
Value apply_bin_op(BinOp op, const Value& l, const Value& r,
                   TypePtr result_type, const FailFn& fail);

// Pure unary-op compute for the VALUE-operand operators (`-`, `!`, `~`,
// unary `+`). Place-based unary ops (`++`/`--`/`&`/`*`) stay in each
// backend's lvalue path since they need slot access.
Value apply_unary_op(UnOp op, const Value& operand,
                     TypePtr result_type, const FailFn& fail);

// C14 / P2741 — runtime dispatch for `std::meta` consteval predicates
// when the AST fold path couldn't reduce the call (info stored in a
// variable / returned from a function survives as a bodyless `Call`).
// Returns true + fills `out` when handled; false to fall through to the
// caller's "no body" error.
bool try_dispatch_meta(const Function& fn, const std::vector<Value>& args,
                       const ::SymbolTable& symbols, Value& out);

}  // namespace ir
