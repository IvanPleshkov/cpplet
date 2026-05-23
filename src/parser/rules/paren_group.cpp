#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `( … )` → `ParenGroup`. The contents are moved across as-is — other
// rules (param-list, arg-list, paren-expr, cast-*) specialise it later.
// Note: most ParenGroups are actually formed by the prefold pass in
// `parser.cpp::close_frame`, not via this rule. This rule covers the
// residual cases where the driver synthesizes a new `(` after that
// pass (e.g. via rule-engine restructuring). CB-104's
// function-declarator-vs-expression disambiguation lives in
// `close_frame` where the parent's left context is visible.
class ParenGroupRule : public Rule {
public:
    std::string_view name() const override { return "paren-group"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::LeftParen; }
    bool produces_raw_container() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lp = peek(p, i);
        if (!is_punct(lp, PunctuatorId::LeftParen)) return {};
        int depth = 1;
        std::size_t j = i + 1;
        while (j < p.children.size()) {
            const Node* x = p.children[j].get();
            if (is_punct(x, PunctuatorId::LeftParen)) ++depth;
            else if (is_punct(x, PunctuatorId::RightParen)) {
                if (--depth == 0) break;
            }
            ++j;
        }
        if (j >= p.children.size()) return {};
        const Node* rp = p.children[j].get();
        auto rep = fresh(NodeKind::ParenGroup, *lp, *rp);
        for (std::size_t k = i + 1; k < j; ++k) {
            rep->children.push_back(std::move(p.children[k]));
        }
        return {j - i + 1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_paren_group_rule() { return std::make_unique<ParenGroupRule>(); }
