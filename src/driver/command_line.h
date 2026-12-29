#pragma once

#include "compile_options.h"
#include "target/target.h"

#include <filesystem>
#include <string>
#include <vector>

namespace driver {

// Everything `run_compiler` used to keep in locals, in one struct.
//
// Split out of main.cpp for the test harness (#906, design in #901): the
// harness feeds `parse_command_line` the tokens from a test's `.args`
// file VERBATIM, so `-I`, `--diag-paths`, `--` and the guest tail (#843)
// mean in a test exactly what they mean in a real invocation.
// Re-implementing option parsing inside the harness was ruled out for
// that reason — two parsers drift, and the drift shows up as a test that
// passes against a command line production never runs.
struct CommandLine {
    std::vector<std::string> inputs;
    std::string output;

    bool dump_pp_tokens = false;
    bool dump_preprocessed_tokens = false;
    bool dump_escape_resolved_tokens = false;
    bool dump_concatenated_tokens = false;
    bool dump_tokens = false;
    bool dump_ast = false;
    bool dump_symbols = false;
    bool dump_resolved_ast = false;
    bool dump_instantiations = false;
    bool dump_instance_symbols = false;
    bool dump_tree_ir = false;
    bool dump_lir = false;
    bool emit_c = false;       // to `output` when -o was given, else stdout
    bool execute = false;
    bool native = false;       // --backend=c: --execute builds and runs C
    // #2300 — print the selected target description as a C++ file of
    // static_asserts (the oracle bridge, tools/target-oracle.sh) and stop.
    // Takes no input.
    bool dump_target = false;
    // #2300 (T1) — print the predefined macros of the selected target and
    // language standard, `-dM -E` style (one sorted `#define` per line),
    // and stop. Takes no input; accepted for EVERY target, because it
    // reads nothing but the description and the language options.
    bool dump_predefined_macros = false;

    bool program_mode = false;
    bool diag_paths = false;

    int max_instantiation_depth = 1024;
    int max_overload_hops = 32;
    int max_resolve_rounds = 24;
    int max_parse_passes = 0;  // 0 = kDefaultMaxParsePasses

    CppStandard cpp_standard = CppStandard::Cpp26;
    // A CLI -std overrides the manifest's `std`, so `run` has to know
    // whether the value above came from the command line or the default.
    bool std_flag_given = false;
    ContractsSemantic contracts_semantic = ContractsSemantic::Enforce;
    // #2300 — `--target=<triple>`, already looked up: an unknown triple is
    // rejected here, so `run` never sees one. Registry storage, never null.
    const ::target::Target* selected_target = &::target::default_target();

    std::string dump_after;
    std::vector<std::filesystem::path> include_paths;
    // #2858 — `-nostdinc++`: do not append cpplet's own std/ (the `std`
    // directory next to the running binary) after `include_paths`.
    bool no_std_include = false;
    // #843 — the guest program's argument tail: everything after a
    // literal `--`. Becomes argv[1..] of the executed entry point.
    std::vector<std::string> guest_args;

    // `cpplet build [dir]` (manifest v0, docs/build-system.md). The
    // subcommand must be argv[1]; the manifest is not read here — that is
    // `run`'s job, because parsing stays pure.
    bool build_mode = false;
    bool build_plan = false;
    std::string build_dir = ".";
    bool build_dir_given = false;
};

// Parse `argv` into `out`. PURE over the command line — opens no file
// except a `@file` response file named on it — and touches no global state, so the harness can call it per test in a
// forked child without ordering hazards.
//
// Returns false when the command line is rejected; the diagnostic has
// already been written to `std::cerr` and `exit_code` holds the status to
// return (2 for every rejection today).
bool parse_command_line(int argc, char** argv,
                        CommandLine& out, int& exit_code);

}  // namespace driver
