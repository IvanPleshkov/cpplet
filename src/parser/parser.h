#pragma once

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"

#include <cstddef>
#include <cstdio>
#include <string>
#include <unordered_map>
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

// Runaway backstop for the rule fixpoint's OUTER loop (#316), i.e. the
// number of whole-tree passes `TreeRewriter::run` will make before it
// gives up. Each pass already runs a level-local fixpoint inside
// `step`, so the outer loop only carries cross-level effects and real
// input converges in a handful of passes; a run that burns all 100 is
// an oscillating or non-monotone rule set, not a big input. Unlike
// `kMaxParseDepth` this is not a stack-safety bound — it is purely a
// defect detector, and reaching it is reported as a fatal because the
// tree handed back is only partially reduced.
inline constexpr std::size_t kDefaultMaxParsePasses = 100;

// Parser options threaded through the spike entry point. Defaults
// match production behaviour — pass `{}` to get them.
struct ParserOptions {
    // Optional FILE* sink for per-node `[step]` diagnostic lines.
    // Null = no trace. When non-null, the parser writes one line per
    // AST node whose rule-fixpoint exceeded the noise floor — useful
    // for spotting grammar hotspots without polluting stderr / the
    // golden-test output stream.
    std::FILE* step_trace = nullptr;
    // Optional sink for the two diagnostics the parser can emit: the
    // `kMaxParseDepth` fatal (#298) and the rule-fixpoint
    // non-convergence fatal (#316). Null = both guards still stop the
    // walk (no segfault, no runaway) but the caller learns nothing;
    // every production caller passes the compiler's Diagnostics so the
    // run fails loudly. Callers MUST check `has_fatal()` after parsing
    // and stop — the returned tree is deliberately unfinished.
    Diagnostics* diagnostics = nullptr;
    // Outer-pass cap for the rule fixpoint (#316). 0 = use
    // `kDefaultMaxParsePasses`; `--max-parse-passes=N` lowers it so a
    // test can reach the non-convergence path on ordinary input.
    std::size_t max_parse_passes = 0;
    // Path reported in that diagnostic's location. Purely cosmetic.
    std::string input_path;
    // #1738 — `--program` only (null in a single-TU run): the identity
    // of every unnamed class/enum definition, keyed by its head keyword's
    // index in the parser's token vector. The identity is a hash of the
    // definition's EXPANDED token text (compiler.cpp
    // `anon_tag_identities`), so a header's unnamed `enum : char {} m;` /
    // `struct { int a; } s;` spells the SAME in every TU that includes
    // it — one declaration, part of the enclosing class's ODR definition
    // — while two .cpp files' tags, or one header tag a macro configures
    // differently per TU, differ. The per-parse counter `__anon_*_N`
    // restarted in every TU and made two TUs' first unnamed tags ONE type.
    const std::unordered_map<std::size_t, std::string>* anon_tag_identity =
        nullptr;

    // ---- per-rule probe knobs (#322) ---------------------------------
    // All three default to "off"; the compiler driver never sets them,
    // so production parsing is exactly what it was. They exist so ONE
    // grammar rule can be exercised on its own — see
    // `tools/rule-probe.cpp`, the harness built on top of them.

    // When non-empty, the main rule-engine fixpoint runs ONLY the rules
    // whose `Rule::name()` appears here (priority order is preserved
    // from `spike_rules()`; unknown names are silently ignored — the
    // probe validates them against `spike_rule_names()` first). Empty =
    // the full rule set.
    std::vector<std::string> only_rules;

    // Skip the skeleton phase, handing the rule fixpoint the raw
    // pre-folded token tree. The skeleton folds declaration structure
    // with its own inline rule dispatch, so leaving it on means a rule
    // under probe sees realistic partially-folded input; turning it off
    // is what isolates a rule down to tokens.
    bool skip_skeleton = false;

    // Optional sink for the rule-engine's one-line-per-firing trace
    // (see `TreeRewriter::set_fire_trace`). Covers the main fixpoint
    // only — firings inside the skeleton phase are not traced.
    std::FILE* fire_trace = nullptr;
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
