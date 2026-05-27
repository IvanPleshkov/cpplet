#pragma once

#include "ir/ir.h"

class SymbolTable;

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
    std::optional<std::string>
    evaluate_to_string(const IrNode& expr) override;

    // C++26 reflection — plugs the SymbolTable into the interpreter
    // so runtime metafunction dispatch (`has_identifier(info)`,
    // `is_virtual(info)`, …) can resolve the int id stashed in an
    // `info` Value back to its `Declaration*`. Compile-time fold
    // paths don't need this; the interpreter falls through to the
    // normal "function has no body" error when null.
    void set_symbol_table(const SymbolTable* st) { symbols_ = st; }

private:
    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
};

}  // namespace ir
