#pragma once

#include "driver/command_line.h"
#include "execution_liveness.h"

namespace driver {

// What a run did, as opposed to what its exit code says. Filled only when
// the caller asks for it, so the standalone binary pays nothing.
//
// This is the seam the test harness reads (#906; design in #901). It grows
// as the harness needs more: the verdict class and the structured
// diagnostics land here next. Today it carries the part that closes the
// measured blind spot — whether the program ran at all.
struct RunReport {
    // Liveness of the last input that reached the interpreter. Under
    // `--program` there is exactly one; under N sequential inputs the loop
    // stops at the first nonzero exit, so this is the one that decided the
    // status. All-default when no mode ran a program.
    ExecutionLiveness liveness;

    // Whether that input's Diagnostics sink holds any Error or Fatal.
    // Together with `liveness` this separates the three meanings today's
    // exit code 1 conflates: a rejected compilation never entered main and
    // has errors; a trap entered main and completed `Trapped`; a guest
    // `return 1` entered main and completed `Returned` with no errors.
    bool had_errors = false;
};

// The compilation driver proper: manifest expansion, mode validation, and
// the per-input Compiler loop. Everything `run_compiler` did after option
// parsing.
//
// Split out of main.cpp for the test harness (#906, design in #901). The
// harness calls this directly instead of spawning a process, so the
// verdict for a test can come from structured state rather than from an
// exit code that means three unrelated things. `main.cpp` keeps only what
// cannot be shared: argv, and the top-level exception handler.
//
// `cmd` is taken by value because manifest expansion rewrites it (adds the
// TU list and the project's include dirs, and picks the default mode).
//
// Throws whatever the pipeline throws — the caller owns the policy for
// turning an exception into a status. Returns the process exit code the
// standalone binary would return.
//
// `report`, when non-null, is filled with what the run actually did. It is
// updated as each input finishes, so it is meaningful even when a later
// input fails.
int run(CommandLine cmd, RunReport* report = nullptr);

}  // namespace driver
