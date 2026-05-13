#pragma once

#include "parser/ast.h"
#include "parser/rule.h"

#include <vector>

// Fixed-point tree rewriter. Walks the tree post-order; at each node it
// scans the children left-to-right and tries each rule in priority order
// at every position. First match wins. The pass returns whether anything
// changed. `run` repeats passes until a pass makes no change (or a safety
// cap is reached — meaningful only as a sanity check; cyclic rule sets
// would be a bug).
class TreeRewriter {
public:
    explicit TreeRewriter(std::vector<RulePtr> rules);

    // Run one pass over the subtree rooted at `node`. Returns true iff
    // some rule fired anywhere in the subtree.
    bool step(Node& node);

    // Run passes until a step makes no change.
    void run(Node& root);

    // Counters useful for the spike writeup (Q1-Q8 in plan/parser/base.md).
    std::size_t pass_count = 0;
    std::size_t total_applications = 0;

private:
    std::vector<RulePtr> rules_;
};
