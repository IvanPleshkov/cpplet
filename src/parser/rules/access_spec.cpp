#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Keyword(public|private|protected), :]` inside a ClassBody →
// AccessSpec. Disambiguating the `:` from ternary, base-spec list,
// mem-init-list, etc., relies on the parent-kind guard (ClassBody)
// and on which keyword precedes the colon — only the three access
// keywords match here.
class AccessSpecRule : public Rule {
public:
    std::string_view name() const override { return "access-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Public
            || kid == KeywordId::Private
            || kid == KeywordId::Protected;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* colon = peek(p, i, 1);
        if (!k || k->kind != NodeKind::TokenKw) return {};
        if (k->keyword_id != KeywordId::Public
            && k->keyword_id != KeywordId::Private
            && k->keyword_id != KeywordId::Protected) return {};
        if (!is_punct(colon, PunctuatorId::Colon)) return {};

        auto rep = fresh(NodeKind::AccessSpec, *k, *colon);
        rep->keyword_id = k->keyword_id;
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_access_spec_rule() { return std::make_unique<AccessSpecRule>(); }
