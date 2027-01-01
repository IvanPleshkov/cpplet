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
    bool gnu_only_;
public:
    explicit AttributeListRule(bool gnu_only) : gnu_only_(gnu_only) {}
    std::string_view name() const override { return "attribute-list"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::BracketGroup || is_type_kind(k);
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* head = peek(p, i);
        if (!head) return {};
        // Preserve postfix declaration attributes by feeding the same
        // DeclModifierList path as leading attributes. No declaration
        // is consumed until its type/name silhouette is unambiguous.
        const Node* name = peek(p, i, 1);
        if (is_type_kind(head->kind) && name && name->kind == NodeKind::NameRef) {
            long attr_off = 2;
            const Node* suffix = peek(p, i, attr_off);
            const bool has_suffix = suffix
                && (suffix->kind == NodeKind::ParenGroup
                    || suffix->kind == NodeKind::ParenExpr
                    || suffix->kind == NodeKind::BracketGroup);
            if (has_suffix) ++attr_off;
            const Node* attr = peek(p, i, attr_off);
            if (attr && attr->kind == NodeKind::AttributeList) {
                const auto attr_idx = index_alive_offset(p, i, attr_off);
                const auto name_idx = index_alive_offset(p, i, 1);
                const auto suffix_idx = index_alive_offset(p, i, 2);
                auto rep = std::move(p.children[attr_idx]);
                rep->is_pack = true;
                auto type = std::move(p.children[i]);
                std::vector<NodePtr> tail;
                tail.push_back(std::move(p.children[name_idx]));
                if (has_suffix)
                    tail.push_back(std::move(p.children[suffix_idx]));
                return {attr_idx + 1 - i, std::move(rep), std::move(type), std::move(tail)};
            }
        }
        // GNU's double-parenthesized spelling is normalized before
        // elaborated-type-spec or func-call can consume its identifier.
        if (head->kind == NodeKind::NameRef
            && (head->text == "__attribute__" || head->text == "__attribute")) {
            const Node* group = peek(p, i, 1);
            if (!group || group->kind != NodeKind::ParenGroup
                || group->children.size() != 1 || !group->children[0]
                || group->children[0]->kind != NodeKind::ParenGroup) return {};
            const auto group_idx = index_alive_offset(p, i, 1);
            auto rep = fresh(NodeKind::AttributeList, *head, *group);
            // The syntax marker (ast.h `AttributeList`): bare names
            // in it are GNU's attributes.
            rep->text = head->text;
            for (auto& c : p.children[group_idx]->children[0]->children)
                rep->children.push_back(std::move(c));
            return {group_idx + 1 - i, std::move(rep)};
        }
        const Node* outer = peek(p, i);
        if (gnu_only_) return {};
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

RulePtr make_attribute_list_rule(bool gnu_only) {
    return std::make_unique<AttributeListRule>(gnu_only);
}
