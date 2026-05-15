#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[ … ]` → `BracketGroup`. Mirrors `paren-group` for square brackets:
// nested bracketed regions are tracked by depth, then collapsed into
// a single `BracketGroup` whose children are the (still-raw) inner
// tokens. Subscript-expr is the only current consumer; future array
// declarators and lambda-captures would join later.
class BracketGroupRule : public Rule {
public:
    std::string_view name() const override { return "bracket-group"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::LeftBracket; }
    bool produces_raw_container() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lb = peek(p, i);
        if (!is_punct(lb, PunctuatorId::LeftBracket)) return {};
        int depth = 1;
        std::size_t j = i + 1;
        while (j < p.children.size()) {
            const Node* x = p.children[j].get();
            if (is_punct(x, PunctuatorId::LeftBracket)) ++depth;
            else if (is_punct(x, PunctuatorId::RightBracket)) {
                if (--depth == 0) break;
            }
            ++j;
        }
        if (j >= p.children.size()) return {};
        const Node* rb = p.children[j].get();
        auto rep = fresh(NodeKind::BracketGroup, *lb, *rb);
        for (std::size_t k = i + 1; k < j; ++k) {
            rep->children.push_back(std::move(p.children[k]));
        }
        return {j - i + 1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_bracket_group_rule() { return std::make_unique<BracketGroupRule>(); }
