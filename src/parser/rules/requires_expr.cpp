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
    // `requires [(params)]? Block` — at most 2 alive slots beyond the
    // keyword. Bound enables scan_pos tracking.
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Requires)) return {};

        std::size_t cur = i + 1;
        const Node* maybe_pg = peek(p, cur);
        bool has_params = false;
        // `ParenGroup` is the canonical shape for a requires-expr's
        // optional `(params)`. A `ParenExpr` arises when the
        // single-param contents `T& t` folded through binary-op
        // (`T & t`); accept it too — but only in unambiguous
        // requires-expression position. In a trailing-requires
        // clause on a function / lambda (`auto f(...) requires
        // EXPR { body }`), the `requires` keyword is preceded by
        // the function's parameter list (a `ParamList` / closing
        // ParenGroup); the EXPR there could also be a ParenExpr
        // and a `{ body }` would follow, but those Blocks belong
        // to the function body, not to the requires expression.
        // Defer in that case so the trailing-requires rule (which
        // pairs `requires EXPR` with the surrounding func declarator)
        // gets the first crack.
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
