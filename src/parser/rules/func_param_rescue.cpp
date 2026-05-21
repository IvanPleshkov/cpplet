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
        if (i < 1) return {};
        const Node* name = peek(p, i, -1);
        const Node* pe = peek(p, i);
        // Two accepted shapes (both share the same ParenExpr-with-
        // mis-folded-BinaryOp rescue):
        //
        //   1. `[Type, Name, ParenExpr]` — regular function declarator
        //      (return type → name → param paren). Needs i >= 2.
        //   2. `[Name, ParenExpr]` — constructor head inside ClassBody.
        //      There's no return-type slot, so we only require i >= 1
        //      and the parent to be ClassBody. CB-66 lives here: a
        //      single-param ctor `H(Box& x)` / `H(Box* p)` was
        //      mis-parsed as `H ParenExpr(BinaryOp(&|*, Box, x))`
        //      because pointer-type / reference-type rules can't
        //      disambiguate single-arg NameRef-typed params from
        //      arithmetic without a trailing comma.
        const Node* type = nullptr;
        const bool ctor_shape = (i == 1) || (peek(p, i, -2) == nullptr)
            || !is_type_kind(peek(p, i, -2)->kind);
        if (ctor_shape) {
            if (p.kind != NodeKind::ClassBody) return {};
        } else {
            type = peek(p, i, -2);
            if (!type || !is_type_kind(type->kind)) return {};
        }
        if (!name
            || (name->kind != NodeKind::NameRef
                && name->kind != NodeKind::QualifiedName
                && name->kind != NodeKind::OperatorName)) return {};
        if (!pe || pe->kind != NodeKind::ParenExpr) return {};
        (void)type;
        if (pe->children.size() != 1) return {};
        const Node& inner = *pe->children[0];
        if (inner.kind != NodeKind::BinaryOp) return {};
        // `&` / `*` / `&&` (rvalue / forwarding reference). The
        // `&&` case is rare in non-template params but common in
        // function templates whose param-type slot starts with a
        // dependent NameRef — `BinaryOp(&&, T, x)` is the parser's
        // ambiguous parse of `T&& x`.
        if (inner.punct_id != PunctuatorId::Amp
            && inner.punct_id != PunctuatorId::Star
            && inner.punct_id != PunctuatorId::LogicalAnd) return {};
        if (inner.children.size() != 2) return {};
        const Node& lhs = *inner.children[0];
        const Node& rhs = *inner.children[1];
        if (!is_type_kind(lhs.kind)) return {};
        if (rhs.kind != NodeKind::NameRef) return {};

        // Synthesise ReferenceType(lhs) / PointerType(lhs). The
        // `&&` form stamps the rvalue-ref marker (`punct_id =
        // LogicalAnd`) so template-deduction's forwarding-ref
        // special case fires on the resulting pattern.
        const NodeKind wrap_kind =
            (inner.punct_id == PunctuatorId::Star)
                ? NodeKind::PointerType
                : NodeKind::ReferenceType;
        auto wrap = fresh(wrap_kind, lhs, lhs);
        wrap->punct_id = (inner.punct_id == PunctuatorId::LogicalAnd)
            ? PunctuatorId::LogicalAnd
            : PunctuatorId::Amp;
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
