#include "driver/run.h"

#include "compiler.h"
#include "diagnostics/diagnostics.h"
#include "driver/manifest.h"
#include "file_system/disk_file_system.h"
#include "preprocessor/preprocessor.h"
#include "target/target.h"

#include <cstdio>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace driver {

namespace {

// #2300 — THE gate each target step lifts as far as its consumers reach
// (docs/design/target-abi.md §7, §8). A mode is accepted for a
// non-default target only when EVERY stage it runs answers that target's
// questions — a stage that still spelled an LP64 fact would SILENTLY give
// x86_64 answers (`sizeof(void*)` 8 under i386), the substitution §0
// decision 5 forbids.
//
// Since T4 the whole front end and the lowering are target-correct: the
// preprocessor's macros (T1), the lexer's literal payload encoding (D12,
// T4), semantics' data-model rules (T2), the IR's identity and scalars
// (T3) and every record layout, `sizeof` / `alignof` / `offsetof` fold
// and member-pointer size, through the one ABI engine (T4). So every
// token dump, `--dump-ast` and every pipeline dump through
// `--dump-tree-ir` (alone, with `--program`, `--dump-after`, or `cpplet
// build`) is accepted. NOT `--execute` (nor `build` without a dump mode,
// which executes): the executor still holds every pointer as a host cell
// and every scalar in a host carrier (T5, T7). The phases-1-3 stub (no
// mode) is not a compilation and stays refused. `--dump-target` and
// `--dump-predefined-macros` are handled before this gate: they read
// nothing but the description. tests/unit/driver/target_* pin both sides;
// tools/target-corpus-cpplet.sh runs the corpus under every accepted mode.
bool compilation_supports(const target::Target& t, const CommandLine& cmd) {
    if (&t == &target::default_target()) return true;
    if (cmd.execute) return false;
    return cmd.dump_pp_tokens || cmd.dump_preprocessed_tokens
        || cmd.dump_escape_resolved_tokens || cmd.dump_concatenated_tokens
        || cmd.dump_tokens || cmd.dump_ast || cmd.dump_symbols
        || cmd.dump_resolved_ast || cmd.dump_instantiations
        || cmd.dump_instance_symbols || cmd.dump_tree_ir;
}

}  // namespace

int run(CommandLine cmd, RunReport* report) {
    // #2300 — `--dump-target` describes the selected target, not a
    // program: an input, another mode or a guest tail given with it is a
    // mistake, rejected rather than ignored.
    // The two no-input dumps also exclude each other and `--dump-after`
    // (which names a pipeline pass they never run): one would otherwise be
    // silently dropped.
    const bool any_other_mode = cmd.dump_pp_tokens || cmd.dump_preprocessed_tokens
        || cmd.dump_escape_resolved_tokens || cmd.dump_concatenated_tokens
        || cmd.dump_tokens || cmd.dump_ast || cmd.dump_symbols
        || cmd.dump_resolved_ast || cmd.dump_instantiations
        || cmd.dump_instance_symbols || cmd.dump_tree_ir || cmd.execute
        || cmd.program_mode || !cmd.dump_after.empty();
    if (cmd.dump_target) {
        const bool other_mode = any_other_mode || cmd.dump_predefined_macros;
        if (cmd.build_mode || !cmd.inputs.empty() || other_mode
            || !cmd.guest_args.empty()) {
            Diagnostics::emit_tool_error(
                std::cerr,
                "--dump-target takes no input file, no other mode and no guest arguments");
            return 2;
        }
        target::print_target_as_cpp(*cmd.selected_target, std::cout);
        return 0;
    }
    // #2300 (T1) — the predefined macros of an EMPTY translation unit:
    // the target's (TargetInfo::predefine_macros) and the language's.
    // `-std=` is honoured (it decides `__cplusplus`); an input, another
    // mode or a guest tail is rejected like `--dump-target`'s.
    if (cmd.dump_predefined_macros) {
        const bool other_mode = any_other_mode;
        if (cmd.build_mode || !cmd.inputs.empty() || other_mode
            || !cmd.guest_args.empty()) {
            Diagnostics::emit_tool_error(
                std::cerr,
                "--dump-predefined-macros takes no input file, no other mode and no "
                "guest arguments");
            return 2;
        }
        DiskFileSystem file_system(cmd.include_paths);
        Diagnostics diagnostics;
        const Preprocessor preprocessor(file_system, diagnostics, *cmd.selected_target,
                                        "<empty>", "", cmd.cpp_standard);
        preprocessor.print_macro_definitions(std::cout);
        return 0;
    }
    if (!compilation_supports(*cmd.selected_target, cmd)) {
        Diagnostics::emit_tool_error(
            std::cerr,
            "target " + cmd.selected_target->info.triple
                + " is accepted only with --dump-target, --dump-predefined-macros, a token dump, "
                  "--dump-ast or a pipeline dump through --dump-tree-ir: the executor does not "
                  "run a program for it yet (#2300)");
        return 2;
    }

    if (cmd.build_mode) {
        driver::Manifest manifest;
        std::string error;
        if (!driver::load_manifest(cmd.build_dir, manifest, error)) {
            Diagnostics::emit_tool_error(std::cerr, error);
            return 2;
        }
        if (cmd.build_plan) {
            // The deterministic build plan: the resolved TU list, in
            // build order, one per line — then stop.
            for (const std::string& tu : manifest.tus)
                std::cout << tu << '\n';
            return 0;
        }
        for (std::string& tu : manifest.tus)
            cmd.inputs.emplace_back(std::move(tu));
        // Manifest include dirs come after any CLI -I so a command-line
        // override can shadow a project header.
        for (std::filesystem::path& dir : manifest.include_dirs)
            cmd.include_paths.emplace_back(std::move(dir));
        if (!cmd.std_flag_given && manifest.std_version == "c++23")
            cmd.cpp_standard = CppStandard::Cpp23;
        // A build IS a whole program; with no mode flag the default
        // action is to run it. An accompanying pipeline dump flag dumps
        // the merged program instead; a per-TU token/AST dump flag is
        // rejected by the --program check below, exit 2.
        cmd.program_mode = true;
        const bool mode_selected = cmd.dump_pp_tokens
            || cmd.dump_preprocessed_tokens
            || cmd.dump_escape_resolved_tokens || cmd.dump_concatenated_tokens
            || cmd.dump_tokens || cmd.dump_ast || cmd.dump_symbols
            || cmd.dump_resolved_ast || cmd.dump_instantiations
            || cmd.dump_instance_symbols || cmd.dump_tree_ir || cmd.execute;
        if (!mode_selected) cmd.execute = true;
    }

    if (cmd.inputs.empty()) {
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
            "  --dump-target                 the selected target as a C++ file of\n"
            "                                static_asserts (no input)\n"
            "  --dump-predefined-macros      the predefined macros, one sorted #define\n"
            "                                per line, like -dM -E (no input)\n"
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
            "  -std=c++23 | -std=c++26       select the language standard (default c++26)\n",
            stderr);
        // The triples come from the registry, never spelled here.
        const std::vector<std::string> triples = target::canonical_triples();
        for (std::size_t t = 0; t < triples.size(); ++t) {
            std::string line = t == 0 ? "  --target=<triple>             " : std::string(32, ' ');
            line += triples[t];
            if (t == 0) line += " (default; the others: every dump mode, no --execute yet)";
            line += '\n';
            std::fputs(line.c_str(), stderr);
        }
        std::fputs(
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
    if (cmd.program_mode) {
        const bool pipeline_mode = cmd.dump_symbols || cmd.dump_resolved_ast
            || cmd.dump_instantiations || cmd.dump_instance_symbols
            || cmd.dump_tree_ir || cmd.execute;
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
    // nonzero exit. An exception from any input propagates to the caller's
    // handler and exits 1 — same as the lone-process case, and later
    // inputs never start. Under --program the loop degenerates to a single
    // iteration: one Compiler sees the whole list and merges it.
    for (std::size_t i = 0; i < cmd.inputs.size();) {
        DiskFileSystem file_system(cmd.include_paths);
        Compiler compiler(std::move(cmd.inputs[i++]), cmd.output, file_system);
        if (cmd.program_mode)
            for (; i < cmd.inputs.size(); ++i)
                compiler.add_program_input(std::move(cmd.inputs[i]));
        compiler.set_max_instantiation_depth(cmd.max_instantiation_depth);
        compiler.set_max_overload_hops(cmd.max_overload_hops);
        compiler.set_max_resolve_rounds(cmd.max_resolve_rounds);
        compiler.set_max_parse_passes(cmd.max_parse_passes);
        compiler.set_cpp_standard(cmd.cpp_standard);
        compiler.set_contracts_semantic(cmd.contracts_semantic);
        compiler.set_target(*cmd.selected_target);
        compiler.set_diag_paths(cmd.diag_paths);
        compiler.set_dump_after(cmd.dump_after);
        compiler.set_guest_args(cmd.guest_args);
        int rc;
        if (cmd.dump_pp_tokens) rc = compiler.dump_pp_tokens();
        else if (cmd.dump_preprocessed_tokens) rc = compiler.dump_preprocessed_tokens();
        else if (cmd.dump_escape_resolved_tokens) rc = compiler.dump_escape_resolved_tokens();
        else if (cmd.dump_concatenated_tokens) rc = compiler.dump_concatenated_tokens();
        else if (cmd.dump_tokens) rc = compiler.dump_tokens();
        else if (cmd.dump_ast) rc = compiler.dump_ast();
        else if (cmd.dump_symbols) rc = compiler.dump_symbols();
        else if (cmd.dump_resolved_ast) rc = compiler.dump_resolved_ast();
        else if (cmd.dump_instantiations) rc = compiler.dump_instantiations();
        else if (cmd.dump_instance_symbols) rc = compiler.dump_instance_symbols();
        else if (cmd.dump_tree_ir) rc = compiler.dump_tree_ir();
        else if (cmd.execute) rc = compiler.execute();
        else rc = compiler.run();
        // #906 — latched per input rather than once at the end so the
        // report describes the input that decided the status, including
        // when that input is the one that failed.
        if (report) {
            report->liveness = compiler.execution_liveness();
            report->had_errors = compiler.diagnostics().has_errors();
        }
        // A separate process flushes everything at exit; match that boundary
        // so concatenated stdout/stderr stay byte-identical to N runs.
        std::cout.flush();
        std::fflush(stdout);
        if (rc != 0) return rc;
    }
    return 0;
}

}  // namespace driver
