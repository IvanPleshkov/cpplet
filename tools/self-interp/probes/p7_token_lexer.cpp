// Execution-ladder probe — translation phase 7 (tokenization).
// Entry point exercised: TokenLexer::run(), which routes through the
// keyword_table() function-static unordered_map (#925/#929 lived here).
// Expected exit: 42 (50/51 name the failing assert).
// Merged with: src/lexer/token_lexer.cpp, src/diagnostics/diagnostics.cpp
#include "diagnostics/diagnostics.h"
#include "lexer/token_lexer.h"
#include "preprocessor/preprocessed_token.h"
#include <string>
#include <vector>
int main() {
    std::string kw = "int", id = "a", num = "12", semi = ";";
    std::string path = "<probe>";
    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    t.kind = PreprocessedTokenKind::Identifier;        t.lexeme = kw;   in.push_back(t);
    t.kind = PreprocessedTokenKind::Identifier;        t.lexeme = id;   in.push_back(t);
    t.kind = PreprocessedTokenKind::PreprocessingNumber; t.lexeme = num; in.push_back(t);
    t.kind = PreprocessedTokenKind::Punctuator;        t.lexeme = semi; in.push_back(t);
    Diagnostics d;
    TokenLexer lx(d, path);
    std::vector<Token> out = lx.run(in);
    if (d.has_errors()) return 50;
    if (out.empty()) return 51;
    return 42;
}
