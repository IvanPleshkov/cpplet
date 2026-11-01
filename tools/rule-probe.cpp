// Per-rule parser probe (#322).
//
// The parser is a fixpoint over ~130 rewrite rules whose only feedback
// channel used to be the whole golden suite: to find out what ONE rule
// does to a given input you had to run the full pipeline, dump the
// final AST, and infer backwards through every other rule that also
// fired. This tool cuts that loop:
//
//   rule-probe --rule=binary-op snippet.cpp
//
// runs the front end up to the rule fixpoint with ONLY `binary-op`
// enabled, prints one line per firing (the committed RuleResult:
// position, how many children it consumed, what it produced) and then
// the resulting tree. Add `--no-skeleton` to hand the rule raw
// pre-folded tokens instead of the skeleton's partially-folded
// declaration structure.
//
// It deliberately links the SAME parser the compiler runs (every
// object except `main.o`) rather than re-implementing a mini driver:
// a harness whose parser can drift from the real one asserts nothing.
// The knobs it drives — `ParserOptions::only_rules` / `skip_skeleton`
// / `fire_trace` — are inert for every production caller.
//
// Scope: the probe covers the main rule-engine fixpoint. Rules the
// skeleton dispatches inline (leaf conversions and the composer set —
// see `skeleton_only()` in spike_rules.cpp) are not individually
// selectable; `--list-rules` prints exactly the set that is.

#include "diagnostics/diagnostics.h"
#include "file_system/disk_file_system.h"
#include "lexer/lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "parser/rule.h"
#include "preprocessor/preprocessor.h"
#include "target/target.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

void usage(std::ostream& out) {
    out <<
        "usage: rule-probe [options] <file>\n"
        "\n"
        "Run the parser's rule fixpoint over <file> with a chosen rule\n"
        "subset and report every firing.\n"
        "\n"
        "  --rule=NAME[,NAME...]  run ONLY these rules (repeatable).\n"
        "                         Default: the full rule set.\n"
        "  --no-skeleton          skip the skeleton phase, so the rules\n"
        "                         see the raw pre-folded token tree.\n"
        "  --no-ast               print the [fire] trace only.\n"
        "  --list-rules           print every selectable rule name in\n"
        "                         priority order and exit.\n"
        "  -I <dir>               add an include search path.\n";
}

// Split `a,b,c` into its comma-separated pieces. Empty pieces are
// dropped so `--rule=a,` is not a request for a nameless rule.
void split_commas(std::string_view spec, std::vector<std::string>& out) {
    while (!spec.empty()) {
        const std::size_t comma = spec.find(',');
        const std::string_view piece = spec.substr(0, comma);
        if (!piece.empty()) out.emplace_back(piece);
        if (comma == std::string_view::npos) break;
        spec.remove_prefix(comma + 1);
    }
}

int list_rules() {
    for (const std::string& name : spike_rule_names()) {
        std::cout << name << "\n";
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string input;
    std::vector<std::string> only_rules;
    std::vector<std::filesystem::path> include_paths;
    bool no_skeleton = false;
    bool no_ast = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--list-rules") {
            return list_rules();
        } else if (arg == "--no-skeleton") {
            no_skeleton = true;
        } else if (arg == "--no-ast") {
            no_ast = true;
        } else if (arg.rfind("--rule=", 0) == 0) {
            split_commas(arg.substr(7), only_rules);
        } else if (arg == "-I" && i + 1 < argc) {
            include_paths.emplace_back(argv[++i]);
        } else if (arg.size() > 2 && arg.substr(0, 2) == "-I") {
            include_paths.emplace_back(std::string(arg.substr(2)));
        } else if (arg == "-h" || arg == "--help") {
            usage(std::cout);
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "rule-probe: unknown option " << arg << "\n";
            usage(std::cerr);
            return 2;
        } else if (input.empty()) {
            input = std::string(arg);
        } else {
            std::cerr << "rule-probe: more than one input file\n";
            return 2;
        }
    }
    if (input.empty()) {
        usage(std::cerr);
        return 2;
    }

    // A misspelled rule name would otherwise degrade into "the fixpoint
    // ran with no rules at all", i.e. an empty trace that reads like a
    // finding about the rule. Reject it up front instead.
    const std::vector<std::string> known = spike_rule_names();
    bool bad_name = false;
    for (const std::string& want : only_rules) {
        if (std::find(known.begin(), known.end(), want) == known.end()) {
            std::cerr << "rule-probe: no such rule: " << want
                      << " (see --list-rules)\n";
            bad_name = true;
        }
    }
    if (bad_name) return 2;

    DiskFileSystem file_system(std::move(include_paths));
    Diagnostics diagnostics;
    auto source = file_system.read(input);
    if (!source) {
        std::cerr << "rule-probe: cannot open " << input << "\n";
        return 2;
    }

    // Phases 1-7, exactly as Compiler::run_pipeline drives them. The
    // token vectors and their owners must outlive the parse: AST nodes
    // hold string_views into them.
    Preprocessor preprocessor(file_system, diagnostics, target::default_target(),
                              std::move(source->path),
                              std::move(source->contents));
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();
    LiteralEscapeResolver resolver(diagnostics, input,
                                   target::default_target().info);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);
    StringLiteralConcatenator concatenator(diagnostics, input,
                                           target::default_target().info);
    const std::vector<PreprocessedToken> concatenated =
        concatenator.run(resolved);
    TokenLexer token_lexer(diagnostics, input);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    ParserOptions opts;
    opts.diagnostics = &diagnostics;
    opts.input_path = input;
    opts.only_rules = std::move(only_rules);
    opts.skip_skeleton = no_skeleton;
    // stdout, so the trace and the tree land in one stream a golden can
    // diff. `print_ast` writes to std::cout, so flush the C stream
    // before handing over to the C++ one.
    opts.fire_trace = stdout;

    NodePtr root = parse_tokens_spike(tokens, opts);
    std::fflush(stdout);
    if (!no_ast) print_ast(*root, std::cout);
    std::cout.flush();
    diagnostics.emit_to(std::cerr);
    return diagnostics.has_errors() ? 1 : 0;
}
