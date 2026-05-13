#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, &, Name, term]` → `ReferenceType` wrapping Type, leaving Name
// (and trailing terminator) for `var-decl` / `param-list`. Same shape
// and left/right-context discipline as `rule_pointer_type` — `&` here
// must not be address-of in an expression, so we refuse if the
// preceding sibling is an Expr or a binary operator punctuator.
class ReferenceTypeRule : public Rule {
public:
    std::string_view name() const override { return "reference-type"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* amp = peek(p, i + 1);
        const Node* name = peek(p, i + 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!is_punct(amp, PunctuatorId::Amp)) return {};
        if (!name || name->kind != NodeKind::NameRef) return {};

        const Node* term = peek(p, i + 3);
        bool right_ok = false;
        if (term && term->kind == NodeKind::TokenPunct) {
            switch (term->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                // `::` — qualified declarator (`int& Class::method()`).
                case PunctuatorId::ScopeResolution:
                    right_ok = true;
                    break;
                default:
                    break;
            }
        } else if (term && term->kind == NodeKind::ParenGroup) {
            // `int& f(…)` — reference return type of a function
            // declarator. Mirror pointer-type's treatment.
            right_ok = true;
        } else if (!term && p.kind == NodeKind::ParenGroup) {
            // Inside a ParenGroup with no following terminator: see
            // pointer-type for the same caveat. `(int & Name)` and
            // `(const int & Name)` are reference params; `(a & b)`
            // (a is NameRef) stays ambiguous and we let the binary-op
            // rule claim it.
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

        auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
        rep->children.push_back(std::move(p.children[i]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_reference_type_rule() { return std::make_unique<ReferenceTypeRule>(); }
