#include "ir/lower.h"

#include "ir/ir.h"

// Phase 2 stub: every source produces an empty Module. Phase 3 turns
// this into a real walker over the resolved AST + Declarations.

namespace ir {

std::unique_ptr<Module> lower_to_ir(const Node& /*root*/,
                                     SymbolTable& /*st*/,
                                     InstanceRegistry& /*reg*/) {
    return std::make_unique<Module>();
}

}  // namespace ir
