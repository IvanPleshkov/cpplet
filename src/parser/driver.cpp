#include "parser/driver.h"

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
    per_rule_apply_calls.assign(rules_.size(), 0);
    per_rule_firings.assign(rules_.size(), 0);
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
            if (sec) ++second_accepts;
        }
        has_second_dispatch_[ri] = (second_accepts < kind_count_) ? 1 : 0;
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
            if (acc) ++pid_accepts;
        }
        has_second_punct_dispatch_[ri] = (pid_accepts < 128) ? 1 : 0;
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

    // Block-level kind mask. Bit k set iff at least one child has
    // kind k. Used in the outer for-loop to skip rules whose
    // accepts_first_kind() set doesn't intersect the block's current
    // kinds at all. Two uint64_t cover 128 NodeKind values.
    // Counts are needed so we can clear a bit when the last
    // occurrence of a kind is consumed.
    std::array<std::uint64_t, 2> block_mask{0, 0};
    std::array<std::uint32_t, 128> kind_count{};
    // Parallel block-level masks for punctuator-id and keyword-id of
    // direct children. Bit p set iff some child is TokenPunct with
    // punct_id == p. Likewise for keyword_id on TokenKw children.
    // Rules with dispatch on a specific punct/kw can short-circuit
    // wholesale when block contains none of their target ids.
    std::array<std::uint64_t, 2> block_punct_mask{0, 0};
    std::array<std::uint32_t, 128> punct_count{};
    std::array<std::uint64_t, 2> block_kw_mask{0, 0};
    std::array<std::uint32_t, 128> kw_count{};
    auto bm_inc = [&](const Node& n) {
        const auto kk = static_cast<std::size_t>(n.kind);
        if (kk < 128 && ++kind_count[kk] == 1)
            block_mask[kk >= 64 ? 1 : 0] |= (1ULL << (kk & 63));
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
        const auto kk = static_cast<std::size_t>(n.kind);
        if (kk < 128 && kind_count[kk] > 0 && --kind_count[kk] == 0)
            block_mask[kk >= 64 ? 1 : 0] &= ~(1ULL << (kk & 63));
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

    // Parent-kind dispatch: cache parent's kind index once so the
    // per-rule check is a single table lookup.
    const auto parent_kind_idx = static_cast<std::size_t>(node.kind);
    const bool parent_kind_in_range = parent_kind_idx < kind_count_;

    bool any_progress = true;
    while (any_progress) {
        any_progress = false;
        ++outer_passes;
        for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
            // Short-circuit on parent-kind: rule never targets this
            // kind of parent (e.g. arg-list only fires under ParenGroup).
            if (parent_kind_in_range
                && !parent_table_[ri * kind_count_ + parent_kind_idx]) {
                continue;
            }
            const RulePtr& r = rules_[ri];
            // Short-circuit: rule has no candidates in this block.
            const std::uint64_t rm0 = rule_mask_[ri * 2 + 0];
            const std::uint64_t rm1 = rule_mask_[ri * 2 + 1];
            if (((rm0 & block_mask[0]) | (rm1 & block_mask[1])) == 0) {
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
                if (((tm0 & block_mask[0]) | (tm1 & block_mask[1])) == 0)
                    continue;
            }
            const std::size_t r_lookfwd = r->lookforward();
            const bool r_bounded = (r_lookfwd != static_cast<std::size_t>(-1));
            const std::size_t initial_i = r_bounded ? scan_pos[ri] : 0;
            std::size_t i = initial_i;
            bool fired_in_rule = false;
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
            while (i < node.children.size()) {
                // Kind-dispatch on (kind[i], kind[i+1]): skip apply()
                // entirely at positions whose pair isn't in the rule's
                // accept set. Default `accepts_second_kind` is true-all,
                // so rules that didn't override pay no extra cost.
                const Node* ch = node.children[i].get();
                if (ch) {
                    const auto kind_idx =
                        static_cast<std::size_t>(ch->kind);
                    if (kind_idx < kind_count_ && !accept_row[kind_idx]) {
                        ++i;
                        continue;
                    }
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
                    if (has_second && i + 1 < node.children.size()) {
                        const Node* ch1 = node.children[i + 1].get();
                        if (ch1) {
                            const auto k1 =
                                static_cast<std::size_t>(ch1->kind);
                            if (k1 < kind_count_ && !second_row[k1]) {
                                ++i;
                                continue;
                            }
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
                    if (has_third && i + 2 < node.children.size()) {
                        const Node* ch2 = node.children[i + 2].get();
                        if (ch2) {
                            const auto k2 =
                                static_cast<std::size_t>(ch2->kind);
                            if (k2 < kind_count_ && !third_row[k2]) {
                                ++i;
                                continue;
                            }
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
                RuleResult res = r->apply(node, i);
                if (!res.replacement) {
                    ++i;
                    continue;
                }
                // Update block_mask incrementally: remove kinds of
                // every consumed child, then add the kind(s) of the
                // replacement (and trailing, if any).
                for (std::size_t cj = 0; cj < res.consumed; ++cj) {
                    if (node.children[i + cj])
                        bm_dec(*node.children[i + cj]);
                }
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
                if (node.children[i]) bm_inc(*node.children[i]);
                if (res.trailing && i + 1 < node.children.size()
                    && node.children[i + 1]) {
                    bm_inc(*node.children[i + 1]);
                }
                ++total_applications;
                fired_in_rule = true;
                any_progress = true;
                fired_here = true;
                // Fold the freshly-installed subtree(s) so their
                // inner structure is folded before any higher-level
                // rule looks at them on the next scan.
                if (node.children[i]) step(*node.children[i]);
                if (res.trailing && i + 1 < node.children.size()
                    && node.children[i + 1]) {
                    step(*node.children[i + 1]);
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
                // Pairs stored as [ri, F]. Kind-specific caring lists
                // mean we visit only rules that COULD newly match.
                if (new_kind_idx < kind_count_) {
                    const std::size_t start = caring_offsets_[new_kind_idx * 2];
                    const std::size_t end = caring_offsets_[new_kind_idx * 2 + 1];
                    for (std::size_t p = start; p < end; p += 2) {
                        const std::size_t rj = caring_pairs_[p];
                        if (rj == ri) continue;
                        const std::size_t f = caring_pairs_[p + 1];
                        const std::size_t floor = (i > f) ? i - f : 0;
                        if (floor < scan_pos[rj]) scan_pos[rj] = floor;
                    }
                }
                if (trail_kind_idx != new_kind_idx
                    && trail_kind_idx < kind_count_) {
                    const std::size_t start = caring_offsets_[trail_kind_idx * 2];
                    const std::size_t end = caring_offsets_[trail_kind_idx * 2 + 1];
                    for (std::size_t p = start; p < end; p += 2) {
                        const std::size_t rj = caring_pairs_[p];
                        if (rj == ri) continue;
                        const std::size_t f = caring_pairs_[p + 1];
                        const std::size_t floor = (i > f) ? i - f : 0;
                        if (floor < scan_pos[rj]) scan_pos[rj] = floor;
                    }
                }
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
                    if (re_match) {
                        scan_pos[ri] = (i > r_lookfwd) ? i - r_lookfwd : 0;
                    } else {
                        scan_pos[ri] = i + 1;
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
                    if (r_bounded) {
                        i = (i > r_lookfwd) ? i - r_lookfwd : 0;
                    } else {
                        i = 0;
                    }
                    fired_in_rule = false;
                    continue;
                }
                break;
            }
            if (fired_in_rule) {
                ri = static_cast<std::size_t>(-1);  // ++ri → 0
            } else if (r_bounded) {
                scan_pos[ri] = node.children.size();
            }
        }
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
