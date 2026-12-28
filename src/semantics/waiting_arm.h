#pragma once

#include "parser/ast.h"

#include <cstddef>

namespace semantics {

// `if constexpr (requires { a.f(); }) … else …` in an instance, where all that is known so far says that the
// condition holds, and only the last fold may take that for the answer: the arm that would then be discarded
// waits. Nothing asks for an instance in it ([stmt.if]/2) until the condition turns out the other way.
// `rewrite_if_constexpr_child` writes the index of that arm into the statement; 0 is none.
inline std::size_t waiting_arm(const Node& n) {
    return n.kind == NodeKind::IfStmt && n.keyword_id == KeywordId::Constexpr ? static_cast<std::size_t>(n.int_value) : 0;
}

}  // namespace semantics
