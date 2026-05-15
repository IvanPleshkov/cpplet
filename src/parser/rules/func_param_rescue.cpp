#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Rescue single-param function-declaration shapes that the slice-1
// reference / pointer type rules can't disambiguate from arithmetic.
//
// Sees `[Type, Name|QualifiedName|OperatorName, ParenExpr]` at a
// declaration-friendly parent (Root / NamespaceBody / ClassBody). The
// ParenExpr's single child must be a `BinaryOp(&|*, X, Y)` where
// `X` is type-shaped and `Y` is a NameRef. That can only have come
// from `(X& Y)` / `(X* Y)` source — the "vexing parse" of a
// single-param signature where the param type is itself a user-
// typed name.
//
// Rewrites the ParenExpr into a `ParenGroup(ParamList(ParamDecl(
// Reference/PointerType(X), Y)))` so the standard func-decl /
// func-def rules can pick it up on the next pass.
class FuncParamRescueRule : public Rule {
public:
    std::string_view name() const override { return "func-param-rescue"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenExpr; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i < 2) return {};
        const Node* type = peek(p, i, -2);
        const Node* name = peek(p, i, -1);
        const Node* pe = peek(p, i);
        if (!type || !is_type_kind(type->kind)) return {};
        if (!name
            || (name->kind != NodeKind::NameRef
                && name->kind != NodeKind::QualifiedName
                && name->kind != NodeKind::OperatorName)) return {};
        if (!pe || pe->kind != NodeKind::ParenExpr) return {};
        if (pe->children.size() != 1) return {};
        const Node& inner = *pe->children[0];
        if (inner.kind != NodeKind::BinaryOp) return {};
        if (inner.punct_id != PunctuatorId::Amp
            && inner.punct_id != PunctuatorId::Star) return {};
        if (inner.children.size() != 2) return {};
        const Node& lhs = *inner.children[0];
        const Node& rhs = *inner.children[1];
        if (!is_type_kind(lhs.kind)) return {};
        if (rhs.kind != NodeKind::NameRef) return {};

        // Synthesise ReferenceType(lhs) / PointerType(lhs).
        const NodeKind wrap_kind =
            (inner.punct_id == PunctuatorId::Amp)
                ? NodeKind::ReferenceType
                : NodeKind::PointerType;
        auto wrap = fresh(wrap_kind, lhs, lhs);
        wrap->children.push_back(deep_copy(lhs));

        auto pd = fresh(NodeKind::ParamDecl, lhs, rhs);
        pd->children.push_back(std::move(wrap));
        pd->children.push_back(deep_copy(rhs));

        auto pl = fresh(NodeKind::ParamList, lhs, rhs);
        pl->children.push_back(std::move(pd));

        auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
        pg->children.push_back(std::move(pl));
        return {1, std::move(pg)};
    }
};

}  // namespace

RulePtr make_func_param_rescue_rule() {
    return std::make_unique<FuncParamRescueRule>();
}
