#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, *, Name, term]` → consume `[Type, *]` into a `PointerType`,
// leaving the Name (and trailing terminator) for `var-decl` /
// `param-list` to pick up. Two context checks keep this from firing
// where it shouldn't:
//
//   - Right: the token following Name must be a declarator terminator
//     (`;`, `=`, `,`, `)`).
//   - Left: nothing to the left, OR the left sibling is not an Expr
//     and not a binary punctuator. This blocks the rule from grabbing
//     the `b * c` inside `a + b * c;` and mis-parsing it as a pointer
//     declaration.
class PointerTypeRule : public Rule {
public:
    std::string_view name() const override { return "pointer-type"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* star = peek(p, i + 1);
        const Node* name = peek(p, i + 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!is_punct(star, PunctuatorId::Star)) return {};
        if (!name || name->kind != NodeKind::NameRef) return {};

        const Node* term = peek(p, i + 3);
        bool right_ok = false;
        if (term && term->kind == NodeKind::TokenPunct) {
            switch (term->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                // `::` after the name means we're in a qualified
                // declarator: `int* Class::method(...)` and friends.
                // The pointer-type fold leaves the bare NameRef
                // behind for qualified-name to combine into a
                // QualifiedName.
                case PunctuatorId::ScopeResolution:
                    right_ok = true;
                    break;
                default:
                    break;
            }
        } else if (term && term->kind == NodeKind::ParenGroup) {
            // `int* f(…)` — pointer return type of a function
            // declarator. Pointer-type folds the return type so the
            // later func-decl / func-def rule sees `[PointerType,
            // Name, ParenGroup, …]`.
            right_ok = true;
        } else if (!term && p.kind == NodeKind::ParenGroup) {
            // Inside a ParenGroup with no following terminator we
            // could be at the end of a single-param declarator (e.g.
            // `(int *p)`, `(const int *p)`) OR inside a parenthesised
            // expression `(a * b)`. The unambiguous shapes all have a
            // non-NameRef Type — when the Type is a bare NameRef the
            // construct is ambiguous (user-typed pointer param vs.
            // multiplication) and we defer to the binary-op
            // interpretation.
            if (t->kind != NodeKind::NameRef) right_ok = true;
        }
        if (!right_ok) return {};

        if (i > 0) {
            const Node* prev = peek(p, i - 1);
            if (prev) {
                if (is_expr_kind(prev->kind)) return {};
                if (prev->kind == NodeKind::TokenPunct
                    && op_precedence(prev->punct_id) > 0) return {};
            }
        }

        auto rep = fresh(NodeKind::PointerType, *t, *star);
        rep->children.push_back(std::move(p.children[i]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_pointer_type_rule() { return std::make_unique<PointerTypeRule>(); }
