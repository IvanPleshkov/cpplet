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
    // `lookforward() == F` can newly match at any position `p < k - F`
    // (its input window can't reach `k`). The driver advances its
    // scan-start cursor accordingly so re-scanning a 100K-child flat
    // parent after each compound firing stays linear instead of O(N²).
    //
    // SIZE_MAX (the default) means "I peek dynamically until a
    // matching close token / comma / etc." — the driver treats this
    // as unbounded and re-scans the rule from position 0 every time.
    // Rules with a static, bounded peek window should override with a
    // small constant (e.g. binary-op = 2, var-decl = 4).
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

// The full rule list, in priority order. The driver tries them top-to-
// bottom at each position; first match wins. Used by the --pure-rules
// path.
std::vector<RulePtr> spike_rules();

// Hybrid main-fixpoint rule set: spike_rules() minus the rules that
// the skeleton handles (leaves, type/name composers, structural decl
// shapes). Run AFTER the skeleton in hybrid pipeline so it processes
// only what the skeleton couldn't fold — primarily expression-level
// content inside function bodies, ambiguity resolvers, and any
// composer/decl shape the skeleton missed.
std::vector<RulePtr> spike_rules_hybrid_post();

// Subset of `spike_rules()` containing only `is_leaf_conversion() ==
// true` rules: name-ref, the 6 literal types, and `this-expr`. These
// have NO cross-rule dependencies — each replaces one TokenX with a
// typed leaf and cannot retroactively enable any other rule. Safe to
// run as a standalone phase BEFORE the main rule fixpoint, e.g. to
// give the hybrid skeleton canonical NameRef leaves to match decl
// shapes against.
std::vector<RulePtr> leaf_conversion_rules();

// Leaves + type/name/template composers. Extends
// `leaf_conversion_rules()` with the type-building rules:
// multi-keyword type composition, qualified-name, pointer/reference/
// array type wrappers, qualified-type-const, member-pointer-type,
// template-id (typed + ambig + disambiguator), and the typename
// prefix stripper.
//
// The dispatcher's priority-first dispatch inside this phase resolves
// the inter-composer ordering (e.g. ptr_type fires before
// qtype_const wraps the result). Per-instance parse_clean epoch
// guarantees the main fixpoint re-walks any subtree this phase
// touched.
//
// What's NOT included: expression-context rules (paren-expr, binary-
// op, unary-prefix, cast-*), structural rules (param-list, init-list,
// access-spec), decl rules. Those rely on expressions being folded —
// running them here would race with composer rules in subtle ways.
std::vector<RulePtr> compose_rules();
