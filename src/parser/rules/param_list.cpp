#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// `Type Name [= Expr] [, Type Name [= Expr]]*` inside a ParenGroup →
// `ParamList` of `ParamDecl`s. Fires only when the ParenGroup's first
// child is a type-shaped node. The optional `= Expr` is the default
// argument; semantics handles missing-default-after-defaulted rules.
class ParamListRule : public Rule {
public:
    std::string_view name() const override { return "param-list"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::ParenGroup) return {};
        if (i != 0) return {};
        const Node* first = peek(p, 0);
        if (!first) return {};
        // Bare `(...)` — a no-named-param variadic function. Produce
        // a ParamList containing only a VariadicEllipsis marker.
        if (is_punct(first, PunctuatorId::Ellipsis)
            && p.children.size() == 1) {
            auto list = fresh(NodeKind::ParamList, *first, *first);
            list->children.push_back(fresh(NodeKind::VariadicEllipsis,
                                            *first, *first));
            return {1, std::move(list)};
        }
        if (!is_type_kind(first->kind)) return {};

        struct ParamSlot { std::size_t type, name, init; };
        constexpr std::size_t kNoInit = static_cast<std::size_t>(-1);
        std::vector<ParamSlot> slots;
        std::size_t j = 0;
        while (j + 1 < p.children.size()) {
            const Node* t = peek(p, j);
            const Node* n = peek(p, j + 1);
            if (!t || !is_type_kind(t->kind)) break;
            if (!n || n->kind != NodeKind::NameRef) break;
            ParamSlot slot{j, j + 1, kNoInit};
            j += 2;
            if (j < p.children.size()
                && is_punct(peek(p, j), PunctuatorId::Assign)) {
                const Node* e = peek(p, j + 1);
                if (!e || !is_expr_kind(e->kind)) break;
                slot.init = j + 1;
                j += 2;
            }
            slots.push_back(slot);
            if (j >= p.children.size()) break;
            if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
            ++j;
        }
        if (slots.empty()) return {};
        // Optional trailing variadic `, ...` — after the last named
        // param's comma, the next sibling is the Ellipsis punct.
        bool variadic = false;
        if (j < p.children.size()
            && is_punct(peek(p, j), PunctuatorId::Ellipsis)) {
            variadic = true;
            ++j;
        }
        const std::size_t consume = j;
        if (consume != p.children.size()) return {};

        auto list = fresh(NodeKind::ParamList,
                          *p.children.front(),
                          *p.children[consume - 1]);
        for (const ParamSlot& s : slots) {
            const Node& start_n = *p.children[s.type];
            const Node& end_n = *p.children[s.init == kNoInit ? s.name : s.init];
            auto pd = fresh(NodeKind::ParamDecl, start_n, end_n);
            pd->children.push_back(std::move(p.children[s.type]));
            pd->children.push_back(std::move(p.children[s.name]));
            if (s.init != kNoInit) {
                pd->children.push_back(std::move(p.children[s.init]));
            }
            list->children.push_back(std::move(pd));
        }
        if (variadic) {
            const Node& v = *p.children[consume - 1];
            list->children.push_back(fresh(NodeKind::VariadicEllipsis, v, v));
        }
        return {consume, std::move(list)};
    }
};

}  // namespace

RulePtr make_param_list_rule() { return std::make_unique<ParamListRule>(); }
