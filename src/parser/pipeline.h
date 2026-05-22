#pragma once

#include "parser/ast.h"

#include <cstdio>
#include <memory>
#include <string_view>
#include <vector>

// Path 3 — phased parser pipeline.
//
// The parser is a sequence of `Phase`s that each transform the AST
// in some specific way. The framework is intentionally minimal: a
// `Phase` knows how to `run(Node& root)`, and a `Pipeline` runs an
// ordered list of phases left-to-right.
//
// Concrete phase kinds (defined in `parser.cpp`):
//
//   - `PreFoldPhase`        — paren/bracket/block grouping (was the
//                             ad-hoc `prefold_groups` call).
//   - `RuleFixpointPhase`   — wraps a `TreeRewriter` over some
//                             rule subset and runs to fixpoint.
//   - `SkeletonPhase`       — calls `run_skeleton_pass` (decl-scope
//                             walker; see skeleton.h).
//
// Invariants between phases are document-level contracts — the
// framework does not enforce them. Each phase's header comment
// states what AST state it expects on input and produces on output;
// composing them correctly is the pipeline-author's job.
//
// Why a Phase abstraction at all? The parser is a three-step
// sequence (prefold → skeleton → rule-engine) and the composition
// used to live as ad-hoc imperative code in `parse_tokens_spike`
// with implicit invariants between the steps. Making the sequence
// first-class lets us add new phases (e.g. a future statement-scope
// skeleton or a pre-semantic resolver pass) without touching
// `parse_tokens_spike` and tag rules with phase membership when the
// rule-engine's `spike_rules()` set needs splitting.
class Phase {
public:
    virtual ~Phase() = default;

    // Stable short identifier, used for diagnostic output and (in the
    // future) per-phase profiling. Should match the kebab-case
    // convention used by Rule::name() so the two coexist cleanly.
    virtual std::string_view name() const = 0;

    // Mutate `root` in-place. Each phase advances the AST closer to
    // the fully-folded shape; no phase rewinds.
    virtual void run(Node& root) = 0;
};

using PhasePtr = std::unique_ptr<Phase>;

class Pipeline {
public:
    Pipeline() = default;

    void add(PhasePtr phase) {
        phases_.push_back(std::move(phase));
    }

    // Run all phases left-to-right. When `trace` is non-null,
    // a one-line `[phase] <name>` marker is printed before each
    // phase — useful for bisecting which phase introduced a bad
    // AST shape during development.
    void run(Node& root, std::FILE* trace = nullptr) {
        for (auto& p : phases_) {
            if (trace) std::fprintf(trace, "[phase] %.*s\n",
                                     static_cast<int>(p->name().size()),
                                     p->name().data());
            p->run(root);
        }
    }

    // Inspect the assembled phases (for tests, diagnostics).
    std::size_t size() const { return phases_.size(); }

private:
    std::vector<PhasePtr> phases_;
};
