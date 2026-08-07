#pragma once

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"

#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

// Maximum structural nesting the front end will parse (#298). Both the
// pre-fold sweep (input `(`/`[`/`{` nesting) and the rule-fixpoint's
// post-order descent (AST depth, which also grows from left-associative
// operator chains like `a[0][0]…` or `1+1+1…`) are bounded by it.
//
// The front end recurses on the native C++ stack; without a bound,
// deeply nested input walks off the end of it and the process dies with
// SIGSEGV and no diagnostic. Empirically the whole pipeline (parse →
// lower → interpret) survives a depth of ~3000 on an 8 MiB stack and
// dies past ~4000, so 2000 leaves ~1.5x headroom while sitting far
// above anything real code reaches — the standard's own recommended
// implementation limit for nested parentheses is 256.
inline constexpr std::size_t kMaxParseDepth = 2000;

// Parser options threaded through the spike entry point. Defaults
// match production behaviour — pass `{}` to get them.
struct ParserOptions {
    // Optional FILE* sink for per-node `[step]` diagnostic lines.
    // Null = no trace. When non-null, the parser writes one line per
    // AST node whose rule-fixpoint exceeded the noise floor — useful
    // for spotting grammar hotspots without polluting stderr / the
    // golden-test output stream.
    std::FILE* step_trace = nullptr;
    // Optional sink for the ONE diagnostic the parser can emit: the
    // `kMaxParseDepth` fatal. Null = the depth guard still stops the
    // walk (no segfault) but the caller learns nothing; every
    // production caller passes the compiler's Diagnostics so the run
    // fails loudly. Callers MUST check `has_fatal()` after parsing and
    // stop — the returned tree is deliberately unfinished.
    Diagnostics* diagnostics = nullptr;
    // Path reported in that diagnostic's location. Purely cosmetic.
    std::string input_path;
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
