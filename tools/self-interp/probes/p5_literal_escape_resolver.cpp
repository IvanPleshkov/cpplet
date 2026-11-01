// Execution-ladder probe — translation phase 5 (escape resolution).
// Entry point exercised: LiteralEscapeResolver::run().  Asserts the escape was
// actually RESOLVED (one real newline byte), not merely that a token came back.
// Expected exit: 42 (50..53 name the failing assert).
// Merged with: src/lexer/literal_escape_resolver.cpp,
//              src/lexer/named_character_table*.cpp, src/diagnostics/diagnostics.cpp,
//              src/target/target.cpp, src/target/itanium_cxx_abi.cpp (the
//              code unit is the target's, D12 / #2300 T4)
#include "diagnostics/diagnostics.h"
#include "lexer/literal_escape_resolver.h"
#include "preprocessor/preprocessed_token.h"
#include "target/target.h"
#include <string>
#include <vector>
int main() {
    std::string lit = "\"a\\nb\"";     // source spelling: "a\nb"
    std::string path = "<probe>";
    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    t.kind = PreprocessedTokenKind::StringLiteral; t.lexeme = lit; in.push_back(t);
    Diagnostics d;
    LiteralEscapeResolver r(d, path, target::default_target().info);
    std::vector<PreprocessedToken> out = r.run(in);
    if (d.has_errors()) return 50;
    if (out.size() != 1) return 51;
    std::string_view got = out[0].lexeme;
    // The two-character escape must have become one real newline byte.
    bool has_real_nl = false;
    for (std::size_t i = 0; i < got.size(); ++i) if (got[i] == '\n') has_real_nl = true;
    if (!has_real_nl) return 52;
    if (got.size() != lit.size() - 1) return 53;
    return 42;
}
