#pragma once

#include "ir/ir.h"

namespace ir {

// Tree-walking interpreter for the Tree IR. First concrete `Backend`
// implementation and the permanent fallback — no native deps, runs
// anywhere, easy to debug, doubles as the engine for constexpr eval.
//
// `compile_module` is essentially bookkeeping (stash the pointer);
// the real work happens in `evaluate`, which interprets a single
// function call by walking its IR body. Recursion handles nested
// calls. Control flow inside one call uses an internal FlowStatus
// enum threaded through statement results (no exceptions).
class TreeInterpBackend : public Backend {
public:
    void compile_module(const Module& m) override;
    Value evaluate(const Function& fn,
                   const std::vector<Value>& args) override;
    Value evaluate_expr(const IrNode& expr) override;

private:
    const Module* module_ = nullptr;
};

}  // namespace ir
