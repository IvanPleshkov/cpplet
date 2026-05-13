#include "compiler.h"
#include "file_system/disk_file_system.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

int main(int argc, char** argv) {
    std::string input;
    std::string output = "out.wasm";
    bool dump_pp_tokens = false;
    bool dump_preprocessed_tokens = false;
    bool dump_escape_resolved_tokens = false;
    bool dump_concatenated_tokens = false;
    bool dump_tokens = false;
    bool dump_ast = false;
    bool dump_symbols = false;
    bool dump_resolved_ast = false;
    std::vector<std::filesystem::path> include_paths;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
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
        } else if (!arg.empty() && arg[0] != '-') {
            if (!input.empty()) {
                std::fputs("cpplet: multiple inputs not supported\n", stderr);
                return 2;
            }
            input = arg;
        } else {
            std::fprintf(stderr, "cpplet: unknown option %s\n", argv[i]);
            return 2;
        }
    }

    if (input.empty()) {
        std::fputs("usage: cpplet [--dump-pp-tokens | --dump-preprocessed-tokens]"
                   " [-I <path>]... <input.cpp> [-o <output.wasm>]\n",
                   stderr);
        return 2;
    }

    DiskFileSystem file_system(std::move(include_paths));
    Compiler compiler(std::move(input), std::move(output), file_system);
    if (dump_pp_tokens) return compiler.dump_pp_tokens();
    if (dump_preprocessed_tokens) return compiler.dump_preprocessed_tokens();
    if (dump_escape_resolved_tokens) return compiler.dump_escape_resolved_tokens();
    if (dump_concatenated_tokens) return compiler.dump_concatenated_tokens();
    if (dump_tokens) return compiler.dump_tokens();
    if (dump_ast) return compiler.dump_ast();
    if (dump_symbols) return compiler.dump_symbols();
    if (dump_resolved_ast) return compiler.dump_resolved_ast();
    return compiler.run();
}
