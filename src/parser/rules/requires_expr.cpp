#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[requires, (params)?, { ... }]` → `RequiresExpr`. The parameter
// list and body are stored as raw children; their internal shape is
// not interpreted today. The opaque payload is fine because semantics
// hasn't grown a requires evaluator yet — the parser just needs to
// shepherd the construct out of the way so the surrounding concept
// declaration (or trailing-requires clause) can fold cleanly.
class RequiresExprRule : public Rule {
public:
    std::string_view name() const override { return "requires-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Requires; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Requires)) return {};

        std::size_t cur = i + 1;
        const Node* maybe_pg = peek(p, cur);
        bool has_params = false;
        if (maybe_pg && maybe_pg->kind == NodeKind::ParenGroup) {
            has_params = true;
            ++cur;
        }
        const Node* body = peek(p, cur);
        if (!body || body->kind != NodeKind::Block) return {};

        auto rep = fresh(NodeKind::RequiresExpr, *k, *body);
        if (has_params) {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        }
        rep->children.push_back(std::move(p.children[cur]));
        return {cur + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_requires_expr_rule() {
    return std::make_unique<RequiresExprRule>();
}
