#pragma once

#include "driver/command_line.h"

namespace driver {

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
int run(CommandLine cmd);

}  // namespace driver
