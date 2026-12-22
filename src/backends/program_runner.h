#pragma once

#include "execution_liveness.h"

#include <string>
#include <vector>

namespace ir { struct Module; }
class RuntimeHost;

// What a run of the program came to. A run never leaves by an exception:
// "ran, then trapped" is a result like any other, and its liveness is as
// interesting as a clean return's (#906).
struct RunResult {
    // The status a process running the program would exit with: the low
    // byte of what `main` returned, 1 after a trap or a termination.
    int exit_code = 1;
    // The diagnostic of a trap. Empty when the program returned, and when
    // it terminated having already said why (`__cpplet_terminate`).
    std::string failure;
    ExecutionLiveness liveness;
};

// Runs a whole program in this process — what `--execute` asks for. A code
// generator is NOT one of these: it produces files (docs/design/codegen.md
// §2.2).
class ProgramRunner {
public:
    virtual ~ProgramRunner() = default;

    // Run `m.entry`, which takes no parameter or `(int, char**)`: the
    // driver refuses every other form first (#843). `argv` is the HOST-side
    // argument vector, argv[0] included; a `main()` without parameters
    // never sees it. The marshalling is the runner's, because the
    // characters must live in the program's own memory.
    virtual RunResult run(const ir::Module& m,
                          const std::vector<std::string>& argv,
                          RuntimeHost& host) = 0;
};
