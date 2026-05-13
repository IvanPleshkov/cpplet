#pragma once

#include "diagnostics/diagnostics.h"

#include <string>

class VirtualFileSystem;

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

private:
    std::string input_path_;
    std::string output_path_;
    VirtualFileSystem& file_system_;
    // Accumulates diagnostics from every phase that runs during one of the
    // entry points above. Each entry point flushes this to stderr before
    // returning, and the exit code reflects `has_errors()`.
    Diagnostics diagnostics_;
};
