#include "parser/driver.h"

#include "parser/parser.h"  // kMaxParseDepth
#include "parser/rule_helpers.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace {

// Build `positions_[K]` only when the child list is large enough to
// amortise the index's per-mutation cost. Below this threshold the
// linear kind-skip in the inner-while wins on constant factor.
constexpr std::size_t kPositionsIndexMinChildren = 64;

// Initial reserve for the scratch list of per-rule scan intervals.
// Typical pass has 1 linear-tail interval plus 0–few dirty windows;
// 8 covers the median without reallocation.
constexpr std::size_t kIntervalsScratchReserve = 8;

}  // namespace

// Helper: fill kind_accept / kind_mask / has_kind_narrow for one
// (rule, offset) by querying the rule's accepts callback for every
// possible kind. `has_kind_narrow` is true iff the rule excludes at
// least one kind (i.e. the wholesale mask check is meaningful).
template <typename Predicate>
static void fill_kind_filter(PositionDispatch& slot, Predicate accepts) {
    std::size_t accept_count = 0;
    for (std::size_t k = 0; k < kNodeKindSlots; ++k) {
        const bool acc = accepts(static_cast<NodeKind>(k));
        slot.kind_accept[k] = acc ? 1 : 0;
        if (acc) {
            ++accept_count;
            slot.kind_mask[k >> 6] |= (1ULL << (k & 63));
        }
    }
    slot.has_kind_narrow = (accept_count < kNodeKindSlots);
}

// Same shape, but for the punct_id sub-narrow of a TokenPunct slot.
template <typename Predicate>
static void fill_punct_filter(PositionDispatch& slot, Predicate accepts) {
    std::size_t accept_count = 0;
    for (std::size_t pid = 0; pid < 128; ++pid) {
        const bool acc = accepts(static_cast<PunctuatorId>(pid));
        slot.punct_accept[pid] = acc ? 1 : 0;
        if (acc) {
            ++accept_count;
            slot.punct_mask[pid >= 64 ? 1 : 0] |= (1ULL << (pid & 63));
        }
    }
    slot.has_punct_narrow = (accept_count < 128);
}

TreeRewriter::TreeRewriter(std::vector<RulePtr> rules) : rules_(std::move(rules)) {
    max_passes_ = kDefaultMaxParsePasses;
    qualified_name_rule_ = static_cast<std::size_t>(
        std::find_if(rules_.begin(), rules_.end(), [](const RulePtr& r) { return r->name() == "qualified-name"; }) - rules_.begin());
    // Process-wide epoch counter. Starts at 1 so that nodes with the
    // default `parse_clean_epoch == 0` are always treated as having a
    // stale clean mark on first encounter. 32 bits = 4B distinct
    // rewriters per process; we'll wrap if anyone hits that.
    static std::atomic<std::uint32_t> next_epoch{1};
    epoch_ = next_epoch.fetch_add(1, std::memory_order_relaxed);
    // Every fixed-width per-rule row is `kNodeKindSlots` wide, and the
    // driver also uses this as the "not a real kind" sentinel bound
    // (`ChildIndex`'s 0xFF tombstone compares >= it). Grow it in
    // parser/ast.h, never here (#1064).
    kind_count_ = kNodeKindSlots;
    dispatch_.assign(rules_.size(), RuleDispatch{});
    per_rule_apply_calls.assign(rules_.size(), 0);
    per_rule_firings.assign(rules_.size(), 0);
    per_rule_iters.assign(rules_.size(), 0);

    // Populate per-rule dispatch: every kind/punct/kw accept callback
    // gets materialized into the bitmap + wholesale-mask form the
    // hot path expects.
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        const Rule& r = *rules_[ri];
        RuleDispatch& d = dispatch_[ri];

        fill_kind_filter(d.pos[0], [&](NodeKind k) { return r.accepts_first_kind(k); });
        fill_kind_filter(d.pos[1], [&](NodeKind k) { return r.accepts_second_kind(k); });
        fill_kind_filter(d.pos[2], [&](NodeKind k) { return r.accepts_third_kind(k); });
        fill_punct_filter(d.pos[0], [&](PunctuatorId p) { return r.accepts_first_punct_id(p); });
        fill_punct_filter(d.pos[1], [&](PunctuatorId p) { return r.accepts_second_punct_id(p); });
        fill_punct_filter(d.pos[2], [&](PunctuatorId p) { return r.accepts_third_punct_id(p); });

        // First-position kw_id narrowing — only meaningful when first
        // can be TokenKw. The wholesale kw_mask check is correct only
        // when first_kind is TokenKw exclusively; otherwise it could
        // wrongly skip a block where the rule fires on a non-TokenKw
        // first child (e.g. structured-binding-decl on BuiltinType auto).
        std::size_t kw_accepts = 0;
        for (std::size_t kid = 0; kid < 128; ++kid) {
            const bool acc = r.accepts_first_keyword_id(static_cast<KeywordId>(kid));
            d.first_kw_accept[kid] = acc ? 1 : 0;
            if (acc) {
                ++kw_accepts;
                d.first_kw_mask[kid >= 64 ? 1 : 0] |= (1ULL << (kid & 63));
            }
        }
        d.has_first_kw_narrow = (kw_accepts < 128);

        for (std::size_t k = 0; k < kind_count_; ++k) {
            d.parent_accept[k] = r.accepts_parent_kind(static_cast<NodeKind>(k)) ? 1 : 0;
        }

        d.lookforward = r.lookforward();
        d.bounded = (d.lookforward != static_cast<std::size_t>(-1));
    }

    // Per-rule anchor: pick the position offset (0/1/2) with the
    // narrowest accepted-kind set (1 or 2 kinds). Driver iterates
    // positions_[anchor_kind] in the inner-while instead of walking
    // every alive child. anchor_offset == 0xFF means no narrow anchor;
    // fall back to linear scan.
    constexpr std::uint8_t kKindPunct =
        static_cast<std::uint8_t>(NodeKind::TokenPunct);
    constexpr std::uint8_t kKindKw =
        static_cast<std::uint8_t>(NodeKind::TokenKw);
    // One-time toggle: CPPLET_DISABLE_SUBIDX=1 disables sub-anchor
    // selection entirely (rules fall back to kind-only anchor). For
    // A/B benchmarking; checked once at constructor time, NEVER in
    // the per-position hot path.
    const bool enable_subidx = !std::getenv("CPPLET_DISABLE_SUBIDX");
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        RuleDispatch& d = dispatch_[ri];
        std::size_t best_count = SIZE_MAX;
        for (std::size_t off = 0; off < 3; ++off) {
            if (off > 0 && !d.pos[off].has_kind_narrow) continue;
            std::size_t count = 0;
            std::uint8_t first = 0xFF, second = 0xFF;
            for (std::size_t k = 0; k < kind_count_; ++k) {
                if (d.pos[off].kind_accept[k]) {
                    if (count == 0) first = static_cast<std::uint8_t>(k);
                    else if (count == 1) second = static_cast<std::uint8_t>(k);
                    ++count;
                }
            }
            if (count >= 1 && count <= 2 && count < best_count) {
                best_count = count;
                d.anchor_offset = static_cast<std::uint8_t>(off);
                d.anchor_kind1 = first;
                d.anchor_kind2 = (count == 2) ? second : 0xFF;
            }
        }
        // Sub-anchor detection: when anchor_kind1 is purely
        // TokenPunct/TokenKw (single-kind) and the per-id narrow at
        // that position is 1-2, jump via positions_of_punct/kw(id)
        // instead of paging through every TokenPunct/TokenKw position.
        if (enable_subidx
            && d.anchor_offset != 0xFF && d.anchor_kind2 == 0xFF) {
            const std::uint8_t ak = d.anchor_kind1;
            const auto off = d.anchor_offset;
            if (ak == kKindPunct && d.pos[off].has_punct_narrow) {
                std::size_t pc = 0;
                std::uint8_t p1 = 0xFF, p2 = 0xFF;
                for (std::size_t p = 0; p < 128; ++p) {
                    if (d.pos[off].punct_accept[p]) {
                        if (pc == 0) p1 = static_cast<std::uint8_t>(p);
                        else if (pc == 1) p2 = static_cast<std::uint8_t>(p);
                        ++pc;
                    }
                }
                if (pc >= 1 && pc <= 2) {
                    d.anchor_sub_kind = kKindPunct;
                    d.anchor_sub_id1 = p1;
                    d.anchor_sub_id2 = (pc == 2) ? p2 : 0xFF;
                }
            } else if (ak == kKindKw && off == 0 && d.has_first_kw_narrow) {
                std::size_t kc = 0;
                std::uint8_t k1 = 0xFF, k2 = 0xFF;
                for (std::size_t k = 0; k < 128; ++k) {
                    if (d.first_kw_accept[k]) {
                        if (kc == 0) k1 = static_cast<std::uint8_t>(k);
                        else if (kc == 1) k2 = static_cast<std::uint8_t>(k);
                        ++kc;
                    }
                }
                if (kc >= 1 && kc <= 2) {
                    d.anchor_sub_kind = kKindKw;
                    d.anchor_sub_id1 = k1;
                    d.anchor_sub_id2 = (kc == 2) ? k2 : 0xFF;
                }
            }
        }
    }

    // min_higher_prio_for_kind_[ri * kind_count + k] = smallest rule
    // index < ri that accepts kind k at first position. Used for
    // restart-skipping: a firing whose product kind has no higher-
    // priority consumer can stay in the current rule.
    min_higher_prio_for_kind_.assign(rules_.size() * kind_count_, rules_.size());
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        for (std::size_t k = 0; k < kind_count_; ++k) {
            std::size_t best = rules_.size();
            for (std::size_t rj = 0; rj < ri; ++rj) {
                if (dispatch_[rj].pos[0].kind_accept[k]) { best = rj; break; }
            }
            min_higher_prio_for_kind_[ri * kind_count_ + k] = best;
        }
    }

    rule_accepts_anywhere_.assign(rules_.size() * kind_count_, 0);
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        const RuleDispatch& d = dispatch_[ri];
        for (std::size_t k = 0; k < kind_count_; ++k) {
            const bool any = d.pos[0].kind_accept[k]
                          || d.pos[1].kind_accept[k]
                          || d.pos[2].kind_accept[k];
            rule_accepts_anywhere_[ri * kind_count_ + k] = any ? 1 : 0;
        }
    }

    rule_is_leaf_.assign(rules_.size(), 0);
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
        if (rules_[ri]->is_leaf_conversion()) {
            rule_is_leaf_[ri] = 1;
            leaf_rules_.push_back(ri);
        }
    }
    fixpoint_rules_by_parent_.assign(kind_count_ + 1, {});
    for (std::size_t k = 0; k <= kind_count_; ++k) {
        for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
            if (rule_is_leaf_[ri]) continue;
            if (k < kind_count_ && !dispatch_[ri].parent_accept[k]) continue;
            fixpoint_rules_by_parent_[k].push_back(ri);
        }
    }

    // Per-kind: which bounded rules care about that kind and at what
    // lookforward window. Used for dirty-window propagation when a
    // firing produces this kind.
    caring_offsets_.assign(kind_count_ * 2, 0);
    for (std::size_t k = 0; k < kind_count_; ++k) {
        caring_offsets_[k * 2] = caring_pairs_.size();
        for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
            if (!dispatch_[ri].bounded) continue;
            if (rule_accepts_anywhere_[ri * kind_count_ + k]) {
                caring_pairs_.push_back(ri);
                caring_pairs_.push_back(dispatch_[ri].lookforward);
            }
        }
        caring_offsets_[k * 2 + 1] = caring_pairs_.size();
    }
}

// Per-block scratch passed into scan_rule_in_block by reference.
// Bundles the block-level state (mutable masks/counters, dirty windows,
// scan cursors) so the per-rule scan body doesn't need to capture a
// forest of locals. Defined out-of-line — only driver.cpp constructs
// one.
struct TreeRewriter::BlockScanCtx {
    Node& node;
    std::vector<std::size_t>& scan_pos;
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>>& dirty_windows;
    std::array<std::uint64_t, 2>& block_punct_mask;
    std::array<std::uint32_t, 128>& punct_count;
    std::array<std::uint64_t, 2>& block_kw_mask;
    std::array<std::uint32_t, 128>& kw_count;
    std::vector<std::pair<std::size_t, std::size_t>>& intervals_to_scan;
    bool use_pos_index;
    std::size_t parent_kind_idx;
    bool parent_kind_in_range;
    bool& any_progress;
    bool& fired_here;
    std::vector<RawList>& raw_lists;
    bool lists_first;           // what stands behind a raw list waits for it
    bool name_first = false;    // the qualified name that begins with the list just read comes before every other rule
};

// One `[fire]` line per committed rewrite (#322). The shape is
//
//   [fire] <rule> parent=<ParentKind> pos=<i> consumed=<n> -> <ProductKind>
//
// with ` trailing=<Kind>` appended when the rule splayed a token back
// into the parent. `pos` is the RAW child index the rule matched at —
// the same number the rule saw, tombstones included — so a trace line
// can be lined up against `--dump-ast` of the same input.
//
// The product's own text is printed for leaf-ish kinds (NameRef,
// TokenId, literals, …): "which identifier did this fold" is the first
// question when a rule fires where it shouldn't, and the kind name
// alone doesn't answer it.
void TreeRewriter::log_firing(const Node& parent, std::size_t i,
                             std::size_t ri, std::size_t consumed,
                             bool had_trailing) const {
    const Node* product = parent.children[i].get();
    const std::string_view rule = rules_[ri]->name();
    const std::string_view parent_kind = node_kind_name(parent.kind);
    const std::string_view kind =
        product ? node_kind_name(product->kind) : std::string_view("<null>");
    std::fprintf(fire_trace_,
                 "[fire] %.*s parent=%.*s pos=%zu consumed=%zu -> %.*s",
                 static_cast<int>(rule.size()), rule.data(),
                 static_cast<int>(parent_kind.size()), parent_kind.data(),
                 i, consumed,
                 static_cast<int>(kind.size()), kind.data());
    if (product && !product->text.empty() && product->children.empty()) {
        std::fprintf(fire_trace_, "(%.*s)",
                     static_cast<int>(product->text.size()),
                     product->text.data());
    }
    if (had_trailing && i + 1 < parent.children.size()
        && parent.children[i + 1]) {
        const std::string_view tk =
            node_kind_name(parent.children[i + 1]->kind);
        std::fprintf(fire_trace_, " trailing=%.*s",
                     static_cast<int>(tk.size()), tk.data());
    }
    std::fputc('\n', fire_trace_);
}

// `Num<N - 1>::value * ns::g(3) * k`: the rules need several steps to read the list, and until then `* ns::g(3)` looks like
// the operand of a prefix operator. So nothing behind such a list is read before it, up to the end of the statement.
void TreeRewriter::find_raw_lists(const Node& node, std::vector<RawList>& lists) {
    lists.clear();
    std::size_t first_without_end = 0;
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        const Node* const c = node.children[i].get();
        if (rules::closes_list(c) && c->int_value != rules::kClosesHead) {
            lists.push_back({i, node.children.size()});
        } else if (rules::is_punct(c, PunctuatorId::Semicolon)) {
            for (; first_without_end < lists.size(); ++first_without_end) lists[first_without_end].end = i;
        }
    }
}

bool TreeRewriter::behind_raw_list(const std::vector<RawList>& lists, std::size_t i) {
    const auto behind = std::lower_bound(lists.begin(), lists.end(), i, [](const RawList& l, std::size_t at) { return l.close < at; });
    return behind != lists.begin() && std::prev(behind)->end > i;
}

// A rule has replaced the children [from, to): the lists that ended there are read, and what waited for them is open. True
// where the name goes on, as in `B<1 | 4>::T a[2]`: `B<1 | 4>::T` has to be made next, or `T a[2]` is taken for an array.
bool TreeRewriter::note_read_lists(BlockScanCtx& ctx, std::size_t from, std::size_t to, std::size_t size_before) {
    const auto first = std::lower_bound(ctx.raw_lists.begin(), ctx.raw_lists.end(), from,
                                        [](const RawList& l, std::size_t at) { return l.close < at; });
    auto last = first;
    while (last != ctx.raw_lists.end() && last->close < to) ++last;
    // `int a, *b;` becomes two declarations: the product has more nodes than it replaces, and what follows moves.
    if (const std::size_t grown = ctx.node.children.size() - size_before) {
        for (auto l = last; l != ctx.raw_lists.end(); ++l) l->close += grown;
        for (RawList& l : ctx.raw_lists) if (l.end >= to) l.end += grown;
    }
    if (first == last) return false;
    const std::size_t end = std::prev(last)->end;
    const Node* const rest = from + 1 < ctx.node.children.size() ? ctx.node.children[from + 1].get() : nullptr;
    if (rules::closes_list(rest)) {   // the second half of `>>`
        first->close = from + 1;
        ctx.raw_lists.erase(first + 1, last);
        return false;
    }
    ctx.raw_lists.erase(first, last);
    if (!ctx.lists_first) return false;
    for (std::size_t rj = 0; rj < rules_.size(); ++rj) {
        const std::size_t hi = std::min(ctx.scan_pos[rj], end);
        if (from < hi) ctx.dirty_windows[rj].push_back({static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(hi)});
    }
    return rules::is_punct(rules::peek(ctx.node, from, 1), PunctuatorId::ScopeResolution);
}

bool TreeRewriter::scan_rule_in_block(BlockScanCtx& ctx, std::size_t ri) {
    const RuleDispatch& d = dispatch_[ri];
    // Short-circuit on parent-kind: rule never targets this kind of
    // parent (e.g. arg-list only fires under ParenGroup).
    if (ctx.parent_kind_in_range && !d.parent_accept[ctx.parent_kind_idx])
        return false;
    const RulePtr& r = rules_[ri];
    // Leaf-conversion rules already ran in Phase 1 at step() entry.
    if (rule_is_leaf_[ri]) return false;

    Node& node = ctx.node;
    const std::uint64_t* bm = node.children.kind_mask_words();
    // Wholesale "does this node contain ANY kind the rule accepts at
    // this position" test, over all `kNodeKindMaskWords` words.
    auto no_overlap = [bm](const std::array<std::uint64_t,
                                            kNodeKindMaskWords>& m) {
        std::uint64_t any = 0;
        for (std::size_t w = 0; w < kNodeKindMaskWords; ++w) any |= m[w] & bm[w];
        return any == 0;
    };

    // Block-mask short-circuits: skip wholesale if the block can't
    // possibly contain a candidate slot for this rule.
    if (no_overlap(d.pos[0].kind_mask))
        return false;
    if (d.pos[0].has_punct_narrow
        && ((d.pos[0].punct_mask[0] & ctx.block_punct_mask[0])
          | (d.pos[0].punct_mask[1] & ctx.block_punct_mask[1])) == 0)
        return false;
    if (d.has_first_kw_narrow
        && ((d.first_kw_mask[0] & ctx.block_kw_mask[0])
          | (d.first_kw_mask[1] & ctx.block_kw_mask[1])) == 0)
        return false;
    if (d.pos[2].has_kind_narrow
        && no_overlap(d.pos[2].kind_mask))
        return false;
    if (d.pos[1].has_kind_narrow
        && no_overlap(d.pos[1].kind_mask))
        return false;
    if (d.pos[1].has_punct_narrow
        && ((d.pos[1].punct_mask[0] & ctx.block_punct_mask[0])
          | (d.pos[1].punct_mask[1] & ctx.block_punct_mask[1])) == 0)
        return false;

    const std::size_t r_lookfwd = d.lookforward;
    const bool r_bounded = d.bounded;

    // Fast path: nothing to scan for this rule on this pass. Catches
    // the dominant case where a rule fully scanned in a previous pass
    // and no firing has marked it dirty since.
    {
        const std::size_t N = node.children.size();
        const std::size_t lin_lo = r_bounded ? ctx.scan_pos[ri] : 0;
        if (lin_lo >= N && ctx.dirty_windows[ri].empty()) return false;
    }

    // Build the list of intervals to scan this pass:
    //   * The linear-scan tail [scan_pos[ri], N), if any.
    //   * Each dirty window narrowed to its slice BELOW scan_pos[ri]
    //     (the rest is covered by the linear tail).
    // Sort + merge so each child position is visited at most once.
    ctx.intervals_to_scan.clear();
    {
        const std::size_t N = node.children.size();
        const std::size_t lin_lo = r_bounded ? ctx.scan_pos[ri] : 0;
        if (lin_lo < N) ctx.intervals_to_scan.push_back({lin_lo, N});
        auto local_windows = std::move(ctx.dirty_windows[ri]);
        for (const auto& w : local_windows) {
            std::size_t wlo = w.first;
            std::size_t whi = std::min(static_cast<std::size_t>(w.second), N);
            if (wlo >= ctx.scan_pos[ri]) continue;
            whi = std::min(whi, ctx.scan_pos[ri]);
            if (wlo < whi) ctx.intervals_to_scan.push_back({wlo, whi});
        }
        // Hand the emptied buffer back: nothing above pushed to
        // `dirty_windows[ri]` since the move, so it is empty either
        // way, and the next window marked for `ri` reuses this
        // capacity instead of allocating afresh.
        local_windows.clear();
        ctx.dirty_windows[ri].swap(local_windows);
        std::sort(ctx.intervals_to_scan.begin(), ctx.intervals_to_scan.end());
        std::size_t w_idx = 0;
        for (std::size_t k = 0; k < ctx.intervals_to_scan.size(); ++k) {
            if (w_idx > 0
                && ctx.intervals_to_scan[k].first <= ctx.intervals_to_scan[w_idx - 1].second) {
                ctx.intervals_to_scan[w_idx - 1].second =
                    std::max(ctx.intervals_to_scan[w_idx - 1].second,
                             ctx.intervals_to_scan[k].second);
            } else {
                ctx.intervals_to_scan[w_idx++] = ctx.intervals_to_scan[k];
            }
        }
        ctx.intervals_to_scan.resize(w_idx);
    }

    std::size_t interval_idx = 0;
    std::size_t i = ctx.intervals_to_scan.empty() ? 0
        : ctx.intervals_to_scan[0].first;
    std::size_t scan_end = ctx.intervals_to_scan.empty() ? 0
        : ctx.intervals_to_scan[0].second;
    bool need_restart_zero = false;

    const std::uint8_t* accept_row = d.pos[0].kind_accept.data();
    const std::uint8_t* second_row = d.pos[1].kind_accept.data();
    const bool has_second = d.pos[1].has_kind_narrow;
    const std::uint8_t* second_pid_row = d.pos[1].punct_accept.data();
    const bool has_second_pid = d.pos[1].has_punct_narrow;
    const std::uint8_t* first_pid_row = d.pos[0].punct_accept.data();
    const bool has_first_pid = d.pos[0].has_punct_narrow;
    const std::uint8_t* first_kw_row = d.first_kw_accept.data();
    const bool has_first_kw = d.has_first_kw_narrow;
    const std::uint8_t* third_row = d.pos[2].kind_accept.data();
    const bool has_third = d.pos[2].has_kind_narrow;
    const std::uint8_t anchor_off = d.anchor_offset;
    const std::uint8_t anchor_k1 = d.anchor_kind1;
    const std::uint8_t anchor_k2 = d.anchor_kind2;
    const std::uint8_t anchor_sub_kind = d.anchor_sub_kind;
    const std::uint8_t anchor_sub_id1 = d.anchor_sub_id1;
    const std::uint8_t anchor_sub_id2 = d.anchor_sub_id2;
    const bool use_pos_jump = ctx.use_pos_index && anchor_k1 != 0xFF;
    const std::vector<std::uint32_t>* pos_a = nullptr;
    const std::vector<std::uint32_t>* pos_b = nullptr;
    std::size_t cur_a = 0, cur_b = 0;
    if (use_pos_jump) {
        // Sub-anchor path: jump via positions_of_punct(id) /
        // positions_of_kw(id) — typically 10-1000× fewer candidates
        // than positions_of(TokenPunct/TokenKw). Lazily build the
        // sub-index on first use; it's maintained by ChildList from
        // there on.
        if (anchor_sub_kind ==
                static_cast<std::uint8_t>(NodeKind::TokenPunct)) {
            if (!node.children.has_positions_punct_index()) {
                node.children.build_positions_punct_index();
            }
            pos_a = &node.children.positions_of_punct(anchor_sub_id1);
            if (anchor_sub_id2 != 0xFF) {
                pos_b = &node.children.positions_of_punct(anchor_sub_id2);
            }
        } else if (anchor_sub_kind ==
                       static_cast<std::uint8_t>(NodeKind::TokenKw)) {
            if (!node.children.has_positions_kw_index()) {
                node.children.build_positions_kw_index();
            }
            pos_a = &node.children.positions_of_kw(anchor_sub_id1);
            if (anchor_sub_id2 != 0xFF) {
                pos_b = &node.children.positions_of_kw(anchor_sub_id2);
            }
        } else {
            pos_a = &node.children.positions_of(anchor_k1);
            if (anchor_k2 != 0xFF) {
                pos_b = &node.children.positions_of(anchor_k2);
            }
        }
    }

    const std::uint8_t* kinds = node.children.kinds_data();

    // Block-mask incremental maintenance for punct/kw — bm_inc on
    // insert, bm_dec on consume. The kind_mask is maintained by
    // ChildList itself, so we don't touch it here.
    auto bm_inc = [&](const Node& n) {
        if (n.kind == NodeKind::TokenPunct) {
            const auto pid = static_cast<std::size_t>(n.punct_id);
            if (pid < 128 && ++ctx.punct_count[pid] == 1)
                ctx.block_punct_mask[pid >= 64 ? 1 : 0] |= (1ULL << (pid & 63));
        }
        if (n.kind == NodeKind::TokenKw) {
            const auto kid = static_cast<std::size_t>(n.keyword_id);
            if (kid < 128 && ++ctx.kw_count[kid] == 1)
                ctx.block_kw_mask[kid >= 64 ? 1 : 0] |= (1ULL << (kid & 63));
        }
    };
    auto bm_dec = [&](const Node& n) {
        if (n.kind == NodeKind::TokenPunct) {
            const auto pid = static_cast<std::size_t>(n.punct_id);
            if (pid < 128 && ctx.punct_count[pid] > 0 && --ctx.punct_count[pid] == 0)
                ctx.block_punct_mask[pid >= 64 ? 1 : 0] &= ~(1ULL << (pid & 63));
        }
        if (n.kind == NodeKind::TokenKw) {
            const auto kid = static_cast<std::size_t>(n.keyword_id);
            if (kid < 128 && ctx.kw_count[kid] > 0 && --ctx.kw_count[kid] == 0)
                ctx.block_kw_mask[kid >= 64 ? 1 : 0] &= ~(1ULL << (kid & 63));
        }
    };

    for (; interval_idx < ctx.intervals_to_scan.size() && !need_restart_zero;
         ++interval_idx) {
        i = ctx.intervals_to_scan[interval_idx].first;
        scan_end = ctx.intervals_to_scan[interval_idx].second;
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
            // Most children of a wide block are nothing the rule starts
            // with: pass over them by their kind bytes alone.
            if (!use_pos_jump && !accept_row[kinds[i]]) {
                const std::size_t from = i;
                do ++i; while (i < scan_end && !accept_row[kinds[i]]);
                inner_iters += i - from;
                per_rule_iters[ri] += i - from;
                continue;
            }
            ++inner_iters;
            ++per_rule_iters[ri];
            // Fast-path: jump from one positions_[K] entry to the next
            // instead of skip-walking every child. With 2-kind anchor,
            // merge two cursors picking the smaller.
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
            if (has_first_pid && ch->kind == NodeKind::TokenPunct) {
                const auto pid = static_cast<std::size_t>(ch->punct_id);
                if (pid < 128 && !first_pid_row[pid]) {
                    ++i;
                    continue;
                }
            }
            if (has_first_kw && ch->kind == NodeKind::TokenKw) {
                const auto kid = static_cast<std::size_t>(ch->keyword_id);
                if (kid < 128 && !first_kw_row[kid]) {
                    ++i;
                    continue;
                }
            }
            if (has_second) {
                // Tombstone-aware kind-dispatch: look up the ALIVE 2nd
                // sibling (skipping tombstones) before checking the
                // rule's accept set.
                const std::size_t a1 = rules::index_alive_offset(node, i, 1);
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
                if (ch1 && k1 < kind_count_
                    && has_second_pid
                    && ch1->kind == NodeKind::TokenPunct) {
                    const auto pid = static_cast<std::size_t>(ch1->punct_id);
                    if (pid < 128 && !second_pid_row[pid]) {
                        ++i;
                        continue;
                    }
                }
            }
            if (has_third) {
                const std::size_t a2 = rules::index_alive_offset(node, i, 2);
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
                if (ch2 && k2 < kind_count_
                    && d.pos[2].has_punct_narrow
                    && ch2->kind == NodeKind::TokenPunct) {
                    const auto pid = static_cast<std::size_t>(ch2->punct_id);
                    if (pid < 128 && !d.pos[2].punct_accept[pid]) {
                        ++i;
                        continue;
                    }
                }
            }
            if (rules::continues_raw_template_id(node, i)
                || (ctx.lists_first && !ctx.raw_lists.empty() && i > ctx.raw_lists.front().close && behind_raw_list(ctx.raw_lists, i))) {
                ++i;
                continue;
            }
            ++apply_calls;
            ++per_rule_apply_calls[ri];
            RuleResult res = r->apply(node, i);
            if (!res.replacement) {
                ++i;
                continue;
            }
#ifndef NDEBUG
            // Narrowing-consistency check: when a rule fires, its own
            // declared dispatch filters must have accepted the start
            // position. A drift between `apply()` and the `accepts_*`
            // overrides is a silent bug otherwise — the wholesale-mask
            // short-circuit would skip blocks where the rule actually
            // can match.
            {
                const std::size_t kk = kinds[i];
                assert(kk < kind_count_ && "fire at dead slot");
                assert(r->accepts_first_kind(static_cast<NodeKind>(kk))
                       && "fire at position whose first-kind isn't accepted");
                const Node* fch = node.children[i].get();
                if (fch && fch->kind == NodeKind::TokenKw) {
                    assert(r->accepts_first_keyword_id(fch->keyword_id)
                           && "fire on TokenKw whose kw_id isn't accepted");
                }
                if (fch && fch->kind == NodeKind::TokenPunct) {
                    assert(r->accepts_first_punct_id(fch->punct_id)
                           && "fire on TokenPunct whose punct_id isn't accepted");
                }
                if (ctx.parent_kind_in_range) {
                    assert(r->accepts_parent_kind(node.kind)
                           && "fire under parent kind that isn't accepted");
                }
            }
#endif
            // Decrement punct/kw counts for consumed children
            // (kind mask is maintained by ChildList itself).
            for (std::size_t cj = 0; cj < res.consumed; ++cj) {
                if (node.children[i + cj])
                    bm_dec(*node.children[i + cj]);
            }
            // Shared commit path (rule.h) — the skeleton pass installs
            // its matches through the same routine, so the two can't
            // drift (#320). `res.trailing` is moved-from once this
            // returns; every check below asks `had_trailing` instead.
            const std::size_t size_before = node.children.size();
            const bool had_trailing = commit_rule_result(node, i, res);
            kinds = node.children.kinds_data();
            if (node.children[i]) bm_inc(*node.children[i]);
            if (had_trailing && i + 1 < node.children.size()
                && node.children[i + 1]) {
                bm_inc(*node.children[i + 1]);
            }
            ++total_applications;
            ++per_rule_firings[ri];
            if (fire_trace_) log_firing(node, i, ri, res.consumed, had_trailing);
            ctx.name_first = !ctx.raw_lists.empty() && note_read_lists(ctx, i, i + res.consumed, size_before);
            ctx.any_progress = true;
            ctx.fired_here = true;
            // Fold the freshly-installed subtree(s) so their inner
            // structure is folded before any higher-level rule looks
            // at them. Only needed for "raw container" rules (block /
            // paren-group / bracket-group) whose product wraps still-
            // unfolded tokens. For every other rule the replacement's
            // children were already folded at the parent level before
            // being moved in.
            if (r->produces_raw_container()) {
                if (node.children[i]) step(*node.children[i]);
                if (had_trailing && i + 1 < node.children.size()
                    && node.children[i + 1]) {
                    step(*node.children[i + 1]);
                }
            }
            // Determine the firing's product kinds for propagate +
            // restart-skip decisions.
            std::size_t new_kind_idx = kind_count_;
            std::size_t trail_kind_idx = kind_count_;
            if (node.children[i]) {
                new_kind_idx = static_cast<std::size_t>(node.children[i]->kind);
            }
            if (had_trailing && i + 1 < node.children.size()
                && node.children[i + 1]) {
                trail_kind_idx = static_cast<std::size_t>(node.children[i + 1]->kind);
            }
            const std::uint32_t fc = static_cast<std::uint32_t>(res.consumed);
            // Unified pull-back: every cross-rule propagation goes
            // through dirty_windows. Linear tail [scan_pos[rj], N) of
            // each caring rule rj handles whatever sits at or above
            // scan_pos[rj] naturally; we only need a narrow re-scan
            // window for [floor, min(scan_pos[rj], i+fc)).
            //
            // Rules peek with alive-aware offsets, so a firing at raw
            // `i` can affect a start position at raw `p` where the
            // alive distance from `p` to `i` is at most F — the raw
            // distance may be larger when tombstones sit in between.
            // walk_back_alive accounts for that.
            auto propagate = [&](std::size_t kind_idx) {
                if (kind_idx >= kind_count_) return;
                const std::size_t start = caring_offsets_[kind_idx * 2];
                const std::size_t end = caring_offsets_[kind_idx * 2 + 1];
                for (std::size_t p = start; p < end; p += 2) {
                    const std::size_t rj = caring_pairs_[p];
                    if (rj == ri) continue;
                    const std::size_t f = caring_pairs_[p + 1];
                    const std::size_t floor = rules::walk_back_alive(node, i, f);
                    const std::size_t hi = std::min(
                        static_cast<std::size_t>(ctx.scan_pos[rj]),
                        static_cast<std::size_t>(i + fc));
                    if (floor < hi) {
                        ctx.dirty_windows[rj].push_back({
                            static_cast<std::uint32_t>(floor),
                            static_cast<std::uint32_t>(hi)});
                    }
                }
            };
            propagate(new_kind_idx);
            if (trail_kind_idx != new_kind_idx) propagate(trail_kind_idx);
            if (r_bounded) {
                // If the replacement kind can re-match THIS rule's
                // first-kind set (i.e. left-associative behaviour —
                // binary-op chains `a+b+c`, member-access `a.b.c`,
                // …), keep the cursor near `i` so we can re-fire.
                // Otherwise the firing is "monotone": advance past it
                // to avoid re-scanning consumed positions.
                //
                // The pull-back is `lookforward` ALIVE siblings, never
                // raw `i - lookforward` (#2048 mechanism 19): a rule
                // peeks with alive offsets, so the earliest start that
                // can see position `i` sits F alive steps back — the
                // same `walk_back_alive` the cross-rule `propagate`
                // above uses. A raw rewind lands short whenever an
                // earlier firing left tombstones in between: after
                // `a.b.c` folded (four tombstones) and `x + 1` folded,
                // `a.b.c > x + 1 && y` restarted PAST `a.b.c`, so `&&`
                // folded before `>` — `a.b.c > ((x + 1) && y)`, whose
                // right side no longer short-circuits.
                const bool re_match = (new_kind_idx < kind_count_
                                       && d.pos[0].kind_accept[new_kind_idx]);
                // #2487 / #2662 — a prefix rule's product is its OWN
                // operand: `* * * f` folds `* f` first, and the `*` in
                // front can only fire NOW, with the new UnaryOp in its
                // second slot. The cursor has already passed that `*`,
                // and `propagate` above re-opens windows for every
                // caring rule but this one, so the chain folded one
                // operator per pass, and lower-priority rules took the
                // half-folded neighbours apart in between (`b =
                // (***f)` as a statement before the call, `y;` after
                // the `:` of `t ? !!x : y`). Re-open the one alive slot
                // in front of the firing for this rule; two of them when
                // the product can stand in the third slot. `cast-unary-
                // ambig` folds `(I) + b` in `(a) - (I) + b > 3` first, and
                // the group `(a)` that it is the operand of comes next;
                // left to the next pass, the `>` took `(I) + b` alone.
                if (!re_match && i > 0 && new_kind_idx < kind_count_) {
                    const std::size_t reach = d.pos[2].kind_accept[new_kind_idx] ? 2
                        : d.pos[1].kind_accept[new_kind_idx] ? 1 : 0;
                    const std::size_t before = rules::walk_back_alive(node, i, reach);
                    if (before < i) {
                        ctx.dirty_windows[ri].push_back({
                            static_cast<std::uint32_t>(before),
                            static_cast<std::uint32_t>(i)});
                    }
                }
                // In MINI-SCAN we're processing a dirty window that
                // sits BELOW scan_pos[ri] — don't yank scan_pos
                // backward (that would replay the [i+1, N) tail);
                // push a fresh dirty window instead.
                if (ctx.scan_pos[ri] > i) {
                    if (re_match) {
                        const std::size_t floor =
                            rules::walk_back_alive(node, i, r_lookfwd);
                        ctx.dirty_windows[ri].push_back({
                            static_cast<std::uint32_t>(floor),
                            static_cast<std::uint32_t>(i + fc)});
                    }
                } else {
                    if (re_match) {
                        ctx.scan_pos[ri] =
                            rules::walk_back_alive(node, i, r_lookfwd);
                    } else {
                        ctx.scan_pos[ri] = i + 1;
                    }
                }
            }
            // Restart-skipping: if the firing's product kinds can't
            // match ANY higher-priority rule, stay in this rule and
            // continue inner-while at the pulled-back position. Saves
            // the per-firing pass-through of higher-priority rules.
            std::size_t restart_to = ctx.name_first ? 0 : rules_.size();
            if (node.children[i]) {
                const auto k = static_cast<std::size_t>(node.children[i]->kind);
                if (k < kind_count_) {
                    restart_to = std::min(restart_to,
                        min_higher_prio_for_kind_[ri * kind_count_ + k]);
                }
            }
            if (had_trailing && i + 1 < node.children.size()
                && node.children[i + 1]) {
                const auto k = static_cast<std::size_t>(node.children[i + 1]->kind);
                if (k < kind_count_) {
                    restart_to = std::min(restart_to,
                        min_higher_prio_for_kind_[ri * kind_count_ + k]);
                }
            }
            if (restart_to >= ri) {
                const std::size_t old_i = i;
                if (r_bounded) {
                    // Alive steps, as above (#2048 mechanism 19).
                    i = rules::walk_back_alive(node, i, r_lookfwd);
                } else {
                    i = 0;
                }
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
            // #3094 — the restart abandons this scan, and the windows
            // it was working through were MOVED out of
            // `dirty_windows[ri]` above. The linear tail is safe
            // (`scan_pos[ri]` keeps it), but what a dirty window still
            // owed us below `scan_pos[ri]` — the rest of this interval
            // and every later one — was silently dropped. A monotone
            // firing inside a window (`multi-decl` splitting off
            // `int a = c ? x : y,` and re-emitting `int` right after
            // its VarDecl) then never saw its own trailing product
            // again, and a later rule (`binary-op`'s `b = 1`) took the
            // rest of the declaration apart. Hand the remainder back.
            if (r_bounded) {
                const std::size_t lin = ctx.scan_pos[ri];
                auto keep = [&](std::size_t lo, std::size_t hi) {
                    hi = std::min(hi, lin);
                    if (lo < hi) {
                        ctx.dirty_windows[ri].push_back({
                            static_cast<std::uint32_t>(lo),
                            static_cast<std::uint32_t>(hi)});
                    }
                };
                keep(i + 1, scan_end);
                for (std::size_t k = interval_idx + 1;
                     k < ctx.intervals_to_scan.size(); ++k) {
                    keep(ctx.intervals_to_scan[k].first,
                         ctx.intervals_to_scan[k].second);
                }
            }
            need_restart_zero = true;
            break;
        }
    }
    if (need_restart_zero) return true;
    if (r_bounded) {
        // Scan reached scan_end on every interval without a
        // restart-zero break — advance the cursor to N so the next
        // outer pass starts in "dirty-windows only" mode for this rule.
        ctx.scan_pos[ri] = node.children.size();
    }
    return false;
}

bool TreeRewriter::step(Node& node) {
    // #298 — depth guard. Stop descending rather than overflow the
    // stack; `parse_tokens_spike` turns the sticky flag into a fatal.
    if (depth_ >= kMaxParseDepth) {
        if (!depth_exceeded_) depth_loc_ = node.start_loc;
        depth_exceeded_ = true;
        return false;
    }
    ++depth_;
    // Restores the depth on every exit path out of the body below.
    struct DepthPop {
        std::size_t& d;
        ~DepthPop() { --d; }
    } depth_pop{depth_};
    // A childless node: no leaf sweep, no rule can find a start
    // position (every block-mask test fails on an empty mask), nothing
    // to compact — exactly one level pass that changes nothing. Count
    // it as the general path would and mark the node clean.
    if (node.children.empty()) {
        ++outer_passes;
        node.parse_clean = true;
        node.parse_clean_epoch = epoch_;
        return false;
    }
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
        if (!c) continue;
        // Clean-subtree skip: if this child's previous step()
        // converged with no firings anywhere in its subtree AND
        // nothing has mutated it since (parse_clean still true),
        // skip the recursive descent. Each run() outer pass would
        // otherwise re-walk every Node from scratch — typical input
        // converges in 1-2 passes locally but takes 5-6 outer
        // passes globally due to inter-level effects, so most clean
        // subtrees get walked redundantly 4-5 times.
        // Lazy invalidation: a clean mark set by a previous
        // TreeRewriter instance (different epoch) can't be trusted —
        // that rewriter's rule set may have failed to match in
        // subtrees ours could match. Clear so the descent proceeds.
        if (c->parse_clean && c->parse_clean_epoch != epoch_) {
            c->parse_clean = false;
        }
        if (c->parse_clean) continue;
        if (step(*c)) changed = true;
    }
    // Phase 1: leaf-conversion sweep. For rules tagged
    // `is_leaf_conversion()` (TokenIntLit → IntegerLit, TokenId →
    // NameRef, …), firing at position i only refines `children[i]`
    // without changing the shape of the surrounding tree — so we can
    // fire on every match in a single linear pass with no restarts.
    // This collapses the dominant cost of 100K-entry initializer lists
    // from O(N²) to O(N).
    for (const std::size_t lri : leaf_rules_) {
        const RulePtr& r = rules_[lri];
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
    // Level-local priority-first fixpoint. Within ONE call to
    // step(node), rules iterate priority-first; when a rule fires we
    // restart the rule scan from the top (priority-first within this
    // level is preserved). The OUTER fixpoint in run() now only
    // re-runs step(root) when CROSS-level effects propagate.
    bool fired_here = false;
    // Per-rule scan cursor: forward-only. Pull-back is handled by
    // dirty_windows entirely.
    // Per-rule narrow re-scan windows pushed by cross-rule propagation
    // and the rule's own re-match self-update. Both live in this
    // depth's reused scratch frame, reset to the state a fresh
    // allocation would have.
    if (step_scratch_.size() <= depth_) step_scratch_.resize(depth_ + 1);
    if (!step_scratch_[depth_]) {
        step_scratch_[depth_] = std::make_unique<StepScratch>();
        step_scratch_[depth_]->scan_pos.assign(rules_.size(), 0);
        step_scratch_[depth_]->dirty_windows.resize(rules_.size());
        step_scratch_[depth_]->intervals_to_scan.reserve(kIntervalsScratchReserve);
    } else {
        std::fill(step_scratch_[depth_]->scan_pos.begin(),
                  step_scratch_[depth_]->scan_pos.end(), 0);
        for (auto& w : step_scratch_[depth_]->dirty_windows) w.clear();
    }
    StepScratch& scratch = *step_scratch_[depth_];
    std::vector<std::size_t>& scan_pos = scratch.scan_pos;
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>>&
        dirty_windows = scratch.dirty_windows;
    // Block-level kind_mask comes straight from the ChildList — it's
    // maintained as an invariant on every mutation, so we no longer
    // need to recompute it per step() call. Punct/kw masks are kept
    // here and updated incrementally via bm_inc/bm_dec inside the
    // per-rule scan.
    std::array<std::uint64_t, 2> block_punct_mask{0, 0};
    std::array<std::uint32_t, 128> punct_count{};
    std::array<std::uint64_t, 2> block_kw_mask{0, 0};
    std::array<std::uint32_t, 128> kw_count{};
    for (const auto& c : node.children) {
        if (!c) continue;
        if (c->kind == NodeKind::TokenPunct) {
            const auto pid = static_cast<std::size_t>(c->punct_id);
            if (pid < 128 && ++punct_count[pid] == 1)
                block_punct_mask[pid >= 64 ? 1 : 0] |= (1ULL << (pid & 63));
        }
        if (c->kind == NodeKind::TokenKw) {
            const auto kid = static_cast<std::size_t>(c->keyword_id);
            if (kid < 128 && ++kw_count[kid] == 1)
                block_kw_mask[kid >= 64 ? 1 : 0] |= (1ULL << (kid & 63));
        }
    }
    // Build positions_[K] index for this step so narrow-first-kind
    // rules can jump directly to candidate positions instead of skip-
    // walking every child. Pays off once the block has > ~64 children.
    const bool use_pos_index = node.children.size() > kPositionsIndexMinChildren;
    if (use_pos_index) node.children.build_positions_index();
    const auto parent_kind_idx = static_cast<std::size_t>(node.kind);
    const bool parent_kind_in_range = parent_kind_idx < kind_count_;
    // Hoisted scratch — saves a vector allocation per (outer_pass ×
    // active_rule).
    std::vector<std::pair<std::size_t, std::size_t>>& intervals_to_scan =
        scratch.intervals_to_scan;

    bool any_progress = true;
    std::size_t local_passes = 0;
    BlockScanCtx ctx{
        node, scan_pos, dirty_windows,
        block_punct_mask, punct_count, block_kw_mask, kw_count,
        intervals_to_scan, use_pos_index, parent_kind_idx, parent_kind_in_range,
        any_progress, fired_here, scratch.raw_lists, /*lists_first=*/true};
    if (punct_count[static_cast<std::size_t>(PunctuatorId::Greater)] != 0
        || punct_count[static_cast<std::size_t>(PunctuatorId::RightShift)] != 0) find_raw_lists(node, scratch.raw_lists);
    else scratch.raw_lists.clear();
    // Two-phase fixpoint. Phase 1: priority-first sweep until no rule
    // fires. Phase 2: if tombstones remain, compact AND re-run the
    // fixpoint ONCE. Many rules (param-list, multi-decl, …) walk
    // siblings via raw `peek(p, i+k)` and reject partial matches when
    // tombstones from earlier-priority rule firings (reference-type,
    // pointer-type, …) sit between alive slots. Historically those
    // rules got a clean retry on the NEXT outer run() pass — paren-
    // group/block/bracket-group firings forced extra run() passes,
    // each ending in compact. Pre-folding those rules removed the
    // outer compaction cycle; doing exactly ONE compact-and-retry
    // here inside step() preserves the rule contracts. The retry is
    // bounded — one shot regardless of pathology — and only fires
    // when tombstones actually accumulated.
    // Only the rules this parent kind admits: every other rule's
    // `scan_rule_in_block` returns false before touching `ctx`.
    const std::vector<std::size_t>& active = fixpoint_rules_by_parent_[
        parent_kind_in_range ? parent_kind_idx : kind_count_];
    auto run_fixpoint = [&]() {
        while (any_progress) {
            any_progress = false;
            ++outer_passes;
            ++local_passes;
            for (std::size_t k = 0; k < active.size(); ++k) {
                if (scan_rule_in_block(ctx, active[k])) {
                    if (std::exchange(ctx.name_first, false) && qualified_name_rule_ < rules_.size()) scan_rule_in_block(ctx, qualified_name_rule_);
                    k = static_cast<std::size_t>(-1);  // ++k → 0
                }
            }
        }
    };
    run_fixpoint();
    // A list that only what stands behind it lets the rules read, or none.
    if (!ctx.raw_lists.empty()) {
        ctx.lists_first = false;
        std::fill(scan_pos.begin(), scan_pos.end(), 0);
        for (auto& w : dirty_windows) w.clear();
        any_progress = true;
        run_fixpoint();
    }
    if (node.children.tombstones() > 0) {
        node.children.compact();
        ctx.raw_lists.clear();
        std::fill(scan_pos.begin(), scan_pos.end(), 0);
        for (auto& w : dirty_windows) w.clear();
        any_progress = true;
        run_fixpoint();
    }
    node.children.compact();
    // Clean-subtree mark: if neither a descendant firing (`changed`)
    // nor a level-local firing (`fired_here`) happened, this subtree
    // converged. Future run() passes can skip recursing into it.
    // Invalidation: any rule firing that touches this node at its
    // parent's level clears the flag — see the firing block in
    // scan_rule_in_block, which clears `parse_clean` on the new
    // replacement and on any inserted trailing nodes.
    node.parse_clean = !(changed || fired_here);
    node.parse_clean_epoch = epoch_;
    const std::size_t step_iters = inner_iters - inner_iters_at_entry;
    const std::size_t step_passes = outer_passes - outer_passes_at_entry;
    const std::size_t step_apps = total_applications - apps_at_entry;
    if (step_iters > 1000000 && step_trace_) {
        std::fprintf(step_trace_,
                     "[step] size=%zu kind=%u iters=%zu passes=%zu local_passes=%zu apps=%zu\n",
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
    pass_count = 0;
    total_applications = 0;
    passes_exhausted_ = false;
    while (pass_count < max_passes_) {
        ++pass_count;
        if (!step(root)) return;
        // Over-deep tree (#298): further passes would only re-walk the
        // part we already refused to descend into. Stop now — the
        // caller reports the fatal.
        if (depth_exceeded_) return;
    }
    // We burned every pass and the last one was still rewriting the
    // tree: the rule set oscillates or is non-monotone on this input
    // (#316). Convergence is what the whole phase promises, so say so
    // — `parse_tokens_spike` turns this into a fatal. Silently
    // returning the stump is what used to send an under-folded tree
    // (raw TokenId / ParenGroup where a FuncDecl belongs) through
    // every downstream phase.
    passes_exhausted_ = true;
}
