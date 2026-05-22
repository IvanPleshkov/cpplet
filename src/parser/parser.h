#pragma once

#include "lexer/token.h"
#include "parser/ast.h"

#include <cstdio>
#include <vector>

// Parser options threaded through the spike entry point. Defaults
// match the historical behaviour — pass `{}` to get them.
struct ParserOptions {
    // Optional FILE* sink for per-node `[step]` diagnostic lines.
    // Null = no trace. When non-null, the parser writes one line per
    // AST node whose rule-fixpoint exceeded the noise floor — useful
    // for spotting grammar hotspots without polluting stderr / the
    // golden-test output stream.
    std::FILE* step_trace = nullptr;

    // Consistency-check escape hatch. When `force_pure_rules` is true,
    // the parser is required to use ONLY the rule-rewriting engine —
    // any hybrid skeleton fast-path that elides part of the rule
    // engine's work must be disabled. Today this is a no-op since
    // only the rule engine exists; reserved for the
    // skeleton-first hybrid documented in
    // `plan/parser/hybrid-parser.md`. A future CI matrix can run the
    // entire test suite once with the default (hybrid enabled) and
    // once with `--pure-rules` and assert AST equality to validate
    // that the two paths converge.
    bool force_pure_rules = false;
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
