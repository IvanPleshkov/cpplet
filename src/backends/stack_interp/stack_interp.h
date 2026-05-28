#pragma once

#include "ir/ir.h"

class SymbolTable;

namespace ir {

// Explicit-stack ("CEK"/CPS) interpreter — the suspendable backend that
// will host the cooperative concurrency scheduler (plan/concurrency.md).
// Built alongside TreeInterpBackend and validated differentially against
// it; selected at the --execute run site via the `CPPLET_BACKEND=stack`
// environment variable while under construction.
//
// SLICE 1 (Phase 1 first cut): EXPRESSION evaluation runs on an explicit
// control stack (the trampoline); STATEMENT execution is still recursive
// (returns a Flow), and function CALLS re-enter. Statement reification,
// explicit exception unwinding, and cross-call suspension are later
// slices. Unsupported nodes throw `std::runtime_error` so the
// differential harness flags coverage gaps loudly (the default backend
// stays TreeInterp, so the test suite is never at risk).
class StackInterpBackend : public Backend {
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
