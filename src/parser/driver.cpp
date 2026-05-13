#include "parser/driver.h"

#include <utility>

TreeRewriter::TreeRewriter(std::vector<RulePtr> rules) : rules_(std::move(rules)) {}

bool TreeRewriter::step(Node& node) {
    // Post-order: descend into children first so child sub-trees are
    // fully reduced before we try to combine them at this level.
    bool changed = false;
    for (auto& c : node.children) {
        if (step(*c)) changed = true;
    }
    // Try rules at this level in *priority order*. For each rule sweep
    // all positions left-to-right; the first rule that fires anywhere
    // wins and we return immediately. The outer fixpoint loop re-runs
    // step() to give higher-priority rules another chance after lower-
    // priority ones have set the stage. This makes priority dominate
    // position: e.g. `return-stmt` consistently wins over `expr-stmt`
    // even when expr-stmt's match starts one position to the right.
    for (const RulePtr& r : rules_) {
        for (std::size_t i = 0; i < node.children.size(); ++i) {
            RuleResult res = r->apply(node, i);
            if (!res.replacement) continue;
            node.children[i] = std::move(res.replacement);
            if (res.consumed > 1) {
                node.children.erase(
                    node.children.begin() + i + 1,
                    node.children.begin() + i + res.consumed);
            }
            if (res.trailing) {
                node.children.insert(node.children.begin() + i + 1,
                                     std::move(res.trailing));
            }
            ++total_applications;
            return true;
        }
    }
    return changed;
}

void TreeRewriter::run(Node& root) {
    constexpr std::size_t kSafetyCap = 10000;
    pass_count = 0;
    total_applications = 0;
    while (pass_count < kSafetyCap) {
        ++pass_count;
        if (!step(root)) return;
    }
    // We hit the safety cap. The caller should treat this as a defect in
    // the rule set (oscillation or non-monotone rules).
}
