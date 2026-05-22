#pragma once

#include "lexer/token.h"
#include "parser/ast.h"

#include <cstdio>
#include <vector>

// Parser options threaded through the spike entry point. Defaults
// match production behaviour — pass `{}` to get them.
struct ParserOptions {
    // Optional FILE* sink for per-node `[step]` diagnostic lines.
    // Null = no trace. When non-null, the parser writes one line per
    // AST node whose rule-fixpoint exceeded the noise floor — useful
    // for spotting grammar hotspots without polluting stderr / the
    // golden-test output stream.
    std::FILE* step_trace = nullptr;
};

// Spike entry point: lexer Token stream → parsed AST.
// The driver runs all rules to a fixed point and returns the root node.
// Anything that didn't reduce stays in the tree under Root (or under some
// intermediate node) — useful for diagnosing "could not parse" cases.
NodePtr parse_tokens_spike(const std::vector<Token>& tokens,
                            ParserOptions opts = {});

// Legacy convenience overload — preserved so callers that only need
// the step-trace knob don't have to construct a ParserOptions.
inline NodePtr parse_tokens_spike(const std::vector<Token>& tokens,
                                    std::FILE* step_trace) {
    ParserOptions opts;
    opts.step_trace = step_trace;
    return parse_tokens_spike(tokens, opts);
}
