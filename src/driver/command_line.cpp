#include "driver/command_line.h"

#include "diagnostics/diagnostics.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace driver {

namespace {

// `@file` response files: the file's whitespace-separated tokens replace
// the argument (clang / gcc convention). A TU list of a few hundred paths
// does not fit the argument line of every tool a run may be wrapped in
// (heaptrack's record buffer is 4 KB; the whole-program ladder's list is
// 6.6 KB). Nested `@file`s expand recursively with a small depth cap; a
// token that starts with `@` past the `--` separator belongs to the
// guest program and is never expanded (the loop below stops at `--`).
bool expand_response_file(const std::string& path, int depth,
                          std::vector<std::string>& into) {
    if (depth > 8) {
        Diagnostics::emit_tool_error(
            std::cerr, "response file '" + path + "' nests too deeply");
        return false;
    }
    std::ifstream in(path);
    if (!in) {
        Diagnostics::emit_tool_error(
            std::cerr, "cannot read response file '" + path + "'");
        return false;
    }
    std::string tok;
    while (in >> tok) {
        if (tok == "--") {
            // The rest of the file is the guest tail; copy it verbatim.
            into.push_back(tok);
            while (in >> tok) into.push_back(tok);
            break;
        }
        if (tok.size() > 1 && tok[0] == '@') {
            if (!expand_response_file(tok.substr(1), depth + 1, into))
                return false;
        } else {
            into.push_back(tok);
        }
    }
    return true;
}

}  // namespace

bool parse_command_line(int argc, char** argv_in,
                        CommandLine& out, int& exit_code) {
    // Expand `@file` arguments first so the option loop sees one flat
    // list; everything past `--` is copied untouched.
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        std::string_view a = argv_in[i];
        if (i > 0 && a.size() > 1 && a[0] == '@') {
            if (!expand_response_file(std::string(a.substr(1)), 0, args)) {
                exit_code = 2;
                return false;
            }
        } else if (a == "--") {
            for (; i < argc; ++i) args.emplace_back(argv_in[i]);
            break;
        } else {
            args.emplace_back(a);
        }
    }
    argc = static_cast<int>(args.size());
    auto argv = [&args](int i) { return args[static_cast<size_t>(i)].c_str(); };

    // `cpplet build [dir]` (manifest v0, docs/build-system.md): the
    // subcommand must be argv[1]; everything after it is parsed by the
    // same option loop, with the one positional argument meaning the
    // project directory instead of an input file.
    out.build_mode = argc >= 2 && std::string_view(argv(1)) == "build";

    // #2559 — the spelling of the first `--target=`, to refuse a second.
    std::string first_target_flag;

    for (int i = out.build_mode ? 2 : 1; i < argc; ++i) {
        std::string_view arg = argv(i);
        if (arg == "--") {
            // #843 — the ONE separator: everything past it belongs to the
            // GUEST program, not to cpplet. Option parsing stops here
            // because a guest tail may legitimately contain tokens that
            // look like cpplet flags (`cpplet --execute self.cpp -- -I std
            // prog.cpp`). Under --execute the tail lands in the entry
            // point's argv[1..]; every other mode ignores it.
            for (++i; i < argc; ++i) out.guest_args.emplace_back(argv(i));
            break;
        }
        if (arg == "-o" && i + 1 < argc) {
            out.output = argv(++i);
        } else if (arg == "-I" && i + 1 < argc) {
            out.include_paths.emplace_back(argv(++i));
        } else if (arg.size() > 2 && arg.substr(0, 2) == "-I") {
            out.include_paths.emplace_back(std::string(arg.substr(2)));
        } else if (arg == "-nostdinc++") {
            // #2858 — opt out of the implicit std/ search directory.
            out.no_std_include = true;
        } else if (arg == "--dump-pp-tokens") {
            out.dump_pp_tokens = true;
        } else if (arg == "--dump-preprocessed-tokens") {
            out.dump_preprocessed_tokens = true;
        } else if (arg == "--dump-escape-resolved-tokens") {
            out.dump_escape_resolved_tokens = true;
        } else if (arg == "--dump-concatenated-tokens") {
            out.dump_concatenated_tokens = true;
        } else if (arg == "--dump-tokens") {
            out.dump_tokens = true;
        } else if (arg == "--dump-ast") {
            out.dump_ast = true;
        } else if (arg == "--dump-symbols") {
            out.dump_symbols = true;
        } else if (arg == "--dump-resolved-ast") {
            out.dump_resolved_ast = true;
        } else if (arg == "--dump-instantiations") {
            out.dump_instantiations = true;
        } else if (arg == "--dump-instance-symbols") {
            out.dump_instance_symbols = true;
        } else if (arg == "--dump-tree-ir") {
            out.dump_tree_ir = true;
        } else if (arg == "--dump-lir") {
            out.dump_lir = true;
        } else if (arg == "--emit-c") {
            out.emit_c = true;
        } else if (arg.size() >= 10 && arg.substr(0, 10) == "--backend=") {
            // Who runs the program under --execute (docs/design/codegen.md).
            const std::string_view which = arg.substr(10);
            if (which != "interp" && which != "c") {
                Diagnostics::emit_tool_error(
                    std::cerr, "unknown backend '" + std::string(which) + "' (use interp or c)");
                exit_code = 2;
                return false;
            }
            out.native = which == "c";
        } else if (arg.size() > 13 && arg.substr(0, 13) == "--dump-after=") {
            // Debug aid: dump the AST right after the named pipeline pass and
            // stop, in whatever mode is selected. Pass names are the STEP
            // labels in Compiler::run_pipeline (e.g. build_scopes,
            // instantiate_all, resolve_overloads).
            out.dump_after = std::string(arg.substr(13));
        } else if (arg == "--dump-target") {
            out.dump_target = true;
        } else if (arg == "--dump-predefined-macros") {
            out.dump_predefined_macros = true;
        } else if (arg.size() >= 9 && arg.substr(0, 9) == "--target=") {
            // #2300 — the target description of this compilation
            // (docs/design/target-abi.md). Looked up HERE so an unknown
            // triple is a command-line rejection like a bad `-std=`.
            //
            // #2559 — at most ONE `--target`, even a repeat of the same
            // triple. A last-one-wins flag let a later `--target=` (a
            // test's `.args`, appended after the `--target=` a per-target
            // run prepends) silently decide which target the compilation
            // was for while the caller graded it as the other one. A
            // compilation's target is never a default to be overridden,
            // so a second spelling is a contradiction, not a refinement.
            if (!first_target_flag.empty()) {
                Diagnostics::emit_tool_error(
                    std::cerr,
                    "--target given more than once ('" + first_target_flag
                        + "', then '" + std::string(arg)
                        + "'); a compilation has exactly one target");
                exit_code = 2;
                return false;
            }
            first_target_flag = std::string(arg);
            const std::string_view triple = arg.substr(9);
            const target::Target* t = target::lookup(triple);
            if (!t) {
                std::string known;
                for (const std::string& c : target::canonical_triples())
                    known += (known.empty() ? "" : " or ") + c;
                Diagnostics::emit_tool_error(
                    std::cerr,
                    "unknown target triple '" + std::string(triple) + "' (use " + known + ")");
                exit_code = 2;
                return false;
            }
            out.selected_target = t;
        } else if (arg == "--execute") {
            out.execute = true;
        } else if (arg == "--diag-paths") {
            // #481 slice: print real input paths in diagnostics instead
            // of `<unknown>`. Opt-in — the `<unknown>` spelling is
            // pinned by existing goldens.
            out.diag_paths = true;
        } else if (arg == "--program") {
            // Build-system stage 1 (#711): treat the whole input list as
            // ONE program — merged symbol space, one main, one execution —
            // instead of N independent sequential compilations.
            out.program_mode = true;
        } else if (out.build_mode && arg == "--plan") {
            out.build_plan = true;
        } else if (arg.size() > 26
                    && arg.substr(0, 26) == "--max-instantiation-depth=") {
            // argv strings are null-terminated, so we can read from
            // the original `argv(i)` past the prefix safely.
            out.max_instantiation_depth = std::atoi(argv(i) + 26);
            if (out.max_instantiation_depth < 1) out.max_instantiation_depth = 1;
        } else if (arg.size() > 20 && arg.substr(0, 20) == "--max-overload-hops=") {
            // Runaway backstop for the auto/overload chain fixpoint (#446).
            // Lowering it is how a test reaches the non-convergence error.
            out.max_overload_hops = std::atoi(argv(i) + 20);
            if (out.max_overload_hops < 1) out.max_overload_hops = 1;
        } else if (arg.size() > 21 && arg.substr(0, 21) == "--max-resolve-rounds=") {
            out.max_resolve_rounds = std::atoi(argv(i) + 21);
            if (out.max_resolve_rounds < 1) out.max_resolve_rounds = 1;
        } else if (arg.size() > 19 && arg.substr(0, 19) == "--max-parse-passes=") {
            // Same idea one phase earlier (#316): the parser's outer rule
            // fixpoint. Lowering it is how a test reaches its
            // non-convergence fatal.
            out.max_parse_passes = std::atoi(argv(i) + 19);
            if (out.max_parse_passes < 1) out.max_parse_passes = 1;
        } else if (arg == "-std=c++23") {
            out.cpp_standard = CppStandard::Cpp23;
            out.std_flag_given = true;
        } else if (arg == "-std=c++26") {
            out.cpp_standard = CppStandard::Cpp26;
            out.std_flag_given = true;
        } else if (arg.size() > 5 && arg.substr(0, 5) == "-std=") {
            Diagnostics::emit_tool_error(
                std::cerr,
                "unsupported -std value '" + std::string(arg.substr(5))
                    + "' (use c++23 or c++26)");
            exit_code = 2;
            return false;
        } else if (arg.size() > 12 && arg.substr(0, 12) == "-fcontracts=") {
            const std::string_view v = arg.substr(12);
            if (v == "ignore") {
                out.contracts_semantic = ContractsSemantic::Ignore;
            } else if (v == "observe") {
                out.contracts_semantic = ContractsSemantic::Observe;
            } else if (v == "enforce") {
                out.contracts_semantic = ContractsSemantic::Enforce;
            } else if (v == "quick_enforce") {
                out.contracts_semantic = ContractsSemantic::QuickEnforce;
            } else {
                Diagnostics::emit_tool_error(
                    std::cerr,
                    "unsupported -fcontracts value '" + std::string(v)
                        + "' (use ignore|observe|enforce|quick_enforce)");
                exit_code = 2;
                return false;
            }
        } else if (!arg.empty() && arg[0] != '-') {
            if (out.build_mode) {
                if (out.build_dir_given) {
                    Diagnostics::emit_tool_error(
                        std::cerr,
                        "build takes at most one project directory (got '"
                            + out.build_dir + "' and '" + std::string(arg) + "')");
                    exit_code = 2;
                    return false;
                }
                out.build_dir = arg;
                out.build_dir_given = true;
            } else {
                out.inputs.emplace_back(arg);
            }
        } else {
            Diagnostics::emit_tool_error(std::cerr,
                                         std::string("unknown option ") + argv(i));
            exit_code = 2;
            return false;
        }
    }

    exit_code = 0;
    return true;
}

}  // namespace driver
