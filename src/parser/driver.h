#pragma once

#include "parser/ast.h"
#include "parser/rule.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

// Per-position dispatch filter (offsets 0 / 1 / 2 of the rule's window).
// Driver hits these tables before any virtual `apply()` call:
//   - `kind_accept[k]` answers "may this rule fire when the child at
//     this offset has kind k?"
//   - `kind_mask` is the same set as a `kNodeKindSlots`-bit bitmask —
//     driver ANDs
//     it against the block's kind mask once per (pass, rule) to short-
//     circuit a wholesale scan when the relevant kind isn't present
//     in the block at all.
//   - `punct_accept` / `punct_mask` mirror the above for TokenPunct's
//     punct_id payload.
// `has_*_narrow` says the rule actually narrowed (false ⇒ the rule
// accepts every kind/punct at this offset, so the per-position check
// and the wholesale mask are both useless).
struct PositionDispatch {
    // Sized by `kNodeKindSlots` (parser/ast.h), NOT by a literal —
    // these rows and the enum have to grow together (#1064). A row has a
    // slot for every byte, so that a tombstone (0xFF) reads as refused.
    static_assert(kNodeKindSlots <= 256);
    std::array<std::uint8_t, 256> kind_accept{};
    std::array<std::uint64_t, kNodeKindMaskWords> kind_mask{};
    std::array<std::uint8_t, 128> punct_accept{};
    std::array<std::uint64_t, 2>  punct_mask{};
    bool has_kind_narrow = false;
    bool has_punct_narrow = false;
};

// Everything driver pre-computes from one Rule's `accepts_*` + the
// metadata methods. Replaces a forest of 30+ parallel flat vectors —
// one struct per rule keeps related fields adjacent in memory.
struct RuleDispatch {
    PositionDispatch pos[3];
    // Position 0 (start) also has keyword-id narrowing — only meaningful
    // when the rule narrows BOTH `accepts_first_kind` to a set including
    // TokenKw AND `accepts_first_keyword_id` to a subset. The wholesale
    // kw_mask check is only valid when first_kind is TokenKw exclusively;
    // otherwise we use the per-position check alone.
    std::array<std::uint8_t, 128> first_kw_accept{};
    std::array<std::uint64_t, 2>  first_kw_mask{};
    bool has_first_kw_narrow = false;
    // Parent-kind acceptance — used once per (step(), rule) to skip
    // the rule entirely under an irrelevant parent (e.g. ctor-decl
    // only ever under ClassBody).
    std::array<std::uint8_t, kNodeKindSlots> parent_accept{};
    // lookforward window: SIZE_MAX = unbounded, finite = bounded
    // (scan_pos advances, dirty windows are narrow).
    std::size_t lookforward = static_cast<std::size_t>(-1);
    bool bounded = false;
    // Anchor for positions_-jump iteration. `anchor_offset == 0xFF`
    // means no narrow anchor — driver falls back to linear scan.
    // anchor_kind1 / anchor_kind2 are the narrowest accepted kind set
    // at `anchor_offset` (1 or 2 kinds; merge-iterated by driver).
    std::uint8_t anchor_offset = 0xFF;
    std::uint8_t anchor_kind1 = 0xFF;
    std::uint8_t anchor_kind2 = 0xFF;
    // Sub-anchor: when anchor_kind1 narrows to TokenPunct AND
    // accepts_first/second_punct_id narrows to 1-2 specific ids, OR
    // similarly for TokenKw + keyword_id, the driver can jump
    // directly via `positions_of_punct(id)` / `positions_of_kw(id)`
    // instead of paging through every TokenPunct / TokenKw position
    // and re-checking sub-id at each. anchor_sub_kind selects which
    // index to query (0xFF = no sub-anchor); anchor_sub_id1/2 are the
    // narrow id set (1 or 2 ids).
    static constexpr std::uint8_t kSubKindNone = 0xFF;
    std::uint8_t anchor_sub_kind = kSubKindNone;  // TokenPunct/TokenKw or 0xFF
    std::uint8_t anchor_sub_id1 = 0xFF;
    std::uint8_t anchor_sub_id2 = 0xFF;
};

// Fixed-point tree rewriter. Walks the tree post-order; at each node it
// scans the children left-to-right and tries each rule in priority order
// at every position. First match wins. The pass returns whether anything
// changed. `run` repeats passes until a pass makes no change (or the
// pass cap is reached — a runaway backstop, not a budget; reaching it
// means the rule set oscillates, which is a defect).
class TreeRewriter {
public:
    explicit TreeRewriter(std::vector<RulePtr> rules);

    // Optional sink for per-node `[step]` diagnostics — set by the
    // compiler driver to `<input>.trace` so the noise stays out of
    // stderr and golden tests can compare clean output. Caller owns
    // the FILE*; null disables tracing.
    void set_step_trace(std::FILE* f) { step_trace_ = f; }

    // Optional sink for a one-line-per-FIRING trace (#322): every time
    // a rule's `apply()` returns a replacement and the result is
    // committed, one `[fire] …` line describing the RuleResult is
    // written here. This is the observation channel the per-rule probe
    // (`tools/rule-probe.cpp`) asserts on — `set_step_trace` above is a
    // different thing (per-NODE hotspot summary, only above a noise
    // floor). Caller owns the FILE*; null (the default, and what the
    // compiler driver leaves it at) disables the trace entirely.
    void set_fire_trace(std::FILE* f) { fire_trace_ = f; }

    // Runaway backstop for the outer fixpoint (#316). Defaults to
    // `kDefaultMaxParsePasses`; `--max-parse-passes=N` lowers it, which
    // is how a test reaches the non-convergence path.
    void set_max_passes(std::size_t n) { max_passes_ = n ? n : 1; }
    std::size_t max_passes() const { return max_passes_; }

    // Run one pass over the subtree rooted at `node`. Returns true iff
    // some rule fired anywhere in the subtree.
    bool step(Node& node);

    // Run passes until a step makes no change.
    void run(Node& root);

    // True once `run` burned `max_passes()` passes with the last one
    // still changing the tree (#316). The tree is then only partially
    // reduced — every kind a later phase expects may still be a raw
    // `TokenId`/`ParenGroup` — so `parse_tokens_spike` turns this into
    // a fatal diagnostic instead of handing the stump downstream.
    bool passes_exhausted() const { return passes_exhausted_; }

    // True once `step` refused to descend below `kMaxParseDepth` (#298).
    // The tree is then only partially reduced and MUST NOT be walked by
    // any other recursive pass — `parse_tokens_spike` turns this into a
    // fatal diagnostic.
    bool depth_exceeded() const { return depth_exceeded_; }
    // Start location of the first node the descent refused to enter —
    // the reported position of the #298 fatal.
    const SourceLocation& depth_location() const { return depth_loc_; }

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
    // Per-block scratch state shared across all rules during one block
    // scan. Defined out-of-line in driver.cpp — no caller outside the
    // driver constructs one of these.
    struct BlockScanCtx;
    // Scan a single rule against the current block. Returns true iff
    // the firing's product matched a higher-priority rule (caller must
    // restart from rule 0). On false, the rule's scan completed and
    // ctx.scan_pos was advanced.
    bool scan_rule_in_block(BlockScanCtx& ctx, std::size_t ri);
    // A list of template arguments that no rule has read yet: where its `>` stands, and the end of the statement around it.
    struct RawList {
        std::size_t close;
        std::size_t end;
    };
    static void find_raw_lists(const Node& node, std::vector<RawList>& lists);
    static bool behind_raw_list(const std::vector<RawList>& lists, std::size_t i);
    bool note_read_lists(BlockScanCtx& ctx, std::size_t from, std::size_t to, std::size_t size_before);
    // Write one `[fire]` line for the firing of rule `ri` that was just
    // committed at `parent.children[i]`. Called only when `fire_trace_`
    // is set; reads the committed product back out of the parent, so it
    // must run AFTER `commit_rule_result` (which moves out of the
    // RuleResult).
    void log_firing(const Node& parent, std::size_t i, std::size_t ri,
                    std::size_t consumed, bool had_trailing) const;

    std::vector<RulePtr> rules_;
    std::size_t qualified_name_rule_ = 0;
    // Optional per-node trace sink. Null = no tracing.
    std::FILE* step_trace_ = nullptr;
    // Optional per-firing trace sink (#322). Null = no tracing.
    std::FILE* fire_trace_ = nullptr;
    // Current `step` recursion depth and the sticky "we hit the cap"
    // flag (#298). `step`'s frame is >1 KiB (two 128-entry count
    // arrays plus the scan vectors), so an unbounded descent overflows
    // an 8 MiB stack a few thousand levels in.
    std::size_t depth_ = 0;
    bool depth_exceeded_ = false;
    SourceLocation depth_loc_{};
    // Outer-fixpoint pass cap and the sticky "we ran out of passes"
    // flag (#316). Initialised to `kDefaultMaxParsePasses` in the
    // constructor — the constant lives in parser.h next to
    // `kMaxParseDepth`, the front end's other structural bound.
    std::size_t max_passes_ = 0;
    bool passes_exhausted_ = false;
    std::size_t kind_count_ = 0;
    // Per-instance epoch for `Node::parse_clean_epoch`. Each
    // TreeRewriter gets a unique value from a process-wide counter
    // so clean marks from a different rewriter are detected as
    // stale during descent and lazily cleared. Avoids an explicit
    // O(N) tree walk at the start of every run().
    std::uint32_t epoch_ = 0;
    // One RuleDispatch per rule — bundles every precomputed filter,
    // mask, anchor, parent-kind table and the rule's lookforward.
    std::vector<RuleDispatch> dispatch_;
    // For each (rule_index ri, output NodeKind k): the smallest rule
    // index ri' < ri whose accept_first_kind set contains k. If no
    // such ri' exists, value is rules_.size() (meaning "no restart
    // needed"). Used by the driver to skip restart-from-rule-0 when
    // firing rule R produces a kind that NO higher-priority rule can
    // target.
    std::vector<std::size_t> min_higher_prio_for_kind_;
    // rule_accepts_anywhere_[ri * kind_count + k] = 1 iff rule ri can
    // accept kind k at any of its dispatched positions (1st / 2nd /
    // 3rd). Used to filter caring_pairs_.
    std::vector<std::uint8_t> rule_accepts_anywhere_;
    // For each kind k, the list of (bounded_rule_index, lookforward)
    // pairs whose accepts_anywhere set contains k. Indexed flat as
    // `caring_offsets_[k * 2 + 0]` = start, `[k * 2 + 1]` = end. Pairs
    // stored in `caring_pairs_` as [ri, F, ri, F, ...].
    std::vector<std::size_t> caring_offsets_;
    std::vector<std::size_t> caring_pairs_;
    // Indices of the `is_leaf_conversion()` rules, in priority order —
    // `step`'s leaf sweep visits exactly these (it used to ask the
    // virtual of every rule on every node).
    std::vector<std::size_t> leaf_rules_;
    // rule_is_leaf_[ri] = rules_[ri]->is_leaf_conversion(), cached.
    std::vector<std::uint8_t> rule_is_leaf_;
    // fixpoint_rules_by_parent_[k]: the non-leaf rules whose
    // `parent_accept[k]` holds, in priority order; the extra last row
    // (index kind_count_) is every non-leaf rule, for a parent kind
    // outside the table. `scan_rule_in_block` returns false at once,
    // touching nothing, for any rule left out — so the level fixpoint
    // iterates this row instead of all of `rules_`.
    std::vector<std::vector<std::size_t>> fixpoint_rules_by_parent_;
    // Per-depth scratch for `step` (scan cursors, dirty windows, the
    // interval list), reused across calls instead of allocated per
    // node. Indexed by `depth_` after the increment, so a nested
    // `step` (raw-container fold) gets its own frame; held by pointer
    // so growing the vector never moves a live frame.
    struct StepScratch {
        std::vector<std::size_t> scan_pos;
        std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> dirty_windows;
        std::vector<std::pair<std::size_t, std::size_t>> intervals_to_scan;
        std::vector<RawList> raw_lists;
    };
    std::vector<std::unique_ptr<StepScratch>> step_scratch_;
};
