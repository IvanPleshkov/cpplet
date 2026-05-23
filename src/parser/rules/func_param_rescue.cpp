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
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup;
    }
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
        if (!pe) return {};
        (void)type;
        // Unnamed reference/pointer-to-array param shape:
        // `T (&)[N]` / `T (*)[N]` (no parameter name).
        // The parser leaves the outer parens as a ParenGroup with
        // three peer children — `[Type, ParenGroup{&|*}, BracketGroup{N}]`
        // — because there is no inner expression to fold into a
        // ParenExpr. Rewrite the ParenGroup's contents into
        // `ParamList{ParamDecl{ReferenceType|PointerType{ArrayType{T,N}}}}`.
        // CB-56 (unnamed) — pairs with the named branch below; without
        // it the unnamed-form overload of `std::size` / `std::cbegin`
        // never folds into a FuncDef.
        if (pe->kind == NodeKind::ParenGroup
            && pe->children.size() == 3
            && pe->children[0]
            && pe->children[1]
            && pe->children[2]
            && is_type_kind(pe->children[0]->kind)
            && pe->children[1]->kind == NodeKind::ParenGroup
            && pe->children[1]->children.size() == 1
            && pe->children[1]->children[0]
            && pe->children[1]->children[0]->kind == NodeKind::TokenPunct
            && (pe->children[1]->children[0]->punct_id == PunctuatorId::Amp
                 || pe->children[1]->children[0]->punct_id == PunctuatorId::Star)
            && pe->children[2]->kind == NodeKind::BracketGroup
            && pe->children[2]->children.size() == 1
            && pe->children[2]->children[0]
            && (pe->children[2]->children[0]->kind == NodeKind::NameRef
                 || pe->children[2]->children[0]->kind
                     == NodeKind::IntegerLit)) {
            const Node& ty = *pe->children[0];
            const Node& size_n = *pe->children[2]->children[0];
            const PunctuatorId ptr_or_ref =
                pe->children[1]->children[0]->punct_id;
            auto arr = fresh(NodeKind::ArrayType, ty, size_n);
            arr->children.push_back(deep_copy(ty));
            arr->children.push_back(deep_copy(size_n));
            auto wrap = fresh(
                ptr_or_ref == PunctuatorId::Star
                    ? NodeKind::PointerType
                    : NodeKind::ReferenceType,
                ty, size_n);
            if (ptr_or_ref == PunctuatorId::Amp) {
                wrap->punct_id = PunctuatorId::Amp;
            }
            wrap->children.push_back(std::move(arr));
            auto pd = fresh(NodeKind::ParamDecl, ty, size_n);
            pd->children.push_back(std::move(wrap));
            auto pl = fresh(NodeKind::ParamList, ty, size_n);
            pl->children.push_back(std::move(pd));
            auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
            pg->children.push_back(std::move(pl));
            return {1, std::move(pg)};
        }
        if (pe->kind != NodeKind::ParenExpr) return {};
        if (pe->children.size() != 1) return {};
        const Node& inner = *pe->children[0];
        // Unnamed-Type-param shape: `Cls(Tag)` (Tag is a single
        // NameRef of a type) inside a ClassBody ctor preamble.
        // Rewrite into `ParenGroup{ParamList{ParamDecl{NameRef}}}`
        // so the standard ctor-def rule can claim the shape on
        // the next pass. Unblocks `optional<int>(std::nullopt)`,
        // `expected(in_place)`, every variant tag-ctor
        // `variant(in_place_index_t<N>)`. CB-100.
        //
        // Disambiguation: only fire when the slot immediately
        // before the ctor name is a clean decl-context anchor —
        // class-body start (i == 1 means slot 0 IS the NameRef
        // ctor name), a modifier `TokenKw` (constexpr / explicit
        // / static / …), or an `AccessSpec` (`public:` etc.).
        // Otherwise a stray mem-init `, size_(N)` left loose
        // after a previous ctor's parens broke would match the
        // same NameRef + ParenExpr{NameRef} silhouette and get
        // mis-claimed as a ctor named `size_` (CB-100 follow-on
        // surfaced on span's `type_identity_t<element_type>(&arr)[N]`
        // ctor head where the array-of-ref shape leaves the
        // mem-inits loose).
        if (inner.kind == NodeKind::NameRef && ctor_shape) {
            bool decl_anchor = (i == 1);
            if (!decl_anchor && i >= 2) {
                const Node* prev2 = peek(p, i, -2);
                if (prev2) {
                    if (prev2->kind == NodeKind::TokenKw
                        || prev2->kind == NodeKind::AccessSpec) {
                        decl_anchor = true;
                    }
                }
            }
            if (decl_anchor) {
                auto pd = fresh(NodeKind::ParamDecl, inner, inner);
                pd->children.push_back(deep_copy(inner));
                auto pl = fresh(NodeKind::ParamList, inner, inner);
                pl->children.push_back(std::move(pd));
                auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
                pg->children.push_back(std::move(pl));
                return {1, std::move(pg)};
            }
        }
        // Unnamed-Type-param for a free function: `void f(Tag)` /
        // `void f(ns::Tag)`. Same shape as the ctor case (single
        // type-name in ParenExpr) but in the function-decl context
        // (Type return slot at i-2). Accepts NameRef and
        // QualifiedName as the inner type spelling — the canonical
        // `std::in_place_t` is qualified. CB-103.
        if (!ctor_shape
            && (inner.kind == NodeKind::NameRef
                 || inner.kind == NodeKind::QualifiedName)) {
            auto pd = fresh(NodeKind::ParamDecl, inner, inner);
            pd->children.push_back(deep_copy(inner));
            auto pl = fresh(NodeKind::ParamList, inner, inner);
            pl->children.push_back(std::move(pd));
            auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
            pg->children.push_back(std::move(pl));
            return {1, std::move(pg)};
        }
        // Reference/pointer-to-array param: `T (&a)[N]` /
        // `T (*a)[N]`. cpplet parses the inner as
        //   `SubscriptExpr(CallExpr(T, ArgList(UnaryOp&|*(a))), N)`
        // because `T(&a)` looks like a call and `[N]` like a subscript.
        // Rewrite into
        //   `ParamDecl(ReferenceType|PointerType(ArrayType(T, N)), a)`.
        // CB-56 — without this rescue the array-reference overload of
        // `begin` / `end` / `size` from `<iterator>` never folds into
        // a FuncDef and the picker for `std::end(arr)` only sees the
        // generic `end(C&)` form (which chokes on `arr.end()`).
        if (inner.kind == NodeKind::SubscriptExpr
            && inner.children.size() == 2
            && inner.children[0]
            && inner.children[0]->kind == NodeKind::CallExpr
            && inner.children[0]->children.size() == 2) {
            const Node& call = *inner.children[0];
            const Node& callee = *call.children[0];
            const Node& arglist = *call.children[1];
            if (is_type_kind(callee.kind)
                && arglist.kind == NodeKind::ArgList
                && arglist.children.size() == 1
                && arglist.children[0]
                && arglist.children[0]->kind == NodeKind::UnaryOp
                && (arglist.children[0]->punct_id == PunctuatorId::Amp
                     || arglist.children[0]->punct_id == PunctuatorId::Star)
                && arglist.children[0]->children.size() == 1
                && arglist.children[0]->children[0]
                && arglist.children[0]->children[0]->kind
                    == NodeKind::NameRef) {
                const Node& size_n = *inner.children[1];
                if (size_n.kind == NodeKind::NameRef
                    || size_n.kind == NodeKind::IntegerLit) {
                    const Node& name_n = *arglist.children[0]->children[0];
                    const PunctuatorId ptr_or_ref =
                        arglist.children[0]->punct_id;
                    auto arr = fresh(NodeKind::ArrayType, callee, size_n);
                    arr->children.push_back(deep_copy(callee));
                    arr->children.push_back(deep_copy(size_n));
                    auto wrap = fresh(
                        ptr_or_ref == PunctuatorId::Star
                            ? NodeKind::PointerType
                            : NodeKind::ReferenceType,
                        callee, size_n);
                    if (ptr_or_ref == PunctuatorId::Amp) {
                        wrap->punct_id = PunctuatorId::Amp;
                    }
                    wrap->children.push_back(std::move(arr));
                    auto pd = fresh(NodeKind::ParamDecl, callee, name_n);
                    pd->children.push_back(std::move(wrap));
                    pd->children.push_back(deep_copy(name_n));
                    auto pl = fresh(NodeKind::ParamList, callee, name_n);
                    pl->children.push_back(std::move(pd));
                    auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
                    pg->children.push_back(std::move(pl));
                    return {1, std::move(pg)};
                }
            }
        }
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
