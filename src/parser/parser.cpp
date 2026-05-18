#include "parser/parser.h"

#include "parser/driver.h"
#include "parser/rule.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

NodePtr parse_tokens_spike(const std::vector<Token>& tokens,
                            std::FILE* step_trace) {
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
    TreeRewriter rewriter(spike_rules());
    rewriter.set_step_trace(step_trace);
    rewriter.run(*root);
    if (const char* s = std::getenv("CPPLET_PARSER_STATS"); s && s[0] == '1') {
        std::fprintf(stderr,
                     "[parser-stats] passes=%zu apps=%zu apply_calls=%zu "
                     "kind_skips=%zu inner_iters=%zu outer_passes=%zu\n",
                     rewriter.pass_count, rewriter.total_applications,
                     rewriter.apply_calls, rewriter.kind_skips,
                     rewriter.inner_iters, rewriter.outer_passes);
        if (s[1] == '2' || (s[0] == '2')) {
            // Top-15 rules by inner_iters.
            std::vector<std::pair<std::size_t, std::size_t>> idx;
            for (std::size_t i = 0; i < rewriter.per_rule_iters.size(); ++i) {
                idx.emplace_back(rewriter.per_rule_iters[i], i);
            }
            std::sort(idx.rbegin(), idx.rend());
            const auto rules = spike_rules();
            std::fprintf(stderr, "[per-rule top by inner_iters]\n");
            for (std::size_t n = 0; n < idx.size() && n < 15; ++n) {
                if (idx[n].first == 0) break;
                const auto ri = idx[n].second;
                const auto ap = rewriter.per_rule_apply_calls[ri];
                const auto fr = rewriter.per_rule_firings[ri];
                std::fprintf(stderr, "  %.*s: iters=%zu apply=%zu fire=%zu\n",
                             (int)rules[ri]->name().size(),
                             rules[ri]->name().data(),
                             idx[n].first, ap, fr);
            }
        }
    }
    return root;
}
