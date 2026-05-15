#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `BracketGroup{ BracketGroup{ contents } }` → `AttributeList{ contents }`.
// The C++ `[[…]]` attribute syntax lexes as two `[` tokens followed
// by content followed by two `]` tokens. After `bracket-group`
// pairs them by depth, the result is a nested BracketGroup whose
// sole child is the inner BracketGroup with the attribute
// contents. This shape is unambiguous in C++ — `arr[i]` and array
// declarators produce a single BracketGroup with a non-BG child.
//
// The rule absorbs the entire `[[…]]` chunk into one AttributeList
// node; per-attribute semantics (recognising `nodiscard`,
// `deprecated`, arguments, etc.) is deliberately not interpreted —
// we keep the raw children for future passes.
class AttributeListRule : public Rule {
public:
    std::string_view name() const override { return "attribute-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::BracketGroup; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* outer = peek(p, i);
        if (!outer || outer->kind != NodeKind::BracketGroup) return {};
        if (outer->children.size() != 1) return {};
        Node& inner = *outer->children[0];
        if (inner.kind != NodeKind::BracketGroup) return {};

        auto rep = fresh(NodeKind::AttributeList, *outer, *outer);
        for (auto& c : inner.children) {
            rep->children.push_back(std::move(c));
        }
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_attribute_list_rule() {
    return std::make_unique<AttributeListRule>();
}
