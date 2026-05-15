#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[default, :]` inside a Block → DefaultLabel.
class DefaultLabelRule : public Rule {
public:
    std::string_view name() const override { return "default-label"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Default; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* colon = peek_alive_offset(p, i, 1);
        if (!is_kw(k, KeywordId::Default)) return {};
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        auto rep = fresh(NodeKind::DefaultLabel, *k, *colon);
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_default_label_rule() { return std::make_unique<DefaultLabelRule>(); }
