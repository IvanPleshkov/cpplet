#pragma once

#include "ir/ir.h"

class SymbolTable;
class RuntimeHost;

namespace ir {

// Fully-reified CEK/CPS interpreter (plan/concurrency.md Phases 2-5).
// THE interpreter: drives both compile-time constexpr (`evaluate_expr`
// / `evaluate_to_string`) and runtime `--execute` (the
// unified-interpreter property — one source of truth). The ENTIRE
// execution state is heap-resident:
//
//   - one unified control stack (`ctrl_`) of continuations + frame markers
//     (Activation / Scope / Loop / Try / Contract),
//   - a call stack of activation environments (`envs_`),
//   - an explicit `mode_` (Running / Unwinding) for abnormal completion —
//     Return / Break / Continue / Goto / Throw all unify into popping the
//     control stack until the matching boundary,
//   - a Process-shared `Shared` (globals / heap / string-pool) so nested
//     machines (field inits, dtors, contract handlers, coro resumes)
//     observe one program-level memory.
//
// Nothing rides host recursion or host C++ exceptions, so the whole
// machine can be paused and resumed at any point — the prerequisite for
// cross-call suspension and the cooperative thread scheduler.
class CpsInterpBackend : public Backend {
public:
    void compile_module(const Module& m) override;
    Value evaluate(const Function& fn,
                   const std::vector<Value>& args) override;
    Value evaluate_expr(const IrNode& expr) override;
    std::optional<std::string>
    evaluate_to_string(const IrNode& expr) override;

    void set_symbol_table(const SymbolTable* st) { symbols_ = st; }
    // Optional runtime bridge for `__cpplet_*` IO / filesystem
    // intrinsics. When unset, stdio falls back to direct host
    // streams and FS intrinsics surface as Placeholder.
    void set_runtime_host(RuntimeHost* host) { runtime_host_ = host; }

private:
    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
    RuntimeHost* runtime_host_ = nullptr;
};

}  // namespace ir
