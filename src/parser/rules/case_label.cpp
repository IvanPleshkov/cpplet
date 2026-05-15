#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[case, Expr, :]` inside a Block → CaseLabel(Expr). The Block here
// is the switch body (we don't separately mark switch bodies — case
// rules are conservative and only fire when the shape matches).
class CaseLabelRule : public Rule {
public:
    std::string_view name() const override { return "case-label"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Case; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* e = peek_alive_offset(p, i, 1);
        const Node* colon = peek_alive_offset(p, i, 2);
        if (!is_kw(k, KeywordId::Case)) return {};
        if (!e || !is_expr_kind(e->kind)) return {};
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        auto rep = fresh(NodeKind::CaseLabel, *k, *colon);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_case_label_rule() { return std::make_unique<CaseLabelRule>(); }
