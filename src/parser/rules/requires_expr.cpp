#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[requires, (params)?, { ... }]` → `RequiresExpr`.
namespace requires_expr_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    if (!is_kw(k, KeywordId::Requires)) return std::nullopt;

    std::size_t cur = i + 1;
    const Node* maybe_pg = peek(p, cur);
    bool has_params = false;
    // Discriminator vs trailing-requires-clause: when preceded by a
    // ParamList/ParenGroup, we're after a function signature and the
    // `{ body }` belongs to the function, not to this requires-expr.
    bool trailing_clause_context = false;
    if (i > 0) {
        const Node* before = peek(p, i, -1);
        if (before
            && (before->kind == NodeKind::ParamList
                 || before->kind == NodeKind::ParenGroup)) {
            trailing_clause_context = true;
        }
    }
    if (maybe_pg
        && (maybe_pg->kind == NodeKind::ParenGroup
             || (maybe_pg->kind == NodeKind::ParenExpr
                  && !trailing_clause_context))) {
        has_params = true;
        ++cur;
    }
    const Node* body = peek(p, cur);
    if (!body || body->kind != NodeKind::Block) return std::nullopt;

    auto rep = fresh(NodeKind::RequiresExpr, *k, *body);
    if (has_params) {
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
    }
    rep->children.push_back(std::move(p.children[cur]));
    return Match{std::move(rep), cur + 1 - i};
}

}  // namespace requires_expr_logic

namespace {

class RequiresExprRule : public Rule {
public:
    std::string_view name() const override { return "requires-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Requires; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = requires_expr_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_requires_expr_rule() {
    return std::make_unique<RequiresExprRule>();
}
