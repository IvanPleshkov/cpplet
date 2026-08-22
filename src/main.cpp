#include "compile_options.h"
#include "compiler.h"
#include "diagnostics/diagnostics.h"
#include "driver/manifest.h"
#include "file_system/disk_file_system.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

// The real driver. `main` below is nothing but the top-level exception
// handler (#300): every phase this calls into may throw — the interpreter
// raises `std::runtime_error` from both its compile-time and its run-time
// entry points, and any allocation can raise `std::bad_alloc` — so the
// process must never reach `std::terminate` with a raw libc++ message.
int run_compiler(int argc, char** argv) {
    std::vector<std::string> inputs;
    std::string output = "out.wasm";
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
    bool execute = false;
    bool program_mode = false;
    bool diag_paths = false;
    int max_instantiation_depth = 1024;
    int max_overload_hops = 32;
    int max_resolve_rounds = 8;
    int max_parse_passes = 0;  // 0 = kDefaultMaxParsePasses
    CppStandard cpp_standard = CppStandard::Cpp26;
    bool std_flag_given = false;  // a CLI -std overrides the manifest's `std`
    ContractsSemantic contracts_semantic = ContractsSemantic::Enforce;
    std::string dump_after;
    std::vector<std::filesystem::path> include_paths;
    // #843 — the guest program's argument tail: everything after a literal
    // `--`. Becomes argv[1..] of the executed entry point.
    std::vector<std::string> guest_args;

    // `cpplet build [dir]` (manifest v0, docs/build-system.md): read
    // <dir>/project.cpplet and feed its expanded TU list to the ordinary
    // --program path below. The subcommand must be argv[1]; everything
    // after it is parsed by the same option loop, with the one positional
    // argument meaning the project directory instead of an input file.
    const bool build_mode = argc >= 2 && std::string_view(argv[1]) == "build";
    bool build_plan = false;
    std::string build_dir = ".";
    bool build_dir_given = false;

    for (int i = build_mode ? 2 : 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--") {
            // #843 — the ONE separator: everything past it belongs to the
            // GUEST program, not to cpplet. Option parsing stops here
            // because a guest tail may legitimately contain tokens that
            // look like cpplet flags (`cpplet --execute self.cpp -- -I std
            // prog.cpp`). Under --execute the tail lands in the entry
            // point's argv[1..]; every other mode ignores it.
            for (++i; i < argc; ++i) guest_args.emplace_back(argv[i]);
            break;
        }
        if (arg == "-o" && i + 1 < argc) {
            output = argv[++i];
        } else if (arg == "-I" && i + 1 < argc) {
            include_paths.emplace_back(argv[++i]);
        } else if (arg.size() > 2 && arg.substr(0, 2) == "-I") {
            include_paths.emplace_back(std::string(arg.substr(2)));
        } else if (arg == "--dump-pp-tokens") {
            dump_pp_tokens = true;
        } else if (arg == "--dump-preprocessed-tokens") {
            dump_preprocessed_tokens = true;
        } else if (arg == "--dump-escape-resolved-tokens") {
            dump_escape_resolved_tokens = true;
        } else if (arg == "--dump-concatenated-tokens") {
            dump_concatenated_tokens = true;
        } else if (arg == "--dump-tokens") {
            dump_tokens = true;
        } else if (arg == "--dump-ast") {
            dump_ast = true;
        } else if (arg == "--dump-symbols") {
            dump_symbols = true;
        } else if (arg == "--dump-resolved-ast") {
            dump_resolved_ast = true;
        } else if (arg == "--dump-instantiations") {
            dump_instantiations = true;
        } else if (arg == "--dump-instance-symbols") {
            dump_instance_symbols = true;
        } else if (arg == "--dump-tree-ir") {
            dump_tree_ir = true;
        } else if (arg.size() > 13 && arg.substr(0, 13) == "--dump-after=") {
            // Debug aid: dump the AST right after the named pipeline pass and
            // stop, in whatever mode is selected. Pass names are the STEP
            // labels in Compiler::run_pipeline (e.g. build_scopes,
            // instantiate_all, resolve_overloads).
            dump_after = std::string(arg.substr(13));
        } else if (arg == "--execute") {
            execute = true;
        } else if (arg == "--diag-paths") {
            // #481 slice: print real input paths in diagnostics instead
            // of `<unknown>`. Opt-in — the `<unknown>` spelling is
            // pinned by existing goldens.
            diag_paths = true;
        } else if (arg == "--program") {
            // Build-system stage 1 (#711): treat the whole input list as
            // ONE program — merged symbol space, one main, one execution —
            // instead of N independent sequential compilations.
            program_mode = true;
        } else if (build_mode && arg == "--plan") {
            build_plan = true;
        } else if (arg.size() > 26
                    && arg.substr(0, 26) == "--max-instantiation-depth=") {
            // argv strings are null-terminated, so we can read from
            // the original `argv[i]` past the prefix safely.
            max_instantiation_depth = std::atoi(argv[i] + 26);
            if (max_instantiation_depth < 1) max_instantiation_depth = 1;
        } else if (arg.size() > 20 && arg.substr(0, 20) == "--max-overload-hops=") {
            // Runaway backstop for the auto/overload chain fixpoint (#446).
            // Lowering it is how a test reaches the non-convergence error.
            max_overload_hops = std::atoi(argv[i] + 20);
            if (max_overload_hops < 1) max_overload_hops = 1;
        } else if (arg.size() > 21 && arg.substr(0, 21) == "--max-resolve-rounds=") {
            max_resolve_rounds = std::atoi(argv[i] + 21);
            if (max_resolve_rounds < 1) max_resolve_rounds = 1;
        } else if (arg.size() > 19 && arg.substr(0, 19) == "--max-parse-passes=") {
            // Same idea one phase earlier (#316): the parser's outer rule
            // fixpoint. Lowering it is how a test reaches its
            // non-convergence fatal.
            max_parse_passes = std::atoi(argv[i] + 19);
            if (max_parse_passes < 1) max_parse_passes = 1;
        } else if (arg == "-std=c++23") {
            cpp_standard = CppStandard::Cpp23;
            std_flag_given = true;
        } else if (arg == "-std=c++26") {
            cpp_standard = CppStandard::Cpp26;
            std_flag_given = true;
        } else if (arg.size() > 5 && arg.substr(0, 5) == "-std=") {
            Diagnostics::emit_tool_error(
                std::cerr,
                "unsupported -std value '" + std::string(arg.substr(5))
                    + "' (use c++23 or c++26)");
            return 2;
        } else if (arg.size() > 12 && arg.substr(0, 12) == "-fcontracts=") {
            const std::string_view v = arg.substr(12);
            if (v == "ignore") {
                contracts_semantic = ContractsSemantic::Ignore;
            } else if (v == "observe") {
                contracts_semantic = ContractsSemantic::Observe;
            } else if (v == "enforce") {
                contracts_semantic = ContractsSemantic::Enforce;
            } else if (v == "quick_enforce") {
                contracts_semantic = ContractsSemantic::QuickEnforce;
            } else {
                Diagnostics::emit_tool_error(
                    std::cerr,
                    "unsupported -fcontracts value '" + std::string(v)
                        + "' (use ignore|observe|enforce|quick_enforce)");
                return 2;
            }
        } else if (!arg.empty() && arg[0] != '-') {
            if (build_mode) {
                if (build_dir_given) {
                    Diagnostics::emit_tool_error(
                        std::cerr,
                        "build takes at most one project directory (got '"
                            + build_dir + "' and '" + std::string(arg) + "')");
                    return 2;
                }
                build_dir = arg;
                build_dir_given = true;
            } else {
                inputs.emplace_back(arg);
            }
        } else {
            Diagnostics::emit_tool_error(std::cerr,
                                         std::string("unknown option ") + argv[i]);
            return 2;
        }
    }

    if (build_mode) {
        driver::Manifest manifest;
        std::string error;
        if (!driver::load_manifest(build_dir, manifest, error)) {
            Diagnostics::emit_tool_error(std::cerr, error);
            return 2;
        }
        if (build_plan) {
            // The deterministic build plan: the resolved TU list, in
            // build order, one per line — then stop.
            for (const std::string& tu : manifest.tus)
                std::cout << tu << '\n';
            return 0;
        }
        for (std::string& tu : manifest.tus)
            inputs.emplace_back(std::move(tu));
        // Manifest include dirs come after any CLI -I so a command-line
        // override can shadow a project header.
        for (std::filesystem::path& dir : manifest.include_dirs)
            include_paths.emplace_back(std::move(dir));
        if (!std_flag_given && manifest.std_version == "c++23")
            cpp_standard = CppStandard::Cpp23;
        // A build IS a whole program; with no mode flag the default
        // action is to run it. An accompanying pipeline dump flag dumps
        // the merged program instead; a per-TU token/AST dump flag is
        // rejected by the --program check below, exit 2.
        program_mode = true;
        const bool mode_selected = dump_pp_tokens || dump_preprocessed_tokens
            || dump_escape_resolved_tokens || dump_concatenated_tokens
            || dump_tokens || dump_ast || dump_symbols || dump_resolved_ast
            || dump_instantiations || dump_instance_symbols || dump_tree_ir
            || execute;
        if (!mode_selected) execute = true;
    }

    if (inputs.empty()) {
        std::fputs(
            "usage: cpplet [MODE] [options] <input.cpp>... [-- <guest args>]\n"
            "       cpplet build [dir] [--plan] [options]\n"
            "\n"
            "modes (pick one; default runs the incomplete phases-4-7 stub):\n"
            "  --execute                     run the program through the CPS interpreter\n"
            "  --dump-pp-tokens              phase 1-3 preprocessing tokens\n"
            "  --dump-preprocessed-tokens    phase 4 preprocessed tokens\n"
            "  --dump-escape-resolved-tokens phase 5 escape-resolved tokens\n"
            "  --dump-concatenated-tokens    phase 6 concatenated tokens\n"
            "  --dump-tokens                 phase 7 parser-facing tokens\n"
            "  --dump-ast                    parsed AST\n"
            "  --dump-symbols                symbol table after scope build\n"
            "  --dump-resolved-ast           AST after name/overload resolution\n"
            "  --dump-instantiations         AST + template instances\n"
            "  --dump-instance-symbols       symbol table after instantiation\n"
            "  --dump-tree-ir                lowered Tree IR module\n"
            "\n"
            "options:\n"
            "  build [dir] [--plan]          read <dir>/project.cpplet (default: .) and run\n"
            "                                its expanded TU list as one --program;\n"
            "                                --plan prints the resolved list and stops\n"
            "  --program                     treat all inputs as ONE program (merged symbol\n"
            "                                space, one main, one execution) instead of N\n"
            "                                independent sequential compilations\n"
            "  --diag-paths                  print real input paths in diagnostics instead\n"
            "                                of <unknown>\n"
            "  -I <dir>                      add an include search directory\n"
            "  -o <file>                     output path (inert; no codegen yet)\n"
            "  -std=c++23 | -std=c++26       select the language standard (default c++26)\n"
            "  -fcontracts=<ignore|observe|enforce|quick_enforce>\n"
            "                                TU-level contract semantic (default enforce)\n"
            "  --max-instantiation-depth=N   template instantiation depth cap (default 1024)\n"
            "  --max-overload-hops=N         auto/overload fixpoint backstop (default 32)\n"
            "  --max-resolve-rounds=N        residual instantiation fixpoint backstop (default 8)\n"
            "  --dump-after=<pass>           dump the AST after the named pipeline pass and stop\n"
            "  -- <guest args>               end of cpplet options; the rest is the executed\n"
            "                                program's argv[1..] (argv[0] = the input path)\n",
            stderr);
        return 2;
    }

    // --program (#711) runs the canonical pipeline once over the merged
    // program, so it only composes with the modes that go through it; the
    // token dumps and --dump-ast are per-TU views by construction.
    if (program_mode) {
        const bool pipeline_mode = dump_symbols || dump_resolved_ast
            || dump_instantiations || dump_instance_symbols || dump_tree_ir
            || execute;
        if (!pipeline_mode) {
            Diagnostics::emit_tool_error(
                std::cerr,
                "--program requires --execute or a pipeline dump mode "
                "(--dump-symbols and later); token/AST dumps are per-TU — "
                "run them on each input separately");
            return 2;
        }
    }

    // N inputs behave exactly like N sequential cpplet processes: a fresh
    // Compiler (and file system) per input, argv order, stop at the first
    // nonzero exit. An exception from any input propagates to `main`'s
    // handler below and exits 1 — same as the lone-process case, and later
    // inputs never start. Under --program the loop degenerates to a single
    // iteration: one Compiler sees the whole list and merges it.
    for (std::size_t i = 0; i < inputs.size();) {
        DiskFileSystem file_system(include_paths);
        Compiler compiler(std::move(inputs[i++]), output, file_system);
        if (program_mode)
            for (; i < inputs.size(); ++i)
                compiler.add_program_input(std::move(inputs[i]));
        compiler.set_max_instantiation_depth(max_instantiation_depth);
        compiler.set_max_overload_hops(max_overload_hops);
        compiler.set_max_resolve_rounds(max_resolve_rounds);
        compiler.set_max_parse_passes(max_parse_passes);
        compiler.set_cpp_standard(cpp_standard);
        compiler.set_contracts_semantic(contracts_semantic);
        compiler.set_diag_paths(diag_paths);
        compiler.set_dump_after(dump_after);
        compiler.set_guest_args(guest_args);
        int rc;
        if (dump_pp_tokens) rc = compiler.dump_pp_tokens();
        else if (dump_preprocessed_tokens) rc = compiler.dump_preprocessed_tokens();
        else if (dump_escape_resolved_tokens) rc = compiler.dump_escape_resolved_tokens();
        else if (dump_concatenated_tokens) rc = compiler.dump_concatenated_tokens();
        else if (dump_tokens) rc = compiler.dump_tokens();
        else if (dump_ast) rc = compiler.dump_ast();
        else if (dump_symbols) rc = compiler.dump_symbols();
        else if (dump_resolved_ast) rc = compiler.dump_resolved_ast();
        else if (dump_instantiations) rc = compiler.dump_instantiations();
        else if (dump_instance_symbols) rc = compiler.dump_instance_symbols();
        else if (dump_tree_ir) rc = compiler.dump_tree_ir();
        else if (execute) rc = compiler.execute();
        else rc = compiler.run();
        // A separate process flushes everything at exit; match that boundary
        // so concatenated stdout/stderr stay byte-identical to N runs.
        std::cout.flush();
        std::fflush(stdout);
        if (rc != 0) return rc;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run_compiler(argc, argv);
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
