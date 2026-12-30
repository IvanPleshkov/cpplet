#pragma once

#include "compile_options.h"
#include "diagnostics/diagnostics.h"
#include "execution_liveness.h"

#include <optional>
#include <string>
#include <vector>

class VirtualFileSystem;
namespace target {
class Target;
}

class Compiler {
public:
    Compiler(std::string input_path,
             std::string output_path,
             VirtualFileSystem& file_system);

    int run();

    // Reads the input through phases 1-3 and prints each preprocessing token
    // to stdout in a stable text format suitable for golden tests.
    int dump_pp_tokens();

    // Reads the input through phases 1-4 and prints each preprocessed token
    // to stdout in a stable text format suitable for golden tests.
    int dump_preprocessed_tokens();

    // Phases 1-5: preprocess, then resolve escape sequences inside string and
    // character literals.
    int dump_escape_resolved_tokens();

    // Phases 1-6: phase 5 plus adjacent-string-literal concatenation.
    int dump_concatenated_tokens();

    // Phases 1-7: full lexer pipeline producing the parser-facing Token stream.
    int dump_tokens();

    // Phases 1-7 then parser spike: prints the AST as an indented
    // S-expression for golden tests.
    int dump_ast();

    // Parser + semantics scope build: prints the SymbolTable scope tree
    // as an indented S-expression for golden tests.
    int dump_symbols();

    // Parser + semantics resolution (collapses Ambiguous nodes where
    // lookup decides): prints the post-resolution AST.
    int dump_resolved_ast();

    // Slice-3 substitution. After resolving + marking dependent names,
    // walk the AST collecting every `TemplateId` whose template-name
    // resolves to a TemplateDecl, build a parameter→argument mapping,
    // and dump `substitute(wrapped, mapping)` for each unique
    // instantiation. Original AST is printed first, then one block
    // per unique substitution sorted by canonical spelling.
    int dump_instantiations();

    // Slice-4 instantiator output. Runs the full pipeline including
    // the instance work queue, then dumps the post-instantiation
    // SymbolTable. Lets goldens verify the instance Declarations and
    // their fresh sub-scopes land in the symbol table correctly.
    int dump_instance_symbols();

    // Tree-IR dump. Runs the full semantic prelude, then lowers the
    // resolved AST into an `ir::Module` and prints it as an indented
    // S-expression. Phase 2 stubs the lowering — empty modules until
    // Phase 3 lands. Drives debugging for all subsequent IR /
    // constexpr / codegen work.
    int dump_tree_ir();

    // The program in LIR (src/lir/lir.h), and as C (to `-o`, or stdout).
    int dump_lir();
    int emit_c();

    // Phase 4: run the program through the CEK interpreter
    // (`cps_interp`). Requires a `main` entry point. Prints the int
    // return value of `main` to stdout and uses it as the process exit
    // code. Errors during evaluation (placeholder hit, uninitialised
    // read, …) print to stderr and exit 1.
    int execute();

    // #906 — what `execute()` actually did, as opposed to what its exit
    // code says. The exit code carries three unrelated meanings (the
    // guest's own return, a rejected compilation, an interpreter trap) and
    // 0 is indistinguishable from "nothing executed"; this is the
    // unforgeable part. Valid after `execute()` returns, including when it
    // returns 1 from a trap. All-default (`entered_main == false`) for
    // every other mode, which never runs a program. Design: #901.
    const ExecutionLiveness& execution_liveness() const {
        return execution_liveness_;
    }

    // #906 — the structured diagnostics of this run. Already carry
    // `severity` and `tool_level`, so a caller classifies a failure
    // without parsing rendered text: a rejected compilation and an
    // interpreter trap are both Errors, but only the trap is tool-level.
    const Diagnostics& diagnostics() const { return diagnostics_; }

    // Override the default instantiation depth limit (1024). Used by
    // the CLI flag `--max-instantiation-depth=N`; mostly for tests
    // that need a small, predictable cutoff.
    void set_max_instantiation_depth(int d) { max_instantiation_depth_ = d; }

    // Override the convergence caps of the two resolve fixpoints in
    // `run_pipeline` (#446). Both are safety nets: reaching one means
    // resolution did NOT settle, which is now a hard error rather than a
    // silent hand-off of an under-resolved AST to lowering. Backed by the
    // CLI flags `--max-overload-hops=N` / `--max-resolve-rounds=N`, whose
    // real purpose is letting a test force the non-convergence path.
    void set_max_overload_hops(int n) { max_overload_hops_ = n; }
    void set_max_resolve_rounds(int n) { max_resolve_rounds_ = n; }

    // Same for the parser's own fixpoint, one phase earlier (#316).
    // 0 keeps `kDefaultMaxParsePasses`. Backed by `--max-parse-passes=N`.
    void set_max_parse_passes(int n) { max_parse_passes_ = n; }

    // Select the C++ standard version. Backs the CLI `-std=c++{23,26}`
    // flag. Default is `c++26` (the latest). Gates `^^` lexing,
    // reflection / pack-indexing / `template for` / etc. parser rules,
    // and the `__cplusplus` preprocessor macro value.
    void set_cpp_standard(CppStandard s) { cpp_standard_ = s; }
    CppStandard cpp_standard() const { return cpp_standard_; }

    // C++26 / P2900 — TU-level contract evaluation semantic. Backs
    // the CLI `-fcontracts={ignore,observe,enforce,quick_enforce}`
    // flag. Default `enforce` matches the proposal's recommended
    // default; the IR `ContractCheck` reads this through the Module.
    void set_contracts_semantic(ContractsSemantic s) { contracts_semantic_ = s; }
    ContractsSemantic contracts_semantic() const { return contracts_semantic_; }

    // #2300 — the target this compilation is FOR (docs/design/
    // target-abi.md). Backs `--target=<triple>`; the default is
    // `target::default_target()`. Owned per Compiler, never global, and
    // handed to the IR `Module` at lowering. Nothing reads it yet (T0).
    void set_target(const target::Target& t) { target_ = &t; }
    const target::Target& selected_target() const { return *target_; }

    // --program (build-system stage 1, #711): an additional translation
    // unit merged into this compilation. Each TU runs the lexer+parser
    // front end on its own (fresh Preprocessor — macros do not leak),
    // then the parse trees are merged into one Root in argv order before
    // scope build, so the whole pipeline sees ONE program: merged symbol
    // space, ODR redefinition diagnostics across TUs, exactly one main,
    // one execution. Empty (default) = ordinary single-TU run.
    void add_program_input(std::string path) {
        program_inputs_.push_back(std::move(path));
    }

    // #481 slice — backs the CLI `--diag-paths` flag: diagnostics print
    // the real input path where they would otherwise print `<unknown>`.
    // Opt-in; the default rendering is pinned by existing goldens (see
    // Diagnostics::set_paths_enabled for the mechanism and the split
    // between the single-TU default file and per-TU emitter stamps).
    void set_diag_paths(bool on) { diagnostics_.set_paths_enabled(on); }

    // Debug aid, backs the CLI `--dump-after=<pass>` flag. When set to a
    // pass name that `run_pipeline` runs, the pipeline prints the AST
    // (via `print_ast`) immediately after that pass and stops — regardless
    // of which mode invoked it. Empty (default) = run to the mode's own
    // stop point.
    void set_dump_after(std::string pass) { dump_after_pass_ = std::move(pass); }

    // #843 — the guest program's argument tail: everything after a
    // literal `--` on the cpplet command line. Under `--execute` an
    // entry point declared `int main(int argc, char** argv)` receives
    // argv[0] = this compilation's primary input path (the single-TU
    // input, or the first TU under `--program`) followed by this list;
    // `int main()` ignores it, and so does every dump mode. The
    // marshalling into guest memory is the runner's — see
    // `ProgramRunner::run`.
    // `--backend=c`: run the program as generated C. `dir` has the runtime
    // libraries (`rt/<triple>/`); empty: the interpreter runs it.
    void set_native_runtime(std::string dir) { native_runtime_ = std::move(dir); }
    void set_guest_args(std::vector<std::string> a) {
        guest_args_ = std::move(a);
    }

private:
    // The named stop points of the ONE canonical pipeline (`run_pipeline`).
    // Ordered by how far through the pipeline each mode runs — comparisons
    // (`stop >= Stage::TreeIr`) gate the later segments. `execute()`'s pass
    // sequence IS the canonical order; every other stage is a prefix/subset
    // of it. See docs/pipeline-inventory.md.
    enum class Stage {
        Symbols,          // --dump-symbols
        ResolvedAst,      // --dump-resolved-ast  (reduced instantiation)
        Instantiations,   // --dump-instantiations
        InstanceSymbols,  // --dump-instance-symbols
        TreeIr,           // --dump-tree-ir
        Lir,              // --dump-lir
        EmitC,            // --emit-c
        Execute,          // --execute
    };

    // The single copy of the ~40-pass driver. Runs the canonical pipeline
    // up to `stop`, timing each pass under CPPLET_PHASE_TIMING and honouring
    // `--dump-after`, then performs the mode-specific output (symbol dump /
    // AST dump / IR dump / run). Replaces the six hand-maintained copies.
    int run_pipeline(Stage stop);
    // One run of it. Null: a constraint has a value now that it had not, and all begins again.
    std::optional<int> run_once(Stage stop, bool may_begin_again);

    std::string input_path_;
    std::vector<std::string> program_inputs_;
    std::string output_path_;
    VirtualFileSystem& file_system_;
    // Accumulates diagnostics from every phase that runs during one of the
    // entry points above. Each entry point flushes this to stderr before
    // returning, and the exit code reflects `has_errors()`.
    Diagnostics diagnostics_;
    int max_instantiation_depth_ = 1024;
    int max_overload_hops_ = 32;
    int max_resolve_rounds_ = 24;
    int max_parse_passes_ = 0;
    CppStandard cpp_standard_ = CppStandard::Cpp26;
    ContractsSemantic contracts_semantic_ = ContractsSemantic::Enforce;
    const target::Target* target_;  // registry storage; set in the ctor
    std::string dump_after_pass_;
    std::vector<std::string> guest_args_;
    std::string native_runtime_;
    ExecutionLiveness execution_liveness_;
};
