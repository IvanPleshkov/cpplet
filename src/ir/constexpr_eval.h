#pragma once

class Diagnostics;

namespace ir {

struct Module;
class Backend;

// Phase N v1 — check every `static_assert` collected during lowering
// by handing its condition expression to a `Backend::evaluate_expr`.
// Reports diagnostics via `diag` for each assertion that:
//   * evaluates to false (with the source-supplied message if any),
//   * fails to evaluate at all (placeholder reach, unsupported op, …).
//
// Independent of any specific backend — works against TreeInterp now
// and (some day) WasmBackend, LlvmBackend via their JIT paths.
void evaluate_static_asserts(Module& module, Backend& backend,
                              Diagnostics& diag);

}  // namespace ir
