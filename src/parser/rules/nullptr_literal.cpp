#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class NullPtrLiteralRule : public Rule {
public:
    std::string_view name() const override { return "nullptr->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenKw) return {};
        if (c->keyword_id != KeywordId::Nullptr) return {};
        auto rep = fresh(NodeKind::NullPtrLit, *c, *c);
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_nullptr_literal_rule() { return std::make_unique<NullPtrLiteralRule>(); }
