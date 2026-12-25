#pragma once

#include "backends/program_runner.h"
#include "ir/constant_evaluator.h"
#include "ir/ir.h"

class SymbolTable;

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
class CpsInterpBackend : public ConstantEvaluator, public ProgramRunner {
public:
    void load(const Module& m) override;
    Value evaluate_expr(const IrNode& expr) override;
    Value evaluate_unchanging(const IrNode& expr) override;
    std::optional<std::string>
    evaluate_to_string(const IrNode& expr) override;

    // `m` is loaded first unless it is the loaded module already.
    //
    // For `int main(int, char**)` (#843) each argument becomes a
    // NUL-terminated block of guest `char` and `argv` itself an
    // `argv.size() + 1` block of pointers whose last element is the null
    // pointer [basic.start.main]/2 requires; they stay valid for the
    // whole execution (the guest may write through `argv`, as C++
    // allows). A second parameter of another type ends the run with a
    // failure.
    RunResult run(const Module& m, const std::vector<std::string>& argv,
                  RuntimeHost& host) override;

    void set_symbol_table(const SymbolTable* st) { symbols_ = st; }

private:
    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
};

}  // namespace ir
