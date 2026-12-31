#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `int(k)`: what can be a parameter-declaration is one, whatever `k` names
// ([dcl.ambig.res]/1, /3). `auto(k)` is a copy, a parameter `auto` makes a template.
bool converts_to_built_in(const Node& callee) {
    return callee.kind == NodeKind::BuiltinType && callee.keyword_id != KeywordId::Auto;
}

// #3221 — is the group at `i` the parameter clause of a function, whatever
// lookup says about the names in it? `callee` is the `X` of the parameter
// `X(name)`. A parenthesised initialiser is the other reading, and it needs
// a variable at namespace scope: a class member has none ([class.mem]), and
// neither a body, a cv-qualifier nor a parameter `void(T)` goes with one.
bool proves_function_declarator(const Node& p, std::size_t i,
                                bool ctor_shape, bool guide_shape,
                                const Node& callee, bool all_parameters) {
    if (guide_shape) return false;
    const Node* after = peek(p, i, 1);
    if (!ctor_shape) {
        return p.kind == NodeKind::ClassBody
            || (callee.kind == NodeKind::BuiltinType
                && callee.keyword_id == KeywordId::Void)
            || (all_parameters && converts_to_built_in(callee))
            || (after && after->kind == NodeKind::Block)
            || is_kw(after, KeywordId::Const)
            || is_kw(after, KeywordId::Volatile);
    }
    // A constructor head starts a member: what a broken constructor left
    // loose, `: a_(x), b_(int(N))`, follows a `:` or a `,`.
    const std::size_t name = index_alive_offset(p, i, -1);
    if (p.kind != NodeKind::ClassBody) {
        return after && (after->kind == NodeKind::MemInitList
                         || after->kind == NodeKind::Block);
    }
    if (name == static_cast<std::size_t>(-1)
        || p.children[name]->kind != NodeKind::NameRef
        || !at_member_decl_start(p, name)
        || only_a_declaration_fits(p, name)) return false;
    const Node* before = peek(p, name, -1);
    if (before && before->kind == NodeKind::TokenPunct
        && before->punct_id != PunctuatorId::Semicolon) return false;
    // `T(f(U));` declares the member function `f` returning `T`; a builtin
    // type is no declarator-id, and a mem-initializer-list follows only a
    // constructor.
    return callee.kind == NodeKind::BuiltinType
        || (after && after->kind == NodeKind::MemInitList);
}

// `int f(K[3]) {…}`, `S(K[3], int);` — the same question for an array of a named
// type. What follows an initializer in parentheses is a `;` or a `,`, a class member
// has none, and only a constructor is named like its class.
bool stands_for_parameters(const Node& p, std::size_t i, bool ctor_shape) {
    const Node* const after = peek(p, i, 1);
    const bool ends = !after || is_punct(after, PunctuatorId::Semicolon) || is_punct(after, PunctuatorId::Comma);
    if (p.kind != NodeKind::ClassBody) return !ends;
    if (!ctor_shape) return true;
    const std::size_t name = index_alive_offset(p, i, -1);
    if (name == static_cast<std::size_t>(-1) || p.children[name]->kind != NodeKind::NameRef
        || p.children[name]->text != p.text || !at_member_decl_start(p, name)) return false;
    const Node* const before = peek(p, name, -1);
    return !before || before->kind != NodeKind::TokenPunct || before->punct_id == PunctuatorId::Semicolon;
}

// Does an entry stand in the list that is a parameter and no expression: `K x`, behind a
// declarator `int` and `...`, too? `va_arg(list[0], int)` is a call, `(p[i], ...)` a fold.
bool holds_a_plain_parameter(const Node& group) {
    bool at_begin = true;
    for (std::size_t k = 0; k < group.children.size(); ++k) {
        const Node* const n = group.children[k].get();
        if (!n) continue;
        if (at_begin) {
            if (n->kind == NodeKind::ParamDecl || (group.is_pack && is_punct(n, PunctuatorId::Ellipsis))) return true;
            const Node* const next = peek(group, k, 1);
            if (is_type_kind(n->kind) && next && next->kind == NodeKind::NameRef) return true;
            if (group.is_pack && is_type_kind(n->kind) && !is_expr_kind(n->kind)
                && (!next || is_punct(next, PunctuatorId::Comma) || is_punct(next, PunctuatorId::Assign))) return true;
        }
        at_begin = is_punct(n, PunctuatorId::Comma);
    }
    return false;
}

// `int f(K[3], K[2]) {…}`: the arrays of named types in a list of parameters.
RuleResult rescue_array_slots(Node& p, std::size_t i, bool ctor_shape) {
    const Node& group = *peek(p, i);
    bool found = false;
    for (std::size_t k = 0; k < group.children.size() && !found; ++k) found = group.children[k] && is_array_slot(group, k);
    if (!found || !stands_for_parameters(p, i, ctor_shape)) return {};
    auto out = fresh(NodeKind::ParenGroup, group, group);
    out->is_pack = group.is_pack;
    for (std::size_t k = 0; k < group.children.size(); ++k) {
        if (!group.children[k]) continue;
        NodePtr entry = deep_copy(*group.children[k]);
        out->children.push_back(is_array_slot(group, k) ? take_unnamed_array_param(std::move(entry)) : std::move(entry));
    }
    return {1, std::move(out)};
}

// The same parameter as one slot of a list, `int g(int (x), void (T)) {…}`
// (#3221): with a comma the group stays a ParenGroup, where the cast is no
// type-shaped slot and `param-list` declines the list.
RuleResult rescue_function_param_slots(Node& p, std::size_t i,
                                       bool ctor_shape, bool guide_shape) {
    const Node& pg = *peek(p, i);
    bool found = false;
    bool comma = false;
    auto is_slot = [&](std::size_t k) {
        const Node* n = peek(pg, k);
        if (!is_function_param_call(n)) return false;
        const Node* before = k == 0 ? nullptr : peek(pg, k, -1);
        const Node* after = peek(pg, k, 1);
        return (!before || is_punct(before, PunctuatorId::Comma))
            && (!after || is_punct(after, PunctuatorId::Comma));
    };
    bool all_parameters = true;
    bool at_begin = true;
    for (std::size_t k = 0; k < pg.children.size(); ++k) {
        const Node* const n = pg.children[k].get();
        if (!n) continue;
        if (at_begin)
            all_parameters = all_parameters
                && (n->kind == NodeKind::ParamDecl || n->kind == NodeKind::BuiltinType
                    || n->kind == NodeKind::PointerType || n->kind == NodeKind::ReferenceType
                    || is_punct(n, PunctuatorId::Ellipsis)
                    || (is_slot(k) && converts_to_built_in(*n->children[0])));
        at_begin = is_punct(n, PunctuatorId::Comma);
    }
    for (std::size_t k = 0; k < pg.children.size(); ++k) {
        if (is_punct(pg.children[k].get(), PunctuatorId::Comma)) comma = true;
        if (!pg.children[k] || !is_slot(k)) continue;
        if (!proves_function_declarator(p, i, ctor_shape, guide_shape,
                                        *pg.children[k]->children[0], all_parameters)) {
            return {};
        }
        found = true;
    }
    if (!found || !comma) return {};
    auto out = fresh(NodeKind::ParenGroup, pg, pg);
    out->is_pack = pg.is_pack;
    for (std::size_t k = 0; k < pg.children.size(); ++k) {
        if (!pg.children[k]) continue;
        out->children.push_back(is_slot(k)
                                    ? make_function_param_decl(*pg.children[k])
                                    : deep_copy(*pg.children[k]));
    }
    return {1, std::move(out)};
}

// `X()`, which `func-pointer-param` has read as a parameter of function type.
bool is_empty_call_param(const Node& n) {
    const Node* const ptr = n.kind == NodeKind::ParamDecl && n.children.size() == 1 ? n.children[0].get() : nullptr;
    const Node* const fn = ptr && ptr->kind == NodeKind::PointerType && ptr->children.size() == 1
        ? ptr->children[0].get() : nullptr;
    return fn && fn->kind == NodeKind::FunctionType && fn->children.size() == 2 && fn->children[0]
        && fn->children[1] && fn->children[1]->kind == NodeKind::ParamList && fn->children[1]->children.empty();
}

// `U c(X(k), k);` at namespace scope declares an object when `k` is a variable and a
// function when it is a type ([dcl.ambig.res]/1). `param-list` leaves a list with a call or
// another expression in it alone; it is an initializer here, and the scope builder, which
// can look the names up, makes a function of it where each entry can be a parameter.
RuleResult take_initializer_list(Node& p, std::size_t i) {
    if (p.kind != NodeKind::Root && p.kind != NodeKind::NamespaceBody) return {};
    Node& group = *p.children[i];
    const Node* const after = peek(p, i, 1);
    if (!group.is_pack || (!is_punct(after, PunctuatorId::Semicolon) && !is_punct(after, PunctuatorId::Comma)))
        return {};
    bool has_expression = false;
    std::vector<NodePtr*> entries;
    for (std::size_t k = 0; k < group.children.size(); ++k) {
        NodePtr& c = group.children[k];
        if (!c) return {};
        if (k % 2 == 1) {
            if (!is_punct(c.get(), PunctuatorId::Comma)) return {};
            continue;
        }
        entries.push_back(&c);
        if (is_empty_call_param(*c)) continue;
        if (is_type_kind(c->kind)) {
            if (c->kind == NodeKind::PackExpansion) return {};
            continue;
        }
        if (!is_expr_kind(c->kind) || c->kind == NodeKind::InitList || c->kind == NodeKind::DesignatedInit) return {};
        has_expression = true;
    }
    if (!has_expression || group.children.size() % 2 == 0 || entries.size() < 2) return {};
    auto list = fresh(NodeKind::ArgList, group, group);
    for (NodePtr* const e : entries) {
        if (!is_empty_call_param(**e)) {
            list->children.push_back(std::move(*e));
            continue;
        }
        auto call = fresh(NodeKind::CallExpr, **e, **e);
        call->children.push_back(std::move((*e)->children[0]->children[0]->children[0]));
        call->children.push_back(fresh(NodeKind::ArgList, **e, **e));
        list->children.push_back(std::move(call));
    }
    auto rep = fresh(NodeKind::ParenGroup, group, group);
    rep->is_pack = true;
    rep->children.push_back(std::move(list));
    return {1, std::move(rep)};
}

// `int h(int(k), int);` in a block. A list of conversions alone is an initializer
// until the scope builder reads it.
RuleResult declares_in_block(Node& p, std::size_t i) {
    const Node* const type = i >= 2 ? peek(p, i, -2) : nullptr;
    const Node* const name = peek(p, i, -1);
    const Node& group = *peek(p, i);
    if (!type || !is_type_kind(type->kind) || !name || name->kind != NodeKind::NameRef
        || group.kind != NodeKind::ParenGroup || !group.is_pack) return {};
    return rescue_function_param_slots(p, i, false, false);
}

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
            || k == NodeKind::ClassBody
            || k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i < 1) return {};
        if (p.kind == NodeKind::Block) return declares_in_block(p, i);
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
        // #1191 — the DEDUCTION-GUIDE head `template<class T> W(
        // const T (&)[N]) -> W<T, N>;`. Its declarator has no return
        // type: the slot at i-2 is the TemplateParamList, so the
        // `Type Name (` test below reads it as the ctor spelling and
        // demands a ClassBody. The trailing `->` is what makes the
        // head unambiguous at namespace scope — nothing else spells
        // `<template-head> NAME ( … ) ->` there. Accepting it here
        // means the guide's parameter clause is decoded by the SAME
        // rescue a function declaration's is (CB-56's unnamed
        // reference/pointer-to-array branch below), not by a twin.
        const bool guide_shape =
            (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody)
            && i >= 2 && peek(p, i, -2)
            && (under_template_head(p, index_alive_offset(p, i, -1)) || follows_explicit(p, index_alive_offset(p, i, -1)))
            && is_punct(peek(p, i, 1), PunctuatorId::Arrow);
        const bool ctor_shape = !guide_shape
            && ((i == 1) || (peek(p, i, -2) == nullptr)
                 || !is_type_kind(peek(p, i, -2)->kind));
        if (ctor_shape) {
            // `C::C(void (T), int) : z(5) {}` (#3221); with one parameter
            // the head folds as a call, which `ctor-def` takes apart.
            if (p.kind != NodeKind::ClassBody
                && !(name && name->kind == NodeKind::QualifiedName
                     && pe && pe->kind == NodeKind::ParenGroup)) return {};
        } else if (!guide_shape) {
            type = peek(p, i, -2);
            if (!type || !is_type_kind(type->kind)) return {};
        }
        if (!name
            || (name->kind != NodeKind::NameRef
                && name->kind != NodeKind::QualifiedName
                && name->kind != NodeKind::OperatorName
                // `template <> int pk<S>(S* p)` (#3254); a variable
                // template's `int vt<int>(a * b);` is decided by lookup
                // like `int x(a * b);`.
                && !(name->kind == NodeKind::TemplateId && type))) return {};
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
            // Stamp BOTH reference spellings, not just `&`: an
            // unstamped ReferenceType reads as `&` downstream, which
            // is how `int (&&a)[3]` used to arrive as `int (&a)[3]`.
            if (ptr_or_ref != PunctuatorId::Star) {
                wrap->punct_id = ptr_or_ref;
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
        if (pe->kind == NodeKind::ParenGroup) {
            RuleResult slots = rescue_function_param_slots(p, i, ctor_shape, guide_shape);
            if (!slots.replacement) slots = rescue_array_slots(p, i, ctor_shape);
            return slots.replacement || !type ? std::move(slots) : take_initializer_list(p, i);
        }
        if (pe->kind != NodeKind::ParenExpr) return {};
        if (pe->children.size() != 1) return {};
        const Node& inner = *pe->children[0];
        if (reads_as_unnamed_array(&inner)) {
            // At namespace scope before a `;` it is an initializer until the scope
            // builder, which can look the name up, reads the mark.
            if (!stands_for_parameters(p, i, ctor_shape)) {
                if (pe->is_pack || ctor_shape || p.kind == NodeKind::ClassBody) return {};
                NodePtr marked = deep_copy(*pe);
                marked->is_pack = true;
                return {1, std::move(marked)};
            }
            auto pl = fresh(NodeKind::ParamList, inner, inner);
            pl->children.push_back(take_unnamed_array_param(deep_copy(inner)));
            auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
            pg->children.push_back(std::move(pl));
            return {1, std::move(pg)};
        }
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
        //
        // #849 — with a DEFAULT ARGUMENT the same declarator arrives one
        // level deeper: `binary-op` fused it with the default into
        // `BinaryOp(=, SubscriptExpr(...), Init)` before this rule ran,
        // so the shape test below missed and the whole declaration
        // stranded. Peel that wrapper, decode the declarator exactly as
        // before, and hand the init through as the ParamDecl's third
        // child — the same `(Type, Name, Init)` shape `param-list`
        // produces for the multi-parameter spelling
        // `void f(int (*a)[3] = &arr, int n)`. The peel is confined to
        // this branch on purpose: the NameRef branches above share their
        // silhouette with a parenthesised assignment `(x = y)`, which
        // CB-240 deliberately leaves to `binary-op`.
        const Node* decl_inner = &inner;
        const Node* default_arg = nullptr;
        if (inner.kind == NodeKind::BinaryOp
            && inner.punct_id == PunctuatorId::Assign
            && inner.children.size() == 2
            && inner.children[0] && inner.children[1]
            && inner.children[0]->kind == NodeKind::SubscriptExpr
            && is_expr_kind(inner.children[1]->kind)) {
            decl_inner = inner.children[0].get();
            default_arg = inner.children[1].get();
        }
        if (decl_inner->kind == NodeKind::SubscriptExpr
            && decl_inner->children.size() == 2
            && decl_inner->children[0]
            && decl_inner->children[0]->kind == NodeKind::CallExpr
            && decl_inner->children[0]->children.size() == 2) {
            const Node& call = *decl_inner->children[0];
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
                const Node& size_n = *decl_inner->children[1];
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
                    if (ptr_or_ref != PunctuatorId::Star) {
                        wrap->punct_id = ptr_or_ref;
                    }
                    wrap->children.push_back(std::move(arr));
                    auto pd = fresh(NodeKind::ParamDecl, callee,
                                     default_arg ? *default_arg : name_n);
                    pd->children.push_back(std::move(wrap));
                    pd->children.push_back(deep_copy(name_n));
                    // #849 — default argument as children[2], the shape
                    // every other defaulted ParamDecl carries.
                    if (default_arg) {
                        pd->children.push_back(deep_copy(*default_arg));
                    }
                    auto pl = fresh(NodeKind::ParamList, callee, name_n);
                    pl->children.push_back(std::move(pd));
                    auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
                    pg->children.push_back(std::move(pl));
                    return {1, std::move(pg)};
                }
            }
        }
        // #968 — `int h(void (T));` of a class member, and
        // `int h(void (T)) {…}`: a parameter of function type, adjusted
        // to a pointer ([dcl.fct]/5).
        if (is_function_param_paren_expr(pe)
            && proves_function_declarator(p, i, ctor_shape, guide_shape,
                                          *inner.children[0], false)) {
            auto pl = fresh(NodeKind::ParamList, inner, inner);
            pl->children.push_back(make_function_param_decl(inner));
            auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
            pg->children.push_back(std::move(pl));
            return {1, std::move(pg)};
        }
        // `&` / `*` / `&&` (rvalue / forwarding reference). The
        // `&&` case is rare in non-template params but common in
        // function templates whose param-type slot starts with a
        // dependent NameRef — `BinaryOp(&&, T, x)` is the parser's
        // ambiguous parse of `T&& x`. The shape test lives in
        // `is_vexing_param_paren_expr` because `var-decl` outranks this
        // rule and has to recognise exactly the same silhouette to
        // defer (#713).
        // `int f(S& (p)) {…}` (#3391): a function has a body, so this is the parameter `p`, or one of
        // function type (`rescue_parenthesized_param_name`).
        if (inner.kind == NodeKind::BinaryOp && inner.children.size() == 2 && inner.children[1]
            && inner.children[1]->kind == NodeKind::ParenExpr && inner.children[1]->children.size() == 1
            && peek(p, i, 1) && peek(p, i, 1)->kind == NodeKind::Block) {
            const NodePtr plain = deep_copy(inner);
            plain->children[1] = deep_copy(*inner.children[1]->children[0]);
            plain->children.refresh_kind(1);
            if (!is_vexing_param_binop(plain.get())) return {};
            NodePtr list = make_vexing_param_list(*plain);
            const Node& named = *list->children[0];
            list->children[0] = make_function_param_decl(*named.children[0], *named.children[1]);
            auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
            pg->children.push_back(std::move(list));
            return {1, std::move(pg)};
        }
        if (!is_vexing_param_paren_expr(pe)) return {};
        // Synthesise ReferenceType(lhs) / PointerType(lhs). The
        // `&&` form stamps the rvalue-ref marker (`punct_id =
        // LogicalAnd`) so template-deduction's forwarding-ref
        // special case fires on the resulting pattern. The decode
        // lives in `make_vexing_param_list` because `ctor-def` has to
        // perform exactly the same one on the ArgList spelling (#1007).
        auto pg = fresh(NodeKind::ParenGroup, *pe, *pe);
        pg->children.push_back(make_vexing_param_list(inner));
        return {1, std::move(pg)};
    }
};

// Build `ParamDecl(ReferenceType|PointerType(ArrayType(ty, size_n))
// [, name])` — the decoded form of a `ty (&name)[size_n]` /
// `ty (*name)[size_n]` parameter declarator.
NodePtr make_array_param_decl(const Node& ty, const Node& size_n,
                               PunctuatorId ptr_or_ref, const Node* name_n) {
    auto arr = fresh(NodeKind::ArrayType, ty, size_n);
    arr->children.push_back(deep_copy(ty));
    arr->children.push_back(deep_copy(size_n));
    auto wrap = fresh(ptr_or_ref == PunctuatorId::Star
                          ? NodeKind::PointerType
                          : NodeKind::ReferenceType,
                      ty, size_n);
    if (ptr_or_ref != PunctuatorId::Star) wrap->punct_id = ptr_or_ref;
    wrap->children.push_back(std::move(arr));
    auto pd = fresh(NodeKind::ParamDecl, ty, name_n ? *name_n : size_n);
    pd->children.push_back(std::move(wrap));
    if (name_n) pd->children.push_back(deep_copy(*name_n));
    return pd;
}

// Same reference/pointer-to-array parameter declarator as the rescue
// above — `T (&a)[N]` / `T (*a)[N]` / their unnamed forms — but as ONE
// slot of a MULTI-parameter list: `void isort(T (&a)[N], Cmp less)`.
//
// The single-param form folds into a ParenExpr, which
// `func-param-rescue` claims from the enclosing declaration. With a
// second parameter the group keeps its commas and stays a ParenGroup,
// so nothing ever decodes the declarator and `param-list` bails at its
// non-type first slot — the whole definition then strands as loose
// siblings (#616). Rewriting the slot in place into a `ParamDecl` hands
// the rest to `param-list`, which carries a pre-folded ParamDecl slot
// through unchanged (same contract `func-pointer-param` uses).
class ArrayRefParamRule : public Rule {
public:
    std::string_view name() const override { return "array-ref-param"; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // `(K[3], int n)`: an unnamed array of a named type (`reads_as_unnamed_array`).
        if (peek(p, i) && p.kind == NodeKind::ParenGroup && p.keyword_id == KeywordId::Invalid && !is_statement_header(p)
            && is_array_slot(p, i) && holds_a_plain_parameter(p)) return {1, take_unnamed_array_param(deep_copy(*peek(p, i)))};
        // `(int (K, int), K x)`: an unnamed parameter of function type reads as a functional cast.
        if (peek(p, i) && p.kind == NodeKind::ParenGroup && p.keyword_id == KeywordId::Invalid && !is_statement_header(p)
            && is_function_type_slot(p, i) && holds_a_plain_parameter(p)) {
            const Node& call = *peek(p, i);
            auto ptr = fresh(NodeKind::PointerType, call, call);
            ptr->children.push_back(take_type_id(deep_copy(call)));
            auto pd = fresh(NodeKind::ParamDecl, call, call);
            pd->children.push_back(std::move(ptr));
            return {1, std::move(pd)};
        }
        // `is_pack` marks a ParenGroup whose left context is an
        // unambiguous function declarator (`Type Name (`). Without it
        // shape A below is indistinguishable from the expression
        // `f(g(&x)[2], y)` — a call whose first argument subscripts a
        // call result.
        if (p.kind != NodeKind::ParenGroup || !p.is_pack) return {};
        // Multi-parameter form only: a lone `T (&a)[N]` parameter is
        // already handled (via the ParenExpr it folds into) by
        // `func-param-rescue`, and claiming it here first would change
        // that working path for no gain.
        bool has_comma = false;
        for (const auto& c : p.children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) {
                has_comma = true;
                break;
            }
        }
        if (!has_comma) return {};
        const Node* n = peek(p, i);
        if (!n) return {};
        // Shape A — named declarator. `T (&a)` parsed as a call and
        // `[N]` as a subscript:
        //   `SubscriptExpr(CallExpr(T, ArgList(UnaryOp &|*(a))), N)`.
        if (n->kind == NodeKind::SubscriptExpr
            && n->children.size() == 2
            && n->children[0] && n->children[1]
            && n->children[0]->kind == NodeKind::CallExpr
            && n->children[0]->children.size() == 2) {
            const Node& call = *n->children[0];
            const Node& callee = *call.children[0];
            const Node& arglist = *call.children[1];
            const Node& size_n = *n->children[1];
            if (is_type_kind(callee.kind)
                && arglist.kind == NodeKind::ArgList
                && arglist.children.size() == 1
                && arglist.children[0]
                && arglist.children[0]->kind == NodeKind::UnaryOp
                && (arglist.children[0]->punct_id == PunctuatorId::Amp
                     || arglist.children[0]->punct_id == PunctuatorId::Star)
                && arglist.children[0]->children.size() == 1
                && arglist.children[0]->children[0]
                && arglist.children[0]->children[0]->kind == NodeKind::NameRef
                && (size_n.kind == NodeKind::NameRef
                     || size_n.kind == NodeKind::IntegerLit)) {
                return {1, make_array_param_decl(
                               callee, size_n, arglist.children[0]->punct_id,
                               arglist.children[0]->children[0].get())};
            }
            return {};
        }
        // Shape B — unnamed declarator `T (&)[N]` / `T (*)[N]`. With no
        // inner expression to fold, the three pieces stay peer siblings
        // of the parameter group: `[Type, ParenGroup{&|*}, BracketGroup{N}]`.
        if (!is_type_kind(n->kind)) return {};
        const Node* mark = peek(p, i, 1);
        const Node* dim = peek(p, i, 2);
        if (!mark || !dim) return {};
        if (mark->kind != NodeKind::ParenGroup
            || mark->children.size() != 1
            || (!is_punct(mark->children[0].get(), PunctuatorId::Amp)
                 && !is_punct(mark->children[0].get(), PunctuatorId::Star))) {
            return {};
        }
        if (dim->kind != NodeKind::BracketGroup
            || dim->children.size() != 1
            || !dim->children[0]
            || (dim->children[0]->kind != NodeKind::NameRef
                 && dim->children[0]->kind != NodeKind::IntegerLit)) return {};
        const std::size_t last = index_alive_offset(p, i, 2);
        if (last == static_cast<std::size_t>(-1)) return {};
        return {last + 1 - i,
                make_array_param_decl(*n, *dim->children[0],
                                       mark->children[0]->punct_id, nullptr)};
    }
};

}  // namespace

// See declaration in all.h (#927).
//
// `virtual void run(N& r) = 0;` — with a SINGLE parameter whose type is
// an identifier-spelled class taken by non-const reference or pointer,
// `( N & r )` is a legal expression, so `binary-op` folds it inside the
// paren and `paren-expr` lifts the result. That much is expected: the
// rescue above exists precisely to undo it. What breaks the declaration
// is the pure-specifier — `= 0` gives `binary-op` a second, outer
// expression reading (`(N & r) = 0`), and `binary-op` (registration
// priority 63) commits it long before `func-param-rescue` (98) gets its
// turn. `virtual`, the return type and the name are then orphaned
// tokens, no method is created at all, and nothing is diagnosed; the
// first call through the base traps far away as "method not found".
//
// Every neighbouring spelling already worked and must keep working, so
// the guard is deliberately the narrowest silhouette that identifies a
// pure-specifier:
//
//   * `= delete` / `= default` were never affected — their RHS is a
//     keyword, not an expression, so `binary-op` never claimed them;
//   * a second parameter (`(N& r, int k)`) lets `reference-type` fire
//     on the trailing comma, so the paren never mis-folds;
//   * `const N&`, `N` by value and `int&` are all unambiguous;
//   * a genuine parenthesised assignment `(x = y)` is untouched:
//     `is_vexing_param_paren_expr` demands the inner
//     `BinaryOp(&|*|&&, Type-shaped, NameRef)` silhouette, which an
//     assignment cannot have.
//
// The declarator context to the left is required for the same reason
// #916 required it: a deferral that the deferred-to rule will not
// actually claim would strand the tokens forever. The left-context test
// here mirrors `FuncParamRescueRule::apply`'s own precondition — a
// name slot, and either a type slot before it or the ClassBody
// constructor shape — so anything this declines, the rescue claims on
// its own turn.
bool pure_specifier_defers_to_param_rescue(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::Root
        && p.kind != NodeKind::NamespaceBody
        && p.kind != NodeKind::ClassBody) return false;
    if (i < 1) return false;
    const Node* pe = peek(p, i);
    // #3221 — `virtual void d(void (T)) = 0;` folds the same way.
    const bool function_param = p.kind == NodeKind::ClassBody
        && (is_function_param_paren_expr(pe) || is_unnamed_array_paren_expr(pe));
    if (!function_param && !is_vexing_param_paren_expr(pe)) return false;
    // The pure-specifier's `0`. A different RHS is a real assignment.
    const Node* rhs = peek(p, i, 2);
    if (!rhs || rhs->kind != NodeKind::IntegerLit
        || rhs->int_value != 0) return false;
    const Node* name = peek(p, i, -1);
    if (!name
        || (name->kind != NodeKind::NameRef
            && name->kind != NodeKind::QualifiedName
            && name->kind != NodeKind::OperatorName)) return false;
    // Same ctor-shape test the rescue uses: no return-type slot means
    // a constructor head, which is only meaningful inside a ClassBody.
    const Node* type = (i >= 2) ? peek(p, i, -2) : nullptr;
    const bool ctor_shape = !type || !is_type_kind(type->kind);
    if (ctor_shape) return p.kind == NodeKind::ClassBody && !function_param;
    return true;
}

RulePtr make_func_param_rescue_rule() {
    return std::make_unique<FuncParamRescueRule>();
}

RulePtr make_array_ref_param_rule() {
    return std::make_unique<ArrayRefParamRule>();
}
