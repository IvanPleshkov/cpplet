#include "parser/parser.h"

#include "parser/driver.h"
#include "parser/pipeline.h"
#include "parser/rule.h"
#include "parser/rule_helpers.h"
#include "parser/skeleton.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace {

// Pre-fold pass: walk the raw token stream once, build the nested
// `ParenGroup` / `BracketGroup` / `Block` / `ClassBody` containers in
// one O(N) sweep. Without this, the rule-engine fires
// `paren-group` / `bracket-group` / `block` rules during the
// fixpoint, which costs ~79% of all inner_iters in the parser
// dispatcher (dominated by per-position visits looking for `(`).
//
// Class-head detection (block → ClassBody) mirrors the original
// `block` rule's leftward walk. At pre-fold time the leftward
// context is purely raw tokens (no folded AttributeList /
// QualifiedName / TemplateId yet) — so the walkback only needs the
// raw-token cases (TokenKw class/struct/union, TokenId, raw
// `:` / `::` / `,` / `<>` / `...`). Folded variants are unreachable
// at this phase.
struct PrefoldFrame {
    std::vector<NodePtr> children;
    NodePtr opener;                          // null for root frame
    NodeKind close_kind = NodeKind::Block;   // intended group kind
    PunctuatorId expected_close = PunctuatorId::Invalid;
};

// Walk leftward through `siblings` (already-accumulated children of
// the current frame) looking for a class-head context: a
// `class`/`struct`/`union` keyword reachable through transparent
// tokens (the class name, base-spec puncts, raw template-arg span).
// `enum` overrides class — `enum class Foo { … }` is an enum body,
// not a class body.
bool detect_class_head_raw(const std::vector<NodePtr>& siblings,
                           KeywordId& out_class_kw) {
    out_class_kw = KeywordId::Invalid;
    bool found_class = false;
    KeywordId class_kw = KeywordId::Invalid;
    std::size_t walked = 0;
    constexpr std::size_t kMaxLookback = 32;
    for (std::size_t scan = siblings.size(); scan > 0 && walked < kMaxLookback;) {
        --scan;
        const Node* x = siblings[scan].get();
        if (!x) continue;
        ++walked;
        if (x->kind == NodeKind::TokenKw) {
            if (x->keyword_id == KeywordId::Enum) {
                return false;  // enum body — not a class body
            }
            if (x->keyword_id == KeywordId::Class
                || x->keyword_id == KeywordId::Struct
                || x->keyword_id == KeywordId::Union) {
                found_class = true;
                class_kw = x->keyword_id;
                continue;
            }
            if (x->keyword_id == KeywordId::Public
                || x->keyword_id == KeywordId::Private
                || x->keyword_id == KeywordId::Protected
                || x->keyword_id == KeywordId::Virtual
                || x->keyword_id == KeywordId::Alignas) {
                continue;
            }
            break;
        }
        if (x->kind == NodeKind::TokenId
            || x->kind == NodeKind::ParenGroup
            || x->kind == NodeKind::BracketGroup) {
            // Names/identifiers + already-folded `alignas(N)` / `[[attr]]`
            // shapes from prior iterations of this very pre-fold (when
            // nested classes have prior siblings that already got
            // pre-folded). Transparent for class-head walkback.
            continue;
        }
        if (x->kind == NodeKind::TokenPunct) {
            const PunctuatorId pid = x->punct_id;
            if (pid == PunctuatorId::Colon
                || pid == PunctuatorId::ScopeResolution
                || pid == PunctuatorId::Comma
                || pid == PunctuatorId::Ellipsis) {
                continue;
            }
            // Skip back over a matched `<…>` template-arg span.
            if (pid == PunctuatorId::Greater
                || pid == PunctuatorId::RightShift) {
                int depth = (pid == PunctuatorId::RightShift) ? 2 : 1;
                std::size_t back = scan;
                while (back > 0 && depth > 0) {
                    --back;
                    const Node* y = siblings[back].get();
                    if (!y || y->kind != NodeKind::TokenPunct) continue;
                    const PunctuatorId yp = y->punct_id;
                    if (yp == PunctuatorId::Greater) ++depth;
                    else if (yp == PunctuatorId::RightShift) depth += 2;
                    else if (yp == PunctuatorId::Less) --depth;
                }
                if (depth == 0) { scan = back; continue; }
            }
        }
        break;
    }
    if (found_class) out_class_kw = class_kw;
    return found_class;
}

// Close the top frame and merge into the parent frame as a group node.
void close_frame(std::vector<PrefoldFrame>& stack, const Node& closer) {
    PrefoldFrame top = std::move(stack.back());
    stack.pop_back();
    NodeKind kind = top.close_kind;
    KeywordId class_kw = KeywordId::Invalid;
    if (kind == NodeKind::Block) {
        if (detect_class_head_raw(stack.back().children, class_kw)) {
            kind = NodeKind::ClassBody;
        }
    }
    auto group = rules::fresh(kind, *top.opener, closer);
    if (kind == NodeKind::ClassBody) group->keyword_id = class_kw;
    for (auto& c : top.children) group->children.push_back(std::move(c));
    stack.back().children.push_back(std::move(group));
}

void prefold_groups(Node& root) {
    std::vector<PrefoldFrame> stack;
    stack.emplace_back();  // root frame, opener = null
    auto& original = root.children;
    const std::size_t n_input = original.size();
    for (std::size_t i = 0; i < n_input; ++i) {
        NodePtr cur = std::move(original[i]);
        Node* nd = cur.get();
        if (nd && nd->kind == NodeKind::TokenPunct) {
            const PunctuatorId pid = nd->punct_id;
            if (pid == PunctuatorId::LeftParen) {
                PrefoldFrame f;
                f.opener = std::move(cur);
                f.close_kind = NodeKind::ParenGroup;
                f.expected_close = PunctuatorId::RightParen;
                stack.push_back(std::move(f));
                continue;
            }
            if (pid == PunctuatorId::LeftBracket) {
                PrefoldFrame f;
                f.opener = std::move(cur);
                f.close_kind = NodeKind::BracketGroup;
                f.expected_close = PunctuatorId::RightBracket;
                stack.push_back(std::move(f));
                continue;
            }
            if (pid == PunctuatorId::LeftBrace) {
                PrefoldFrame f;
                f.opener = std::move(cur);
                f.close_kind = NodeKind::Block;
                f.expected_close = PunctuatorId::RightBrace;
                stack.push_back(std::move(f));
                continue;
            }
            if (stack.size() > 1 && pid == stack.back().expected_close) {
                close_frame(stack, *nd);
                continue;
            }
        }
        stack.back().children.push_back(std::move(cur));
    }
    // Unmatched openers: if any frames remain beyond the root, fold
    // them in best-effort order. Each open frame becomes a flat
    // sequence (opener + its accumulated children) in the parent.
    while (stack.size() > 1) {
        PrefoldFrame top = std::move(stack.back());
        stack.pop_back();
        stack.back().children.push_back(std::move(top.opener));
        for (auto& c : top.children) stack.back().children.push_back(std::move(c));
    }
    // Reset root.children, then move the root frame's collected
    // children in. ChildList has an `operator=(vector<NodePtr>&&)`
    // that recomputes shadow state from scratch.
    root.children.clear();
    root.children = std::move(stack.front().children);
}

// ============================================================================
// Phase implementations
// ============================================================================
//
// Each phase wraps one of the three things `parse_tokens_spike` did
// inline before: pre-fold, the optional skeleton walk, and the
// rule-engine fixpoint. They live in this anonymous namespace because
// `parse_tokens_spike` is their only consumer right now; if a second
// caller appears (e.g. a test harness wanting to inspect intermediate
// AST state), they can be promoted to pipeline.cpp.

class PreFoldPhase : public Phase {
public:
    std::string_view name() const override { return "pre-fold"; }
    void run(Node& root) override { prefold_groups(root); }
};

// Wraps `run_skeleton_pass` from skeleton.h. The skeleton is itself
// gated by `CPPLET_HYBRID_SKEL=1` internally; this phase always runs
// the function and the function no-ops when the env var is unset.
// Keeping the env-var check inside the skeleton (not here) means
// pipelines built elsewhere don't have to know about the gate.
class SkeletonPhase : public Phase {
public:
    std::string_view name() const override { return "skeleton"; }
    void run(Node& root) override { run_skeleton_pass(root); }
};

// Owns a `TreeRewriter` over its rule set and runs it to fixpoint.
// Exposed via `rewriter()` so the caller can fish out per-pass
// counters for diagnostics (parse-stats env reporting). The
// long-term direction is to move stats into the phase itself, but
// for the initial refactor we keep stats at the call site.
class RuleFixpointPhase : public Phase {
public:
    explicit RuleFixpointPhase(std::vector<RulePtr> rules,
                                std::string_view phase_name = "rule-fixpoint")
        : rewriter_(std::move(rules)), name_(phase_name) {}

    std::string_view name() const override { return name_; }
    void run(Node& root) override { rewriter_.run(root); }

    TreeRewriter& rewriter() { return rewriter_; }
    void set_step_trace(std::FILE* f) { rewriter_.set_step_trace(f); }

private:
    TreeRewriter rewriter_;
    std::string_view name_;
};

}  // namespace

NodePtr parse_tokens_spike(const std::vector<Token>& tokens,
                            ParserOptions opts) {
    auto root = std::make_unique<Node>();
    root->kind = NodeKind::Root;
    if (!tokens.empty()) {
        root->start_loc = tokens.front().location;
        root->end_loc = tokens.back().location;
    }
    for (const Token& tok : tokens) {
        if (tok.kind == TokenKind::EndOfFile) continue;
        root->children.push_back(wrap_token_as_node(tok));
    }

    // Build the pipeline.
    //
    // Pure-rules path (--pure-rules):
    //   pre-fold → main-fixpoint(spike_rules)
    // The historical two-step shape. Acts as the consistency gate
    // against hybrid output.
    //
    // Hybrid path (CPPLET_HYBRID_SKEL=1):
    //   pre-fold → leaf-conversion → skeleton → main-fixpoint
    // The leaf phase runs the 8 `is_leaf_conversion()` rules to
    // fixpoint so the skeleton sees canonical NameRef / literal
    // leaves instead of raw tokens. Composed types (PointerType,
    // QualifiedName, TemplateId, …) are NOT pre-composed — they
    // have circular soft dependencies on expression-folding rules
    // and can't be lifted into a standalone phase reliably (see
    // plan/parser/hybrid-parser.md).
    //
    // The main rule-fixpoint still includes all rules, including
    // the leaf rules — they'll be no-ops after the leaf phase has
    // run, costing only the dispatcher's accept-first kind filter
    // pass. Keeping them in spike_rules() preserves identical
    // pure-rules behaviour.
    //
    // The borrow-only raw pointer to the rule-fixpoint phase lets
    // the post-run stats block reach its TreeRewriter. Pipeline
    // owns the unique_ptr lifetime.
    Pipeline pipeline;
    pipeline.add(std::make_unique<PreFoldPhase>());
    bool hybrid_on = false;
    if (!opts.force_pure_rules) {
        if (const char* s = std::getenv("CPPLET_HYBRID_SKEL");
            s && s[0] == '1') {
            hybrid_on = true;
        }
    }
    if (hybrid_on) {
        // Path 2 Phase E: skeleton handles leaves + type composers
        // + all extracted decl shapes. Pipeline:
        //   PreFold -> Skeleton -> MainFixpoint(reduced rules)
        // The reduced rule set excludes everything skeleton already
        // covered — that's the real win: main fixpoint per-position
        // cost drops because fewer rules participate in the
        // dispatcher's kind-mask check / inner-while loop.
        pipeline.add(std::make_unique<SkeletonPhase>());
    }
    auto rfp = std::make_unique<RuleFixpointPhase>(
        hybrid_on ? spike_rules_hybrid_post() : spike_rules(),
        "main-fixpoint");
    rfp->set_step_trace(opts.step_trace);
    RuleFixpointPhase* rfp_ptr = rfp.get();
    pipeline.add(std::move(rfp));
    pipeline.run(*root);

    TreeRewriter& rewriter = rfp_ptr->rewriter();
    if (const char* s = std::getenv("CPPLET_PARSER_STATS"); s && s[0] == '1') {
        std::fprintf(stderr,
                     "[parser-stats] passes=%zu apps=%zu apply_calls=%zu "
                     "kind_skips=%zu inner_iters=%zu outer_passes=%zu\n",
                     rewriter.pass_count, rewriter.total_applications,
                     rewriter.apply_calls, rewriter.kind_skips,
                     rewriter.inner_iters, rewriter.outer_passes);
        if (s[1] == '2' || (s[0] == '2')) {
            // Use the SAME rule set the rewriter actually ran with —
            // hybrid path uses a reduced set, so spike_rules() here
            // would map per-rule counters to wrong rule names.
            const auto rules = hybrid_on
                ? spike_rules_hybrid_post()
                : spike_rules();
            const std::size_t total_apply = rewriter.apply_calls;
            const std::size_t total_iters = rewriter.inner_iters;
            auto dump = [&](const char* title,
                            std::vector<std::pair<std::size_t, std::size_t>> idx) {
                std::sort(idx.rbegin(), idx.rend());
                std::fprintf(stderr, "%s\n", title);
                std::fprintf(stderr,
                  "  %-32s %12s %12s %12s %7s %7s\n",
                  "rule", "iters", "apply", "fire", "fail%", "apply%");
                for (std::size_t n = 0; n < idx.size() && n < 20; ++n) {
                    if (idx[n].first == 0) break;
                    const auto ri = idx[n].second;
                    const auto it = rewriter.per_rule_iters[ri];
                    const auto ap = rewriter.per_rule_apply_calls[ri];
                    const auto fr = rewriter.per_rule_firings[ri];
                    const double fail_pct =
                        ap ? 100.0 * double(ap - fr) / double(ap) : 0.0;
                    const double apply_pct =
                        total_apply ? 100.0 * double(ap) / double(total_apply)
                                    : 0.0;
                    std::fprintf(stderr,
                                 "  %-32.*s %12zu %12zu %12zu %6.1f%% %6.1f%%\n",
                                 (int)rules[ri]->name().size(),
                                 rules[ri]->name().data(),
                                 it, ap, fr, fail_pct, apply_pct);
                }
            };
            // Build three sorted views over the same per-rule arrays.
            std::vector<std::pair<std::size_t, std::size_t>> by_iters;
            std::vector<std::pair<std::size_t, std::size_t>> by_fail;
            std::vector<std::pair<std::size_t, std::size_t>> by_apply;
            for (std::size_t i = 0; i < rewriter.per_rule_iters.size(); ++i) {
                by_iters.emplace_back(rewriter.per_rule_iters[i], i);
                const auto ap = rewriter.per_rule_apply_calls[i];
                const auto fr = rewriter.per_rule_firings[i];
                by_fail.emplace_back(ap > fr ? ap - fr : 0, i);
                by_apply.emplace_back(ap, i);
            }
            dump("[per-rule top by FAILED apply_calls — memoizable waste]",
                 by_fail);
            dump("[per-rule top by total apply_calls]", by_apply);
            dump("[per-rule top by inner_iters]", by_iters);
            std::fprintf(stderr,
                         "[totals] apply=%zu iters=%zu fire=%zu\n",
                         total_apply, total_iters,
                         rewriter.total_applications);
        }
    }
    return root;
}
