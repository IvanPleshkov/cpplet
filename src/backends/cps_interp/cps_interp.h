#pragma once

#include "ir/ir.h"

class SymbolTable;

namespace ir {

// Fully-reified CEK/CPS interpreter (plan/concurrency.md Phase 2/3). Unlike
// `StackInterpBackend` (expressions on a trampoline, but STATEMENTS and
// CALLS still on the host C++ stack and exceptions via host `throw`), this
// backend keeps the ENTIRE execution state heap-resident:
//
//   - one unified control stack (`ctrl_`) of continuations + frame markers
//     (Activation / Scope / Loop / Try),
//   - a call stack of activation environments (`envs_`),
//   - an explicit `mode_` (Running / Unwinding) for abnormal completion —
//     Return / Break / Continue / Goto / Throw all unify into popping the
//     control stack until the matching boundary.
//
// Nothing rides host recursion, so the whole machine can be paused and
// resumed at any point — the prerequisite for cross-call suspension and the
// cooperative thread scheduler. Selected via `CPPLET_BACKEND=cps`; built
// alongside (and differentially validated against) the recursive
// `stack`/`tree` backends. Under construction: unsupported nodes throw
// `cps-interp: ...` so the harness flags coverage gaps loudly.
class CpsInterpBackend : public Backend {
public:
    void compile_module(const Module& m) override;
    Value evaluate(const Function& fn,
                   const std::vector<Value>& args) override;
    Value evaluate_expr(const IrNode& expr) override;
    std::optional<std::string>
    evaluate_to_string(const IrNode& expr) override;

    void set_symbol_table(const SymbolTable* st) { symbols_ = st; }

private:
    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
};

}  // namespace ir
