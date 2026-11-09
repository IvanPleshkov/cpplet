#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/angle_disambig.h"

using namespace rules;

namespace {

// `Concept auto` (a constrained placeholder, [dcl.spec.auto]) →
// `ConstrainedAutoType(Concept)`. Fires inside a ParenGroup, i.e. a
// function/lambda parameter list, or at the start of a template
// parameter (a constrained placeholder non-type parameter).
//
// This MUST run before pointer-type / reference-type / the east-const
// machinery: those all key on a type-shaped LEFT sibling, and until
// the concept name and the `auto` keyword are one node the sequence
// `C auto const& v` looks like `NameRef(C)` followed by an
// `auto`-typed declarator — reference-type then sees an Expr-kind
// `NameRef` to its left and bails, and `& v` eventually falls to
// unary-prefix, stranding the whole parameter list (#539). Folding
// first makes `ConstrainedAutoType` an ordinary type slot, so every
// existing cv/ptr/ref suffix rule applies unchanged.
class ConstrainedAutoRule : public Rule {
public:
    std::string_view name() const override { return "constrained-auto"; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup || k == NodeKind::Root
            || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody;
    }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef
            || k == NodeKind::QualifiedName
            || k == NodeKind::TemplateId;
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::BuiltinType || k == NodeKind::QualifiedType;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const bool template_param = angle::starts_template_parameter(p, i);
        if (p.kind != NodeKind::ParenGroup && !template_param) return {};
        const Node* c = peek(p, i);
        const std::size_t ai = index_alive_offset(p, i, 1);
        if (!c || ai == static_cast<std::size_t>(-1)) return {};
        Node* a = p.children[ai].get();
        if (!a) return {};
        if (c->kind != NodeKind::NameRef
            && c->kind != NodeKind::QualifiedName
            && c->kind != NodeKind::TemplateId) return {};
        // The `auto` slot is either the bare keyword or — when the
        // concept name needed another composer sweep to fold and
        // `qualified-type-const` got the east-`const` first — an
        // already cv-wrapped `QualifiedType(const, auto)`. Descend to
        // the wrapper's core; the wrappers stay put and only the
        // `auto` is replaced, which is exactly what
        // `abbreviated_templates`' `find_auto_slot` expects.
        NodePtr* auto_slot = nullptr;
        if (a->kind == NodeKind::BuiltinType) {
            if (a->keyword_id != KeywordId::Auto) return {};
        } else {
            Node* cur = a;
            while (cur->kind == NodeKind::QualifiedType
                   && !cur->children.empty() && cur->children[0]) {
                if (cur->children[0]->kind == NodeKind::BuiltinType) {
                    if (cur->children[0]->keyword_id != KeywordId::Auto) {
                        return {};
                    }
                    auto_slot = &cur->children[0];
                    break;
                }
                cur = cur->children[0].get();
            }
            if (!auto_slot) return {};
        }
        // A `::` to our left means the concept name is still an
        // unfolded qualified-name tail (`ns::C auto`) — defer until
        // `qualified-name` has folded it, or we'd drop the `ns::`
        // prefix. Same for a `<` (an in-flight template-arg list,
        // `C<int> auto`): let `template-id` fold first.
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (is_punct(prev, PunctuatorId::ScopeResolution)
                || (is_punct(prev, PunctuatorId::Less) && !template_param)) return {};
        }
        auto core = fresh(NodeKind::ConstrainedAutoType, *c, *a);
        core->children.push_back(std::move(p.children[i]));
        const std::size_t consumed = ai + 1 - i;
        if (!auto_slot) return {consumed, std::move(core)};
        *auto_slot = std::move(core);
        return {consumed, std::move(p.children[ai])};
    }
};

}  // namespace

RulePtr make_constrained_auto_rule() {
    return std::make_unique<ConstrainedAutoRule>();
}
