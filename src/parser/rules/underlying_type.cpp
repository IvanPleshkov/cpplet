#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `CallExpr(NameRef "__underlying_type", ArgList{Type})` →
// `BuiltinType int`. The standard intrinsic returns an enum's
// underlying type; cpplet's parse-time fold treats every enum as
// having `int` as the underlying (the default for unscoped /
// no-explicit-base enums). Refining to honour `enum E : long {}` would
// need semantic-time resolution that this parser rule can't do —
// captured as a deferred item in plan/intrinsics.md.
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

        auto rep = fresh(NodeKind::BuiltinType, *call, *call);
        rep->keyword_id = KeywordId::Int;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_underlying_type_rule() { return std::make_unique<UnderlyingTypeRule>(); }
