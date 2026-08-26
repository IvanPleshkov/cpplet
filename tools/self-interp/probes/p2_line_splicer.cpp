// Execution-ladder probe — translation phase 2 (line splicing).
// Entry point exercised: LineSplicer::run() on an in-memory string that ends
// a line with a backslash. Expected exit: 42 (50/51 name the failing assert).
// Merged with: src/lexer/line_splicer.cpp
#include "lexer/line_splicer.h"
#include <string>
int main() {
    std::string in = "ab\\\ncd\n";
    LineSplicer s(in);
    std::string out = s.run();
    if (out.size() != 5) return 50;
    if (out[2] != 'c') return 51;
    return 42;
}
