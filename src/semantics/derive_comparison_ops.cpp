#include <functional>
#include "semantics/builtin_kinds.h"
#include "semantics/derive_comparison_ops.h"

#include "semantics/ast_helpers.h"
#include "parser/ast.h"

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
                                  unordered_fields) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;

    auto lhs_of = [&](std::string_view field) {
        return lhs_access(friend_form, field, src);
    };

    // Map the requested op onto a "strict-less" comparator pair:
    //   <   : a < b  → true,  b < a → false, else → false.
    //   <=  : a < b  → true,  b < a → false, else → true.
    //   >   : b < a  → true,  a < b → false, else → false.
    //   >=  : b < a  → true,  a < b → false, else → true.
    auto less_chain = [&](bool swap_operands, bool tail_value) {
        for (auto field : fields) {
            // First check: a < b (or b < a if swapped) → return true.
            NodePtr lhs = swap_operands ? rhs_dot(field, src)
                                         : lhs_of(field);
            NodePtr rhs = swap_operands ? lhs_of(field)
                                         : rhs_dot(field, src);
            blk->children.push_back(make_if_return(
                make_binary_op(PunctuatorId::Less,
                                std::move(lhs), std::move(rhs), src),
                true, src));
            // Second: the other direction → return false. If neither
            // strictly-less, fall through to the next field.
            NodePtr lhs2 = swap_operands ? lhs_of(field)
                                          : rhs_dot(field, src);
            NodePtr rhs2 = swap_operands ? rhs_dot(field, src)
                                          : lhs_of(field);
            blk->children.push_back(make_if_return(
                make_binary_op(PunctuatorId::Less,
                                std::move(lhs2), std::move(rhs2), src),
                false, src));
            // Neither `<` nor `>` but `!=`: unordered → false.
            if (names_field(unordered_fields, field)) {
                blk->children.push_back(make_if_return(
                    make_binary_op(PunctuatorId::NotEqual,
                                   lhs_of(field), rhs_dot(field, src), src),
                    false, src));
            }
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
                            bool friend_form) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;
    for (auto field : fields) {
        NodePtr cmp = make_binary_op(PunctuatorId::NotEqual,
                                      lhs_access(friend_form, field, src),
                                      rhs_dot(field, src), src);
        blk->children.push_back(make_if_return(std::move(cmp),
                                                /*ret_val=*/!is_eq, src));
    }
    blk->children.push_back(make_return(
        make_bool_lit(is_eq, src), src));
    return blk;
}

// Build a `ParamList` that mirrors the source `<=>`'s param shape.
// For member form (single source param), produces one ParamDecl named
// `__rhs`. For friend form (two source params), produces two
// ParamDecls named `__lhs` and `__rhs`. The types are copied from the
// source params verbatim.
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

// True when any data member is a floating-point builtin — the
// defaulted `<=>` then yields `std::partial_ordering`
// ([class.spaceship]/4: the common comparison category).
bool class_has_floating_field(const Node& body) {
    for (const auto& m : body.children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());  // #785
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.empty() || !c->children[0]) continue;
        const Node* t = c->children[0].get();
        while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
        }
        if (t && t->kind == NodeKind::BuiltinType
            && semantics::is_floating_type_keyword(t->keyword_id)) {
            return true;
        }
    }
    return false;
}

// #1678 — the names of the members `class_has_floating_field` counts:
// the only members whose pair can be neither `<`, `>` nor `==` (a NaN)
// under this scheme, so the only ones the partial-ordering builders
// test with `!=`.
std::vector<std::string_view> floating_field_names(const Node& body) {
    std::vector<std::string_view> out;
    for (const auto& m : body.children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[0] || !c->children[1]
            || c->children[1]->kind != NodeKind::NameRef) {
            continue;
        }
        const Node* t = c->children[0].get();
        while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
        }
        if (t && t->kind == NodeKind::BuiltinType
            && semantics::is_floating_type_keyword(t->keyword_id)) {
            out.push_back(c->children[1]->text);
        }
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
                                 unordered_fields) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;
    for (auto field : fields) {
        blk->children.push_back(make_if_return_expr(
            make_binary_op(PunctuatorId::Less,
                           lhs_access(friend_form, field, src),
                           rhs_dot(field, src), src),
            make_std_ordering(cat, "less", src), src));
        blk->children.push_back(make_if_return_expr(
            make_binary_op(PunctuatorId::Less,
                           rhs_dot(field, src),
                           lhs_access(friend_form, field, src), src),
            make_std_ordering(cat, "greater", src), src));
        if (cat == "partial_ordering"
            && names_field(unordered_fields, field)) {
            blk->children.push_back(make_if_return_expr(
                make_binary_op(PunctuatorId::NotEqual,
                               lhs_access(friend_form, field, src),
                               rhs_dot(field, src), src),
                make_std_ordering(cat, "unordered", src), src));
        }
    }
    blk->children.push_back(
        make_return(make_std_ordering(cat, "equivalent", src), src));
    return blk;
}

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
                                 unordered_fields = {}) {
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
                                        unordered_fields);
            break;
        case PunctuatorId::Equal:
            body = build_equality_body(true, fields, source, friend_form);
            break;
        case PunctuatorId::NotEqual:
            body = build_equality_body(false, fields, source, friend_form);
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
// order. Only own VarDecl children with a NameRef name slot count.
// Class-typed members are included by name; recursive comparison
// would invoke the member's own `<` / `==`.
std::vector<std::string_view> collect_field_names(const Node& body) {
    std::vector<std::string_view> out;
    for (const auto& m : body.children) {
        // #785 — a `mutable` / `alignas` member is wrapped in a
        // DeclModifierList; a static one is not compared.
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[1]) continue;
        if (c->children[1]->kind != NodeKind::NameRef) continue;
        out.push_back(c->children[1]->text);
    }
    return out;
}

void process_class_body(Node& body) {
    std::vector<std::size_t> spaceship_positions;
    std::vector<std::size_t> user_spaceship_positions;
    std::vector<std::size_t> equality_only_positions;
    for (std::size_t k = 0; k < body.children.size(); ++k) {
        const Node* c = body.children[k].get();
        if (!c) continue;
        if (is_spaceship_decl(*c)) {
            spaceship_positions.push_back(k);
        } else if (is_user_spaceship_decl(*c)) {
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
    std::vector<PunctuatorId> spaceship_ops;
    spaceship_ops.reserve(kOps.size());
    for (PunctuatorId op : kOps) {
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
        for (std::size_t i = 0; i < spaceship_ops.size(); ++i) {
            NodePtr synth = synth_comparison_def(src, spaceship_ops[i], fields,
                                                  friend_form,
                                                  /*via_user_spaceship=*/false,
                                                  unordered_fields);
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
            if (mut_src->children[0]
                && mut_src->children[0]->kind == NodeKind::BuiltinType
                && mut_src->children[0]->keyword_id == KeywordId::Auto) {
                auto ret = std::make_unique<Node>();
                ret->kind = NodeKind::QualifiedName;
                ret->start_loc = mut_src->start_loc;
                ret->end_loc = mut_src->end_loc;
                ret->children.push_back(make_name_ref("std", *mut_src));
                ret->children.push_back(make_name_ref(cat, *mut_src));
                mut_src->children[0] = std::move(ret);
            }
            while (mut_src->children.size() > 3) mut_src->children.pop_back();
            mut_src->children.push_back(
                build_spaceship_body(fields, *mut_src, friend_form, cat,
                                     unordered_fields));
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
            NodePtr synth = synth_comparison_def(src, kEqOps[i], fields,
                                                  friend_form);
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

void walk(Node& n) {
    if (n.kind == NodeKind::ClassBody) {
        process_class_body(n);
    }
    for (auto& c : n.children) {
        if (c) walk(*c);
    }
}

}  // namespace

void derive_comparison_ops(Node& root) {
    walk(root);
}
