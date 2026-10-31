#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class IntLiteralRule : public Rule {
public:
    std::string_view name() const override { return "intlit->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenIntLit; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenIntLit) return {};
        auto rep = fresh(NodeKind::IntegerLit, *c, *c);
        rep->int_value = c->int_value;
        rep->ud_suffix = c->ud_suffix;
        rep->text = c->text; // #2214: numeric UDL source spelling
        rep->literal_magnitude_overflow = c->literal_magnitude_overflow;
        rep->type_modifiers = c->type_modifiers;
        rep->int_literal_form = c->int_literal_form;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_int_literal_rule() { return std::make_unique<IntLiteralRule>(); }
