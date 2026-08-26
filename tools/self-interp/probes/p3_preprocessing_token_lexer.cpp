// Execution-ladder probe — translation phase 3 (preprocessing tokens).
// Entry point exercised: PreprocessingTokenLexer::run(); also prints the
// token-kind histogram, which must match the host build's exactly.
// Expected exit: 42.
// Merged with: src/lexer/preprocessing_token_lexer.cpp,
//              src/diagnostics/diagnostics.cpp
#include "diagnostics/diagnostics.h"
#include "lexer/preprocessing_token_lexer.h"
#include <iostream>
#include <string>
#include <vector>
int main() {
    std::string src = "int a = 1 + 2;\n";
    std::string path = "<probe>";
    Diagnostics d;
    PreprocessingTokenLexer lx(src, d, path);
    std::vector<PreprocessingToken> toks = lx.run();
    std::cout << "n=" << toks.size() << " errs=" << (d.has_errors()?1:0) << "\n";
    int kinds[10] = {0,0,0,0,0,0,0,0,0,0};
    for (std::size_t i = 0; i < toks.size(); ++i) { int k = (int)toks[i].kind; if (k>=0&&k<10) kinds[k]++; }
    for (int k = 0; k < 10; ++k) std::cout << "kind" << k << "=" << kinds[k] << "\n";
    return 42;
}
