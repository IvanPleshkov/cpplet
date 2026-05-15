#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `TokenStringLit` → `StringLit`. Pure leaf rule. The decoded content
// is already carried in `text` by `wrap_token_as_node`.
class StringLiteralRule : public Rule {
public:
    std::string_view name() const override { return "string->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenStringLit; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenStringLit) return {};
        auto rep = fresh(NodeKind::StringLit, *c, *c);
        rep->text = c->text;
        rep->ud_suffix = c->ud_suffix;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_string_literal_rule() { return std::make_unique<StringLiteralRule>(); }
