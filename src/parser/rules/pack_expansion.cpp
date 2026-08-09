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

        // Left-context guard: an unfolded `::` immediately before the
        // pattern means the pattern is only the TAIL of a qualified
        // name — `Trait<A>::type...` arrives as
        // `[TemplateId, ::, NameRef type, ...]`. Grabbing just `type`
        // strands the `::` and the whole template-arg list never
        // folds. Stand down so `qualified-name` can close first; the
        // rule then re-fires on the resulting QualifiedName pattern.
        // Only defers when a nested-name-specifier head is actually
        // present, so a global-scope-qualified pack (`::x...`, no
        // left operand for the fold) still expands here. The head is
        // matched negatively — at the time this rule can fire the
        // specifier is often still raw tokens (`decay_ < A > :: type`,
        // the template-id not yet folded), so anything that isn't a
        // slot-opening punctuator counts as a head.
        const Node* sep = peek(p, i, -1);
        if (is_punct(sep, PunctuatorId::ScopeResolution)) {
            const Node* head = peek(p, i, -2);
            const bool global_scope_qualifier =
                !head
                || is_punct(head, PunctuatorId::LeftParen)
                || is_punct(head, PunctuatorId::LeftBracket)
                || is_punct(head, PunctuatorId::LeftBrace)
                || is_punct(head, PunctuatorId::Comma)
                || is_punct(head, PunctuatorId::Less)
                || is_punct(head, PunctuatorId::Semicolon)
                || is_punct(head, PunctuatorId::Assign);
            if (!global_scope_qualifier) return {};
        }

        // Left-context guard #2: a PARENTHESISED pattern whose left
        // neighbour is an expression is the ARGUMENT LIST of a call,
        // not a pattern — `f(g(ts)...)`, `f(obj.m(ts)...)`. `paren-expr`
        // lifts a single-argument `( ts )` into a ParenExpr long before
        // `func-call` (registered much later) can close `g(ts)`, so
        // without this guard the rule claims the argument list and
        // strands the callee: `[NameRef g, PackExpansion(ParenExpr ts)]`
        // — silently one element too many in an init-list, Placeholder
        // in an argument slot. Stand down so `func-call` folds first;
        // the rule then re-fires on the resulting CallExpr pattern.
        // Only single-argument calls need this: `g()...` / `g(a, b)...`
        // leave a ParenGroup, which is not an Expr pattern at all.
        if (pattern->kind == NodeKind::ParenExpr) {
            const Node* head = peek(p, i, -1);
            if (head && is_expr_kind(head->kind)) return {};
        }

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
