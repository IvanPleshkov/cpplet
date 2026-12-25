#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Does the token in front of the pattern at `i` take it as an operand?
bool waits_for_operand(const Node& p, std::size_t i, const Node& pattern) {
    const Node* sep = peek(p, i, -1);
    if (is_kw(sep, KeywordId::Sizeof) || is_kw(sep, KeywordId::Noexcept)
        || is_kw(sep, KeywordId::Typeid) || is_kw(sep, KeywordId::Alignof)
        || is_kw(sep, KeywordId::CoAwait) || is_kw(sep, KeywordId::Delete)) return true;
    if (!sep || sep->kind != NodeKind::TokenPunct) return false;
    switch (sep->punct_id) {
        case PunctuatorId::Tilde: case PunctuatorId::LogicalNot:
        case PunctuatorId::PlusPlus: case PunctuatorId::MinusMinus:
        case PunctuatorId::Dot: case PunctuatorId::Arrow:   // `{x.k...}`
            return true;
        case PunctuatorId::Less:
            // `X<v...>` opens a list; `f(n < v...)` ends without a `>`.
            return !opens_list(sep)
                && (!peek(p, i, 2) || is_punct(peek(p, i, 2), PunctuatorId::RightParen)
                    || is_punct(peek(p, i, 2), PunctuatorId::Semicolon));
        case PunctuatorId::Greater:
        case PunctuatorId::RightShift:
            // `f<N>(v)...` is a call, `n > v...` a comparison.
            return !closes_list(sep) || pattern.kind == NodeKind::ParenExpr;
        case PunctuatorId::Colon:
            // `c ? 1 : v...`; no operator in `struct D : Bases...`.
            for (long k = -2;; --k) {
                const Node* before = peek(p, i, k);
                if (!before || is_punct(before, PunctuatorId::Comma)
                    || is_punct(before, PunctuatorId::Semicolon)) return false;
                if (is_punct(before, PunctuatorId::Question)) return true;
            }
        default:
            return op_precedence(sep->punct_id) > 0;
    }
}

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
                || is_punct(head, PunctuatorId::LessOperator)
                || is_punct(head, PunctuatorId::Semicolon)
                || is_punct(head, PunctuatorId::Assign);
            if (!global_scope_qualifier) return {};
        }

        // `f(new (int)(a)...)` — the parenthesised type-id and the
        // initializer folded as a cast or a call; `new-expr` takes them,
        // and the new-expression is the pattern (#2814).
        if (is_kw(sep, KeywordId::New)) return {};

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
            // #2746 — the same theft by a FUNCTIONAL CAST to a builtin
            // or decltype type: in `cnt(int(a)...)` the pattern is the
            // whole `int(a)` ([temp.variadic]/5), but `int` is a type,
            // not an expression, so the guard above let the rule claim
            // `(a)` and strand `int` — `builtin-functional-cast`
            // (registered later) never saw the pair again and the
            // statement reached the lowerer as loose tokens. Stand down
            // so the cast folds first; the rule then re-fires on the
            // resulting CallExpr. Composed argument lists are excluded
            // exactly as builtin-functional-cast excludes them: there
            // adjacent children are separate arguments.
            if (head
                && (head->kind == NodeKind::BuiltinType
                    || head->kind == NodeKind::DecltypeExpr)
                && p.kind != NodeKind::TemplateArgList
                && p.kind != NodeKind::ArgList) {
                return {};
            }
        }

        // Left-context guard #3 (#2746): a pattern whose left neighbour
        // is a still-unfolded C-STYLE CAST type-id `(T)` is only the
        // OPERAND of that cast — in `cnt((int)a...)` the pattern is the
        // whole cast-expression `(int)a` ([temp.variadic]/5). Rules apply
        // RULE-major and this one outranks `cast-builtin` /
        // `cast-named-primary-ambig`, so without the guard it folded
        // `a...` first and the cast then wrapped the expansion —
        // `CastExpr(int, PackExpansion(a))`, which expands to ONE element,
        // silently. Stand down while the group still waits for its
        // operand; the rule re-fires on the CastExpr / Ambiguous the cast
        // rule builds.
        //
        // An unfolded ParenGroup immediately followed by an expression
        // has no other reading in an expression: a call's argument list
        // follows its callee, and the keyword-owned groups (`sizeof (T)`,
        // `alignof`, `alignas`, `decltype`, `if (c)`, …) are refused by
        // the same `paren_group_may_start_cast` the cast rules consult.
        // The group may still be several raw tokens (`(const int)`,
        // `(unsigned long)`) when this rule first sees it — the type
        // composes later in the pass — so its contents are not inspected
        // beyond being non-empty. A keyword-spelled builtin keeps
        // cast-builtin's unguarded reach.
        {
            const Node* group = peek(p, i, -1);
            if (group && group->kind == NodeKind::ParenGroup
                && !group->children.empty()
                && is_expr_kind(pattern->kind)) {
                const Node* before = peek(p, i, -2);
                const bool owned_by_keyword =
                    is_kw(before, KeywordId::Sizeof)
                    || is_kw(before, KeywordId::Alignof)
                    || is_kw(before, KeywordId::Alignas);
                const bool builtin_spec =
                    group->children.size() == 1 && group->children[0]
                    && group->children[0]->kind == NodeKind::BuiltinType;
                if (!owned_by_keyword
                    && (builtin_spec || paren_group_may_start_cast(
                                            p, index_alive_offset(p, i, -1)))) {
                    return {};
                }
            }
        }

        // Left-context guard #4 (#2812): an OPERATOR in front of the
        // pattern still has to take it as its operand — in `cnt(-a...)`
        // the pattern is `-a`, in `cnt(a * 2 ...)` it is `a * 2`, in
        // `{&xs...}` it is `&xs` ([temp.variadic]/5: the whole
        // initializer-clause before the ellipsis). This rule outranks
        // the operator rules, so firing here expanded the operand alone
        // and the operator then wrapped ONE element — `{-a...}` over
        // three values was `{-1}`, and a call received an unexpanded
        // pack. Stand down; the rule re-fires on the UnaryOp / BinaryOp
        // the operator builds. A lambda's capture list (`[&xs...]`,
        // a by-reference pack capture) is not an expression.
        if (is_expr_kind(pattern->kind) && p.kind != NodeKind::BracketGroup
            && waits_for_operand(p, i, *pattern)) {
            return {};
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
