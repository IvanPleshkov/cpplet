#pragma once

#include "parser/ast.h"

#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

// A rule attempts to rewrite a window of consecutive children inside some
// parent node. Each rule sees the *parent* (so it can inspect surrounding
// siblings and the parent's kind for context) and the starting index of
// the window. If the rule matches, it returns the number of children to
// consume and a fresh node to replace them with. If it doesn't match,
// `replacement` is null and `consumed` is ignored.
struct RuleResult {
    std::size_t consumed = 0;
    NodePtr replacement;
};

// Abstract base for every rewrite rule. Implementations live in
// `src/parser/rules/<name>.cpp` and are exposed to the registry via a
// `make_<name>_rule()` factory function declared in
// `parser/rules/all.h`.
//
// The two virtual methods are intentionally small: `name()` returns a
// stable identifier (used by the driver's debug output and tests);
// `apply()` does the actual matching. Rules are stateless — instances
// can be cheaply held in the registry's `vector<unique_ptr<Rule>>` for
// the program's lifetime.
class Rule {
public:
    virtual ~Rule() = default;
    virtual std::string_view name() const = 0;
    virtual RuleResult apply(Node& parent, std::size_t start) const = 0;
};

using RulePtr = std::unique_ptr<Rule>;

// The full rule list, in priority order. The driver tries them top-to-
// bottom at each position; first match wins.
std::vector<RulePtr> spike_rules();
