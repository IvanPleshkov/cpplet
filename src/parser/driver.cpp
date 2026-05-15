#include "parser/driver.h"

#include "parser/rule_helpers.h"

#include <cstdio>
#include <utility>

TreeRewriter::TreeRewriter(std::vector<RulePtr> rules) : rules_(std::move(rules)) {
    // Pre-compute the max bounded lookforward.
    for (const auto& r : rules_) {
        std::size_t f = r->lookforward();
        if (f != static_cast<std::size_t>(-1) && f > bounded_lookforward_max_) {
            bounded_lookforward_max_ = f;
        }
    }
    // Pre-compute the kind acceptance table. Indexed flat as
    // `accepts_table_[ri * kind_count_ + (int)kind]`. We pessimistically
    // size the kind dimension to NodeKind::Ambiguous (the last known
    // NodeKind value) + 1; if new kinds are added later they'll need
    // to be < this bound or the table grows.
    kind_count_ = 128;  // safe upper bound — NodeKind has < 128 values
    accepts_table_.assign(rules_.size() * kind_count_, 0);
    rule_mask_.assign(rules_.size() * 2, 0);
    parent_table_.assign(rules_.size() * kind_count_, 0);
    second_table_.assign(rules_.size() * kind_count_, 0);
    has_second_dispatch_.assign(rules_.size(), 0);
    second_punct_table_.assign(rules_.size() * 128, 0);
    has_second_punct_dispatch_.assign(rules_.size(), 0);
    first_punct_table_.assign(rules_.size() * 128, 0);
    has_first_punct_dispatch_.assign(rules_.size(), 0);
    first_kw_table_.assign(rules_.size() * 128, 0);
    has_first_kw_dispatch_.assign(rules_.size(), 0);
    rule_first_punct_mask_.assign(rules_.size() * 2, 0);
    rule_first_kw_mask_.assign(rules_.size() * 2, 0);
    third_table_.assign(rules_.size() * kind_count_, 0);
    has_third_dispatch_.assign(rules_.size(), 0);
    rule_third_mask_.assign(rules_.size() * 2, 0);
    third_required_.assign(rules_.size(), 0);
    third_punct_table_.assign(rules_.size() * 128, 0);
    has_third_punct_dispatch_.assign(rules_.size(), 0);
    rule_second_mask_.assign(rules_.size() * 2, 0);
    second_required_.assign(rules_.size(), 0);
    rule_second_punct_mask_.assign(rules_.size() * 2, 0);
    second_punct_required_.assign(rules_.size(), 0);
    per_rule_apply_calls.assign(rules_.size(), 0);
    per_rule_firings.assign(rules_.size(), 0);
    per_rule_iters.assign(rules_.size(), 0);
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        const Rule& r = *rules_[ri];
        std::size_t second_accepts = 0;
        for (std::size_t k = 0; k < kind_count_; ++k) {
            const NodeKind kind = static_cast<NodeKind>(k);
            const bool acc = r.accepts_first_kind(kind);
            accepts_table_[ri * kind_count_ + k] = acc ? 1 : 0;
            if (acc) {
                rule_mask_[ri * 2 + (k >= 64 ? 1 : 0)] |= (1ULL << (k & 63));
            }
            parent_table_[ri * kind_count_ + k] =
                r.accepts_parent_kind(kind) ? 1 : 0;
            const bool sec = r.accepts_second_kind(kind);
            second_table_[ri * kind_count_ + k] = sec ? 1 : 0;
            if (sec) {
                ++second_accepts;
                rule_second_mask_[ri * 2 + (k >= 64 ? 1 : 0)] |= (1ULL << (k & 63));
            }
        }
        has_second_dispatch_[ri] = (second_accepts < kind_count_) ? 1 : 0;
        second_required_[ri] = has_second_dispatch_[ri];
        std::size_t third_accepts = 0;
        for (std::size_t k = 0; k < kind_count_; ++k) {
            const NodeKind kind = static_cast<NodeKind>(k);
            const bool acc = r.accepts_third_kind(kind);
            third_table_[ri * kind_count_ + k] = acc ? 1 : 0;
            if (acc) {
                ++third_accepts;
                rule_third_mask_[ri * 2 + (k >= 64 ? 1 : 0)] |= (1ULL << (k & 63));
            }
        }
        has_third_dispatch_[ri] = (third_accepts < kind_count_) ? 1 : 0;
        third_required_[ri] = has_third_dispatch_[ri];
        std::size_t tpid_accepts = 0;
        for (std::size_t pid = 0; pid < 128; ++pid) {
            const bool acc = r.accepts_third_punct_id(static_cast<PunctuatorId>(pid));
            third_punct_table_[ri * 128 + pid] = acc ? 1 : 0;
            if (acc) ++tpid_accepts;
        }
        has_third_punct_dispatch_[ri] = (tpid_accepts < 128) ? 1 : 0;
        std::size_t pid_accepts = 0;
        for (std::size_t pid = 0; pid < 128; ++pid) {
            const bool acc = r.accepts_second_punct_id(static_cast<PunctuatorId>(pid));
            second_punct_table_[ri * 128 + pid] = acc ? 1 : 0;
            if (acc) {
                ++pid_accepts;
                rule_second_punct_mask_[ri * 2 + (pid >= 64 ? 1 : 0)] |= (1ULL << (pid & 63));
            }
        }
        has_second_punct_dispatch_[ri] = (pid_accepts < 128) ? 1 : 0;
        second_punct_required_[ri] = has_second_punct_dispatch_[ri];
        std::size_t fpid_accepts = 0;
        for (std::size_t pid = 0; pid < 128; ++pid) {
            const bool acc = r.accepts_first_punct_id(static_cast<PunctuatorId>(pid));
            first_punct_table_[ri * 128 + pid] = acc ? 1 : 0;
            if (acc) {
                ++fpid_accepts;
                rule_first_punct_mask_[ri * 2 + (pid >= 64 ? 1 : 0)] |= (1ULL << (pid & 63));
            }
        }
        has_first_punct_dispatch_[ri] = (fpid_accepts < 128) ? 1 : 0;
        std::size_t fkw_accepts = 0;
        for (std::size_t kid = 0; kid < 128; ++kid) {
            const bool acc = r.accepts_first_keyword_id(static_cast<KeywordId>(kid));
            first_kw_table_[ri * 128 + kid] = acc ? 1 : 0;
            if (acc) {
                ++fkw_accepts;
                rule_first_kw_mask_[ri * 2 + (kid >= 64 ? 1 : 0)] |= (1ULL << (kid & 63));
            }
        }
        has_first_kw_dispatch_[ri] = (fkw_accepts < 128) ? 1 : 0;
    }
    // Compute min_higher_prio_for_kind_[ri * kind_count + k] =
    // smallest ri' < ri whose accepts_first_kind(k) is true. If none,
    // = rules_.size().
    min_higher_prio_for_kind_.assign(rules_.size() * kind_count_, rules_.size());
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        for (std::size_t k = 0; k < kind_count_; ++k) {
            std::size_t best = rules_.size();
            for (std::size_t rj = 0; rj < ri; ++rj) {
                if (accepts_table_[rj * kind_count_ + k]) {
                    best = rj;
                    break;
                }
            }
            min_higher_prio_for_kind_[ri * kind_count_ + k] = best;
        }
    }
    rule_accepts_anywhere_.assign(rules_.size() * kind_count_, 0);
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        for (std::size_t k = 0; k < kind_count_; ++k) {
            const bool any =
                accepts_table_[ri * kind_count_ + k]
                || second_table_[ri * kind_count_ + k]
                || third_table_[ri * kind_count_ + k];
            rule_accepts_anywhere_[ri * kind_count_ + k] = any ? 1 : 0;
        }
        const std::size_t f = rules_[ri]->lookforward();
        if (f != static_cast<std::size_t>(-1)) {
            bounded_rules_.push_back(ri);
            bounded_rules_lookfwd_.push_back(f);
        }
    }
    // Determine per-rule single-first-kind (if narrow). 0xFF means
    // the rule accepts multiple kinds (or none); the driver falls back
    // to its linear inner-while scan for those.
    single_first_kind_.assign(rules_.size(), 0xFF);
    anchor_offset_.assign(rules_.size(), 0xFF);
    anchor_kind_.assign(rules_.size(), 0xFF);
    anchor_kind2_.assign(rules_.size(), 0xFF);
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        std::size_t first_count = 0, second_count = 0, third_count = 0;
        std::uint8_t first_a = 0xFF, first_b = 0xFF;
        std::uint8_t second_a = 0xFF, second_b = 0xFF;
        std::uint8_t third_a = 0xFF, third_b = 0xFF;
        for (std::size_t k = 0; k < kind_count_; ++k) {
            if (accepts_table_[ri * kind_count_ + k]) {
                if (first_count == 0) first_a = static_cast<std::uint8_t>(k);
                else if (first_count == 1) first_b = static_cast<std::uint8_t>(k);
                ++first_count;
            }
            if (has_second_dispatch_[ri]
                && second_table_[ri * kind_count_ + k]) {
                if (second_count == 0) second_a = static_cast<std::uint8_t>(k);
                else if (second_count == 1) second_b = static_cast<std::uint8_t>(k);
                ++second_count;
            }
            if (has_third_dispatch_[ri]
                && third_table_[ri * kind_count_ + k]) {
                if (third_count == 0) third_a = static_cast<std::uint8_t>(k);
                else if (third_count == 1) third_b = static_cast<std::uint8_t>(k);
                ++third_count;
            }
        }
        if (first_count == 1) single_first_kind_[ri] = first_a;
        // Pick the most-narrowed offset for positions_-jump iteration.
        // Up to 2 kinds: driver merges via 2 cursors.
        std::size_t best_count = SIZE_MAX;
        std::uint8_t best_off = 0xFF, best_a = 0xFF, best_b = 0xFF;
        if (first_count >= 1 && first_count <= 2 && first_count < best_count) {
            best_count = first_count;
            best_off = 0;
            best_a = first_a;
            best_b = (first_count == 2) ? first_b : 0xFF;
        }
        if (has_second_dispatch_[ri] && second_count >= 1 && second_count <= 2
            && second_count < best_count) {
            best_count = second_count;
            best_off = 1;
            best_a = second_a;
            best_b = (second_count == 2) ? second_b : 0xFF;
        }
        if (has_third_dispatch_[ri] && third_count >= 1 && third_count <= 2
            && third_count < best_count) {
            best_count = third_count;
            best_off = 2;
            best_a = third_a;
            best_b = (third_count == 2) ? third_b : 0xFF;
        }
        anchor_offset_[ri] = best_off;
        anchor_kind_[ri] = best_a;
        anchor_kind2_[ri] = best_b;
    }
    // Build per-kind list of bounded rules that care about that kind.
    caring_offsets_.assign(kind_count_ * 2, 0);
    for (std::size_t k = 0; k < kind_count_; ++k) {
        caring_offsets_[k * 2] = caring_pairs_.size();
        for (std::size_t bi = 0; bi < bounded_rules_.size(); ++bi) {
            const std::size_t ri = bounded_rules_[bi];
            if (rule_accepts_anywhere_[ri * kind_count_ + k]) {
                caring_pairs_.push_back(ri);
                caring_pairs_.push_back(bounded_rules_lookfwd_[bi]);
            }
        }
        caring_offsets_[k * 2 + 1] = caring_pairs_.size();
    }
}

bool TreeRewriter::step(Node& node) {
    const std::size_t inner_iters_at_entry = inner_iters;
    const std::size_t outer_passes_at_entry = outer_passes;
    const std::size_t apps_at_entry = total_applications;
    // Post-order: descend into children first so child sub-trees are
    // fully reduced before we try to combine them at this level.
    bool changed = false;
    for (auto& c : node.children) {
        // Defensive: a buggy rule may have move()'d a child into a
        // staging container, then returned `{}` on a later validation
        // failure — leaving a null unique_ptr in our children list.
        // Skip it rather than dereferencing null. Tests will catch the
        // raw-token leakage; we just don't want to crash.
        if (!c) continue;
        if (step(*c)) changed = true;
    }
    // Phase 1: leaf-conversion sweep. For rules tagged
    // `is_leaf_conversion()` (TokenIntLit → IntegerLit, TokenId →
    // NameRef, …), firing at position i only refines `children[i]`
    // without changing the shape of the surrounding tree — so we
    // can fire on every match in a single linear pass with no
    // restarts. This collapses the dominant cost of 100K-entry
    // initializer lists from O(N²) to O(N).
    for (const RulePtr& r : rules_) {
        if (!r->is_leaf_conversion()) continue;
        for (std::size_t i = 0; i < node.children.size(); ++i) {
            RuleResult res = r->apply(node, i);
            if (!res.replacement) continue;
            // Leaf-conversion invariants: consumed=1, no trailing.
            node.children[i] = std::move(res.replacement);
            node.children.refresh_kind(i);
            ++total_applications;
            changed = true;
        }
    }
    // Level-local priority-first fixpoint. The OLD driver did "fire one
    // rule, return all the way to root, re-walk" — that's O(N²) for N
    // tokens because each leaf-conversion forces a full tree walk.
    //
    // The new contract: within ONE call to step(node), we run a
    // level-local fixpoint at `node`. Rules iterate priority-first;
    // when a rule fires we restart the rule scan from the top
    // (priority-first within this level is preserved). When a rule's
    // replacement is a fresh compound subtree, we immediately step()
    // into it so its inner structure is folded BEFORE any other rule
    // at this level looks at it — without that, e.g. bracket-group
    // would create an inner BG whose leaves never get folded (no
    // step() ever called on it because it didn't exist at the time
    // of the parent's children-descent pass).
    //
    // The OUTER fixpoint in run() now only re-runs step(root) when
    // CROSS-level effects propagate (a rule at this level made
    // something newly possible up the tree). Most realistic parses
    // settle in a small constant number of outer passes.
    bool fired_here = false;
    // Per-rule scan cursors. For bounded rules, `scan_pos[R]` is the
    // leftmost position we still need to (re-)check for rule R.
    // Cursor advances as we scan without firing, and gets pulled
    // BACK if a firing at position j brings R's input window at
    // some earlier position p < scan_pos[R] back into play (i.e.,
    // p + F_R >= j ⇒ p >= j - F_R). For unbounded rules we keep
    // scan_pos at 0 — they always re-scan everything.
    std::vector<std::size_t> scan_pos(rules_.size(), 0);
    // Per-rule dirty-window list. Each entry is a (lo, hi) raw-index
    // pair; a fresh firing at position p of consume k records
    // (p - F_R, p + k) for every caring rule R, so R can re-check
    // ONLY that narrow window next pass instead of [min_pull_back, N).
    // That's what keeps the per-firing rescan cost at O(F) and breaks
    // the outer_passes × N quadratic for non-firing rules.
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>>
        dirty_windows(rules_.size());

    // Block-level kind mask. Bit k set iff at least one child has
    // kind k. Used in the outer for-loop to skip rules whose
    // accepts_first_kind() set doesn't intersect the block's current
    // kinds at all. Two uint64_t cover 128 NodeKind values.
    // Counts are needed so we can clear a bit when the last
    // occurrence of a kind is consumed.
    // Block-level kind mask comes straight from the ChildList — it's
    // maintained as an invariant on every mutation, so we no longer
    // need to recompute it per step() call.
    auto block_mask_lo = [&]() { return node.children.kind_mask_lo(); };
    auto block_mask_hi = [&]() { return node.children.kind_mask_hi(); };
    // Punctuator-id and keyword-id masks are computed once at step()
    // entry. They change rarely enough across a single fixpoint pass
    // that the cost of incremental maintenance isn't worth it; we
    // recompute on demand if any firing affects a TokenPunct/TokenKw.
    std::array<std::uint64_t, 2> block_punct_mask{0, 0};
    std::array<std::uint32_t, 128> punct_count{};
    std::array<std::uint64_t, 2> block_kw_mask{0, 0};
    std::array<std::uint32_t, 128> kw_count{};
    auto bm_inc = [&](const Node& n) {
        if (n.kind == NodeKind::TokenPunct) {
            const auto pid = static_cast<std::size_t>(n.punct_id);
            if (pid < 128 && ++punct_count[pid] == 1)
                block_punct_mask[pid >= 64 ? 1 : 0] |= (1ULL << (pid & 63));
        }
        if (n.kind == NodeKind::TokenKw) {
            const auto kid = static_cast<std::size_t>(n.keyword_id);
            if (kid < 128 && ++kw_count[kid] == 1)
                block_kw_mask[kid >= 64 ? 1 : 0] |= (1ULL << (kid & 63));
        }
    };
    auto bm_dec = [&](const Node& n) {
        if (n.kind == NodeKind::TokenPunct) {
            const auto pid = static_cast<std::size_t>(n.punct_id);
            if (pid < 128 && punct_count[pid] > 0 && --punct_count[pid] == 0)
                block_punct_mask[pid >= 64 ? 1 : 0] &= ~(1ULL << (pid & 63));
        }
        if (n.kind == NodeKind::TokenKw) {
            const auto kid = static_cast<std::size_t>(n.keyword_id);
            if (kid < 128 && kw_count[kid] > 0 && --kw_count[kid] == 0)
                block_kw_mask[kid >= 64 ? 1 : 0] &= ~(1ULL << (kid & 63));
        }
    };
    for (const auto& c : node.children) {
        if (c) bm_inc(*c);
    }
    const std::uint8_t* kinds = node.children.kinds_data();
    // Build positions_[K] index for this step so narrow-first-kind rules
    // can jump directly to candidate positions instead of skip-walking
    // every child. Pays off once the block has > ~64 children; below
    // that, the linear scan's lower constant factor wins.
    const bool use_pos_index = node.children.size() > 64;
    if (use_pos_index) node.children.build_positions_index();

    // Parent-kind dispatch: cache parent's kind index once so the
    // per-rule check is a single table lookup.
    const auto parent_kind_idx = static_cast<std::size_t>(node.kind);
    const bool parent_kind_in_range = parent_kind_idx < kind_count_;

    bool any_progress = true;
    std::size_t local_passes = 0;
    // Hoisted scratch buffer for the per-rule scan-interval list — saves
    // a vector allocation per (outer_pass × active_rule).
    std::vector<std::pair<std::size_t, std::size_t>> intervals_to_scan;
    intervals_to_scan.reserve(8);
    while (any_progress) {
        any_progress = false;
        ++outer_passes;
        ++local_passes;
        for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
            // Short-circuit on parent-kind: rule never targets this
            // kind of parent (e.g. arg-list only fires under ParenGroup).
            if (parent_kind_in_range
                && !parent_table_[ri * kind_count_ + parent_kind_idx]) {
                continue;
            }
            const RulePtr& r = rules_[ri];
            // Leaf-conversion rules already ran in Phase 1 above. Their
            // contract guarantees no new matches can appear during the
            // fixpoint (since they only refine same-position tokens that
            // don't get re-emitted by other rules at this level). Skip.
            if (r->is_leaf_conversion()) continue;
            // Short-circuit: rule has no candidates in this block.
            const std::uint64_t rm0 = rule_mask_[ri * 2 + 0];
            const std::uint64_t rm1 = rule_mask_[ri * 2 + 1];
            if (((rm0 & block_mask_lo()) | (rm1 & block_mask_hi())) == 0) {
                continue;
            }
            // If the rule narrows its first-position punctuator set,
            // the block must contain at least one TokenPunct whose
            // punct_id is in that set — else the rule cannot fire.
            if (has_first_punct_dispatch_[ri]) {
                const std::uint64_t pm0 = rule_first_punct_mask_[ri * 2 + 0];
                const std::uint64_t pm1 = rule_first_punct_mask_[ri * 2 + 1];
                if (((pm0 & block_punct_mask[0]) | (pm1 & block_punct_mask[1])) == 0)
                    continue;
            }
            if (has_first_kw_dispatch_[ri]) {
                const std::uint64_t km0 = rule_first_kw_mask_[ri * 2 + 0];
                const std::uint64_t km1 = rule_first_kw_mask_[ri * 2 + 1];
                if (((km0 & block_kw_mask[0]) | (km1 & block_kw_mask[1])) == 0)
                    continue;
            }
            if (third_required_[ri]) {
                const std::uint64_t tm0 = rule_third_mask_[ri * 2 + 0];
                const std::uint64_t tm1 = rule_third_mask_[ri * 2 + 1];
                if (((tm0 & block_mask_lo()) | (tm1 & block_mask_hi())) == 0)
                    continue;
            }
            // Rule narrows the SECOND-position kind: skip if block has
            // no child of any accepted second-position kind.
            if (second_required_[ri]) {
                const std::uint64_t sm0 = rule_second_mask_[ri * 2 + 0];
                const std::uint64_t sm1 = rule_second_mask_[ri * 2 + 1];
                if (((sm0 & block_mask_lo()) | (sm1 & block_mask_hi())) == 0)
                    continue;
            }
            // Rule narrows the SECOND-position punctuator id (e.g.
            // qualified-name on `::`, pack-expansion on `...`): skip
            // if the block has no TokenPunct with any of those ids.
            if (second_punct_required_[ri]) {
                const std::uint64_t spm0 = rule_second_punct_mask_[ri * 2 + 0];
                const std::uint64_t spm1 = rule_second_punct_mask_[ri * 2 + 1];
                if (((spm0 & block_punct_mask[0]) | (spm1 & block_punct_mask[1])) == 0)
                    continue;
            }
            const std::size_t r_lookfwd = r->lookforward();
            const bool r_bounded = (r_lookfwd != static_cast<std::size_t>(-1));
            // Fast path: nothing to scan for this rule on this pass.
            // Catches the dominant case where a rule fully scanned in a
            // previous pass and no firing has marked it dirty since.
            {
                const std::size_t N = node.children.size();
                const std::size_t lin_lo = r_bounded ? scan_pos[ri] : 0;
                if (lin_lo >= N && dirty_windows[ri].empty()) {
                    continue;  // skip this rule entirely
                }
            }
            // Build the list of intervals to scan this pass:
            //   * The linear-scan tail [scan_pos[ri], N), if any.
            //   * Each dirty window narrowed to its slice BELOW
            //     scan_pos[ri] (the rest is covered by the linear tail).
            // Sort + merge so each child position is visited at most once.
            intervals_to_scan.clear();
            {
                const std::size_t N = node.children.size();
                const std::size_t lin_lo = r_bounded ? scan_pos[ri] : 0;
                if (lin_lo < N) intervals_to_scan.push_back({lin_lo, N});
                auto local_windows = std::move(dirty_windows[ri]);
                for (const auto& w : local_windows) {
                    std::size_t wlo = w.first;
                    std::size_t whi = std::min(static_cast<std::size_t>(w.second), N);
                    if (wlo >= scan_pos[ri]) continue;  // covered by linear tail
                    whi = std::min(whi, scan_pos[ri]);
                    if (wlo < whi) intervals_to_scan.push_back({wlo, whi});
                }
                std::sort(intervals_to_scan.begin(), intervals_to_scan.end());
                std::size_t w_idx = 0;
                for (std::size_t k = 0; k < intervals_to_scan.size(); ++k) {
                    if (w_idx > 0
                        && intervals_to_scan[k].first <= intervals_to_scan[w_idx - 1].second) {
                        intervals_to_scan[w_idx - 1].second =
                            std::max(intervals_to_scan[w_idx - 1].second,
                                     intervals_to_scan[k].second);
                    } else {
                        intervals_to_scan[w_idx++] = intervals_to_scan[k];
                    }
                }
                intervals_to_scan.resize(w_idx);
            }
            std::size_t interval_idx = 0;
            std::size_t i = intervals_to_scan.empty() ? 0
                : intervals_to_scan[0].first;
            std::size_t scan_end = intervals_to_scan.empty() ? 0
                : intervals_to_scan[0].second;
            bool fired_in_rule = false;
            bool need_restart_zero = false;
            const std::uint8_t* accept_row =
                accepts_table_.data() + ri * kind_count_;
            const std::uint8_t* second_row =
                second_table_.data() + ri * kind_count_;
            const bool has_second = has_second_dispatch_[ri] != 0;
            const std::uint8_t* second_pid_row =
                second_punct_table_.data() + ri * 128;
            const bool has_second_pid =
                has_second_punct_dispatch_[ri] != 0;
            const std::uint8_t* first_pid_row =
                first_punct_table_.data() + ri * 128;
            const bool has_first_pid =
                has_first_punct_dispatch_[ri] != 0;
            const std::uint8_t* first_kw_row =
                first_kw_table_.data() + ri * 128;
            const bool has_first_kw =
                has_first_kw_dispatch_[ri] != 0;
            const std::uint8_t* third_row =
                third_table_.data() + ri * kind_count_;
            const bool has_third = has_third_dispatch_[ri] != 0;
            const std::uint8_t anchor_off = anchor_offset_[ri];
            const std::uint8_t anchor_k1 = anchor_kind_[ri];
            const std::uint8_t anchor_k2 = anchor_kind2_[ri];
            const bool use_pos_jump = use_pos_index && anchor_k1 != 0xFF;
            const std::vector<std::uint32_t>* pos_a = nullptr;
            const std::vector<std::uint32_t>* pos_b = nullptr;
            std::size_t cur_a = 0, cur_b = 0;
            if (use_pos_jump) {
                pos_a = &node.children.positions_of(anchor_k1);
                if (anchor_k2 != 0xFF) {
                    pos_b = &node.children.positions_of(anchor_k2);
                }
            }
            for (; interval_idx < intervals_to_scan.size() && !need_restart_zero;
                 ++interval_idx) {
                i = intervals_to_scan[interval_idx].first;
                scan_end = intervals_to_scan[interval_idx].second;
                if (use_pos_jump) {
                    const std::uint32_t need0 =
                        static_cast<std::uint32_t>(i + anchor_off);
                    cur_a = static_cast<std::size_t>(
                        std::lower_bound(pos_a->begin(), pos_a->end(), need0)
                        - pos_a->begin());
                    if (pos_b) {
                        cur_b = static_cast<std::size_t>(
                            std::lower_bound(pos_b->begin(), pos_b->end(), need0)
                            - pos_b->begin());
                    }
                }
            while (i < scan_end) {
                ++inner_iters;
                ++per_rule_iters[ri];
                // Fast-path: jump from one positions_[K] entry to the
                // next instead of skip-walking every child. With 2-kind
                // anchor, merge two cursors picking the smaller.
                if (use_pos_jump) {
                    const std::uint32_t need =
                        static_cast<std::uint32_t>(i + anchor_off);
                    while (cur_a < pos_a->size()
                           && (*pos_a)[cur_a] < need) ++cur_a;
                    while (pos_b && cur_b < pos_b->size()
                           && (*pos_b)[cur_b] < need) ++cur_b;
                    const bool has_a = cur_a < pos_a->size();
                    const bool has_b = pos_b && cur_b < pos_b->size();
                    if (!has_a && !has_b) break;
                    std::size_t anchor_pos;
                    bool from_a;
                    if (has_a && (!has_b || (*pos_a)[cur_a] <= (*pos_b)[cur_b])) {
                        anchor_pos = (*pos_a)[cur_a];
                        from_a = true;
                    } else {
                        anchor_pos = (*pos_b)[cur_b];
                        from_a = false;
                    }
                    if (anchor_off == 0) {
                        i = anchor_pos;
                    } else {
                        // Walk backwards from anchor_pos by anchor_off
                        // alive slots to find the rule's start position.
                        std::size_t steps = anchor_off;
                        std::size_t cur = anchor_pos;
                        bool ok = true;
                        while (steps > 0) {
                            if (cur == 0) { ok = false; break; }
                            --cur;
                            if (kinds[cur] < kind_count_) --steps;
                        }
                        if (!ok || cur < i) {
                            if (from_a) ++cur_a; else ++cur_b;
                            continue;
                        }
                        i = cur;
                    }
                }
                // Fast-path kind dispatch via shadow `kinds` array.
                // Bypasses the unique_ptr dereference (3 cache lines)
                // when the first-position kind is already rejected.
                const std::size_t kind_idx = kinds[i];
                if (kind_idx >= kind_count_) {  // null tombstone
                    ++i;
                    continue;
                }
                if (!accept_row[kind_idx]) {
                    ++i;
                    continue;
                }
                const Node* ch = node.children[i].get();
                {
                    // First-position punct-id / keyword-id narrowing.
                    if (has_first_pid && ch->kind == NodeKind::TokenPunct) {
                        const auto pid =
                            static_cast<std::size_t>(ch->punct_id);
                        if (pid < 128 && !first_pid_row[pid]) {
                            ++i;
                            continue;
                        }
                    }
                    if (has_first_kw && ch->kind == NodeKind::TokenKw) {
                        const auto kid =
                            static_cast<std::size_t>(ch->keyword_id);
                        if (kid < 128 && !first_kw_row[kid]) {
                            ++i;
                            continue;
                        }
                    }
                    if (has_second) {
                        // Tombstone-aware kind-dispatch: look up the
                        // ALIVE 2nd sibling (skipping tombstones)
                        // before checking the rule's accept set.
                        const std::size_t a1 = rules::index_alive_offset(
                            node, i, 1);
                        if (a1 == static_cast<std::size_t>(-1)) {
                            ++i;
                            continue;
                        }
                        const std::size_t k1 = kinds[a1];
                        if (k1 < kind_count_ && !second_row[k1]) {
                            ++i;
                            continue;
                        }
                        const Node* ch1 = (k1 < kind_count_) ? node.children[a1].get() : nullptr;
                        if (ch1 && k1 < kind_count_) {
                            // Further narrow: when the 2nd-position
                            // child is a TokenPunct and the rule has
                            // a punct-id mask, only allow positions
                            // whose punct_id is in the mask.
                            if (has_second_pid
                                && ch1->kind == NodeKind::TokenPunct) {
                                const auto pid =
                                    static_cast<std::size_t>(ch1->punct_id);
                                if (pid < 128 && !second_pid_row[pid]) {
                                    ++i;
                                    continue;
                                }
                            }
                        }
                    }
                    if (has_third) {
                        // Tombstone-aware 3rd-position dispatch.
                        const std::size_t a2 = rules::index_alive_offset(
                            node, i, 2);
                        if (a2 == static_cast<std::size_t>(-1)) {
                            ++i;
                            continue;
                        }
                        const std::size_t k2 = kinds[a2];
                        if (k2 < kind_count_ && !third_row[k2]) {
                            ++i;
                            continue;
                        }
                        const Node* ch2 = (k2 < kind_count_) ? node.children[a2].get() : nullptr;
                        if (ch2 && k2 < kind_count_) {
                            if (has_third_punct_dispatch_[ri]
                                && ch2->kind == NodeKind::TokenPunct) {
                                const auto pid =
                                    static_cast<std::size_t>(ch2->punct_id);
                                if (pid < 128
                                    && !third_punct_table_[ri * 128 + pid]) {
                                    ++i;
                                    continue;
                                }
                            }
                        }
                    }
                }
                ++apply_calls;
                ++per_rule_apply_calls[ri];
                RuleResult res = r->apply(node, i);
                if (!res.replacement) {
                    ++i;
                    continue;
                }
                // Decrement punct/kw counts for consumed children
                // (kind mask is maintained by ChildList itself).
                for (std::size_t cj = 0; cj < res.consumed; ++cj) {
                    if (node.children[i + cj])
                        bm_dec(*node.children[i + cj]);
                }
                node.children[i] = std::move(res.replacement);
                node.children.refresh_kind(i);
                if (res.consumed > 1) {
                    node.children.erase_tomb_range(i + 1, i + res.consumed);
                }
                if (res.trailing) {
                    if (res.consumed >= 2 && i + 1 < node.children.size()
                        && !node.children[i + 1]) {
                        node.children[i + 1] = std::move(res.trailing);
                        node.children.refresh_kind(i + 1);
                    } else {
                        node.children.insert(node.children.begin() + i + 1,
                                             std::move(res.trailing));
                    }
                }
                kinds = node.children.kinds_data();
                if (node.children[i]) bm_inc(*node.children[i]);
                if (res.trailing && i + 1 < node.children.size()
                    && node.children[i + 1]) {
                    bm_inc(*node.children[i + 1]);
                }
                ++total_applications;
                ++per_rule_firings[ri];
                fired_in_rule = true;
                any_progress = true;
                fired_here = true;
                // Fold the freshly-installed subtree(s) so their
                // inner structure is folded before any higher-level
                // rule looks at them on the next scan. Only needed for
                // "raw container" rules (block / paren-group /
                // bracket-group) whose product wraps still-unfolded
                // tokens. For every other rule the replacement's
                // children were already folded at the parent level
                // before being moved in, so recursive step() is wasted
                // work — and that wasted work scales with N because
                // every firing triggers it.
                if (r->produces_raw_container()) {
                    if (node.children[i]) step(*node.children[i]);
                    if (res.trailing && i + 1 < node.children.size()
                        && node.children[i + 1]) {
                        step(*node.children[i + 1]);
                    }
                }
                // Pull every OTHER bounded rule's scan cursor back to
                // `max(0, i - F_R)` if it's currently past that
                // point — but only when the new replacement / trailing
                // kinds can ACTUALLY fit somewhere in that rule's
                // window. Avoids pointless re-scans for rules whose
                // kind set has no overlap with the firing's product.
                std::size_t new_kind_idx = kind_count_;
                std::size_t trail_kind_idx = kind_count_;
                if (node.children[i]) {
                    new_kind_idx = static_cast<std::size_t>(node.children[i]->kind);
                }
                if (res.trailing && i + 1 < node.children.size()
                    && node.children[i + 1]) {
                    trail_kind_idx = static_cast<std::size_t>(node.children[i + 1]->kind);
                }
                // Iterate caring bounded rules for the new kind(s).
                // If a caring rule's scan_pos is already past the
                // firing (it scanned this region in a prior pass), we
                // record a narrow (i-F, i+consumed) dirty-window so it
                // can re-check ONLY that slice next pass — instead of
                // pulling scan_pos all the way back to i-F and forcing
                // an O(N - i + F) rescan. For rules still in their
                // first scan we keep the conservative pull-back so the
                // linear scan sees the new kind on the same pass.
                const std::uint32_t fc = static_cast<std::uint32_t>(res.consumed);
                // Rules peek with alive-aware offsets, so a firing at
                // raw `i` can affect a start position at raw `p` where
                // the alive distance from `p` to `i` is at most F — the
                // raw distance may be larger when tombstones sit in
                // between. `i - F` directly misses those alive-reach
                // cases (e.g. var-decl at a QualifiedName head missing
                // a binary-op fire 4 alive slots away separated by
                // tombs from `::` folding).
                auto alive_walk_back = [&](std::size_t pos,
                                           std::size_t alive_count) -> std::size_t {
                    while (alive_count > 0 && pos > 0) {
                        --pos;
                        if (kinds[pos] < kind_count_) --alive_count;
                    }
                    return pos;
                };
                auto propagate = [&](std::size_t kind_idx) {
                    if (kind_idx >= kind_count_) return;
                    const std::size_t start = caring_offsets_[kind_idx * 2];
                    const std::size_t end = caring_offsets_[kind_idx * 2 + 1];
                    for (std::size_t p = start; p < end; p += 2) {
                        const std::size_t rj = caring_pairs_[p];
                        if (rj == ri) continue;
                        const std::size_t f = caring_pairs_[p + 1];
                        const std::size_t floor = alive_walk_back(i, f);
                        if (scan_pos[rj] > i) {
                            // Already fully scanned past `i` — record
                            // the narrow window for a targeted re-check.
                            dirty_windows[rj].push_back({
                                static_cast<std::uint32_t>(floor),
                                static_cast<std::uint32_t>(i + fc)});
                        } else if (floor < scan_pos[rj]) {
                            // First scan hasn't reached this region yet
                            // — fall through to the legacy pull-back.
                            scan_pos[rj] = floor;
                        }
                    }
                };
                propagate(new_kind_idx);
                if (trail_kind_idx != new_kind_idx) propagate(trail_kind_idx);
                if (r_bounded) {
                    // If the replacement kind can re-match THIS rule's
                    // first-kind set (i.e. left-associative behaviour
                    // — binary-op chains `a+b+c`, member-access `a.b.c`,
                    // …), keep the cursor near `i` so we can re-fire.
                    // Otherwise the firing is "monotone": advance past
                    // it to avoid re-scanning consumed positions.
                    bool re_match = false;
                    if (new_kind_idx < kind_count_
                        && accepts_table_[ri * kind_count_ + new_kind_idx]) {
                        re_match = true;
                    }
                    // In MINI-SCAN we're processing a dirty window that
                    // sits BELOW scan_pos[ri] — the rule already scanned
                    // past `i` in a prior pass. Don't yank scan_pos
                    // backward (that would replay the [i+1, N) tail);
                    // instead push a fresh dirty window so re-matches
                    // are picked up on the next pass.
                    if (scan_pos[ri] > i) {
                        if (re_match) {
                            const std::size_t floor =
                                (i > r_lookfwd) ? i - r_lookfwd : 0;
                            dirty_windows[ri].push_back({
                                static_cast<std::uint32_t>(floor),
                                static_cast<std::uint32_t>(i + fc)});
                        }
                        // scan_pos[ri] stays where it is.
                    } else {
                        if (re_match) {
                            scan_pos[ri] = (i > r_lookfwd) ? i - r_lookfwd : 0;
                        } else {
                            scan_pos[ri] = i + 1;
                        }
                    }
                }
                // Restart-skipping: if the firing's product kinds
                // can't match ANY higher-priority rule, stay in this
                // rule and continue inner-while at the pulled-back
                // scan_pos. Saves the per-firing pass-through of
                // higher-priority rules (each of which does a
                // mask short-circuit but still adds overhead).
                std::size_t restart_to = rules_.size();
                if (node.children[i]) {
                    const auto k = static_cast<std::size_t>(
                        node.children[i]->kind);
                    if (k < kind_count_) {
                        restart_to = std::min(restart_to,
                            min_higher_prio_for_kind_[ri * kind_count_ + k]);
                    }
                }
                if (res.trailing && i + 1 < node.children.size()
                    && node.children[i + 1]) {
                    const auto k = static_cast<std::size_t>(
                        node.children[i + 1]->kind);
                    if (k < kind_count_) {
                        restart_to = std::min(restart_to,
                            min_higher_prio_for_kind_[ri * kind_count_ + k]);
                    }
                }
                if (restart_to >= ri) {
                    const std::size_t old_i = i;
                    if (r_bounded) {
                        i = (i > r_lookfwd) ? i - r_lookfwd : 0;
                    } else {
                        i = 0;
                    }
                    fired_in_rule = false;
                    // When restart-skip rewinds `i` (re-match — `i`
                    // dropped below the firing position), the anchor
                    // cursors are now sitting PAST the rewound target.
                    // Natural advancement only moves them forward, so
                    // we'd skip the re-match candidates. Re-anchor via
                    // binary search ONLY in that case.
                    if (use_pos_jump && i < old_i) {
                        const std::uint32_t need =
                            static_cast<std::uint32_t>(i + anchor_off);
                        cur_a = static_cast<std::size_t>(
                            std::lower_bound(pos_a->begin(), pos_a->end(), need)
                            - pos_a->begin());
                        if (pos_b) {
                            cur_b = static_cast<std::size_t>(
                                std::lower_bound(pos_b->begin(), pos_b->end(), need)
                                - pos_b->begin());
                        }
                    }
                    continue;
                }
                need_restart_zero = true;
                break;
            }
            }  // close: for (interval_idx ...)
            if (need_restart_zero) {
                ri = static_cast<std::size_t>(-1);  // ++ri → 0
            } else if (fired_in_rule) {
                ri = static_cast<std::size_t>(-1);
            } else if (r_bounded) {
                scan_pos[ri] = node.children.size();
            }
        }
    }
    // Always compact — `tombstone_count_` may underestimate if a rule
    // moves out of an alive slot through `operator[]` without going
    // through `erase_tomb`. Cheap when empty (just walks the vec).
    node.children.compact();
    const std::size_t step_iters = inner_iters - inner_iters_at_entry;
    const std::size_t step_passes = outer_passes - outer_passes_at_entry;
    const std::size_t step_apps = total_applications - apps_at_entry;
    if (step_iters > 1000000) {
        std::fprintf(stderr, "[step] size=%zu kind=%u iters=%zu passes=%zu local_passes=%zu apps=%zu\n",
                     node.children.size(), (unsigned)node.kind,
                     step_iters, step_passes, local_passes, step_apps);
    }
    return changed || fired_here;
}

void TreeRewriter::run(Node& root) {
    // Outer fixpoint now only carries cross-level effects: level-local
    // fixpoint inside step() handles all same-level interactions in
    // one walk. A small cap is plenty since each pass does a full
    // tree's worth of work, not just one firing.
    constexpr std::size_t kSafetyCap = 100;
    pass_count = 0;
    total_applications = 0;
    while (pass_count < kSafetyCap) {
        ++pass_count;
        if (!step(root)) return;
    }
    // We hit the safety cap. The caller should treat this as a defect in
    // the rule set (oscillation or non-monotone rules).
}
