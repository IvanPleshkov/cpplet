#pragma once

#include <iosfwd>
#include <string>

namespace lir { struct Module; }

// Turns a program in LIR into the text of a target language
// (docs/design/codegen.md §2). A generator knows lir/lir.h and the target
// description, nothing of C++.
class CodeGenerator {
public:
    virtual ~CodeGenerator() = default;

    // Writes the whole program. False with `error` set when it holds
    // something this generator cannot express.
    virtual bool generate(const lir::Module& m, std::ostream& out, std::string& error) = 0;
};
