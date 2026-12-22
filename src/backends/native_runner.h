#pragma once

#include "backends/program_runner.h"

#include <string>

namespace ir { class ConstantEvaluator; }
class CodeGenerator;

// `--execute --backend=c`: generates code for the program, builds it with
// the system's C compiler and the runtime library, and runs the result.
class NativeRunner : public ProgramRunner {
public:
    // `runtime_dir` holds the runtime library: the directory of the running
    // cpplet. `evaluator` has the module loaded.
    NativeRunner(ir::ConstantEvaluator& evaluator, CodeGenerator& generator, std::string runtime_dir)
        : evaluator_(evaluator), generator_(generator), runtime_dir_(std::move(runtime_dir)) {}

    // Environment: CPPLET_CC is the C compiler with its flags (default
    // `cc -O1`), CPPLET_KEEP_C a directory that keeps program.c.
    RunResult run(const ir::Module& m, const std::vector<std::string>& argv,
                  RuntimeHost& host) override;

private:
    ir::ConstantEvaluator& evaluator_;
    CodeGenerator& generator_;
    std::string runtime_dir_;
};
