#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `CallExpr(NameRef "__underlying_type", ArgList{Type})` →
// `TemplateId(NameRef "__underlying_type", TemplateArgList{Type})`.
// The intrinsic answers an enum's underlying type, which the parser
// cannot know (it used to fold EVERY enum to `int`, so
// `underlying_type_t<E>` of `enum E : char` was `int`). The type-shaped
// TemplateId is reduced semantically — `semantics::underlying_type_for`
// (fold_constants.h), called by `fold_intrinsics` and by `substitute`
// once the argument names a concrete enumeration (n1).
//
// We match the *already-folded* CallExpr shape (func-call rule wins
// before us at the priority-band level), then replace it with a
// regular Type-shape so `using T = __underlying_type(E);` falls
// through the standard `using-alias` machinery.
class UnderlyingTypeRule : public Rule {
public:
    std::string_view name() const override { return "underlying-type-intrinsic"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::CallExpr; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* call = peek(p, i);
        if (!call || call->kind != NodeKind::CallExpr) return {};
        if (call->children.size() < 2) return {};
        const Node& callee = *call->children[0];
        if (callee.kind != NodeKind::NameRef
            || callee.text != "__underlying_type") return {};
        const Node& args = *call->children[1];
        if (args.kind != NodeKind::ArgList) return {};
        if (args.children.empty() || !args.children[0]) return {};
        if (!is_type_kind(args.children[0]->kind)) return {};

        auto rep = fresh(NodeKind::TemplateId, *call, *call);
        auto head = fresh(NodeKind::NameRef, callee, callee);
        head->text = callee.text;
        auto targs = fresh(NodeKind::TemplateArgList, args, args);
        targs->children.push_back(deep_copy(*args.children[0]));
        rep->children.push_back(std::move(head));
        rep->children.push_back(std::move(targs));
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_underlying_type_rule() { return std::make_unique<UnderlyingTypeRule>(); }
