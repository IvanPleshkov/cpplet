#pragma once

#include "execution_liveness.h"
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

    // #843 — run the program's entry point with a guest `(argc, argv)`.
    // `args` is the HOST-side argument vector, already including
    // argv[0]; the marshalling into guest memory happens here because
    // the cells `argv` points at must live in this backend's own heap,
    // which does not exist until execution state is set up (see the
    // note on `Backend::evaluate` in ir.h). Each string becomes a
    // NUL-terminated block of one `Value` cell per `char` — the same
    // encoding string literals get, so `strcmp`, `strlen` and friends
    // walk it unchanged — and `argv` itself an `args.size() + 1` block
    // of pointers whose last element is the null terminator C requires.
    // Both blocks carry #452 provenance registered at their true cell
    // count, so `argv[argc]` and each string's NUL read in bounds and a
    // clearly out-of-range index is attributed to the right block.
    //
    // `fn` must declare exactly two parameters, shaped `(int, char**)`;
    // anything else throws. The zero-parameter `int main()` form does
    // not come here at all — the driver calls `evaluate(fn, {})`.
    // Blocks live in the run's string pool and stay valid for the whole
    // execution (the guest may write through `argv`, as C++ allows).
    Value evaluate_main(const Function& fn,
                        const std::vector<std::string>& args);
    Value evaluate_expr(const IrNode& expr) override;
    std::optional<std::string>
    evaluate_to_string(const IrNode& expr) override;

    void set_symbol_table(const SymbolTable* st) { symbols_ = st; }
    // Optional runtime bridge for `__cpplet_*` IO / filesystem
    // intrinsics. When unset, stdio falls back to direct host
    // streams and FS intrinsics surface as Placeholder.
    void set_runtime_host(RuntimeHost* host) { runtime_host_ = host; }

    // #906 — what the last program run through `evaluate` /
    // `evaluate_main` actually did. Valid after either returns AND after
    // either throws: a trap latches the counts on its way out, because
    // "ran, then trapped" and "never ran" are different verdicts.
    // Untouched by `evaluate_expr` / `evaluate_to_string`, which are
    // compile-time constant evaluation and not a program run.
    const ExecutionLiveness& liveness() const { return liveness_; }

private:
    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
    RuntimeHost* runtime_host_ = nullptr;
    ExecutionLiveness liveness_;
};

}  // namespace ir
