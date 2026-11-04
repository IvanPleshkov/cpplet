#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[template, for, ParenGroup{header}, body]` → TemplateForStmt
// (P1306 expansion statement). The header is always shaped like
// the range-based-for variant — `Type Name : Expr` — because
// `template for` only iterates over a range. Layout mirrors
// `RangeForStmt`'s: (Type, NameRef, range-Expr, body). A later
// fold-time pass unrolls the body once per range element with
// the loop var substituted.
//
// We bind the rule to a Block-parent context so it doesn't try
// to fire mid-declarator or inside the std prelude's
// `template <...>` declarations — those don't have a following
// `for` keyword anyway, but the parent-kind hint keeps the rule
// scan tight.
class TemplateForStmtRule : public Rule {
public:
    std::string_view name() const override { return "template-for-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Template; }
    // `template for (decl : range) Block` — at most ~5 alive slots
    // beyond the leading `template`. Cap at 8 for headroom.
    std::size_t lookforward() const override { return 8; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* tkw = peek(p, i);
        if (!is_kw(tkw, KeywordId::Template)) return {};
        // Need `for` token next.
        std::size_t for_idx = index_alive_offset(p, i, 1);
        if (for_idx == static_cast<std::size_t>(-1)) return {};
        const Node* fkw = p.children[for_idx].get();
        if (!is_kw(fkw, KeywordId::For)) return {};
        // Then a ParenGroup.
        std::size_t pg_idx = index_alive_offset(p, for_idx, 1);
        if (pg_idx == static_cast<std::size_t>(-1)) return {};
        Node* pg_node = p.children[pg_idx].get();
        if (!pg_node || pg_node->kind != NodeKind::ParenGroup) return {};
        // Body — accept any statement; skip [[attributes]].
        std::size_t body_idx = index_alive_offset(p, pg_idx, 1);
        while (body_idx != static_cast<std::size_t>(-1)
               && p.children[body_idx]->kind == NodeKind::AttributeList) {
            body_idx = index_alive_offset(p, body_idx, 1);
        }
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        const Node* body = p.children[body_idx].get();
        if (!is_substatement(body)) return {};
        const std::size_t consume = body_idx + 1 - i;

        // Header must be range-based-for shaped:
        // [Type, NameRef, :, Range].
        // Range accepts Expr OR a Block — `{1, 2, 3}` after the `:`
        // hasn't been re-classified as an InitList by the
        // init-list rule (which doesn't fire after `:`), so we
        // do it here: re-shape the Block into an InitList by
        // dropping the comma TokenPuncts between elements.
        auto& hc = pg_node->children;
        if (hc.size() != 4
            || !is_type_kind(hc[0]->kind)
            || hc[1]->kind != NodeKind::NameRef
            || !is_punct(hc[2].get(), PunctuatorId::Colon)) {
            return {};
        }
        NodePtr range_node;
        if (is_expr_kind(hc[3]->kind)) {
            range_node = std::move(hc[3]);
        } else if (hc[3]->kind == NodeKind::Block) {
            // Re-classify brace-list-after-`:` as an InitList.
            auto il = fresh(NodeKind::InitList, *hc[3], *hc[3]);
            for (auto& c : hc[3]->children) {
                if (!c) continue;
                if (is_punct(c.get(), PunctuatorId::Comma)) continue;
                il->children.push_back(std::move(c));
            }
            range_node = std::move(il);
        } else {
            return {};
        }

        auto rep = fresh(NodeKind::TemplateForStmt, *tkw, *body);
        rep->children.push_back(std::move(hc[0]));
        rep->children.push_back(std::move(hc[1]));
        rep->children.push_back(std::move(range_node));
        rep->children.push_back(take_substatement(std::move(p.children[body_idx])));
        return {consume, std::move(rep)};
    }
};

}  // namespace

RulePtr make_template_for_stmt_rule() {
    return std::make_unique<TemplateForStmtRule>();
}
