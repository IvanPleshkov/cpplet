#pragma once

#include "backends/code_generator.h"

// LIR -> one C11 file for gcc or clang, linked with the runtime of
// src/rt/ (docs/design/codegen.md §5). The text relies on no undefined
// behaviour of C beyond what the C++ program itself had.
class CGenerator : public CodeGenerator {
public:
    bool generate(const lir::Module& m, std::ostream& out, std::string& error) override;
};
