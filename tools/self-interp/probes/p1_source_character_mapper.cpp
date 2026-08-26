// Execution-ladder probe — translation phase 1 (source character mapping).
// Entry point exercised: SourceCharacterMapper::run() on an in-memory string.
// Expected exit: 42 (50/51 name the failing assert).
// Merged with: src/lexer/source_character_mapper.cpp
#include "lexer/source_character_mapper.h"
#include <string>
int main() {
    std::string in = "a\r\nb\rc\n";
    SourceCharacterMapper m(in);
    std::string out = m.run();
    if (out.size() != 6) return 50;
    if (out[1] != '\n' || out[3] != '\n') return 51;
    return 42;
}
