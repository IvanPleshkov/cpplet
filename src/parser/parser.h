#pragma once

#include "lexer/token.h"
#include "parser/ast.h"

#include <vector>

// Spike entry point: lexer Token stream → parsed AST.
// The driver runs all rules to a fixed point and returns the root node.
// Anything that didn't reduce stays in the tree under Root (or under some
// intermediate node) — useful for diagnosing "could not parse" cases.
NodePtr parse_tokens_spike(const std::vector<Token>& tokens);
