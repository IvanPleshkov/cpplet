#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class NameRefRule : public Rule {
public:
    std::string_view name() const override { return "id->nameref"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenId; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenId) return {};
        auto rep = fresh(NodeKind::NameRef, *c, *c);
        rep->text = c->text;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_name_ref_rule() { return std::make_unique<NameRefRule>(); }
