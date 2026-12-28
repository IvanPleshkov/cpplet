#include <functional>
#include "semantics/builtin_kinds.h"
#include "semantics/derive_comparison_ops.h"

#include "semantics/ast_helpers.h"
#include "parser/ast.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

// Unwrap a child slot that may be a bare FuncDecl/FuncDef or one
// wrapped in `DeclModifierList` (`constexpr auto operator<=>(...) const = default;`).
// Returns the inner func node so the caller can pattern-match it
// without juggling the wrapper.
const Node* unwrap_modifier_list(const Node& n) {
    if (n.kind != NodeKind::DeclModifierList) return &n;
    for (const auto& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::FuncDecl || c->kind == NodeKind::FuncDef) {
            return c.get();
        }
    }
    return &n;
}

bool is_spaceship_decl(const Node& outer) {
    const Node& n = *unwrap_modifier_list(outer);
    if (n.kind != NodeKind::FuncDecl && n.kind != NodeKind::FuncDef) return false;
    if (!n.is_defaulted) return false;
    if (n.children.size() < 2) return false;
    const Node& name = *n.children[1];
    return name.kind == NodeKind::OperatorName
        && name.punct_id == PunctuatorId::Spaceship;
}

// CB-193 — `operator<=>` with a USER-WRITTEN body (NOT `= default`).
// Per [class.spaceship], the four relational operators (`<`, `>`,
// `<=`, `>=`) auto-rewrite to `(a <=> b) op 0` against ANY `<=>` —
// defaulted or user-body. cpplet's rewrite pass originally only
// fired for the defaulted form (`is_spaceship_decl`), so a class
// with a real `<=>` body lost the four relational ops. `==` / `!=`
// stay un-synthesised here per the standard: from a user-body
// `<=>` the user must spell `==` separately (or write `<=> = default`
// which routes through the existing six-op synth path).
bool is_user_spaceship_decl(const Node& outer) {
    const Node& n = *unwrap_modifier_list(outer);
    if (n.kind != NodeKind::FuncDef) return false;
    if (n.is_defaulted) return false;
    if (n.children.size() < 2) return false;
    const Node& name = *n.children[1];
    return name.kind == NodeKind::OperatorName
        && name.punct_id == PunctuatorId::Spaceship;
}

// Does the `<=>` take an object by value? A function that passes its own parameter on would copy the
// operand twice, and `a < b` is `(a <=> b) < 0` with one ([over.match.oper]/8): the comparison itself
// is rewritten where it is written.
bool takes_an_object_by_value(const Node& outer) {
    const Node& n = *unwrap_modifier_list(outer);
    const Node* const params = n.children.size() > 2 ? n.children[2].get() : nullptr;
    return params && std::any_of(params->children.begin(), params->children.end(), [](const NodePtr& p) {
        const Node* const type = p && p->kind == NodeKind::ParamDecl && !p->children.empty()
            ? ast_helpers::peel_cv(p->children[0].get()) : nullptr;
        return type && type->kind != NodeKind::ReferenceType && type->kind != NodeKind::BuiltinType
            && type->kind != NodeKind::PointerType;
    });
}

// `friend bool operator== = default;` (or member form) without a
// sibling defaulted `<=>`. CB-94 — chrono::weekday / stop_token /
// any equality-only class. We synthesise just the `==` body
// (matching field-wise equality, mirroring `build_equality_body`)
// when no spaceship exists in the same class body.
bool is_equality_default_decl(const Node& outer) {
    const Node& n = *unwrap_modifier_list(outer);
    if (n.kind != NodeKind::FuncDecl && n.kind != NodeKind::FuncDef) return false;
    if (!n.is_defaulted) return false;
    if (n.children.size() < 2) return false;
    const Node& name = *n.children[1];
    return name.kind == NodeKind::OperatorName
        && name.punct_id == PunctuatorId::Equal;
}

// True if `outer` is a `DeclModifierList` whose modifier set includes
// `constexpr` (or `consteval`). Used to propagate the constexpr-ness
// of the source `<=>` onto each synthesised relational/equality op.
bool source_is_constexpr(const Node& outer) {
    if (outer.kind != NodeKind::DeclModifierList) return false;
    for (const auto& c : outer.children) {
        if (!c) continue;
        if (c->kind != NodeKind::TokenKw) continue;
        if (c->keyword_id == KeywordId::Constexpr
            || c->keyword_id == KeywordId::Consteval) {
            return true;
        }
    }
    return false;
}

// True if `outer` carries a `friend` modifier — i.e. the source
// `<=>` is a non-member friend operator (`friend auto operator<=>(C,
// C) = default`). The synthesised relational/equality ops then need
// to be friends too so they resolve as free-standing operators with
// access to private fields.
bool source_is_friend(const Node& outer) {
    if (outer.kind != NodeKind::DeclModifierList) return false;
    for (const auto& c : outer.children) {
        if (!c) continue;
        if (c->kind != NodeKind::TokenKw) continue;
        if (c->keyword_id == KeywordId::Friend) return true;
    }
    return false;
}

// --- Builders for synthesised body AST -----------------------------------

NodePtr make_bool_lit(bool v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BoolLit;
    n->keyword_id = v ? KeywordId::True : KeywordId::False;
    n->int_value = v ? 1 : 0;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::NameRef;
    n->text = text;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_this_expr(const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::ThisExpr;
    n->keyword_id = KeywordId::This;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// `obj.field` (PunctuatorId::Dot) or `obj->field` (PunctuatorId::Arrow).
NodePtr make_member_access(NodePtr obj, std::string_view field,
                           PunctuatorId access_kind, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::MemberAccess;
    n->punct_id = access_kind;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(obj));
    n->children.push_back(make_name_ref(field, src));
    return n;
}

NodePtr make_binary_op(PunctuatorId op, NodePtr lhs, NodePtr rhs,
                       const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BinaryOp;
    n->punct_id = op;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(lhs));
    n->children.push_back(std::move(rhs));
    return n;
}

NodePtr make_return(NodePtr expr, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::ReturnStmt;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    if (expr) n->children.push_back(std::move(expr));
    return n;
}

NodePtr make_if_return(NodePtr cond, bool ret_val, const Node& src) {
    auto then_blk = std::make_unique<Node>();
    then_blk->kind = NodeKind::Block;
    then_blk->start_loc = src.start_loc;
    then_blk->end_loc = src.end_loc;
    then_blk->children.push_back(make_return(make_bool_lit(ret_val, src), src));

    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IfStmt;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(cond));
    n->children.push_back(std::move(then_blk));
    return n;
}

// `this->field` for the synthesised member-method body.
NodePtr this_dot(std::string_view field, const Node& src) {
    return make_member_access(make_this_expr(src), field,
                              PunctuatorId::Arrow, src);
}

// `__lhs.field` for the synthesised non-member (friend) body.
NodePtr lhs_dot(std::string_view field, const Node& src) {
    return make_member_access(make_name_ref("__lhs", src), field,
                              PunctuatorId::Dot, src);
}

// `__rhs.field`.
NodePtr rhs_dot(std::string_view field, const Node& src) {
    return make_member_access(make_name_ref("__rhs", src), field,
                              PunctuatorId::Dot, src);
}

// LHS-side access for an op body — `this->field` for member synths,
// `__lhs.field` for friend (two-param) synths.
NodePtr lhs_access(bool friend_form, std::string_view field, const Node& src) {
    return friend_form ? lhs_dot(field, src) : this_dot(field, src);
}

// --- Array members ([class.compare.default]/6) ---------------------------
//
// The expanded list of subobjects replaces a member of array type by
// its elements, in increasing index order, recursively — so `T a[2][3]`
// is compared as its six `T`s. A member's ARRAY RANK (the number of
// `[N]` declarators, 0 for a non-array) decides whether a member's
// comparison is emitted as is or inside `rank` nested loops over its
// elements (`emit_member_compare`); comparing the member itself would
// compare the decayed POINTERS, i.e. the two objects' addresses.
using ArrayRanks = std::vector<std::pair<std::string_view, int>>;

int array_rank_of(const ArrayRanks& ranks, std::string_view field) {
    for (const auto& r : ranks) {
        if (r.first == field) return r.second;
    }
    return 0;
}

// A data member's declared type with its `cv` and array declarators
// peeled — the type of the elements a defaulted comparison compares —
// and the number of array declarators peeled on the way.
const Node* compared_element_type(const Node* t, int* rank = nullptr) {
    int r = 0;
    for (;;) {
        if (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (t && t->kind == NodeKind::ArrayType && !t->children.empty()) {
            t = t->children[0].get();
            ++r;
            continue;
        }
        break;
    }
    if (rank) *rank = r;
    return t;
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IntegerLit;
    n->int_value = v;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_subscript(NodePtr base, NodePtr index, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::SubscriptExpr;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(base));
    n->children.push_back(std::move(index));
    return n;
}

NodePtr make_sizeof(NodePtr operand, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::SizeofExpr;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(operand));
    return n;
}

// The loop index of array dimension `k` (`Node::text` is a view, so the
// names are literals).
std::string_view array_index_name(int k) {
    static constexpr std::array<std::string_view, 8> kNames = {
        "__i0", "__i1", "__i2", "__i3", "__i4", "__i5", "__i6", "__i7",
    };
    return kNames[static_cast<std::size_t>(k)];
}
constexpr int kMaxComparedArrayRank = 8;

// `base[__i0]…[__i(depth-1)]`, then `[0]` `zeros` more times.
NodePtr index_element(NodePtr base, int depth, int zeros, const Node& src) {
    for (int k = 0; k < depth; ++k) {
        base = make_subscript(std::move(base),
                              make_name_ref(array_index_name(k), src), src);
    }
    for (int k = 0; k < zeros; ++k) {
        base = make_subscript(std::move(base), make_int_lit(0, src), src);
    }
    return base;
}

// The comparison of ONE member of a defaulted comparison: `emit(into,
// L, R)` appends the statements comparing an element pair, each of `L`
// and `R` building a fresh copy of that pair's left / right operand.
// For a non-array member they are the member accesses themselves; for
// an array member of rank `n` the statements go inside `n` nested
//   for (decltype(sizeof 0) __iK = 0;
//        __iK < sizeof(x[__i0]…[__i(K-1)]) / sizeof(x[__i0]…[__i(K-1)][0]);
//        ++__iK) { … }
// over `x[__i0]…[__i(n-1)]` — the extent is spelled through `sizeof`
// of the member itself, so it names nothing a lookup in the operator's
// scope could find differently from the member's declaration. A
// `return` inside the loops ends the comparison exactly as it does for
// a scalar member.
using OperandFn = std::function<NodePtr()>;
using EmitFn = std::function<void(Node& into, const OperandFn& lhs,
                                  const OperandFn& rhs)>;

void emit_member_compare(Node& into, std::string_view field, int rank,
                         bool friend_form, const Node& src,
                         const EmitFn& emit) {
    if (rank > kMaxComparedArrayRank) rank = kMaxComparedArrayRank;
    std::function<void(Node&, int)> level = [&](Node& blk, int k) {
        if (k == rank) {
            emit(blk,
                 [&] { return index_element(lhs_access(friend_form, field, src),
                                            rank, 0, src); },
                 [&] { return index_element(rhs_dot(field, src), rank, 0,
                                            src); });
            return;
        }
        auto idx_ty = std::make_unique<Node>();
        idx_ty->kind = NodeKind::DecltypeExpr;
        idx_ty->start_loc = src.start_loc;
        idx_ty->end_loc = src.end_loc;
        idx_ty->children.push_back(make_sizeof(make_int_lit(0, src), src));
        auto init = std::make_unique<Node>();
        init->kind = NodeKind::VarDecl;
        init->start_loc = src.start_loc;
        init->end_loc = src.end_loc;
        init->children.push_back(std::move(idx_ty));
        init->children.push_back(make_name_ref(array_index_name(k), src));
        init->children.push_back(make_int_lit(0, src));

        NodePtr extent = make_binary_op(
            PunctuatorId::Slash,
            make_sizeof(index_element(lhs_access(friend_form, field, src), k,
                                      0, src), src),
            make_sizeof(index_element(lhs_access(friend_form, field, src), k,
                                      1, src), src),
            src);
        auto cond = std::make_unique<Node>();
        cond->kind = NodeKind::ExprStmt;
        cond->start_loc = src.start_loc;
        cond->end_loc = src.end_loc;
        cond->children.push_back(make_binary_op(
            PunctuatorId::Less, make_name_ref(array_index_name(k), src),
            std::move(extent), src));

        auto body = std::make_unique<Node>();
        body->kind = NodeKind::Block;
        body->start_loc = src.start_loc;
        body->end_loc = src.end_loc;
        level(*body, k + 1);

        auto loop = std::make_unique<Node>();
        loop->kind = NodeKind::ForStmt;
        loop->start_loc = src.start_loc;
        loop->end_loc = src.end_loc;
        loop->children.push_back(std::move(init));
        loop->children.push_back(std::move(cond));
        auto incr = std::make_unique<Node>();
        incr->kind = NodeKind::UnaryOp;
        incr->punct_id = PunctuatorId::PlusPlus;
        incr->start_loc = src.start_loc;
        incr->end_loc = src.end_loc;
        incr->children.push_back(make_name_ref(array_index_name(k), src));
        loop->children.push_back(std::move(incr));
        loop->children.push_back(std::move(body));
        blk.children.push_back(std::move(loop));
    };
    level(into, 0);
}

// --- Direct base class subobjects ([class.spaceship]/3, [class.eq]/3) ---
//
// The subobject list of a defaulted comparison is the direct base
// class subobjects in declaration order, THEN the members. A base is
// reached as `static_cast<const B&>(obj)`, `B` a copy of the base
// specifier's type, so a dependent `B<T>` is substituted with the body.

NodePtr make_unary_op(PunctuatorId op, NodePtr operand, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::UnaryOp;
    n->punct_id = op;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(operand));
    return n;
}

// `const B&` — the ReferenceType is stamped `&` (an unstamped one is
// undefined, CLAUDE.md landmine).
NodePtr make_const_ref_to(const Node& type, const Node& src) {
    auto qt = std::make_unique<Node>();
    qt->kind = NodeKind::QualifiedType;
    qt->keyword_id = KeywordId::Const;
    qt->start_loc = src.start_loc;
    qt->end_loc = src.end_loc;
    qt->children.push_back(deep_copy(type));
    auto rt = std::make_unique<Node>();
    rt->kind = NodeKind::ReferenceType;
    rt->punct_id = PunctuatorId::Amp;
    rt->start_loc = src.start_loc;
    rt->end_loc = src.end_loc;
    rt->children.push_back(std::move(qt));
    return rt;
}

// `static_cast<const B&>(obj)`.
NodePtr make_base_cast(const Node& base, NodePtr obj, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::NamedCast;
    n->keyword_id = KeywordId::StaticCast;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(make_const_ref_to(base, src));
    n->children.push_back(std::move(obj));
    return n;
}

// The left operand's base subobject: `static_cast<const B&>(*this)`
// for a member synth, `static_cast<const B&>(__lhs)` for a friend.
NodePtr lhs_base(bool friend_form, const Node& base, const Node& src) {
    NodePtr obj = friend_form
        ? make_name_ref("__lhs", src)
        : make_unary_op(PunctuatorId::Star, make_this_expr(src), src);
    return make_base_cast(base, std::move(obj), src);
}

NodePtr rhs_base(const Node& base, const Node& src) {
    return make_base_cast(base, make_name_ref("__rhs", src), src);
}

// `std::<fn>(args…)`.
NodePtr make_std_call(std::string_view fn, std::vector<NodePtr> args,
                      const Node& src) {
    auto callee = std::make_unique<Node>();
    callee->kind = NodeKind::QualifiedName;
    callee->start_loc = src.start_loc;
    callee->end_loc = src.end_loc;
    callee->children.push_back(make_name_ref("std", src));
    callee->children.push_back(make_name_ref(fn, src));
    auto al = std::make_unique<Node>();
    al->kind = NodeKind::ArgList;
    al->start_loc = src.start_loc;
    al->end_loc = src.end_loc;
    for (auto& a : args) al->children.push_back(std::move(a));
    auto call = std::make_unique<Node>();
    call->kind = NodeKind::CallExpr;
    call->start_loc = src.start_loc;
    call->end_loc = src.end_loc;
    call->children.push_back(std::move(callee));
    call->children.push_back(std::move(al));
    return call;
}

// `std::<cat>::<member>` as a QualifiedName (three NameRef slots).
NodePtr make_std_ordering(std::string_view cat, std::string_view member,
                          const Node& src) {
    auto qn = std::make_unique<Node>();
    qn->kind = NodeKind::QualifiedName;
    qn->start_loc = src.start_loc;
    qn->end_loc = src.end_loc;
    qn->children.push_back(make_name_ref("std", src));
    qn->children.push_back(make_name_ref(cat, src));
    qn->children.push_back(make_name_ref(member, src));
    return qn;
}

// `if (std::<pred>(__cb)) return <ret>;`
NodePtr make_cb_if_return(std::string_view pred, NodePtr ret,
                          const Node& src) {
    std::vector<NodePtr> args;
    args.push_back(make_name_ref("__cb", src));
    auto then_blk = std::make_unique<Node>();
    then_blk->kind = NodeKind::Block;
    then_blk->start_loc = src.start_loc;
    then_blk->end_loc = src.end_loc;
    then_blk->children.push_back(make_return(std::move(ret), src));
    auto ifs = std::make_unique<Node>();
    ifs->kind = NodeKind::IfStmt;
    ifs->start_loc = src.start_loc;
    ifs->end_loc = src.end_loc;
    ifs->children.push_back(make_std_call(pred, std::move(args), src));
    ifs->children.push_back(std::move(then_blk));
    return ifs;
}

// One base step of a three-way cascade, in its own block so every base
// reuses the one name:
//   { std::partial_ordering __cb = lhs_base <=> rhs_base;
//     <the step's returns> }
// The base is compared by its OWN `<=>` — the one [class.spaceship]/3
// asks for — so an `unordered` base (a NaN in a floating member) is a
// non-equivalent result like `less`, never "walk on". The relationals
// (`ret_fn` = `is_lt` & co.) return `ret_fn(__cb)` when
// `std::is_neq(__cb)` ([over.match.oper]/8: `(a <=> b) @ 0`, false for
// `unordered`); the `<=>` itself (`ret_fn` empty) maps `__cb` back
// onto its return type: `std::strong_ordering::less` / `::greater`,
// which every comparison category converts from, and — only when that
// type can be `partial_ordering` (`may_be_unordered`) —
// `std::partial_ordering::unordered`.
//
// `__cb` is SPELLED `std::partial_ordering`, never `auto`: every
// comparison category converts to it without loss, and a base with no
// usable `<=>` makes the `<=>` / relationals deleted
// ([class.spaceship]/2.2) — the init is then the interpreter's loud
// Placeholder, which traps when such an operator is CALLED and stays
// silent when it is not, while an `auto __cb` would leave every read of
// it untyped and reject the valid program under CPPLET_UNTYPED_STRICT.
//
// The same step compares a MEMBER whose type is not a builtin (`T v`,
// `P p`, an element of `P arr[2]` — `own_three_way_members`): its
// category is its own `<=>`'s, so it goes through that like a base.
// In a template the return type differs per instance (strong for
// `T = int`, partial for `T = double`), so `std::partial_ordering::
// unordered` would not convert to it in every instance: there
// (`reevaluate_unordered`) the unordered answer is the subobject's own
// `<=>` again, which converts to the common category it is part of. The
// same for an `auto` `<=>` over bases outside a template: the common
// category is not known here.
NodePtr make_three_way_step(const Node& lhs, const Node& rhs,
                            const Node& src, std::string_view ret_fn,
                            bool may_be_unordered, bool reevaluate_unordered) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;

    auto cb_ty = std::make_unique<Node>();
    cb_ty->kind = NodeKind::QualifiedName;
    cb_ty->start_loc = src.start_loc;
    cb_ty->end_loc = src.end_loc;
    cb_ty->children.push_back(make_name_ref("std", src));
    cb_ty->children.push_back(make_name_ref("partial_ordering", src));
    auto vd = std::make_unique<Node>();
    vd->kind = NodeKind::VarDecl;
    vd->start_loc = src.start_loc;
    vd->end_loc = src.end_loc;
    vd->children.push_back(std::move(cb_ty));
    vd->children.push_back(make_name_ref("__cb", src));
    vd->children.push_back(make_binary_op(PunctuatorId::Spaceship,
                                          deep_copy(lhs), deep_copy(rhs), src));
    blk->children.push_back(std::move(vd));

    if (!ret_fn.empty()) {
        std::vector<NodePtr> ret_args;
        ret_args.push_back(make_name_ref("__cb", src));
        blk->children.push_back(make_cb_if_return(
            "is_neq", make_std_call(ret_fn, std::move(ret_args), src), src));
        return blk;
    }
    blk->children.push_back(make_cb_if_return(
        "is_lt", make_std_ordering("strong_ordering", "less", src), src));
    blk->children.push_back(make_cb_if_return(
        "is_gt", make_std_ordering("strong_ordering", "greater", src), src));
    if (may_be_unordered) {
        blk->children.push_back(make_cb_if_return(
            "is_neq",
            reevaluate_unordered
                ? make_binary_op(PunctuatorId::Spaceship, deep_copy(lhs),
                                 deep_copy(rhs), src)
                : make_std_ordering("partial_ordering", "unordered", src),
            src));
    }
    return blk;
}

NodePtr make_base_three_way_step(const Node& base, bool friend_form,
                                 const Node& src,
                                 std::string_view ret_fn,
                                 bool may_be_unordered,
                                 bool reevaluate_unordered = false) {
    NodePtr lhs = lhs_base(friend_form, base, src);
    NodePtr rhs = rhs_base(base, src);
    return make_three_way_step(*lhs, *rhs, src, ret_fn, may_be_unordered,
                               reevaluate_unordered);
}

// `decltype(std::declval<const X&>() <=> std::declval<const X&>())`.
NodePtr make_declval(const Node& type, const Node& src);   // below
NodePtr make_three_way_result_operand(const Node& type, const Node& src) {
    return make_binary_op(PunctuatorId::Spaceship, make_declval(type, src),
                          make_declval(type, src), src);
}

// A class template's `auto` defaulted `<=>` returns the common
// comparison category of its subobjects' `<=>` ([class.spaceship]/2),
// which for a base or a member of a dependent type is known only per
// instance. Spelled as ONE `decltype` — `decltype(true ? (x1 <=> x1) :
// (true ? (x2 <=> x2) : …))`, each `xi` a `std::declval<const Xi&>()`:
// a conditional over two comparison categories has the weaker one's
// type ([expr.cond]/4: only the stronger converts to the weaker), which
// IS their common category. (An alias template over a dependent
// `decltype` is not typed at a call site of an instance yet; a bare
// `decltype` return is.) The builtin members' category `strong` is the
// identity of that fold and is left out; `partial` absorbs every other
// and never reaches here.
NodePtr make_common_category_decltype(const std::vector<const Node*>& types,
                                      const Node& src) {
    NodePtr expr;
    for (auto it = types.rbegin(); it != types.rend(); ++it) {
        NodePtr cur = make_three_way_result_operand(**it, src);
        if (!expr) {
            expr = std::move(cur);
            continue;
        }
        auto tern = std::make_unique<Node>();
        tern->kind = NodeKind::TernaryExpr;
        tern->start_loc = src.start_loc;
        tern->end_loc = src.end_loc;
        tern->children.push_back(make_bool_lit(true, src));
        tern->children.push_back(std::move(cur));
        tern->children.push_back(std::move(expr));
        expr = std::move(tern);
    }
    auto dt = std::make_unique<Node>();
    dt->kind = NodeKind::DecltypeExpr;
    dt->start_loc = src.start_loc;
    dt->end_loc = src.end_loc;
    dt->children.push_back(std::move(expr));
    return dt;
}

// `std::declval<const X&>()`.
NodePtr make_declval(const Node& type, const Node& src) {
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::QualifiedName;
    head->start_loc = src.start_loc;
    head->end_loc = src.end_loc;
    head->children.push_back(make_name_ref("std", src));
    head->children.push_back(make_name_ref("declval", src));
    auto targs = std::make_unique<Node>();
    targs->kind = NodeKind::TemplateArgList;
    targs->start_loc = src.start_loc;
    targs->end_loc = src.end_loc;
    targs->children.push_back(make_const_ref_to(type, src));
    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = src.start_loc;
    tid->end_loc = src.end_loc;
    tid->children.push_back(std::move(head));
    tid->children.push_back(std::move(targs));
    auto al = std::make_unique<Node>();
    al->kind = NodeKind::ArgList;
    al->start_loc = src.start_loc;
    al->end_loc = src.end_loc;
    auto call = std::make_unique<Node>();
    call->kind = NodeKind::CallExpr;
    call->start_loc = src.start_loc;
    call->end_loc = src.end_loc;
    call->children.push_back(std::move(tid));
    call->children.push_back(std::move(al));
    return call;
}

// `std::common_comparison_category_t<
//      decltype(std::declval<const B1&>() <=> std::declval<const B1&>()),
//      …, std::<member_cat>>`
// — [class.spaceship]/2: an `auto` defaulted `<=>` returns the common
// comparison category of every subobject's `<=>`. The members' part is
// still the builtin scheme's (`member_cat`); each base contributes the
// type its own `<=>` returns, so a base without a usable `<=>` leaves
// the return type unresolvable, as the deleted `<=>` it is.
NodePtr make_common_category_type(const std::vector<const Node*>& bases,
                                  std::string_view member_cat,
                                  const Node& src) {
    auto declval_of = [&](const Node& base) { return make_declval(base, src); };
    auto targs = std::make_unique<Node>();
    targs->kind = NodeKind::TemplateArgList;
    targs->start_loc = src.start_loc;
    targs->end_loc = src.end_loc;
    for (const Node* b : bases) {
        auto dt = std::make_unique<Node>();
        dt->kind = NodeKind::DecltypeExpr;
        dt->start_loc = src.start_loc;
        dt->end_loc = src.end_loc;
        dt->children.push_back(make_binary_op(PunctuatorId::Spaceship,
                                              declval_of(*b),
                                              declval_of(*b), src));
        targs->children.push_back(std::move(dt));
    }
    auto mcat = std::make_unique<Node>();
    mcat->kind = NodeKind::QualifiedName;
    mcat->start_loc = src.start_loc;
    mcat->end_loc = src.end_loc;
    mcat->children.push_back(make_name_ref("std", src));
    mcat->children.push_back(make_name_ref(member_cat, src));
    targs->children.push_back(std::move(mcat));
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::QualifiedName;
    head->start_loc = src.start_loc;
    head->end_loc = src.end_loc;
    head->children.push_back(make_name_ref("std", src));
    head->children.push_back(make_name_ref("common_comparison_category_t", src));
    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = src.start_loc;
    tid->end_loc = src.end_loc;
    tid->children.push_back(std::move(head));
    tid->children.push_back(std::move(targs));
    return tid;
}

// Build a `Block` body for the relational operator `op` over the
// given field-name list (in declaration order). Uses the
// if-return cascade from [class.spaceship]: for each member, if the
// strict-less holds in one direction we return true/false, else we
// keep walking; falling off the end means "neither strictly less".
//
// #1678 — "neither strictly less" is `equivalent` only under a total
// order. When the defaulted `<=>` is `partial_ordering` (some member
// is floating), a member pair that is neither `<` nor `>` and still
// `!=` (a NaN) makes the whole comparison `unordered` — the first
// non-equivalent member decides ([class.spaceship]/3) — and every
// relational operator answers false for `unordered`
// ([over.match.oper]/8: `(a <=> b) @ 0`). So a member named in
// `unordered_fields` gets that third check, ahead of the walk to the
// next one. Only a FLOATING BUILTIN member is named there (the members
// that make the category partial, `floating_field_names`): a class
// member keeps going through its own `<` alone — it may have `<=>`
// and no `==` at all, and `!=` on it would not even be a call.
bool names_field(const std::vector<std::string_view>& fields,
                 std::string_view field) {
    for (auto f : fields) {
        if (f == field) return true;
    }
    return false;
}

NodePtr build_relational_body(PunctuatorId op,
                              const std::vector<std::string_view>& fields,
                              const Node& src,
                              bool friend_form,
                              const std::vector<std::string_view>&
                                  unordered_fields,
                              const std::vector<const Node*>& bases,
                              const std::vector<std::string_view>&
                                  own_three_way_fields,
                              const ArrayRanks& arrays) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;

    // The base subobjects come first, each through its own `<=>`.
    std::string_view base_ret;
    switch (op) {
        case PunctuatorId::Less:         base_ret = "is_lt";   break;
        case PunctuatorId::LessEqual:    base_ret = "is_lteq"; break;
        case PunctuatorId::Greater:      base_ret = "is_gt";   break;
        case PunctuatorId::GreaterEqual: base_ret = "is_gteq"; break;
        default: break;
    }
    if (!base_ret.empty()) {
        for (const Node* b : bases) {
            blk->children.push_back(
                make_base_three_way_step(*b, friend_form, src, base_ret,
                                         /*may_be_unordered=*/true));
        }
    }

    // Map the requested op onto a "strict-less" comparator pair:
    //   <   : a < b  → true,  b < a → false, else → false.
    //   <=  : a < b  → true,  b < a → false, else → true.
    //   >   : b < a  → true,  a < b → false, else → false.
    //   >=  : b < a  → true,  a < b → false, else → true.
    auto less_chain = [&](bool swap_operands, bool tail_value) {
        for (auto field : fields) {
          emit_member_compare(*blk, field, array_rank_of(arrays, field),
                              friend_form, src,
                              [&](Node& into, const OperandFn& lhs_of,
                                  const OperandFn& rhs_of) {
            // A member whose category is its own `<=>`'s: through that
            // `<=>`, like a base.
            if (!base_ret.empty()
                && names_field(own_three_way_fields, field)) {
                NodePtr l = lhs_of();
                NodePtr r = rhs_of();
                into.children.push_back(make_three_way_step(
                    *l, *r, src, base_ret, /*may_be_unordered=*/true,
                    /*reevaluate_unordered=*/false));
                return;
            }
            // First check: a < b (or b < a if swapped) → return true.
            NodePtr lhs = swap_operands ? rhs_of() : lhs_of();
            NodePtr rhs = swap_operands ? lhs_of() : rhs_of();
            into.children.push_back(make_if_return(
                make_binary_op(PunctuatorId::Less,
                                std::move(lhs), std::move(rhs), src),
                true, src));
            // Second: the other direction → return false. If neither
            // strictly-less, fall through to the next field.
            NodePtr lhs2 = swap_operands ? lhs_of() : rhs_of();
            NodePtr rhs2 = swap_operands ? rhs_of() : lhs_of();
            into.children.push_back(make_if_return(
                make_binary_op(PunctuatorId::Less,
                                std::move(lhs2), std::move(rhs2), src),
                false, src));
            // Neither `<` nor `>` but `!=`: unordered → false.
            if (names_field(unordered_fields, field)) {
                into.children.push_back(make_if_return(
                    make_binary_op(PunctuatorId::NotEqual,
                                   lhs_of(), rhs_of(), src),
                    false, src));
            }
          });
        }
        blk->children.push_back(make_return(
            make_bool_lit(tail_value, src), src));
    };

    switch (op) {
        case PunctuatorId::Less:        less_chain(false, false); break;
        case PunctuatorId::LessEqual:   less_chain(false, true);  break;
        case PunctuatorId::Greater:     less_chain(true,  false); break;
        case PunctuatorId::GreaterEqual:less_chain(true,  true);  break;
        default: break;
    }
    return blk;
}

// CB-193 — Body builder for relational ops derived from a USER-BODY
// `<=>`. Per [class.spaceship], `a < b` rewrites to `(a <=> b) < 0`
// (and similarly for `>`, `<=`, `>=`). The user's `<=>` is called
// once, then compared to literal `0` via the comparison-category's
// `operator<(X, int)` overload set in `<compare>`.
//
// For friend form: `return (__lhs <=> __rhs) op 0;`
// For member form: `return (*this <=> __rhs) op 0;`
//
// The body never touches the class's fields directly — `fields` is
// not consulted here. The actual ordering logic lives in the user's
// `<=>` body, this just chains the comparison.
NodePtr build_relational_via_spaceship_body(PunctuatorId op,
                                             const Node& src,
                                             bool friend_form) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;

    // LHS of `<=>`: `__lhs` for friend, `*this` for member.
    NodePtr lhs;
    if (friend_form) {
        lhs = make_name_ref("__lhs", src);
    } else {
        // `*this` — UnaryOp Deref of ThisExpr.
        auto deref = std::make_unique<Node>();
        deref->kind = NodeKind::UnaryOp;
        deref->punct_id = PunctuatorId::Star;
        deref->start_loc = src.start_loc;
        deref->end_loc = src.end_loc;
        deref->children.push_back(make_this_expr(src));
        lhs = std::move(deref);
    }
    NodePtr rhs = make_name_ref("__rhs", src);

    // `<=>` call on (lhs, rhs).
    NodePtr ship = make_binary_op(PunctuatorId::Spaceship,
                                   std::move(lhs), std::move(rhs), src);

    // Literal `0` to compare against.
    auto zero = std::make_unique<Node>();
    zero->kind = NodeKind::IntegerLit;
    zero->int_value = 0;
    zero->start_loc = src.start_loc;
    zero->end_loc = src.end_loc;

    // `(ship) op 0` — outer comparison.
    NodePtr cmp = make_binary_op(op, std::move(ship),
                                  std::move(zero), src);

    blk->children.push_back(make_return(std::move(cmp), src));
    return blk;
}

// `==` / `!=` chain: pairwise compare each field; mismatch flips the
// running answer. Bodies built with explicit if-returns to avoid
// short-circuit IR shapes we can't always lower (`&&` chains of
// custom-typed operands aren't a regression risk this way).
NodePtr build_equality_body(bool is_eq,
                            const std::vector<std::string_view>& fields,
                            const Node& src,
                            bool friend_form,
                            const std::vector<const Node*>& bases,
                            const ArrayRanks& arrays) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;
    // [class.eq]/3: the base subobjects first, each through its own
    // `==` — `!(b == b')`, which needs no `!=` of the base.
    for (const Node* b : bases) {
        NodePtr eq = make_binary_op(PunctuatorId::Equal,
                                    lhs_base(friend_form, *b, src),
                                    rhs_base(*b, src), src);
        blk->children.push_back(make_if_return(
            make_unary_op(PunctuatorId::LogicalNot, std::move(eq), src),
            /*ret_val=*/!is_eq, src));
    }
    for (auto field : fields) {
        emit_member_compare(*blk, field, array_rank_of(arrays, field),
                            friend_form, src,
                            [&](Node& into, const OperandFn& lhs_of,
                                const OperandFn& rhs_of) {
            NodePtr cmp = make_binary_op(PunctuatorId::NotEqual, lhs_of(),
                                         rhs_of(), src);
            into.children.push_back(make_if_return(std::move(cmp),
                                                   /*ret_val=*/!is_eq, src));
        });
    }
    blk->children.push_back(make_return(
        make_bool_lit(is_eq, src), src));
    return blk;
}

// `if (cond) return <expr>;` — `make_if_return` with the bool literal
// swapped for an arbitrary expression (the shape stays whatever that
// helper builds).
NodePtr make_if_return_expr(NodePtr cond, NodePtr expr, const Node& src) {
    NodePtr ifs = make_if_return(std::move(cond), true, src);
    std::function<bool(Node&)> swap_ret;
    swap_ret = [&](Node& n) -> bool {
        if (n.kind == NodeKind::ReturnStmt && !n.children.empty()) {
            n.children[0] = std::move(expr);
            return true;
        }
        for (auto& c : n.children) {
            if (c && swap_ret(*c)) return true;
        }
        return false;
    };
    swap_ret(*ifs);
    return ifs;
}

// A data member a defaulted comparison compares: a variable member or a
// NAMED bit-field ([class.compare.default]/6 — the expanded list of
// subobjects is the base classes and the non-static data members; an
// unnamed bit-field is not a member, [class.bit]/2). The parser builds a named bit-field as `[type, name, width, init?]`
// and an unnamed one as `[type, width]` (rules/bit_field_decl.cpp), and
// a width may itself be a NameRef (`int : N;`, `int : pad;`), so for a
// bit-field the child COUNT is what tells the name from the width — as
// in scope_builder's `register_var_decl`.
bool named_field_like(const Node& c) {
    if (c.kind == NodeKind::BitFieldDecl) {
        return c.children.size() >= 3 && c.children[1]
            && c.children[1]->kind == NodeKind::NameRef;
    }
    return c.kind == NodeKind::VarDecl
        && c.children.size() >= 2 && c.children[1]
        && c.children[1]->kind == NodeKind::NameRef;
}

// True when any data member is a floating-point builtin, or an array
// of them (its elements are the subobjects compared) — the defaulted
// `<=>` then yields `std::partial_ordering` ([class.spaceship]/4: the
// common comparison category).
bool class_has_floating_field(const Node& body) {
    for (const auto& m : body.children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());  // #785
        if (!c || !named_field_like(*c)) continue;
        if (c->children.empty() || !c->children[0]) continue;
        const Node* t = compared_element_type(c->children[0].get());
        if (t && t->kind == NodeKind::BuiltinType
            && semantics::is_floating_type_keyword(t->keyword_id)) {
            return true;
        }
    }
    return false;
}

// The members an `auto` defaulted `<=>` compares through their own
// `<=>` (`make_three_way_step`), with the types of the elements
// compared: a member whose type is a name (`T v`, `P p`, `B<T> b`,
// `typename T::type t`, `decltype(…) d`), or an array of such (`P
// arr[2]`, element by element), has the category of that type's `<=>`
// — `TB<double>`'s `T v`, or a `P p` whose `P` holds a `double`, is
// partial, and the builtin `<` cascade answered `equivalent` for a
// NaN. A builtin, a pointer or a reference member, and an array of
// builtins or pointers, keeps the builtin scheme.
std::vector<std::pair<std::string_view, const Node*>>
own_three_way_members(const Node& body) {
    std::vector<std::pair<std::string_view, const Node*>> out;
    for (const auto& m : body.children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[0] || !c->children[1]
            || c->children[1]->kind != NodeKind::NameRef) {
            continue;
        }
        int rank = 0;
        const Node* t = compared_element_type(c->children[0].get(), &rank);
        if (!t) continue;
        switch (t->kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
        case NodeKind::DecltypeExpr:
            out.emplace_back(c->children[1]->text,
                             rank == 0 ? c->children[0].get() : t);
            break;
        default:
            break;
        }
    }
    return out;
}

// #1678 — the names of the members `class_has_floating_field` counts:
// the only members whose pair can be neither `<`, `>` nor `==` (a NaN)
// under this scheme, so the only ones the partial-ordering builders
// test with `!=`.
std::vector<std::string_view> floating_field_names(const Node& body) {
    std::vector<std::string_view> out;
    for (const auto& m : body.children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || !named_field_like(*c)) continue;
        if (c->children.size() < 2 || !c->children[0] || !c->children[1]
            || c->children[1]->kind != NodeKind::NameRef) {
            continue;
        }
        const Node* t = compared_element_type(c->children[0].get());
        if (t && t->kind == NodeKind::BuiltinType
            && semantics::is_floating_type_keyword(t->keyword_id)) {
            out.push_back(c->children[1]->text);
        }
    }
    return out;
}

// The array members' ranks (`ArrayRanks`): a member declared with `n`
// array declarators is compared as its elements, in `n` nested loops.
ArrayRanks array_member_ranks(const Node& body) {
    ArrayRanks out;
    for (const auto& m : body.children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[0] || !c->children[1]
            || c->children[1]->kind != NodeKind::NameRef) {
            continue;
        }
        int rank = 0;
        compared_element_type(c->children[0].get(), &rank);
        if (rank > 0) out.emplace_back(c->children[1]->text, rank);
    }
    return out;
}

// #760 — the BODY of a defaulted `operator<=>` itself. The relational
// siblings never needed it (they compare the fields directly, see
// `build_relational_body`), so a direct `a <=> b` reached the
// interpreter as a call to a body-less function. [class.spaceship]/3:
// compare the members in declaration order, return the first
// non-equivalent result, `equivalent` when all agree. Spelled through
// `<` so that class-typed members work the same way the siblings do.
// #1678: under `partial_ordering` a member pair that is neither `<`
// nor `>` but `!=` (a NaN) is `unordered`, which is non-equivalent and
// so the answer — not a reason to walk on; the synthesized three-way
// comparison of [class.spaceship]/1 for `partial_ordering` spells the
// same `==` / `<` / `>` / unordered cascade. As in
// `build_relational_body`, only a member named in `unordered_fields`
// (a floating builtin) gets the `!=` test.
NodePtr build_spaceship_body(const std::vector<std::string_view>& fields,
                             const Node& src, bool friend_form,
                             std::string_view cat,
                             const std::vector<std::string_view>&
                                 unordered_fields,
                             const std::vector<const Node*>& bases,
                             bool ret_may_be_partial,
                             const std::vector<std::string_view>&
                                 own_three_way_fields,
                             bool reevaluate_unordered,
                             const ArrayRanks& arrays) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;
    // The base subobjects first: the first non-equivalent `<=>` of a
    // base is the answer, converted to the return type.
    for (const Node* b : bases) {
        blk->children.push_back(
            make_base_three_way_step(*b, friend_form, src, /*ret_fn=*/{},
                                     ret_may_be_partial,
                                     reevaluate_unordered));
    }
    for (auto field : fields) {
      emit_member_compare(*blk, field, array_rank_of(arrays, field),
                          friend_form, src,
                          [&](Node& into, const OperandFn& lhs_of,
                              const OperandFn& rhs_of) {
        if (names_field(own_three_way_fields, field)) {
            NodePtr l = lhs_of();
            NodePtr r = rhs_of();
            into.children.push_back(make_three_way_step(
                *l, *r, src, /*ret_fn=*/{}, ret_may_be_partial,
                reevaluate_unordered));
            return;
        }
        into.children.push_back(make_if_return_expr(
            make_binary_op(PunctuatorId::Less, lhs_of(), rhs_of(), src),
            make_std_ordering(cat, "less", src), src));
        into.children.push_back(make_if_return_expr(
            make_binary_op(PunctuatorId::Less, rhs_of(), lhs_of(), src),
            make_std_ordering(cat, "greater", src), src));
        if (cat == "partial_ordering"
            && names_field(unordered_fields, field)) {
            into.children.push_back(make_if_return_expr(
                make_binary_op(PunctuatorId::NotEqual, lhs_of(), rhs_of(),
                               src),
                make_std_ordering(cat, "unordered", src), src));
        }
      });
    }
    blk->children.push_back(
        make_return(make_std_ordering(cat, "equivalent", src), src));
    return blk;
}

// True when `type` spells `std::strong_ordering` or
// `std::weak_ordering` (its last name component) — a comparison
// category with no `unordered`.
bool names_total_ordering(const Node* type) {
    if (!type) return false;
    const Node* last = type;
    if (type->kind == NodeKind::QualifiedName) {
        if (type->children.empty() || !type->children.back()) return false;
        last = type->children.back().get();
    }
    return last->kind == NodeKind::NameRef
        && (last->text == "strong_ordering" || last->text == "weak_ordering");
}

// Build a `ParamList` that mirrors the source `<=>`'s param shape.
// For member form (single source param), produces one ParamDecl named
// `__rhs`. For friend form (two source params), produces two
// ParamDecls named `__lhs` and `__rhs`. The types are copied from the
// source params verbatim.
NodePtr build_synth_param_list(const Node& source_paramlist,
                               bool friend_form, const Node& src) {
    auto pl = std::make_unique<Node>();
    pl->kind = NodeKind::ParamList;
    pl->start_loc = src.start_loc;
    pl->end_loc = src.end_loc;
    auto emit_param = [&](const Node& src_pd, std::string_view name_text) {
        if (src_pd.children.empty()) return;
        auto pd = std::make_unique<Node>();
        pd->kind = NodeKind::ParamDecl;
        pd->start_loc = src.start_loc;
        pd->end_loc = src.end_loc;
        pd->children.push_back(deep_copy(*src_pd.children[0]));   // type
        pd->children.push_back(make_name_ref(name_text, src));    // name
        pl->children.push_back(std::move(pd));
    };
    if (friend_form) {
        if (source_paramlist.children.size() >= 2
            && source_paramlist.children[0]
            && source_paramlist.children[0]->kind == NodeKind::ParamDecl
            && source_paramlist.children[1]
            && source_paramlist.children[1]->kind == NodeKind::ParamDecl) {
            emit_param(*source_paramlist.children[0], "__lhs");
            emit_param(*source_paramlist.children[1], "__rhs");
        }
    } else {
        if (!source_paramlist.children.empty()
            && source_paramlist.children[0]
            && source_paramlist.children[0]->kind == NodeKind::ParamDecl) {
            emit_param(*source_paramlist.children[0], "__rhs");
        }
    }
    return pl;
}

// Generate a `FuncDef` for one synthesised comparison operator. The
// body comes from the op-specific builders above; the param list is
// rewritten so the body can address the right-hand side via the
// stable name `__rhs` (and `__lhs` for non-member friend synths).
// CB-193 — when `via_user_spaceship` is set, the relational op
// bodies route through `(*this <=> rhs) op 0` (or `(__lhs <=> __rhs)
// op 0` for friends) instead of walking `fields`. `==` / `!=`
// aren't synthesised in this mode — see is_user_spaceship_decl.
NodePtr synth_comparison_def(const Node& source, PunctuatorId op,
                             const std::vector<std::string_view>& fields,
                             bool friend_form,
                             bool via_user_spaceship = false,
                             const std::vector<std::string_view>&
                                 unordered_fields = {},
                             const std::vector<const Node*>& bases = {},
                             const std::vector<std::string_view>&
                                 own_three_way_fields = {},
                             const ArrayRanks& arrays = {}) {
    auto rep = std::make_unique<Node>();
    rep->kind = NodeKind::FuncDef;
    rep->start_loc = source.start_loc;
    rep->end_loc = source.end_loc;
    rep->keyword_id = friend_form ? KeywordId::Invalid
                                  : source.keyword_id; // const passthrough only for members.
    rep->is_defaulted = false;

    auto ret = std::make_unique<Node>();
    ret->kind = NodeKind::BuiltinType;
    ret->keyword_id = KeywordId::Bool;
    ret->start_loc = source.start_loc;
    ret->end_loc = source.end_loc;
    rep->children.push_back(std::move(ret));

    auto name = std::make_unique<Node>();
    name->kind = NodeKind::OperatorName;
    name->punct_id = op;
    name->start_loc = source.start_loc;
    name->end_loc = source.end_loc;
    rep->children.push_back(std::move(name));

    if (source.children.size() >= 3 && source.children[2]) {
        rep->children.push_back(build_synth_param_list(
            *source.children[2], friend_form, source));
    } else {
        auto pl = std::make_unique<Node>();
        pl->kind = NodeKind::ParamList;
        pl->start_loc = source.start_loc;
        pl->end_loc = source.end_loc;
        rep->children.push_back(std::move(pl));
    }

    NodePtr body;
    switch (op) {
        case PunctuatorId::Less:
        case PunctuatorId::LessEqual:
        case PunctuatorId::Greater:
        case PunctuatorId::GreaterEqual:
            body = via_user_spaceship
                ? build_relational_via_spaceship_body(op, source, friend_form)
                : build_relational_body(op, fields, source, friend_form,
                                        unordered_fields, bases,
                                        own_three_way_fields, arrays);
            break;
        case PunctuatorId::Equal:
            body = build_equality_body(true, fields, source, friend_form,
                                       bases, arrays);
            break;
        case PunctuatorId::NotEqual:
            body = build_equality_body(false, fields, source, friend_form,
                                       bases, arrays);
            break;
        default:
            body = std::make_unique<Node>();
            body->kind = NodeKind::Block;
            body->start_loc = source.start_loc;
            body->end_loc = source.end_loc;
            break;
    }
    rep->children.push_back(std::move(body));
    return rep;
}

// Collect data-member field names from a ClassBody, in declaration
// order. Only own VarDecl / named BitFieldDecl children count.
// Class-typed members are included by name; recursive comparison
// would invoke the member's own `<` / `==`.
std::vector<std::string_view> collect_field_names(const Node& body) {
    std::vector<std::string_view> out;
    for (const auto& m : body.children) {
        // #785 — a `mutable` / `alignas` member is wrapped in a
        // DeclModifierList; a static one is not compared.
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || !named_field_like(*c)) continue;
        if (c->children.size() < 2 || !c->children[1]) continue;
        if (c->children[1]->kind != NodeKind::NameRef) continue;
        out.push_back(c->children[1]->text);
    }
    return out;
}

// The operators that a class body declares by name, friends and templates included.
std::vector<PunctuatorId> declared_operators(const Node& body) {
    std::vector<PunctuatorId> out;
    for (const auto& m : body.children) {
        const Node* c = m ? unwrap_modifier_list(*m) : nullptr;
        if (c && c->kind == NodeKind::TemplateDecl) {
            c = template_wrapped_decl(*c);
            if (c) c = unwrap_modifier_list(*c);
        }
        if (c && (c->kind == NodeKind::FuncDecl || c->kind == NodeKind::FuncDef) && c->children.size() > 1
            && c->children[1] && c->children[1]->kind == NodeKind::OperatorName) out.push_back(c->children[1]->punct_id);
    }
    return out;
}

void process_class_body(Node& body, const std::vector<const Node*>& bases,
                        bool in_template) {
    std::vector<std::size_t> spaceship_positions;
    std::vector<std::size_t> user_spaceship_positions;
    std::vector<std::size_t> equality_only_positions;
    for (std::size_t k = 0; k < body.children.size(); ++k) {
        const Node* c = body.children[k].get();
        if (!c) continue;
        if (is_spaceship_decl(*c)) {
            spaceship_positions.push_back(k);
        } else if (is_user_spaceship_decl(*c) && !takes_an_object_by_value(*c)) {
            user_spaceship_positions.push_back(k);
        } else if (is_equality_default_decl(*c)) {
            equality_only_positions.push_back(k);
        }
    }
    // A defaulted `<=>` alongside a defaulted `==` — the C++20 idiom
    // for "ordering is defaulted, but equality can be cheaper".
    //
    // CB-94 used to drop the equality-only path here, on the reasoning
    // that the `<=>` path's synthesised `==` covers it. It does not,
    // and the difference is exactly the two paths' splice policy: the
    // `<=>` loop INSERTS its six operators after the source decl and
    // leaves the user's `==` where it is, while the equality-only loop
    // REPLACES the user's decl with the synthesised body. So dropping
    // the equality path left the user's `= default` `==` in the class
    // with no body at all, sitting ahead of the synthesised one in
    // declaration order — and the member picker landed on the empty
    // one, which answers TRUE for every pair (#897).
    //
    // Keep both paths and divide the work instead: the equality path
    // gives the user's `==` its body (and derives `!=` from it), and
    // the `<=>` path drops `==`/`!=` from its six so no duplicate
    // comes back. That split is also what [class.compare.default]
    // describes — an explicitly-defaulted `==` is defined as
    // memberwise equality in its own right, not as a by-product of
    // the ordering.
    const bool spaceship_skips_equality =
        !spaceship_positions.empty() && !equality_only_positions.empty();
    if (spaceship_positions.empty()
        && user_spaceship_positions.empty()
        && equality_only_positions.empty()) return;

    const std::vector<std::string_view> fields = collect_field_names(body);
    const ArrayRanks arrays = array_member_ranks(body);

    // Six derived operators per [class.spaceship]/3. Order chosen to
    // give the symbol-table dump a deterministic layout when each
    // synth shares its source loc.
    static constexpr std::array<PunctuatorId, 6> kOps = {
        PunctuatorId::Less,
        PunctuatorId::LessEqual,
        PunctuatorId::Greater,
        PunctuatorId::GreaterEqual,
        PunctuatorId::Equal,
        PunctuatorId::NotEqual,
    };

    // ...minus `==`/`!=` when the user spelled a defaulted `==` of
    // their own: those two come from the equality-only path below,
    // which is the one that can give the user's decl a body. Without
    // the skip the duplicate would come straight back. When the user
    // wrote no `==`, this is `kOps` element-for-element, so every
    // existing golden is untouched.
    // ...and minus what the class declares itself, as a member or a friend: a defaulted `<=>`
    // declares no `==` then ([class.compare.default]/5), and of the others none is a function of
    // the program. An expression that the declared one does not take is rewritten where it stands.
    const std::vector<PunctuatorId> written = declared_operators(body);
    const auto is_written = [&](PunctuatorId op) {
        return std::find(written.begin(), written.end(), op) != written.end();
    };
    // `a != b` is `!(a == b)` without a `!=` of the class. One that is made hides that of a base.
    const bool makes_not_equal = !is_written(PunctuatorId::NotEqual) && bases.empty();
    std::vector<PunctuatorId> spaceship_ops;
    spaceship_ops.reserve(kOps.size());
    for (PunctuatorId op : kOps) {
        if (is_written(op) || (op == PunctuatorId::NotEqual && (!makes_not_equal || is_written(PunctuatorId::Equal)))) continue;
        if (spaceship_skips_equality
            && (op == PunctuatorId::Equal || op == PunctuatorId::NotEqual)) {
            continue;
        }
        spaceship_ops.push_back(op);
    }

    auto make_modifier_kw = [](KeywordId kw_id, const Node& src) {
        auto kw = std::make_unique<Node>();
        kw->kind = NodeKind::TokenKw;
        kw->keyword_id = kw_id;
        kw->start_loc = src.start_loc;
        kw->end_loc = src.end_loc;
        return kw;
    };

    for (auto it = spaceship_positions.rbegin();
         it != spaceship_positions.rend(); ++it) {
        const std::size_t pos = *it;
        const Node& outer = *body.children[pos];
        const Node& src = *unwrap_modifier_list(outer);
        const bool propagate_constexpr = source_is_constexpr(outer);
        const bool friend_form = source_is_friend(outer);
        const bool partial = class_has_floating_field(body);
        const std::vector<std::string_view> unordered_fields =
            floating_field_names(body);
        // An `auto` `<=>`'s category is the common one over the
        // subobjects, and a class-type member's is its own `<=>`'s (see
        // `own_three_way_members`): those members, and the bases, go
        // through their own `<=>`. In a class template the return type
        // is spelled so that it is computed after substitution.
        const bool auto_spaceship = src.children.size() >= 1
            && src.children[0]
            && src.children[0]->kind == NodeKind::BuiltinType
            && src.children[0]->keyword_id == KeywordId::Auto;
        const auto own_members = auto_spaceship
            ? own_three_way_members(body)
            : std::vector<std::pair<std::string_view, const Node*>>{};
        std::vector<std::string_view> own_fields;
        for (const auto& m : own_members) own_fields.push_back(m.first);
        for (std::size_t i = 0; i < spaceship_ops.size(); ++i) {
            NodePtr synth = synth_comparison_def(src, spaceship_ops[i], fields,
                                                  friend_form,
                                                  /*via_user_spaceship=*/false,
                                                  unordered_fields, bases,
                                                  own_fields, arrays);
            synth->start_loc.column += i + 1;
            NodePtr to_insert = std::move(synth);
            if (propagate_constexpr || friend_form) {
                auto wrap = std::make_unique<Node>();
                wrap->kind = NodeKind::DeclModifierList;
                wrap->start_loc = to_insert->start_loc;
                wrap->end_loc = to_insert->end_loc;
                if (friend_form) {
                    wrap->children.push_back(
                        make_modifier_kw(KeywordId::Friend, *to_insert));
                }
                if (propagate_constexpr) {
                    wrap->children.push_back(
                        make_modifier_kw(KeywordId::Constexpr, *to_insert));
                }
                wrap->children.push_back(std::move(to_insert));
                to_insert = std::move(wrap);
            }
            body.children.insert(body.children.begin() + pos + 1 + i,
                                 std::move(to_insert));
        }
        // #760 — the defaulted `<=>` itself: turn the declaration into
        // a definition with the memberwise body, name its parameters
        // the way the siblings' bodies expect (`__rhs` / `__lhs`), and
        // pin an `auto` return type to the comparison category.
        Node* mut_outer = body.children[pos].get();
        Node* mut_src = mut_outer;
        if (mut_src && mut_src->kind == NodeKind::DeclModifierList) {
            mut_src = nullptr;
            for (auto& c : mut_outer->children) {
                if (c && (c->kind == NodeKind::FuncDecl
                          || c->kind == NodeKind::FuncDef)) {
                    mut_src = c.get();
                }
            }
        }
        if (mut_src && mut_src->is_defaulted
            && mut_src->children.size() >= 3 && mut_src->children[2]
            && mut_src->children[2]->kind == NodeKind::ParamList) {
            const std::string_view cat =
                partial ? "partial_ordering" : "strong_ordering";
            mut_src->children[2] = build_synth_param_list(
                *mut_src->children[2], friend_form, *mut_src);
            const bool auto_ret = mut_src->children[0]
                && mut_src->children[0]->kind == NodeKind::BuiltinType
                && mut_src->children[0]->keyword_id == KeywordId::Auto;
            // Can the return type be `partial_ordering`, i.e. hold a
            // base's or a member's `unordered`? An `auto` one is the
            // common category over them (see below), so yes; a spelled
            // `strong_ordering` / `weak_ordering` cannot.
            const bool per_instance_category = auto_ret && in_template
                && !partial && (!bases.empty() || !own_members.empty());
            const bool ret_may_be_partial = auto_ret
                ? !bases.empty() || !own_members.empty() || partial
                : !names_total_ordering(mut_src->children[0].get());
            if (auto_ret) {
                auto ret = std::make_unique<Node>();
                ret->kind = NodeKind::QualifiedName;
                ret->start_loc = mut_src->start_loc;
                ret->end_loc = mut_src->end_loc;
                ret->children.push_back(make_name_ref("std", *mut_src));
                ret->children.push_back(make_name_ref(cat, *mut_src));
                // With bases the category is the common one over the
                // bases' `<=>` too ([class.spaceship]/2). In a template
                // a floating builtin member makes it `partial_ordering`
                // whatever the rest is; otherwise it is computed per
                // instance by `make_common_category_decltype` over the
                // bases and the `own_three_way_members` — an alias
                // template over a dependent `decltype` (`std::
                // common_comparison_category_t<…>`) is not typed at a
                // call site of an instance yet, a bare `decltype` is.
                // Outside a template the members' and bases' types are
                // known here, and `common_comparison_category_t` over
                // them (and `cat`, the builtin members') is typed.
                std::vector<const Node*> types(bases.begin(), bases.end());
                for (const auto& m : own_members) types.push_back(m.second);
                if (per_instance_category) {
                    mut_src->children[0] =
                        make_common_category_decltype(types, *mut_src);
                } else {
                    mut_src->children[0] = types.empty() || in_template
                        ? std::move(ret)
                        : make_common_category_type(types, cat, *mut_src);
                }
            }
            while (mut_src->children.size() > 3) mut_src->children.pop_back();
            mut_src->children.push_back(
                build_spaceship_body(fields, *mut_src, friend_form, cat,
                                     unordered_fields, bases,
                                     ret_may_be_partial, own_fields,
                                     /*reevaluate_unordered=*/
                                     per_instance_category
                                         || !own_members.empty()
                                         || (auto_ret && !partial && !bases.empty()),
                                     arrays));
            mut_src->kind = NodeKind::FuncDef;
            mut_src->is_defaulted = false;
        }
    }

    // CB-193 — user-body `<=>`. Synthesise the four relational ops
    // (`<`, `>`, `<=`, `>=`) that route through the user's `<=>`:
    // `a < b` ↔ `(a <=> b) < 0` per [class.spaceship]. `==`/`!=`
    // are NOT generated here — the standard only auto-derives them
    // when `<=>` is `= default`, which routes through the loop
    // above. The user must spell `==` separately if needed.
    //
    // Skip the synthesis when the class body ALREADY defines any of
    // the four relational ops directly — the comparison-category
    // types in `<compare>` (partial_ordering / weak_ordering /
    // strong_ordering) spell their `operator<(X, int)` etc. as
    // explicit friend bodies alongside `operator<=>(X, int)`, and
    // auto-deriving on top would create signature-duplicate
    // overload pairs the picker has to disambiguate. The check
    // looks for ANY `operator<`/`>`/`<=`/`>=` declaration in the
    // class body, not just same-signature; users who wrote one
    // relational op typically wrote them all, so the
    // conservative skip avoids the cycle entirely.
    static constexpr std::array<PunctuatorId, 4> kRelOps = {
        PunctuatorId::Less,
        PunctuatorId::LessEqual,
        PunctuatorId::Greater,
        PunctuatorId::GreaterEqual,
    };
    auto class_has_relational_op = [](const Node& cb) {
        for (const auto& c : cb.children) {
            if (!c) continue;
            const Node* inner = unwrap_modifier_list(*c);
            if (!inner) continue;
            if (inner->kind != NodeKind::FuncDecl
                && inner->kind != NodeKind::FuncDef) continue;
            if (inner->children.size() < 2) continue;
            const Node& nm = *inner->children[1];
            if (nm.kind != NodeKind::OperatorName) continue;
            switch (nm.punct_id) {
                case PunctuatorId::Less:
                case PunctuatorId::LessEqual:
                case PunctuatorId::Greater:
                case PunctuatorId::GreaterEqual:
                    return true;
                default: break;
            }
        }
        return false;
    };
    const bool skip_user_spaceship_synth = class_has_relational_op(body);
    if (skip_user_spaceship_synth) user_spaceship_positions.clear();
    for (auto it = user_spaceship_positions.rbegin();
         it != user_spaceship_positions.rend(); ++it) {
        const std::size_t pos = *it;
        const Node& outer = *body.children[pos];
        const Node& src = *unwrap_modifier_list(outer);
        const bool propagate_constexpr = source_is_constexpr(outer);
        const bool friend_form = source_is_friend(outer);
        for (std::size_t i = 0; i < kRelOps.size(); ++i) {
            NodePtr synth = synth_comparison_def(src, kRelOps[i],
                                                  /*fields=*/{},
                                                  friend_form,
                                                  /*via_user_spaceship=*/true);
            synth->start_loc.column += i + 1;
            NodePtr to_insert = std::move(synth);
            if (propagate_constexpr || friend_form) {
                auto wrap = std::make_unique<Node>();
                wrap->kind = NodeKind::DeclModifierList;
                wrap->start_loc = to_insert->start_loc;
                wrap->end_loc = to_insert->end_loc;
                if (friend_form) {
                    wrap->children.push_back(
                        make_modifier_kw(KeywordId::Friend, *to_insert));
                }
                if (propagate_constexpr) {
                    wrap->children.push_back(
                        make_modifier_kw(KeywordId::Constexpr, *to_insert));
                }
                wrap->children.push_back(std::move(to_insert));
                to_insert = std::move(wrap);
            }
            body.children.insert(body.children.begin() + pos + 1 + i,
                                 std::move(to_insert));
        }
    }

    // The indices above were captured before either synthesis loop
    // ran, and both loops INSERT into `body.children` — so a `==`
    // declared after a `<=>` has moved by now. Re-scan for it. The
    // synthesised `==` this loop is about to produce cannot be
    // mistaken for the source: `is_equality_default_decl` requires
    // `is_defaulted`, which only the user's decl carries.
    if (!equality_only_positions.empty()) {
        equality_only_positions.clear();
        for (std::size_t k = 0; k < body.children.size(); ++k) {
            const Node* c = body.children[k].get();
            if (c && is_equality_default_decl(*c)) {
                equality_only_positions.push_back(k);
            }
        }
    }

    // Defaulted `==`, with or without a sibling `<=>`. Synthesise the
    // `==` body and the matching `!=` op; the first synth REPLACES
    // the source decl, which is the whole reason this path has to run
    // even when a defaulted `<=>` is present. CB-94, #897.
    for (auto it = equality_only_positions.rbegin();
         it != equality_only_positions.rend(); ++it) {
        const std::size_t pos = *it;
        const Node& outer = *body.children[pos];
        // Take an owned deep copy of the source FuncDecl so the
        // synth_comparison_def calls below have a stable reference
        // even after we splice the first synth into body.children
        // (replacing the original outer's slot). Same trick the
        // spaceship loop avoids by inserting AFTER rather than
        // replacing.
        NodePtr src_copy = deep_copy(*unwrap_modifier_list(outer));
        const Node& src = *src_copy;
        const bool propagate_constexpr = source_is_constexpr(outer);
        const bool friend_form = source_is_friend(outer);
        // Generate `==` and `!=` only — no relational derivation
        // without a `<=>` source per [class.compare.default]/3.
        // First synth REPLACES the source defaulted-`==` decl
        // (otherwise the body-less original would coexist with
        // the synthesised body, and the member picker — iterating
        // in declaration order — could land on the empty one).
        // Second synth (`!=`) inserts after.
        const std::array<PunctuatorId, 2> kEqOps = {
            PunctuatorId::Equal,
            PunctuatorId::NotEqual,
        };
        for (std::size_t i = 0; i < kEqOps.size(); ++i) {
            if (i && !makes_not_equal) continue;
            NodePtr synth = synth_comparison_def(src, kEqOps[i], fields,
                                                  friend_form,
                                                  /*via_user_spaceship=*/false,
                                                  /*unordered_fields=*/{},
                                                  bases,
                                                  /*own_three_way_fields=*/{},
                                                  arrays);
            synth->start_loc.column += i + 1;
            NodePtr to_insert = std::move(synth);
            if (propagate_constexpr || friend_form) {
                auto wrap = std::make_unique<Node>();
                wrap->kind = NodeKind::DeclModifierList;
                wrap->start_loc = to_insert->start_loc;
                wrap->end_loc = to_insert->end_loc;
                if (friend_form) {
                    wrap->children.push_back(
                        make_modifier_kw(KeywordId::Friend, *to_insert));
                }
                if (propagate_constexpr) {
                    wrap->children.push_back(
                        make_modifier_kw(KeywordId::Constexpr, *to_insert));
                }
                wrap->children.push_back(std::move(to_insert));
                to_insert = std::move(wrap);
            }
            if (i == 0) {
                body.children[pos] = std::move(to_insert);
            } else {
                body.children.insert(body.children.begin() + pos + i,
                                     std::move(to_insert));
            }
        }
    }
}

// The type nodes of the direct base specifiers next to a ClassBody
// (`parent` is the class head that owns it), in declaration order. A
// pack expansion base (`: Ts...`, a PackExpansion around its BaseSpec)
// names no single subobject here, so it is left out.
std::vector<const Node*> direct_base_types(const Node* parent) {
    std::vector<const Node*> out;
    if (!parent) return out;
    auto add = [&](const Node& bs) {
        if (bs.kind != NodeKind::BaseSpec) return;
        if (bs.children.empty() || !bs.children[0]) return;
        out.push_back(bs.children[0].get());
    };
    for (const auto& ch : parent->children) {
        if (!ch) continue;
        if (ch->kind == NodeKind::BaseSpec) {
            add(*ch);
        } else if (ch->kind == NodeKind::BaseSpecList) {
            for (const auto& bs : ch->children) {
                if (bs) add(*bs);
            }
        }
    }
    return out;
}

void walk(Node& n, const Node* parent, bool in_template) {
    in_template = in_template || n.kind == NodeKind::TemplateDecl;
    if (n.kind == NodeKind::ClassBody) {
        process_class_body(n, direct_base_types(parent), in_template);
    }
    for (auto& c : n.children) {
        if (c) walk(*c, &n, in_template);
    }
}

}  // namespace

void derive_comparison_ops(Node& root) {
    walk(root, nullptr, false);
}

bool is_derived_comparison(const Node& fn) {
    if (fn.kind != NodeKind::FuncDef || fn.children.size() < 3 || !fn.children[1] || !fn.children[2]) return false;
    const Node& params = *fn.children[2];
    if (fn.children[1]->kind != NodeKind::OperatorName || params.children.empty() || !params.children.back()) return false;
    // The name that `build_synth_param_list` gives the right operand.
    const Node& rhs = *params.children.back();
    return rhs.children.size() > 1 && rhs.children[1] && rhs.children[1]->kind == NodeKind::NameRef
        && rhs.children[1]->text == "__rhs";
}
