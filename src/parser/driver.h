#pragma once

#include "parser/ast.h"
#include "parser/rule.h"

#include <cstdint>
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
    // Profiling counters. Off-default cost is zero (simple ++).
    std::size_t apply_calls = 0;        // virtual apply() invocations
    std::size_t kind_skips = 0;         // skipped via accepts_first_kind
    std::size_t inner_iters = 0;        // total inner-while iterations
    std::size_t outer_passes = 0;       // outer while(any_progress) passes
    std::vector<std::size_t> per_rule_apply_calls;
    std::vector<std::size_t> per_rule_firings;
    std::vector<std::size_t> per_rule_iters;

private:
    std::vector<RulePtr> rules_;
    // Max `lookforward()` across all bounded-window rules. Caches the
    // scan-start advancement bound so step() doesn't recompute it.
    std::size_t bounded_lookforward_max_ = 0;
    // Flat (rule_index, NodeKind) → bool acceptance table, indexed as
    // `accepts_table_[ri * kKindCount_ + (int)k]`. Pre-computed once
    // at construction so the inner scan loop avoids virtual calls.
    // Default per Rule::accepts_first_kind(): true (rule accepts all
    // kinds). Specific rules override with a tight kind set so the
    // driver can skip apply() at positions whose kind they can't
    // possibly match. This is what makes per-position cost O(1)
    // amortised instead of O(R) for unbounded rules.
    std::size_t kind_count_ = 0;
    std::vector<std::uint8_t> accepts_table_;
    // Per-rule kind mask (2 × uint64_t covers 128 NodeKind values).
    // `rule_mask_[ri * 2 + 0..1]` ORed bit-k means rule R accepts kind k
    // as its first-child kind. Pre-computed from accepts_first_kind so
    // step() can test `rule_mask & block_mask` to skip irrelevant rules
    // wholesale (i.e. avoid even entering the inner per-position loop).
    std::vector<std::uint64_t> rule_mask_;
    // Per-rule parent-kind acceptance table. Indexed flat as
    // `parent_table_[ri * kind_count_ + (int)parent_kind]`. Bit==1
    // means rule R might fire under a parent of that kind. Mirrors
    // `accepts_first_kind` / `accepts_table_` but pivots on the
    // parent rather than the first-child kind. The driver tests this
    // ONCE per (step(), rule) — wholesale-skipping irrelevant rules
    // for the current parent.
    std::vector<std::uint8_t> parent_table_;
    // Per-rule second-child kind acceptance table. Indexed flat as
    // `second_table_[ri * kind_count_ + (int)kind]`. Bit==1 means
    // rule R might fire when children[start+1].kind == k. Defaults
    // all-ones for rules that don't override `accepts_second_kind`.
    // Used by the driver to dispatch on (kind[i], kind[i+1]) pairs.
    std::vector<std::uint8_t> second_table_;
    // Per-rule "has nontrivial second_table" flag — true iff the rule
    // overrode `accepts_second_kind` (i.e. some kinds map to 0). When
    // false the driver skips the position-+1 check (saves a load).
    std::vector<std::uint8_t> has_second_dispatch_;
    std::vector<std::uint8_t> third_table_;
    std::vector<std::uint8_t> has_third_dispatch_;
    std::vector<std::uint8_t> third_punct_table_;
    std::vector<std::uint8_t> has_third_punct_dispatch_;
    // Block-mask AND check for rules that require a specific 3rd-position
    // kind to ever match.
    std::vector<std::uint64_t> rule_third_mask_;
    std::vector<std::uint8_t> third_required_;
    // Per-rule punctuator-id mask for the second position. Indexed
    // flat as `second_punct_mask_[ri * 128 + (int)pid]`. Consulted
    // only when `has_second_punct_dispatch_[ri]` is true AND
    // children[start+1].kind == TokenPunct. Lets rules like
    // qualified-name, member-access, template-id-typed pivot on a
    // SPECIFIC punctuator (`::`, `.`, `<`) instead of just TokenPunct.
    std::vector<std::uint8_t> second_punct_table_;
    std::vector<std::uint8_t> has_second_punct_dispatch_;
    // Same idea but for position 0 — paren-group/bracket-group/block
    // pivot on a SPECIFIC punct, many keyword-start rules on a single
    // keyword.
    std::vector<std::uint8_t> first_punct_table_;
    std::vector<std::uint8_t> has_first_punct_dispatch_;
    std::vector<std::uint8_t> first_kw_table_;
    std::vector<std::uint8_t> has_first_kw_dispatch_;
    // Per-rule wholesale mask of accepted first-position punctuator
    // ids / keyword ids (2 × uint64_t = 128 bits). Used in the outer
    // for-loop to short-circuit a rule when the block has no punct
    // (or kw) child it could fire on. Mirrors `rule_mask_` for the
    // payload-id level.
    std::vector<std::uint64_t> rule_first_punct_mask_;
    std::vector<std::uint64_t> rule_first_kw_mask_;
    // Same wholesale check, but for the SECOND-position narrowing.
    // Catches rules like qualified-name (`::` at +1), pack-expansion
    // (`...` at +1), member-access (`.`/`->` at +1) when the block
    // contains no token of the required punct/kw kind anywhere —
    // before paying any per-position iter cost.
    std::vector<std::uint64_t> rule_second_punct_mask_;
    std::vector<std::uint8_t>  second_punct_required_;
    std::vector<std::uint64_t> rule_second_mask_;
    std::vector<std::uint8_t>  second_required_;
    // For each (rule_index ri, output NodeKind k): the smallest rule
    // index ri' < ri whose accept_first_kind set contains k. If no
    // such ri' exists, value is rules_.size() (meaning "no restart
    // needed"). Computed from the per-rule accepts table. Used by the
    // driver to skip restart-from-rule-0 when firing rule R produces
    // a kind that NO higher-priority rule can target.
    std::vector<std::size_t> min_higher_prio_for_kind_;
    // rule_accepts_anywhere_[ri * kind_count + k] = 1 iff rule ri can
    // accept kind k at any of its dispatched positions (1st / 2nd /
    // 3rd). Used to skip per-firing scan_pos pull-back when the new
    // replacement kind has no chance of fitting into rule ri's
    // window (whatever offset).
    std::vector<std::uint8_t> rule_accepts_anywhere_;
    // Indices of bounded rules (those that override lookforward()).
    // Used in the per-firing pull-back loop to avoid iterating
    // unbounded rules (whose scan_pos stays at 0 anyway).
    std::vector<std::size_t> bounded_rules_;
    // For each bounded rule index, its lookforward window size.
    std::vector<std::size_t> bounded_rules_lookfwd_;
    // For each kind k, the list of (bounded_rule_index, lookforward)
    // pairs whose accepts_anywhere set contains k. Indexed flat as
    // `caring_offsets_[k * 2 + 0]` = start, `[k * 2 + 1]` = end. Pairs
    // stored in `caring_pairs_` as [ri, F, ri, F, ...].
    std::vector<std::size_t> caring_offsets_;
    std::vector<std::size_t> caring_pairs_;
    // Per-rule: the single kind accepted at first position, or 0xFF if
    // the rule accepts ≥2 kinds (or none) at first. Used by the driver
    // to choose positions_[K]-jump iteration for narrow rules.
    std::vector<std::uint8_t> single_first_kind_;
    // Per-rule: anchor offset (0, 1, or 2) and up to 2 narrow kinds at
    // that offset. 0xFF in anchor_kind means no narrow anchor; fall back
    // to linear scan. Driver iterates positions_[anchor_kind_(_2)] in
    // merged sorted order and computes start = pos - anchor_offset.
    std::vector<std::uint8_t> anchor_offset_;
    std::vector<std::uint8_t> anchor_kind_;
    std::vector<std::uint8_t> anchor_kind2_;  // 0xFF if single-kind anchor
};
