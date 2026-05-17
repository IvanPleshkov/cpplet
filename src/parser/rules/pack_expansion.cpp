#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Pattern, Ellipsis]` → `PackExpansion(Pattern)`. The pattern is
// any Expr or Type node — at parse time we don't yet know which
// names inside reference parameter packs; that's a semantic concern
// for the substitution pass.
//
// Right-context guard: only fires when the slot after `...` is a
// declarator terminator (`,`, `)`, `>`, `;`) or end-of-children.
// This keeps the rule from grabbing the trailing variadic `...` in
// `f(int, ...)` (where `,` precedes the ellipsis, leaving no Pattern
// to its left).
//
// Contexts where pack expansion appears:
//   - Function-call args:           `f(args..., x)`, `f(args...)`.
//   - Template-arg lists:           `Tuple<Ts...>`, `vector<T*...>`.
//   - Base-class lists / mem-init:  `class X : public Bases<T>... { … };`.
//   - Param lists for nested templates (rare; not handled here).
class PackExpansionRule : public Rule {
public:
    std::string_view name() const override { return "pack-expansion"; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Ellipsis; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* pattern = peek(p, i);
        const Node* ell = peek(p, i, 1);
        if (!pattern || !ell) return {};
        if (!is_punct(ell, PunctuatorId::Ellipsis)) return {};
        if (!is_expr_kind(pattern->kind) && !is_type_kind(pattern->kind)) return {};

        const Node* next = peek(p, i, 2);
        if (next) {
            if (next->kind != NodeKind::TokenPunct) return {};
            switch (next->punct_id) {
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                case PunctuatorId::Greater:
                // `>>` closes two nested template-ids at once
                // (`Outer<Inner<T...>>`); the outer template-id
                // splits it back into two `>`s. Without this, the
                // pack rule wouldn't fire when the closing context
                // is `>>` rather than `>`.
                case PunctuatorId::RightShift:
                case PunctuatorId::Semicolon:
                    break;
                default:
                    return {};
            }
        }

        auto rep = fresh(NodeKind::PackExpansion, *pattern, *ell);
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_pack_expansion_rule() {
    return std::make_unique<PackExpansionRule>();
}
