// Execution-ladder probe — translation phase 4 (preprocessing).
// Entry point exercised: Preprocessor::run() over an in-memory VirtualFileSystem,
// asserting the macro expanded EXACTLY once (52 was #946's residual).
// Expected exit: 42.  Byte-identity with the host build was shown 2026-08-25
// (ladder wave 6) by a dump-comparison probe; this one asserts the expansion count only.
// Merged with: src/preprocessor/*.cpp, src/lexer/*.cpp, src/diagnostics/diagnostics.cpp,
// src/target/target.cpp, src/target/predefine_macros.cpp (the predefined macros, #2300), src/gnu_builtins.cpp
#include "diagnostics/diagnostics.h"
#include "file_system/virtual_file_system.h"
#include "preprocessor/preprocessor.h"
#include "semantics/builtin_kinds.h"
#include "target/target.h"
#include <string>
#include <vector>

// `__has_builtin(x)` (src/gnu_builtins.cpp) asks this one function of semantics/builtin_kinds.cpp, whose own link closure
// is most of src/semantics. The source below has no `__has_builtin`, so the probe answers in its place.
namespace semantics {
std::optional<BuiltinFloatSpecial> builtin_float_special(std::string_view) { return std::nullopt; }
}

class MemFs : public VirtualFileSystem {
public:
    std::optional<File> read(std::string_view path) override {
        File f; f.path = std::string(path); f.contents = ""; return f;
    }
    std::optional<File> resolve_include(std::string_view name, bool,
                                        std::string_view) override {
        File f; f.path = std::string(name); f.contents = "int inc = 5;\n"; return f;
    }
};

int main() {
    MemFs fs;
    Diagnostics d;
    std::string src = "#define TWO 2\nint x = TWO;\n";
    Preprocessor pp(fs, d, target::default_target(), std::string("<probe>"), src);
    std::vector<PreprocessedToken> out = pp.run();
    if (d.has_errors()) return 50;
    if (out.empty()) return 51;
    int twos = 0;
    for (std::size_t i = 0; i < out.size(); ++i)
        if (out[i].lexeme == "2") ++twos;
    if (twos != 1) return 52;   // the macro must have expanded
    return 42;
}
