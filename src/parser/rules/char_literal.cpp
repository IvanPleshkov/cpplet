#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class CharLiteralRule : public Rule {
public:
    std::string_view name() const override { return "char->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenCharLit; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenCharLit) return {};
        auto rep = fresh(NodeKind::CharLit, *c, *c);
        rep->text = c->text;
        rep->ud_suffix = c->ud_suffix;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_char_literal_rule() { return std::make_unique<CharLiteralRule>(); }
