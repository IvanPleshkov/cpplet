#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class CharLiteralRule : public Rule {
public:
    std::string_view name() const override { return "char->literal"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenCharLit) return {};
        auto rep = fresh(NodeKind::CharLit, *c, *c);
        rep->text = c->text;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_char_literal_rule() { return std::make_unique<CharLiteralRule>(); }
