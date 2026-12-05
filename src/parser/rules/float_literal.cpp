#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class FloatLiteralRule : public Rule {
public:
    std::string_view name() const override { return "float->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenFloatLit; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenFloatLit) return {};
        auto rep = fresh(NodeKind::FloatLit, *c, *c);
        rep->float_value = c->float_value;
        rep->set_float_spelling(c->float_spelling());   // #2300 T5
        rep->keyword_id = c->keyword_id;
        rep->type_modifiers = c->type_modifiers;
        rep->ud_suffix = c->ud_suffix;
        rep->text = c->text; // #2214: numeric UDL source spelling
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_float_literal_rule() { return std::make_unique<FloatLiteralRule>(); }
