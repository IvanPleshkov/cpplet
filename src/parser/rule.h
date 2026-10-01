#pragma once

#include "parser/ast.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// A rule attempts to rewrite a window of consecutive children inside some
// parent node. Each rule sees the *parent* (so it can inspect surrounding
// siblings and the parent's kind for context) and the starting index of
// the window. If the rule matches, it returns the number of children to
// consume and a fresh node to replace them with. If it doesn't match,
// `replacement` is null and `consumed` is ignored.
//
// `consumed` is a RAW sibling span, NOT a count of alive siblings:
// `commit_rule_result` below tombstones `[i + 1, i + consumed)` by
// VECTOR INDEX, tombstones included. Every matcher helper
// (`peek(p, i, k)`, `index_alive_offset`) counts ALIVE siblings instead,
// skipping the tombstones an earlier firing in the same block left
// behind. A rule that peeked across N alive siblings must therefore
// convert with `rules::raw_span(p, i, N)` (rule_helpers.h) before
// returning; handing back the literal alive count erases a live
// neighbour and leaves one of the rule's own inputs alive with its
// children moved out of it (#1191's infinite hang, #1209).
//
// The optional `trailing` slot lets a rule splay a token back into the
// parent's child list — specifically used by template-id closing to
// split a `>>` punctuator into two `>` (one closes the inner template
// id, one is left behind for the outer one). When non-null, `trailing`
// is inserted at position i+1 after the consumed range is erased.
struct RuleResult {
    std::size_t consumed = 0;
    NodePtr replacement;
    NodePtr trailing;
    // Additional trailing nodes inserted after `trailing`. Used by
    // multi-declarator-with-modifiers (`constexpr int a = 1, b = 2;`)
    // where the rule must put `constexpr`, Type, etc. back into the
    // parent for the next declarator to pick up. Empty by default.
    std::vector<NodePtr> trailing_extra;
};

// #1828: a RuleResult whose trailing sequence is `lead...` then
// `trailing` (see `commit_trailing_seq` below for the skeleton twin).
inline RuleResult trailing_with_lead(std::size_t consumed, NodePtr rep,
                                     NodePtr trailing,
                                     std::vector<NodePtr> lead) {
    RuleResult r;
    r.consumed = consumed;
    r.replacement = std::move(rep);
    if (lead.empty()) {
        r.trailing = std::move(trailing);
        return r;
    }
    r.trailing = std::move(lead.front());
    for (std::size_t k = 1; k < lead.size(); ++k)
        r.trailing_extra.push_back(std::move(lead[k]));
    if (trailing) r.trailing_extra.push_back(std::move(trailing));
    return r;
}

// Splice a rule's `trailing` node back into `parent` right after a
// match committed at `i` that consumed `consumed` children. ONE
// spelling of the "reuse the first tombstone the commit just opened,
// otherwise insert" contract — shared by the rule-engine dispatcher
// (driver.cpp), the skeleton's rule dispatch and the skeleton's decl
// dispatch (which has a `trailing` but no RuleResult around it).
inline void commit_trailing_node(Node& parent, std::size_t i,
                                 std::size_t consumed, NodePtr trailing) {
    if (!trailing) return;
    if (consumed >= 2 && i + 1 < parent.children.size()
        && !parent.children[i + 1]) {
        parent.children[i + 1] = std::move(trailing);
        parent.children.refresh_kind(i + 1);
        return;
    }
    parent.children.insert(parent.children.begin() + i + 1,
                           std::move(trailing));
}

// #1828: splice `lead...` then `trailing` right after a match committed
// at `i` — the class-/enum-specifier-with-declarator form hands back the
// declaration's leading specifiers (`static`, `const`, ...) together
// with the type name, so the remaining declaration reads `static T v;`.
inline void commit_trailing_seq(Node& parent, std::size_t i,
                                std::size_t consumed,
                                std::vector<NodePtr> lead, NodePtr trailing) {
    if (lead.empty()) {
        commit_trailing_node(parent, i, consumed, std::move(trailing));
        return;
    }
    commit_trailing_node(parent, i, consumed, std::move(lead.front()));
    std::size_t pos = i + 2;
    for (std::size_t k = 1; k < lead.size(); ++k) {
        parent.children.insert(parent.children.begin() + pos,
                               std::move(lead[k]));
        ++pos;
    }
    if (trailing) {
        parent.children.insert(parent.children.begin() + pos,
                               std::move(trailing));
    }
}

// Install a fired rule's result at `parent.children[i]`: replace the
// pivot, tombstone the rest of the consumed window, splice `trailing`
// and then `trailing_extra` back into the parent.
//
// The ONE commit path — both the rule-engine dispatcher (driver.cpp)
// and the skeleton pass (skeleton.cpp) go through it, so what folds
// during the skeleton pass cannot drift from what folds in the main
// fixpoint (#320).
//
// Returns true when a `trailing` node was installed at `i + 1`. The
// caller MUST use that return value rather than re-testing
// `res.trailing`: the splice moves out of it, so `res.trailing` is
// null on every path after this call.
inline bool commit_rule_result(Node& parent, std::size_t i, RuleResult& res) {
    parent.children[i] = std::move(res.replacement);
    parent.children.refresh_kind(i);
    if (res.consumed > 1) {
        parent.children.erase_tomb_range(i + 1, i + res.consumed);
    }
    const bool had_trailing = static_cast<bool>(res.trailing);
    commit_trailing_node(parent, i, res.consumed, std::move(res.trailing));
    // Multi-trailing extension: extra trailing nodes splay in order
    // after the first `trailing` slot. Used by multi-declarator-with-
    // modifiers so leading `constexpr` / `static` tokens copy forward
    // to wrap each split-out VarDecl.
    if (!res.trailing_extra.empty()) {
        std::size_t insert_pos = i + (had_trailing ? 2 : 1);
        for (auto& extra : res.trailing_extra) {
            if (!extra) continue;
            parent.children.insert(parent.children.begin() + insert_pos,
                                   std::move(extra));
            ++insert_pos;
        }
    }
    return had_trailing;
}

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
    // Returns true if this rule is a "leaf-conversion": its firing at
    // position `i` replaces a single child with a same-position
    // refined leaf (`TokenIntLit` → `IntegerLit`, `TokenId` →
    // `NameRef`, …) and CANNOT create new matches for any rule at
    // earlier positions. The driver fast-paths these rules: instead
    // of the O(R × K²) "restart after every firing" loop, leaf-
    // conversions fire on every matching position in a single linear
    // sweep before the main level-local fixpoint runs.
    //
    // Concretely, a leaf rule must:
    //   - Always consume exactly 1 child (no growth, no shrinkage).
    //   - Never emit a `trailing` node.
    //   - Replace `children[i]` with a node whose presence/kind at
    //     position `i` does not retroactively enable a higher-prio
    //     rule at any position `p < i`.
    virtual bool is_leaf_conversion() const { return false; }
    // Returns true if this rule's product is a "raw container" — its
    // children include unfolded tokens that still need rule firing
    // (block / paren-group / bracket-group wrap tokens between
    // delimiters). The driver only recurses into the new subtree for
    // such rules; for everything else the replacement is already
    // fully folded (the children were folded at the parent level
    // before being moved in), so recursive step() is wasted work.
    virtual bool produces_raw_container() const { return false; }

    // How far past the pivot this rule peeks during a match attempt.
    // Used by the driver's level-local monotone scan-frontier
    // optimisation: after a firing at position `k`, no rule with
    // `lookforward() == F` can newly match at any position more than F
    // ALIVE siblings before `k` (its input window can't reach `k`;
    // tombstones in between do not count — the driver pulls back with
    // `walk_back_alive`, #2048 mechanism 19). The driver advances its
    // scan-start cursor accordingly so re-scanning a 100K-child flat
    // parent after each compound firing stays linear instead of O(N²).
    //
    // SIZE_MAX (the default) means "I peek dynamically until a
    // matching close token / comma / etc." — the driver treats this
    // as unbounded and re-scans the rule from position 0 every time.
    // Rules with a static, bounded peek window should override with a
    // small constant (e.g. binary-op = 5, member-access = 4).
    virtual std::size_t lookforward() const {
        return static_cast<std::size_t>(-1);
    }
    // Returns true if this rule MIGHT fire when `children[start].kind == k`.
    // Used by the driver to skip the apply() call entirely at positions
    // whose kind the rule can't possibly match — a big win when most
    // rules at each position would early-return on a kind check anyway.
    //
    // Default returns true (the rule accepts all kinds, i.e. it does
    // its own dispatch or matches on parent-kind / multiple kinds).
    // Rules that match a SPECIFIC kind at position 0 should override
    // — e.g., block matches only `TokenPunct` (`{`), paren-group only
    // `TokenPunct` (`(`).
    virtual bool accepts_first_kind(NodeKind k) const {
        (void)k;
        return true;
    }
    // Returns true if this rule MIGHT fire when the SECOND child in
    // its window (children[start + 1]) has kind `k`. Default accepts
    // all. Combined with `accepts_first_kind`, lets the driver do a
    // 2-token kind-pair lookup before paying the virtual-call cost
    // of `apply()`. Rules whose pivot is a punctuator/keyword at
    // position +1 (pointer-type `T *`, reference-type `T &`,
    // member-access `expr . name`, binary-op `expr op expr`) can
    // narrow drastically.
    virtual bool accepts_second_kind(NodeKind k) const {
        (void)k;
        return true;
    }
    virtual bool accepts_third_kind(NodeKind k) const {
        (void)k;
        return true;
    }
    virtual bool accepts_third_punct_id(PunctuatorId pid) const {
        (void)pid;
        return true;
    }
    // Same idea as `accepts_second_punct_id`, but for the FIRST
    // position: rules like paren-group / bracket-group / block fire
    // on a single specific punctuator; without this they'd accept
    // every TokenPunct child and scan the full Block.
    virtual bool accepts_first_punct_id(PunctuatorId pid) const {
        (void)pid;
        return true;
    }
    virtual bool accepts_first_keyword_id(KeywordId kid) const {
        (void)kid;
        return true;
    }
    // For rules whose 2nd-position pivot is a SPECIFIC punctuator
    // (member-access on `.`/`->`, qualified-name on `::`, template-id
    // on `<`, binary-op on operators, …) — narrows beyond
    // `accepts_second_kind == TokenPunct`. Driver only consults this
    // when children[start+1].kind == TokenPunct. Default accepts all.
    virtual bool accepts_second_punct_id(PunctuatorId pid) const {
        (void)pid;
        return true;
    }
    // Returns true if this rule MIGHT fire when its parent node has
    // kind `k`. Used by the driver to skip the rule entirely at parent
    // nodes whose kind it can't possibly target — e.g., arg-list and
    // param-list only ever fire inside a ParenGroup, mem-init-list
    // only inside a Block, etc. Default returns true (accept any
    // parent).
    virtual bool accepts_parent_kind(NodeKind k) const {
        (void)k;
        return true;
    }
};

using RulePtr = std::unique_ptr<Rule>;

// Rule list for the main rule-engine fixpoint phase. Excludes rules
// the skeleton handles inline (leaves, a few composers). See
// `spike_rules.cpp` for the audit / exclusion list. Priority order
// is preserved from the full source list.
std::vector<RulePtr> spike_rules();

// The names in that list, in the same order. Lets a caller name a rule
// (`ParserOptions::only_rules`) without constructing the rule objects,
// and gives the per-rule probe something to validate a `--rule=` spelling
// against.
std::vector<std::string> spike_rule_names();
