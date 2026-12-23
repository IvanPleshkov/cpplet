#pragma once

#include "lir/lir.h"

#include <memory>
#include <string>
#include <vector>

namespace ir {
struct Module;
class ConstantEvaluator;
}

namespace lir {

// Something the builder cannot translate yet, or an internal fault.
struct Problem {
    std::size_t line = 0;
    std::size_t column = 0;
    std::string what;
    std::string function;   // where it is; empty outside a function
};

// The program as LIR: `main`, the initialisation of the globals, and every
// function they reach. `evaluator` (loaded with `m`) computes the constant
// initialisers. Null when `problems` is not empty: a construct without a
// translation is reported, never approximated.
std::unique_ptr<Module> build(const ir::Module& m, ir::ConstantEvaluator& evaluator,
                              std::vector<Problem>& problems);

}  // namespace lir
