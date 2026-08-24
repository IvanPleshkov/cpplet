#include "diagnostics/diagnostics.h"
#include "driver/command_line.h"
#include "driver/run.h"

#include <exception>
#include <iostream>
#include <utility>

// The cpplet executable is deliberately thin (#906): option parsing lives
// in `driver::parse_command_line` and the compilation driver in
// `driver::run`, both linkable, so the test harness can drive the compiler
// with the exact tokens a test's `.args` carries instead of re-deriving
// their meaning. What stays here is what cannot be shared — argv, and the
// top-level exception handler (#300): every phase the driver calls into may
// throw (the interpreter raises `std::runtime_error` from both its
// compile-time and its run-time entry points, and any allocation can raise
// `std::bad_alloc`), so the process must never reach `std::terminate` with
// a raw libc++ message.
int main(int argc, char** argv) {
    try {
        driver::CommandLine cmd;
        int exit_code = 0;
        if (!driver::parse_command_line(argc, argv, cmd, exit_code))
            return exit_code;
        return driver::run(std::move(cmd));
    } catch (const std::exception& e) {
        // Mirrors the per-run handler in Compiler::run_pipeline: an empty
        // `what()` is the interpreter's "I already printed the diagnostic,
        // just terminate" marker (C2 / P2900 `__cpplet_terminate`), so it
        // must not grow a second "cpplet:" line here either.
        const char* what = e.what();
        if (what && *what) Diagnostics::emit_tool_error(std::cerr, what);
        return 1;
    } catch (...) {
        Diagnostics::emit_tool_error(std::cerr,
                                     "internal error (unknown exception)");
        return 1;
    }
}
