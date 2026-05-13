#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `TokenKw(int|char|bool|void)` → `BuiltinType`. Pure leaf rule.
class TypeKeywordRule : public Rule {
public:
    std::string_view name() const override { return "type-kw->builtin"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenKw) return {};
        if (!is_type_kw(c->keyword_id)) return {};
        auto rep = fresh(NodeKind::BuiltinType, *c, *c);
        rep->keyword_id = c->keyword_id;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_type_keyword_rule() { return std::make_unique<TypeKeywordRule>(); }
