#pragma once

#include "lexer/token.h"
#include "parser/ast.h"

#include <cstdio>
#include <vector>

// Spike entry point: lexer Token stream → parsed AST.
// The driver runs all rules to a fixed point and returns the root node.
// Anything that didn't reduce stays in the tree under Root (or under some
// intermediate node) — useful for diagnosing "could not parse" cases.
//
// `step_trace`: optional FILE* sink for per-node `[step]` diagnostic
// lines. Null = no trace (default). When non-null, the parser writes
// one line per AST node whose rule-fixpoint exceeded the noise floor
// — useful for spotting grammar hotspots without polluting stderr or
// the golden-test output stream.
NodePtr parse_tokens_spike(const std::vector<Token>& tokens,
                            std::FILE* step_trace = nullptr);
