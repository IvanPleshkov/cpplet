#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class IntLiteralRule : public Rule {
public:
    std::string_view name() const override { return "intlit->literal"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenIntLit) return {};
        auto rep = fresh(NodeKind::IntegerLit, *c, *c);
        rep->int_value = c->int_value;
        rep->ud_suffix = c->ud_suffix;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_int_literal_rule() { return std::make_unique<IntLiteralRule>(); }
