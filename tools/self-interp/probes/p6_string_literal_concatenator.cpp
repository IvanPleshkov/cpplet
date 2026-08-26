// Execution-ladder probe — translation phase 6 (adjacent string literals).
// Entry point exercised: StringLiteralConcatenator::run() on two adjacent
// string-literal tokens, which must fold into one.
// Expected exit: 42 (50/51 name the failing assert).
// Merged with: src/lexer/string_literal_concatenator.cpp,
//              src/diagnostics/diagnostics.cpp
#include "diagnostics/diagnostics.h"
#include "lexer/string_literal_concatenator.h"
#include "preprocessor/preprocessed_token.h"
#include <string>
#include <vector>
int main() {
    std::string a = "\"ab\"", b = "\"cd\"";
    std::string path = "<probe>";
    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    t.kind = PreprocessedTokenKind::StringLiteral; t.lexeme = a; in.push_back(t);
    t.kind = PreprocessedTokenKind::StringLiteral; t.lexeme = b; in.push_back(t);
    Diagnostics d;
    StringLiteralConcatenator c(d, path);
    std::vector<PreprocessedToken> out = c.run(in);
    if (d.has_errors()) return 50;
    if (out.size() != 1) return 51;
    return 42;
}
