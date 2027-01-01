#include <cstdio>
#include <cstdlib>
#include "semantics/fold_constants.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/resolve_auto.h"

#include "semantics/scope_builder.h"

#include "parser/ast.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/deduce.h"
#include "semantics/desugar_tuple_like_bindings.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/overload_internal.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"
#include "diagnostics/diagnostics.h"

#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using ast_helpers::is_auto_builtin;   // #1052 D1 — one definition
using ast_helpers::is_decltype_auto;  // #1052 D1 — one definition

// #2723 — a placeholder's type-constraint whose deduced type provably
// does not satisfy it ([dcl.type.auto.deduct]/2). Collected during the
// resolve fixpoint (which has no Diagnostics sink) and drained by
// `report_unsatisfied_placeholders` once it converged.
struct UnsatisfiedPlaceholder {
    DiagnosticLocation loc;
    std::string message;
};
thread_local std::vector<UnsatisfiedPlaceholder> g_unsatisfied_placeholders;

// #2723 — the check is ONE-SIDED: it runs only while the walk is in
// NON-TEMPLATE code of the main tree. Inside a templated entity the
// declaration may never be instantiated — a discarded `if constexpr
// (C<T>)` branch whose condition is still undecided when this walk
// runs ([stmt.if]/2), a member of a class-template instance nobody
// odr-uses ([temp.inst]/11, which cpplet's eager member instantiation
// still deduces) — and this walk cannot tell a reached instance body
// from one of those. So every instance tree, every TemplateDecl
// subtree of the main tree and every re-entrant return-type query
// (`infer_auto_return_type`, asked from deduce_expressions.cpp about any function)
// runs with the flag OFF. Silence there is not validity.
thread_local bool g_check_placeholders = false;

struct PlaceholderCheckScope {
    bool saved;
    explicit PlaceholderCheckScope(bool on) : saved(g_check_placeholders) {
        g_check_placeholders = on;
    }
    ~PlaceholderCheckScope() { g_check_placeholders = saved; }
    PlaceholderCheckScope(const PlaceholderCheckScope&) = delete;
    PlaceholderCheckScope& operator=(const PlaceholderCheckScope&) = delete;
};

// The `auto` a placeholder slot deduces into, under its cv / ref /
// pointer wrappers or inside `decltype(auto)`; null when none.
const Node* placeholder_anchor(const Node& t) {
    if (is_auto_builtin(t)) return &t;
    if (is_decltype_auto(t)) return t.children[0].get();
    if ((t.kind == NodeKind::ReferenceType
         || t.kind == NodeKind::QualifiedType
         || t.kind == NodeKind::PointerType)
        && !t.children.empty() && t.children[0]) {
        return placeholder_anchor(*t.children[0]);
    }
    return nullptr;
}

// A cv-free `auto&&` slot directly over its anchor: a FORWARDING
// reference ([dcl.spec.auto.deduct]/4 -> [temp.deduct.call]/3), whose
// placeholder deduces `U&` from an lvalue and `U` from an rvalue.
bool is_forwarding_placeholder(const Node& t) {
    return t.kind == NodeKind::ReferenceType
        && t.punct_id == PunctuatorId::LogicalAnd
        && !t.children.empty() && t.children[0]
        && is_auto_builtin(*t.children[0]);
}

// `U&`, spelled the way the parser writes an lvalue reference.
NodePtr lvalue_reference_to(const Node& u) {
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = PunctuatorId::Amp;
    ref->start_loc = u.start_loc;
    ref->end_loc = u.end_loc;
    ref->children.push_back(deep_copy(u));
    return ref;
}

enum class PlaceholderVerdict { Satisfied, Unsatisfied, Unknown };

// The type-constraint `unconstrain_declared_placeholders`
// (abbreviated_templates.h) left as the `auto` anchor's one child,
// evaluated for the type `t` the placeholder deduced: `C<t, args...>`
// ([temp.param]/4's form for a type-constraint). An undecided or
// still-dependent concept-id is Unknown and fails open, like every
// other constraint walk. `cname` receives the concept's name.
PlaceholderVerdict eval_placeholder_constraint(const Node& slot,
                                               const Node& t,
                                               SymbolTable& st,
                                               const Scope* scope,
                                               std::string* cname) {
    const Node* anchor = placeholder_anchor(slot);
    if (!anchor || anchor->children.size() != 1 || !anchor->children[0])
        return PlaceholderVerdict::Unknown;
    const Node& c = *anchor->children[0];
    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = c.start_loc;
    args->end_loc = c.end_loc;
    args->children.push_back(deep_copy(t));
    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = c.start_loc;
    tid->end_loc = c.end_loc;
    if (c.kind == NodeKind::TemplateId && c.children.size() == 2
        && c.children[0] && c.children[1]
        && c.children[1]->kind == NodeKind::TemplateArgList) {
        tid->children.push_back(deep_copy(*c.children[0]));
        for (const auto& a : c.children[1]->children)
            if (a) args->children.push_back(deep_copy(*a));
    } else {
        tid->children.push_back(deep_copy(c));
    }
    tid->children.push_back(std::move(args));
    if (tree_has_dependent_name_ref(*tid)) return PlaceholderVerdict::Unknown;
    bool satisfied = true;
    if (!evaluate_concept_id_to_bool(*tid, st, scope, satisfied))
        return PlaceholderVerdict::Unknown;
    if (satisfied) return PlaceholderVerdict::Satisfied;
    if (cname) {
        const Node* head = tid->children[0].get();
        if (head && head->kind == NodeKind::QualifiedName
            && !head->children.empty())
            head = head->children.back().get();
        if (head && head->kind == NodeKind::NameRef)
            *cname = " '" + std::string(head->text) + "'";
    }
    return PlaceholderVerdict::Unsatisfied;
}

// Records the declaration `at` when the type its placeholder deduced,
// `t`, provably does not satisfy the slot's type-constraint. `alt`,
// when given, is a second candidate for that type the caller could not
// rule out (a forwarding `auto&&` over an initializer not proven an
// lvalue: `U` or `U&`) — then BOTH must provably fail. No-op outside
// non-template code (`g_check_placeholders`).
void check_placeholder_constraint(const Node& slot, const Node& t,
                                  const Node* alt, const Node& at,
                                  std::string_view what,
                                  SymbolTable& st, const Scope* scope) {
    if (!g_check_placeholders) return;
    std::string cname;
    if (eval_placeholder_constraint(slot, t, st, scope, &cname)
        != PlaceholderVerdict::Unsatisfied)
        return;
    if (alt && eval_placeholder_constraint(slot, *alt, st, scope, nullptr)
                   != PlaceholderVerdict::Unsatisfied)
        return;
    UnsatisfiedPlaceholder u;
    u.loc.line = static_cast<std::uint32_t>(at.start_loc.line);
    u.loc.column = static_cast<std::uint32_t>(at.start_loc.column);
    u.loc.tu_index = at.tu_index;
    u.message = "deduced " + std::string(what)
        + " does not satisfy its type-constraint" + cname;
    g_unsatisfied_placeholders.push_back(std::move(u));
}

// `decltype(auto)` shape: DecltypeExpr whose single child is bare auto
// (`ast_helpers::is_decltype_auto`, one definition — #1052 D1).
// Preserves value category per [dcl.spec.auto.deduct]/5.2 —
// `is_lvalue_expr` below classifies the initializer so the inferred
// type can be wrapped in a `ReferenceType` when init is an lvalue.

// The `ReferenceType` node a cast's TARGET type spells, or null when
// the target is not a reference. Both `NamedCast` (`static_cast<T&>`)
// and `CastExpr` (`(T&)x`) keep the target type in `children[0]`.
//
// #765 — this is the one shape whose value category cannot be read
// back off the INFERRED type. `infer_type` deliberately peels the
// outer reference off a cast target (deduce_expressions.cpp, `NamedCast` case:
// the TYPE of `static_cast<T&&>(x)` is `T`, the reference part is the
// value CATEGORY, which the overload ranker reads separately). Every
// other reference-yielding shape here — notably a `T&`/`T&&`-returning
// call — has its reference surfaced by `infer_type` instead, which is
// why those legs already worked. So for casts, and only for casts, the
// category has to come from the target node.
const Node* cast_target_reference(const Node& e) {
    if (e.kind != NodeKind::NamedCast && e.kind != NodeKind::CastExpr) {
        return nullptr;
    }
    if (e.children.empty() || !e.children[0]) return nullptr;
    const Node* tgt = e.children[0].get();
    return tgt->kind == NodeKind::ReferenceType ? tgt : nullptr;
}

// w118 r5 (#2136) — the ONE category question for an operator
// expression whose BUILT-IN form has a fixed category (`*x`, `++x`,
// `--x`, `x[i]` are lvalues). An overloaded operator is a CALL, and
// [dcl.type.decltype]/1.3 with [expr.call]/14 gives it its return
// type's category, so:
//   * pinned to a user `operator@` — `value_category::
//     operator_call_result_category` (#1405: the predicate
//     `is_lvalue_expr_shape` asks first, and the one every binary /
//     postfix / compound reader already goes through); a pinned
//     operator whose return category is not provable there is still a
//     call → `PRValue` here, because the type `infer_type` produced
//     IS that return type (a reference return surfaces as a
//     ReferenceType, which `apply_decltype_category` keeps as is);
//   * unpinned with an operator function selected — the type
//     `infer_type` answered came from the operator function the one
//     unevaluated ranker selected (`unevaluated_member_operator_type`,
//     or the #729 member `operator*` arm) → `PRValue` likewise; an
//     operator nothing could select leaves the expression untyped
//     upstream (no answer; the fold declines), never a built-in guess;
//   * otherwise (`Builtin`) — the built-in rule.
// Never decided by the operand's spelling.
value_category::OpCallCategory operator_expr_category(
        const Node& e, const DecltypeCategoryContext& ctx) {
    using C = value_category::OpCallCategory;
    const C pinned = value_category::operator_call_result_category(e);
    if (pinned != C::Builtin) return pinned;
    const Declaration* d = e.resolved_decl;
    if (d && d->kind == DeclKind::Function && value_category::declares_operator(*d)) {
        return C::PRValue;
    }
    if (e.children.empty() || !e.children[0]) return C::Builtin;
    if (!ctx.st) return C::Builtin;
    // w118 r6 — a call only when the operator is SELECTED: its category
    // is the SELECTED operator's return type's. The type `infer_type`
    // produced is not that proof — outside a decltype operand the #729
    // member arm used to answer the FIRST `operator*` by name, and a
    // by-value `int operator*(int)` declared before the selected `int&
    // operator*()` made `decltype(auto) r = *x;` a copy. No selection
    // (no viable / no single best / a mixed member and non-member set /
    // an untyped operand) keeps the built-in reading, as before r5.
    NodePtr sel = selected_operator_return_type(e, *ctx.st, ctx.scope,
                                                ctx.registry);
    if (!sel) return C::Builtin;
    // A selected `T&` / `T&&` return gives the call its category
    // directly. Any other spelling — a class-scope alias (`reference
    // operator*()` with `using reference = int&;`) included — is the
    // type `infer_type` answered through this same selection (the r4
    // arm inside a decltype operand, the #729 arm outside one), so it
    // is taken AS WRITTEN: a reference behind the alias is already in
    // it, and adding a built-in `&` would spell `reference&`.
    if (sel->kind == NodeKind::ReferenceType) {
        if (sel->punct_id == PunctuatorId::Amp) return C::LValue;
        if (sel->punct_id == PunctuatorId::LogicalAnd) return C::XValue;
        return C::Builtin;   // unstamped: undefined, keep the old reading
    }
    return C::PRValue;
}

// Is the last comma of `a, b, c` the call of an `operator,` that nothing has pinned yet? What that returns
// is the type of the expression, a reference included.
bool comma_calls_operator(const Node& e, const DecltypeCategoryContext& ctx) {
    const NodePtr nested = nested_commas(e);
    return operator_expr_category(nested ? *nested : e, ctx) != value_category::OpCallCategory::Builtin;
}

bool operator_expr_is_builtin_or_lvalue(const Node& e,
                                        const DecltypeCategoryContext& ctx) {
    const value_category::OpCallCategory c = operator_expr_category(e, ctx);
    return c == value_category::OpCallCategory::Builtin
        || c == value_category::OpCallCategory::LValue;
}

bool is_xvalue_expr(const Node& e, const DecltypeCategoryContext& ctx);
value_category::OpCallCategory conditional_arm_category(
        const Node& x, const DecltypeCategoryContext& ctx);
bool ternary_arms_share_glvalue(const Node& e, const DecltypeCategoryContext& ctx,
                                value_category::OpCallCategory category);

// The category of a conditional one arm of which is converted to match the other one
// ([expr.cond]/4); `Unknown` where none is.
refbind::Category converted_conditional_category(const Node& e, const DecltypeCategoryContext& ctx) {
    if (!ctx.st || e.kind != NodeKind::TernaryExpr || e.children.size() != 3 || !e.children[1] || !e.children[2]
        || e.children[1]->kind == NodeKind::ThrowExpr || e.children[2]->kind == NodeKind::ThrowExpr)
        return refbind::Category::Unknown;
    const NodePtr a = infer_operand_type(*e.children[1], *ctx.st, ctx.scope, ctx.registry);
    const NodePtr b = infer_operand_type(*e.children[2], *ctx.st, ctx.scope, ctx.registry);
    if (!a || !b) return refbind::Category::Unknown;
    const refbind::Category category = conditional_conversion(e, *a, *b, *ctx.st, ctx.scope).category();
    return category == refbind::Category::Unknown ? category_of_converted_conditional(e, *ctx.st, ctx.scope) : category;
}

// An rvalue by the overload ranker's reading: an element of an rvalue array (`mv(a)[0]`,
// `f().arr[1]`, `0[f().arr]`; [expr.sub]/2), a conditional with an arm that is no lvalue.
bool proven_rvalue(const Node& e, const DecltypeCategoryContext& ctx) {
    if (!ctx.st) return false;
    const refbind::Category c = argument_value_category(e, nullptr, *ctx.st, ctx.scope);
    return c == refbind::Category::XValue || c == refbind::Category::PRValue;
}

// `f<int>`: it names a function, found already or by its template alone.
bool names_function_template(const Node& e) {
    if (e.kind != NodeKind::TemplateId) return false;
    const Declaration* d = e.resolved_decl;
    if (!d && !e.children.empty() && e.children[0]) {
        const Node& head = *e.children[0];
        d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
    }
    if (!d) return false;
    const Node* const declares = d->template_decl_node ? template_wrapped_decl(*d->template_decl_node) : d->ast_node;
    return declares && (declares->kind == NodeKind::FuncDef || declares->kind == NodeKind::FuncDecl);
}

// Conservative AST-shape lvalue classification — covers the common
// shapes that drive `decltype(auto)` deduction. Anything not on the
// list is treated as a prvalue (so the inferred type is taken as-is
// without a reference wrap). Function-call expressions are prvalues
// unless overload resolution annotated them with a reference return
// type, which `infer_type` already surfaces.
// `static_cast<decltype(r)&&>(x)`, whose target does not show what it denotes. Unknown for any other.
refbind::Category category_of_cast_target(const Node& e, const DecltypeCategoryContext& ctx) {
    return ctx.st ? cast_value_category(*ast_helpers::peel_parens(&e), *ctx.st, ctx.scope)
                  : refbind::Category::Unknown;
}

bool is_lvalue_expr(const Node& e, const DecltypeCategoryContext& ctx) {
    if (const auto c = category_of_cast_target(e, ctx); c != refbind::Category::Unknown)
        return c == refbind::Category::LValue;
    if (const Node* r = cast_target_reference(e)) {
        // [expr.static.cast]/1: a cast to `T&` is an lvalue, a cast to
        // `T&&` is an xvalue (see `is_xvalue_expr`). A synthesised
        // ReferenceType carrying no `punct_id` is not pinned either
        // way, so it stays a prvalue rather than guessing. #2627 — the
        // target is read by the one reference-type reader, which
        // collapses `LR&&` over `using LR = C&;` to `C&` ([dcl.ref]/6).
        return value_category::return_type_category(r)
            == value_category::OpCallCategory::LValue;
    }
    switch (e.kind) {
        case NodeKind::NameRef:
            // An ENUMERATOR is a prvalue ([expr.prim.id.unqual]/3), as
            // the QualifiedName arm below already reads it (#2740: an
            // `auto&& e = red;` must keep its `&&`).
            return !e.resolved_decl
                || e.resolved_decl->kind != DeclKind::Enumerator;
        case NodeKind::TemplateId:
            // `(f<int>)`: a function is an lvalue too.
            return value_category::names_variable_template(e) || names_function_template(e);
        case NodeKind::ThisExpr:
            // `this` is a PRVALUE ([expr.prim.this]/2): `decltype(this)` is
            // `S*`, never `S*&` (#2300 T7d-4 review r2).
            return false;
        case NodeKind::SubscriptExpr:
            // The built-in subscript is an lvalue but for an element of
            // an rvalue array; an `operator[]` call has its return
            // type's category (w118 r5).
            return operator_expr_is_builtin_or_lvalue(e, ctx)
                && !proven_rvalue(e, ctx);
        case NodeKind::UnaryOp:
            // The built-in `*p` yields an lvalue. Prefix `++` / `--`
            // too — postfix returns a prvalue. Over a class / enum
            // operand they are calls (w118 r5, `operator_expr_category`).
            if (e.punct_id == PunctuatorId::Star
                || e.punct_id == PunctuatorId::PlusPlus
                || e.punct_id == PunctuatorId::MinusMinus) {
                return operator_expr_is_builtin_or_lvalue(e, ctx);
            }
            return false;
        case NodeKind::ParenExpr:
            return !e.children.empty()
                && is_lvalue_expr(*e.children[0], ctx);
        case NodeKind::QualifiedName: {
            // w118 (#2136) — `(N::v)`: a qualified id naming a variable
            // or data member is an lvalue ([expr.prim.id.qual]/5); an
            // enumerator is a prvalue. `fold_intrinsics` answered this
            // shape through the shared classifier before its private
            // decltype copy was folded onto this rule.
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children.back()) {
                d = e.children.back()->resolved_decl;
            }
            return !d || d->kind != DeclKind::Enumerator;
        }
        case NodeKind::BinaryOp:
            // #780 — [expr.mptr.oper]/6: `E1.*E2` (a data member) has
            // E1's category and `E1->*E2` is an lvalue. E1 is read by
            // this classifier, not by the shape one: `declval<T&>()` is
            // a call whose reference hides behind an alias.
            if (e.punct_id == PunctuatorId::DotStar && e.children.size() == 2
                && e.children[0] && ctx.st) {
                return conditional_arm_category(*e.children[0], ctx)
                    == value_category::OpCallCategory::LValue;
            }
            // #1688 — [expr.ass]/1: a built-in assignment, simple or
            // compound, is an lvalue referring to its left operand, so
            // `decltype((g = h))` and `decltype(x *= 2)` are `int&` and
            // `auto&& a = (i += 1);` declares an `int&`. Asked of the
            // shape classifier overload ranking already reads (#2500's
            // arm), after the operator-call rule every other operator
            // arm here asks first: a user `operator=` is a call, whose
            // reference return `infer_type` surfaces itself.
            return operator_expr_is_builtin_or_lvalue(e, ctx)
                && value_category::is_lvalue_expr_shape(e);
        case NodeKind::CommaExpr:
            // w118 (#2136) — [expr.comma]/1: the built-in comma has the
            // category of its RIGHT operand (`(arr, arr[1])` is `int&`).
            // A user `operator,` is a call, whose reference return
            // `infer_type` surfaces itself.
            return !value_category::is_overloaded_comma(e)
                && !e.children.empty() && e.children.back()
                && is_lvalue_expr(*e.children.back(), ctx)
                && !comma_calls_operator(e, ctx);
        case NodeKind::TernaryExpr:
            // #3139 — two lvalue arms of class types one of which
            // converts to the other through a constructor or a
            // conversion function yielding a prvalue make a TEMPORARY
            // ([expr.cond]/4.3): a prvalue, whatever the shapes say —
            // asked of deduce_operators.cpp's oracle directly, which the shape
            // classifier only consults when the pipeline installed it.
            // And, with the context, two lvalue arms the shape
            // classifier cannot read (`declval<T&>()`: a `T&` behind an
            // alias template).
            if (const refbind::Category c = converted_conditional_category(e, ctx); c != refbind::Category::Unknown)
                return c == refbind::Category::LValue;
            if (value_category::is_lvalue_expr_shape(e))
                return !(ctx.st && (ternary_arm_types_provably_differ(e, *ctx.st)
                                    || proven_rvalue(e, ctx)));
            return ternary_arms_share_glvalue(
                e, ctx, value_category::OpCallCategory::LValue);
        case NodeKind::MemberAccess:
            if (const Declaration* field = ctx.st
                    ? member_access_field_decl(e, *ctx.st, ctx.scope, ctx.registry) : nullptr) {
                if (field->is_static_member) return true;
                if (e.punct_id == PunctuatorId::Arrow) return true;
                const Node* inner = e.children.empty() ? nullptr : e.children[0].get();
                while (inner && inner->kind == NodeKind::ParenExpr && !inner->children.empty())
                    inner = inner->children[0].get();
                if (inner) {
                    const Node& object = *inner;
                    // Each `.` asks its own object ([expr.ref]/6.2): `f().a.m`, `mv(a)[0].m`.
                    if (object.kind == NodeKind::MemberAccess || object.kind == NodeKind::SubscriptExpr
                        || object.kind == NodeKind::TernaryExpr || object.kind == NodeKind::CommaExpr
                        || object.kind == NodeKind::BinaryOp) {
                        return is_lvalue_expr(object, ctx);
                    }
                    if (object.kind == NodeKind::CallExpr) {
                        NodePtr type = infer_unevaluated_type(object, *ctx.st, ctx.scope);
                        if (type) return value_category::return_type_category(type.get())
                            == value_category::OpCallCategory::LValue;
                    }
                }
                return value_category::is_lvalue_expr_shape(
                    e, value_category::MemberProof::PlainDataMember);
            }
            return true;
        default:
            return false;
    }
}

// Conservative AST-shape XVALUE classification, the third leg of
// [basic.lval] that this file used to be missing entirely: every
// non-lvalue was treated as a prvalue, so `decltype(auto)` deduced a
// BY-VALUE type for an xvalue operand (#765).
//
// That was not a cosmetic mis-deduction. The function then carried a
// by-value return type while `lower_return` still lowered the operand
// as a reference (an `AddrOf`), and nothing reconciled the two — the
// caller read the address bits as the value. Hence the issue's
// symptom: `fwd(3)` returned 0, and a longer program printed a
// pointer-sized integer.
//
// Only the cast shape is listed, for the reason spelled out on
// `cast_target_reference`: a `T&&`-returning CALL already has its
// reference surfaced by `infer_type`, so classifying it here would
// double-wrap it into `T&& &&`.
bool is_xvalue_expr(const Node& e, const DecltypeCategoryContext& ctx) {
    if (const auto c = category_of_cast_target(e, ctx); c != refbind::Category::Unknown)
        return c == refbind::Category::XValue;
    if (const Node* r = cast_target_reference(e)) {
        // The parser folds a written `&&` into `LogicalAnd`; #2627 — one
        // over an alias of an lvalue reference collapses to `&`.
        return value_category::return_type_category(r)
            == value_category::OpCallCategory::XValue;
    }
    // Parentheses do not change the value category. (They do change
    // whether the operand NAMES an entity, but that test is separate —
    // see `decltype_names_an_entity`.)
    if (e.kind == NodeKind::ParenExpr && !e.children.empty()
        && e.children[0]) {
        return is_xvalue_expr(*e.children[0], ctx);
    }
    if (e.kind == NodeKind::MemberAccess && e.punct_id == PunctuatorId::Dot
        && ctx.st && member_access_field_decl(e, *ctx.st, ctx.scope, ctx.registry)) {
        return !is_lvalue_expr(e, ctx);
    }
    // #780 — [expr.mptr.oper]/6: `E1.*E2` naming a data member of an
    // rvalue object is an xvalue (the caller has typed it, so `E2` is
    // not a member function's, which names no object).
    if (e.kind == NodeKind::BinaryOp && e.punct_id == PunctuatorId::DotStar
        && ctx.st) {
        return !is_lvalue_expr(e, ctx);
    }
    // #2372: two xvalue arms of the same type keep their category.
    // Calls need their semantic return type here, since the conditional
    // type inference strips the arms' reference wrappers.
    if (e.kind == NodeKind::CallExpr && ctx.st) {
        NodePtr type = infer_unevaluated_type(e, *ctx.st, ctx.scope);
        return type && value_category::return_type_category(type.get())
            == value_category::OpCallCategory::XValue;
    }
    // #2372 / #3139 — two xvalue arms of one type.
    if (e.kind == NodeKind::TernaryExpr) {
        if (const refbind::Category c = converted_conditional_category(e, ctx); c != refbind::Category::Unknown)
            return c == refbind::Category::XValue;
        return ternary_arms_share_glvalue(
            e, ctx, value_category::OpCallCategory::XValue);
    }
    // w118 r5 (#2136) — a user operator pinned with a `T&&` return is
    // an xvalue call ([expr.call]/14); `infer_type` usually surfaces
    // that reference itself, this covers a return slot it spells
    // through an alias.
    if (e.kind == NodeKind::UnaryOp || e.kind == NodeKind::SubscriptExpr) {
        return value_category::operator_call_result_category(e)
                   == value_category::OpCallCategory::XValue
            || (e.kind == NodeKind::SubscriptExpr
                && operator_expr_category(e, ctx) == value_category::OpCallCategory::Builtin
                && proven_rvalue(e, ctx));
    }
    return false;
}

// #3139 — the value category of one arm of a conditional: a call by
// its return type (the conditional's type inference strips the arms'
// reference wrappers), anything else by the two classifiers above.
value_category::OpCallCategory conditional_arm_category(
        const Node& x, const DecltypeCategoryContext& ctx) {
    using C = value_category::OpCallCategory;
    if (x.kind == NodeKind::CallExpr) {
        NodePtr type = infer_unevaluated_type(x, *ctx.st, ctx.scope);
        const C c = type ? value_category::return_type_category(type.get())
                         : C::PRValue;
        return c == C::Builtin ? C::PRValue : c;
    }
    if (is_xvalue_expr(x, ctx)) return C::XValue;
    if (is_lvalue_expr(x, ctx)) return C::LValue;
    return C::PRValue;
}

// [expr.cond]/5 — the conditional `e` is a glvalue of `category` when both
// result arms are, and are of one type. (An arm that is converted first:
// `converted_conditional_category`.) A throw arm, an untyped arm or any other
// pair answers false.
bool ternary_arms_share_glvalue(const Node& e, const DecltypeCategoryContext& ctx,
                                value_category::OpCallCategory category) {
    if (e.kind != NodeKind::TernaryExpr || e.children.size() != 3
        || !e.children[1] || !e.children[2] || !ctx.st) {
        return false;
    }
    const Node& x = *e.children[1];
    const Node& y = *e.children[2];
    // #1853 — [expr.cond]/2.1: with exactly one throw arm the result has
    // the OTHER operand's type and value category.
    if ((x.kind == NodeKind::ThrowExpr) != (y.kind == NodeKind::ThrowExpr)) {
        return conditional_arm_category(
                   x.kind == NodeKind::ThrowExpr ? y : x, ctx) == category;
    }
    if (x.kind == NodeKind::ThrowExpr) return false;
    if (conditional_arm_category(x, ctx) != category
        || conditional_arm_category(y, ctx) != category) {
        return false;
    }
    const NodePtr a = infer_operand_type(x, *ctx.st, ctx.scope, ctx.registry);
    const NodePtr b = infer_operand_type(y, *ctx.st, ctx.scope, ctx.registry);
    const auto core = [](const Node* t) {
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) t = t->children[0].get();
        return t;
    };
    const Node* const at = core(a.get());
    const Node* const bt = core(b.get());
    return at && bt && same_canonical_type(*at, *bt, ctx.st->target_info())
        && !value_category::cv_qualifiers_incomparable(a.get(), b.get());
}

// [dcl.type.decltype]/1: an UNPARENTHESIZED id-expression or class
// member access names an entity, so `decltype` yields that entity's
// declared type — no reference wrap even though the expression is an
// lvalue. Every other lvalue operand yields `T&`.
//
// BOTH `decltype(auto)` legs go through this (#818). The var-decl leg
// used to skip it and wrap a bare NameRef too, so
// `decltype(auto) d = ci;` deduced `const int&` where the standard
// says `const int` — and the reference was not a cosmetic difference:
// `decltype(auto) e = mi; e = 9;` wrote through to `mi`, which is the
// opposite of what the declaration means. Reproducing the
// initializer's declared type EXACTLY is the entire difference from
// plain `auto`, so the two legs must not disagree about it.
bool decltype_names_an_entity(const Node& e) {
    return e.kind == NodeKind::NameRef
        || e.kind == NodeKind::QualifiedName
        || e.kind == NodeKind::MemberAccess
        || value_category::names_variable_template(e) || names_function_template(e);
}

// The ONE place [dcl.type.decltype]/1's category rule is applied to a
// `decltype(auto)` placeholder, shared by the var-decl and return-type
// legs (they must not disagree — see the note above
// `decltype_names_an_entity`). Given the type `infer_type` produced for
// operand `e`, add the reference the category calls for:
//
//   e names an entity      -> the entity's declared type, unchanged
//   e is an xvalue         -> T&&
//   e is an lvalue         -> T&
//   e is a prvalue         -> T, unchanged
//
// An `inferred` that is ALREADY a ReferenceType is left alone: that
// means `infer_type` surfaced the reference itself (a `T&`/`T&&`-
// returning call), and wrapping again would spell `T& &`.
}  // namespace

namespace {
// #2740 — the value category of `e` depends on a template argument: a
// NameRef the resolver left unbound and marked dependent (a non-type
// template parameter in its primary). `is_lvalue_expr`'s NameRef arm
// reads every unbound name as an lvalue, which a `template <int N>`'s
// `N` — a prvalue ([temp.param]/8) — is not, and the primary's slot is
// what every instance copies. Parentheses and the built-in comma pass
// the category through, as in `is_lvalue_expr`.
bool category_is_template_dependent(const Node& e) {
    switch (e.kind) {
        case NodeKind::NameRef:
            return !e.resolved_decl && e.is_dependent;
        case NodeKind::ParenExpr:
            return !e.children.empty() && e.children[0]
                && category_is_template_dependent(*e.children[0]);
        case NodeKind::CommaExpr:
            return !value_category::is_overloaded_comma(e)
                && !e.children.empty() && e.children.back()
                && category_is_template_dependent(*e.children.back());
        default:
            return false;
    }
}
}  // namespace

// d15 — [expr.type]/2: the type of `e`, inferred as `inferred`, once a
// PRVALUE of cv-qualified non-class, non-array type has lost its cv
// (`mki()` with `CI mki();`, `using CI = const int;`, is an `int`
// prvalue). Anything else — a reference-typed answer, an lvalue, an
// xvalue, a dependent operand, a class or an array — is kept.
NodePtr non_class_prvalue_adjusted(NodePtr inferred, const Node& e,
                                   const DecltypeCategoryContext& ctx) {
    if (!inferred || !ctx.st || inferred->kind == NodeKind::ReferenceType)
        return inferred;
    if (category_is_template_dependent(e) || is_xvalue_expr(e, ctx)
        || is_lvalue_expr(e, ctx)) {
        return inferred;
    }
    if (NodePtr adj = non_class_prvalue_type(*inferred, *ctx.st, ctx.scope))
        return adj;
    return inferred;
}

// d15 — see resolve_auto.h.
NodePtr forwarding_auto_prvalue_type(const Node& pattern, NodePtr inferred,
                                     const Node& init,
                                     const DecltypeCategoryContext& ctx) {
    if (!is_forwarding_placeholder(pattern)) return inferred;
    return non_class_prvalue_adjusted(std::move(inferred), init, ctx);
}

// #2740 — see resolve_auto.h.
bool forwarding_auto_deduces_lvalue_ref(const Node& pattern,
                                        const Node* inferred,
                                        const Node& init,
                                        const DecltypeCategoryContext& ctx) {
    if (!is_forwarding_placeholder(pattern)) return false;
    if (inferred && inferred->kind == NodeKind::ReferenceType
        && inferred->punct_id == PunctuatorId::Amp)
        return true;
    if (category_is_template_dependent(init)) return false;
    return is_lvalue_expr(init, ctx);
}

// See resolve_auto.h — the ONE place the cv of a class member access
// (`obj.m`, `p->m`, and the implicit `(*this).m` of a bare member name)
// is added to the member's declared type.
NodePtr qualify_member_expression_type(NodePtr inferred, const Node& e,
                                        const DecltypeCategoryContext& ctx) {
    if (!inferred) return inferred;
    const Node* inner = &e;
    while (inner->kind == NodeKind::ParenExpr && !inner->children.empty()
           && inner->children[0]) inner = inner->children[0].get();
    if (ctx.st) {
        const bool implicit = inner->kind == NodeKind::NameRef;
        const Declaration* named = implicit ? inner->resolved_decl : nullptr;
        // Asked before the names of a body are resolved: `auto& [a, b] = m;`
        // in a const member function (#2783).
        if (implicit && !named && ctx.scope && !inner->is_dependent) {
            LookupRequest req;
            req.path.push_back(inner->text);
            req.from_scope = const_cast<Scope*>(ctx.scope);
            req.kind = LookupKind::Ordinary;
            const LookupResult found = lookup(*ctx.st, req);
            if (!found.is_ambiguous && found.candidates.size() == 1
                && found.candidates[0]
                && found.candidates[0]->kind == DeclKind::Variable)
                named = found.candidates[0];
        }
        const Declaration* field = implicit ? named
            : inner->kind == NodeKind::MemberAccess
                ? member_access_field_decl(*inner, *ctx.st, ctx.scope, ctx.registry)
                : nullptr;
        // The capture of a lambda whose closure has its type: an lvalue of that
        // (`synthesized_type`), found by its name as the member alone.
        if (implicit && field && field->ast_node && field->ast_node->kind == NodeKind::Capture
            && field->synthesized_type && inferred->kind != NodeKind::ReferenceType
            && value_category::is_cv_qualified_type(field->synthesized_type.get(), KeywordId::Const, {})
            && !value_category::is_cv_qualified_type(inferred.get(), KeywordId::Const, {})) {
            add_object_cv(inferred, /*add_const=*/true, /*add_volatile=*/false);
            return inferred;
        }
        if (implicit && (!field || !field->owning_scope
            || field->owning_scope->kind != ScopeKind::Class)) return inferred;
        if (field && !field->is_static_member) {
            const Node* core = peel_type_alias_chain(inferred.get(), *ctx.st,
                field->owning_scope, ctx.registry);
            if (core && core->kind == NodeKind::ReferenceType) {
                // A reference data member denotes an lvalue even through
                // an xvalue object; its declared reference is entity-only.
                inferred = deep_copy(*core);
                inferred->punct_id = PunctuatorId::Amp;
                return inferred;
            }
            // Asked with the reference taken off: `src + 2` in a lambda with `[&src]`.
            const Node* const declared = field->ast_node && field->ast_node->kind == NodeKind::VarDecl
                    && !field->ast_node->children.empty()
                ? peel_type_alias_chain(field->ast_node->children[0].get(), *ctx.st, field->owning_scope, ctx.registry)
                : nullptr;
            if (declared && declared->kind == NodeKind::ReferenceType) return inferred;
            // #2586 — the object of an implicit access is `*this`. A
            // SCOPE-LESS caller (a registry key spelling a `decltype((m))`
            // argument) still knows where the operand was written:
            // `this_scope` is that lexical scope, and the enclosing
            // member function's cv is the same there. The OBJECT of an
            // explicit `obj.m` may itself be a member access (`t.c` with
            // `t` a member of a const `*this`, `a.b.c`): its cv comes from
            // this same rule, applied recursively, since `infer_type`
            // answers a member's declared type only.
            NodePtr object;
            if (implicit) {
                const Scope* from = ctx.scope ? ctx.scope : ctx.this_scope;
                // `[w = f(v)]` in the body of a closure with the member `v`:
                // the object is that closure, around the nested lambda.
                if (field->owning_scope->lambda_enclosing)
                    for (const Scope* s = from; s && s != field->owning_scope; s = s->parent)
                        if (s->kind == ScopeKind::Function && s->ast_node
                            && s->ast_node->kind == NodeKind::LambdaExpr && s->parent) from = s->parent;
                // A member of any other class is read through the `this` of its member function, which
                // the lambdas between have captured.
                Node self;
                self.kind = NodeKind::ThisExpr;
                self.start_loc = inner->start_loc;
                self.end_loc = inner->end_loc;
                self.tu_index = inner->tu_index;
                object = infer_this_type(field->owning_scope->lambda_enclosing ? *inner : self, from);
            } else if (!inner->children.empty() && inner->children[0]) {
                const Node& obj = *inner->children[0];
                object = qualify_member_expression_type(
                    infer_type(obj, *ctx.st, ctx.scope, ctx.registry), obj,
                    ctx);
                // wave-d10 — an object typed through an ALIAS TEMPLATE
                // (`std::move(cs)` answers its declared return,
                // `remove_reference_t<const S&>&&`) is the type it
                // names ([temp.alias]/2); the name-alias peel below
                // cannot see through the template-id, so the object's
                // const was lost and `std::move(cs).c` typed `C`, not
                // `const C` — `h(std::move(cs).c)` picked `h(C&&)`.
                // Reduced by the operand-type funnel `infer_operand_type`
                // applies to every operand.
                if (object && operand_type_spells_alias_template(*object)) {
                    reduce_inferred_operand_type(object, *ctx.st);
                }
            }
            const Node* type = object.get();
            type = peel_type_alias_chain(type, *ctx.st, ctx.scope, ctx.registry);
            if (type && type->kind == NodeKind::ReferenceType && !type->children.empty()) {
                type = type->children[0].get();
                // A reference to an alias of a const class (`using CS =
                // const S; CS&&`) is that class's cv too.
                type = peel_type_alias_chain(type, *ctx.st, ctx.scope, ctx.registry);
            }
            if (implicit || inner->punct_id == PunctuatorId::Arrow) {
                type = ast_helpers::peel_cv(type);
                // `it->m` of a class `it`: the object is what the pointer of its `operator->` points to.
                if (!implicit && type && type->kind != NodeKind::PointerType) {
                    object = arrow_pointer_type(*inner->children[0], *ctx.st, ctx.scope);
                    type = ast_helpers::peel_cv(peel_type_alias_chain(object.get(), *ctx.st, ctx.scope, ctx.registry));
                }
                if (type && type->kind == NodeKind::PointerType && !type->children.empty())
                    type = type->children[0].get();
            }
            // The object's cv, minus a mutable member's const, onto the
            // member's type — onto the ELEMENTS of an array member (#2593:
            // `cs.buf` is `const char[8]`, so it decays to `const char*`),
            // by the one cv-adder the structured bindings use too.
            const auto add = [&](KeywordId cv) {
                if (cv == KeywordId::Const && field->is_mutable_member) return false;
                return value_category::is_cv_qualified_type(type, cv, {})
                    && !value_category::is_cv_qualified_type(inferred.get(), cv, {});
            };
            const bool add_const = add(KeywordId::Const);
            const bool add_volatile = add(KeywordId::Volatile);
            add_object_cv(inferred, add_const, add_volatile);
        }
    }
    return inferred;
}

// #1203 — SHARED. `try_reduce_decltype_arg` (instantiate_aliases.cpp) used to
// carry its own narrower copy of this rule for the registry KEY: it
// applied the reference wrap only to the PARENTHESISED form, so
// `decltype(*p)` / `decltype(p[0])` keyed as `int` instead of `int&`,
// and the `ReferenceType` it built carried NO `punct_id` — the `&` vs
// `&&` discriminator every consumer reads and two of them default
// OPPOSITE ways. One rule, one definition.
bool expression_is_xvalue(const Node& operand, const DecltypeCategoryContext& ctx) {
    return is_xvalue_expr(operand, ctx);
}

bool conditional_arm_is_lvalue(const Node& operand, const DecltypeCategoryContext& ctx) {
    return ctx.st && conditional_arm_category(operand, ctx)
        == value_category::OpCallCategory::LValue;
}

NodePtr apply_decltype_category(NodePtr inferred, const Node& operand,
                                const DecltypeCategoryContext& ctx) {
    if (!inferred) return inferred;
    // A built-in `l, r` has the type and the category of `r` ([expr.comma]/1) and names no entity.
    const Node* right = &operand;
    bool of_a_comma = false;
    for (;;) {
        const Node* const inner = ast_helpers::peel_parens(right);
        if (inner->kind != NodeKind::CommaExpr || value_category::is_overloaded_comma(*inner)
            || inner->children.empty() || !inner->children.back() || comma_calls_operator(*inner, ctx)) break;
        right = inner->children.back().get();
        of_a_comma = true;
    }
    const Node& e = *right;
    // #2586 — a structured binding's NAME types as the reference the
    // declaration wrote (`auto& [c, n] = m;` → `const S&`), but the
    // binding is not a reference variable: `decltype(c)` is the
    // REFERENCED type `const S` ([dcl.type.decltype]/1.1), and
    // `decltype((c))` that type's lvalue reference — never the `&&` of
    // `auto&& [c]`, the name being an lvalue. So the category rule below
    // starts from the referenced type for both forms.
    bool names_binding = false;
    {
        const Node* inner = &e;
        while (inner->kind == NodeKind::ParenExpr && !inner->children.empty()
               && inner->children[0]) inner = inner->children[0].get();
        const Declaration* d =
            inner->kind == NodeKind::NameRef ? inner->resolved_decl : nullptr;
        names_binding = d && d->ast_node
            && (d->ast_node->kind == NodeKind::StructuredBindingDecl
                || (d->ast_node->kind == NodeKind::VarDecl
                    && d->ast_node->is_tuple_like_binding));
        // The per-binding type of a binding declared `auto&` / `auto&&`
        // is the referenced type wrapped in exactly one reference
        // (scope_builder.h `structured_binding_declares_reference`):
        // peel that wrapper off the inferred copy, which keeps whatever
        // alias reduction the caller already applied to the answer. A
        // by-value binding's type is the referenced type already — a
        // reference MEMBER's `int&` included.
        NodePtr element = names_binding && ctx.st ? tuple_like_binding_type(*d, *ctx.st, ctx.registry) : nullptr;
        if (element) {
            inferred = std::move(element);
        } else if (d && structured_binding_declares_reference(*d)
            && inferred->kind == NodeKind::ReferenceType
            && inferred->children.size() == 1 && inferred->children[0]) {
            hoist_child(inferred, 0);
        }
    }
    if (!of_a_comma && (decltype_names_an_entity(e)
                        || (e.kind == NodeKind::TemplateId && inferred->kind == NodeKind::FunctionType)))
        return inferred;
    // #2679 — `decltype((b))` of a binding whose referenced type is
    // itself a reference (`Ti` = `int&&` from `std::tuple<int&&, int>`,
    // a member `int&& r`): the name is an lvalue of the REFERRED type
    // ([dcl.struct.bind]/4-5, [expr.type]/1 drops the reference), so
    // the answer is `int&`, never the `int&&` the referenced type spells.
    if (names_binding) {
        while (inferred->kind == NodeKind::ReferenceType
               && inferred->children.size() == 1 && inferred->children[0])
            hoist_child(inferred, 0);
    }
    inferred = qualify_member_expression_type(std::move(inferred), e, ctx);
    // `static_cast<decltype(r)&&>(x)`: the reference that is written collapses with the one it names.
    if (category_of_cast_target(e, ctx) != refbind::Category::Unknown)
        while (inferred->kind == NodeKind::ReferenceType && inferred->children.size() == 1
               && inferred->children[0]) hoist_child(inferred, 0);
    if (inferred->kind == NodeKind::ReferenceType) {
        // The name of a variable is an lvalue: `decltype((rr))` of an
        // `int&& rr` is `int&`.
        const Node* named = ast_helpers::peel_parens(&e);
        if (named->kind == NodeKind::NameRef && named->resolved_decl
            && named->resolved_decl->kind == DeclKind::Variable)
            inferred->punct_id = PunctuatorId::Amp;
        // A function is an lvalue behind a `F&&` too ([expr.call]/13, [expr.static.cast]/1).
        const Node* referent = inferred->children.empty() ? nullptr : inferred->children[0].get();
        if (referent && ctx.st) referent = peel_type_alias_chain(referent, *ctx.st, ctx.scope, ctx.registry);
        if (referent && referent->kind == NodeKind::FunctionType) inferred->punct_id = PunctuatorId::Amp;
        return inferred;
    }
    PunctuatorId spelling;
    if (inferred->kind == NodeKind::FunctionType) {
        spelling = PunctuatorId::Amp;   // every expression of such a type is an lvalue
    } else if (is_xvalue_expr(e, ctx)) {
        spelling = PunctuatorId::LogicalAnd;
    } else if (is_lvalue_expr(e, ctx)) {
        spelling = PunctuatorId::Amp;
    } else {
        // #3150 — [expr.type]/2: a prvalue of a cv-qualified
        // NON-CLASS, non-array type has the unqualified type, so
        // `decltype(g())` for `const long g();` is `long`. Only a
        // provably non-class core (a builtin or a pointer) is
        // stripped; a class keeps its cv. d15 — the core is proved
        // through aliases and for an enumeration too, by the one
        // predicate the ranker and call deduction read
        // (`non_class_prvalue_type`): `decltype(mki())` with `CI
        // mki();` (`using CI = const int;`) is `int`.
        if (ctx.st) {
            if (NodePtr adj = non_class_prvalue_type(*inferred, *ctx.st,
                                                     ctx.scope)) {
                return adj;
            }
        }
        const Node* core = inferred.get();
        while (core && core->kind == NodeKind::QualifiedType
               && core->children.size() == 1 && core->children[0]
               && (core->keyword_id == KeywordId::Const
                   || core->keyword_id == KeywordId::Volatile)) {
            core = core->children[0].get();
        }
        if (core != inferred.get() && core
            && (core->kind == NodeKind::BuiltinType
                || core->kind == NodeKind::PointerType)) {
            while (inferred->kind == NodeKind::QualifiedType) {
                hoist_child(inferred, 0);
            }
        }
        return inferred;                       // prvalue
    }
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    // Spell the punctuator the parser would have written, so consumers
    // that read it back (`value_category::is_lvalue_ref_type`,
    // `types_equal` against a declared `T&` / `T&&`) cannot tell a
    // synthesised reference from a written one (#818).
    ref->punct_id = spelling;
    ref->start_loc = inferred->start_loc;
    ref->end_loc = inferred->end_loc;
    ref->children.push_back(std::move(inferred));
    return ref;
}

// Apply [dcl.spec.auto.deduct]/(5.1) deduction rules to a freshly-
// inferred initializer type when the user wrote bare `auto` (no
// reference / cv-qualifier wrappers around it). Strip top-level
// references, strip top-level cv, decay arrays to pointers, decay
// functions to function-pointers. `decltype(auto)` and wrapper
// variants (`auto&` / `const auto` / `const auto&`) bypass this —
// the wrapper itself supplies the binding/qualification.
NodePtr decay_auto_inference(NodePtr t) {
    // Alias qualification belongs to the denoted type: `using P = T*
    // const; auto p = P{...};` must drop the const behind the name too.
    // Keep ordinary aliases intact unless adjustment is actually needed.
    std::vector<const Node*> seen_aliases;
    std::vector<KeywordId> array_cv;
    while (t) {
        if ((t->kind == NodeKind::ReferenceType
             || t->kind == NodeKind::QualifiedType)
            && t->children.size() == 1) {
            if (t->kind == NodeKind::QualifiedType) {
                array_cv.push_back(t->keyword_id);
            } else {
                array_cv.clear();  // cv applied to a reference is ignored
            }
            hoist_child(t, 0);
            continue;
        }
        const Node* alias = canonical::peel_alias_target(*t);
        if (!alias || (alias->kind != NodeKind::ReferenceType
                       && alias->kind != NodeKind::QualifiedType
                       && alias->kind != NodeKind::ArrayType
                       && alias->kind != NodeKind::FunctionType)) break;
        bool seen = false;
        for (const Node* previous : seen_aliases) {
            if (previous == alias) { seen = true; break; }
        }
        if (seen) return t;  // malformed cyclic alias: leave unresolved
        seen_aliases.push_back(alias);
        t = deep_copy(*alias);
    }
    if (!t) return t;
    // Array T[N] → T*.
    if (t->kind == NodeKind::ArrayType
        && !t->children.empty()) {
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = t->start_loc;
        ptr->end_loc = t->end_loc;
        NodePtr element = std::move(t->children[0]);
        // A cv-qualified array typedef qualifies its elements, unlike
        // top-level cv on a scalar/pointer. Keep it after array decay.
        for (KeywordId cv : array_cv) {
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = cv;
            q->start_loc = t->start_loc;
            q->end_loc = t->end_loc;
            q->children.push_back(std::move(element));
            element = std::move(q);
        }
        ptr->children.push_back(std::move(element));
        return ptr;
    }
    // Function R(Args) → pointer-to-function R(*)(Args).
    if (t->kind == NodeKind::FunctionType) {
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = t->start_loc;
        ptr->end_loc = t->end_loc;
        ptr->children.push_back(std::move(t));
        return ptr;
    }
    return t;
}

namespace {

// True iff the `auto`-anchor wrapper chain contains a
// `ReferenceType`, i.e. the user wrote `auto&` / `auto&&` /
// `const auto&` etc. — anything where the wrapper supplies the
// reference binding. Used to decide which deduction-decay strength
// applies before splicing.
bool wrapper_chain_has_reference(const Node& t) {
    if (t.kind == NodeKind::ReferenceType) return true;
    if (t.kind == NodeKind::QualifiedType
        && !t.children.empty()) {
        return wrapper_chain_has_reference(*t.children[0]);
    }
    return false;
}

// Strip exactly one top-level `ReferenceType` wrapper from a type.
// Used when splicing into an `auto&` / `const auto&` anchor: the
// wrapper supplies the reference, so the deduced T should be the
// referent (cv preserved per the reference-binding rules).
NodePtr strip_top_reference(NodePtr t) {
    if (t && t->kind == NodeKind::ReferenceType
        && t->children.size() == 1) {
        return std::move(t->children[0]);
    }
    return t;
}

// Detect whether `t` contains an `auto`-anchor — i.e. is either bare
// `BuiltinType auto`, `decltype(auto)`, or a chain of `ReferenceType`
// / `QualifiedType` / `PointerType` wrappers ending in one of those.
// Enables resolving the qualifier variants (`auto&`, `const auto`,
// `const auto&`), the pointer variant `auto*`, and the C++14
// `decltype(auto)` placeholder.
bool contains_auto_anchor(const Node& t) {
    if (is_auto_builtin(t)) return true;
    if (is_decltype_auto(t)) return true;
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType) {
        if (!t.children.empty()) {
            return contains_auto_anchor(*t.children[0]);
        }
    }
    return false;
}

// Replace the `BuiltinType auto` anchor inside a wrapper chain with
// `inferred`. The wrapper chain (`auto&`, `const auto`, `const
// auto&`, `auto*`) stays intact so the variable keeps the user-
// written reference / cv-qualifier / pointer shape. Returns true
// when a replacement happened. Caller handles the bare-auto case
// (no wrappers) by swapping `inferred` into the parent's slot
// directly. For `auto*`, the caller is responsible for peeling one
// pointer level off the inferred initializer type (so that
// `auto* p = new T(...)` deduces `auto = T`, not `auto = T*`).
bool splice_auto_anchor(Node& t, NodePtr inferred) {
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType) {
        if (t.children.empty()) return false;
        if (is_auto_builtin(*t.children[0])
            || is_decltype_auto(*t.children[0])) {
            t.children[0] = std::move(inferred);
            return true;
        }
        return splice_auto_anchor(*t.children[0], std::move(inferred));
    }
    return false;
}

// True iff the auto-anchor sits inside a `PointerType` wrapper
// chain (`auto*` / `const auto*` / `auto* const`). Used to drive
// the [dcl.spec.auto.deduct]/(5.1) "T*" deduction step — strip one
// pointer layer from the initializer type so the auto binds to the
// pointee.
bool wrapper_chain_has_pointer(const Node& t) {
    if (t.kind == NodeKind::PointerType) return true;
    if ((t.kind == NodeKind::ReferenceType
          || t.kind == NodeKind::QualifiedType)
        && !t.children.empty()) {
        return wrapper_chain_has_pointer(*t.children[0]);
    }
    return false;
}

// The node directly under the FIRST `ReferenceType` of the anchor
// chain — what the declaration spells on the `auto` anchor itself:
// `const auto&` yields the `QualifiedType const` wrapping the anchor,
// `auto&` the anchor.
const Node* anchor_chain_below_reference(const Node& t) {
    if (t.kind == NodeKind::ReferenceType) {
        return t.children.empty() ? nullptr : t.children[0].get();
    }
    if (t.kind == NodeKind::QualifiedType && !t.children.empty()) {
        return anchor_chain_below_reference(*t.children[0]);
    }
    return nullptr;
}

// #1453 — [dcl.spec.auto.deduct]/(5.1)/[temp.deduct]: the cv the
// DECLARATION spells on the anchor is MATCHED against the
// initializer's, never added on top of it. P = `const auto*` against
// A = `const V*` deduces `auto = V`, so the variable reads `const
// V*`. The pointer arm below peels one `*` off A and spliced the
// pointee `const V` straight into the anchor, yielding `const const
// V*` — a shape no speller can spell. That cost a whole cluster one
// phase later: `types_equal` says `const const V*` != `const V*`, so
// the composite pointer type of `c ? get() : p` ([expr.cond]/7) came
// back empty and `const auto* s = c ? get() : p;` stayed UNTYPED —
// with it the range-for over `*s`, its `__it` / `__end` and the loop
// body (eleven census sites in cpplet's own `probe_construct`).
// Drop from the peeled pointee exactly the qualifiers the pattern
// already spells, one occurrence each; a qualifier the pattern adds
// but A does not have (`const auto* p = <V*>`) simply has nothing to
// strip, which is the qualification conversion doing its job.
NodePtr strip_pattern_cv(const Node* pattern_below_ptr, NodePtr inferred) {
    bool want_const = false;
    bool want_volatile = false;
    for (const Node* p = pattern_below_ptr;
         p && p->kind == NodeKind::QualifiedType && !p->children.empty();
         p = p->children[0].get()) {
        if (p->keyword_id == KeywordId::Const) want_const = true;
        if (p->keyword_id == KeywordId::Volatile) want_volatile = true;
    }
    if (!want_const && !want_volatile) return inferred;
    // Peel the inferred type's whole top-level cv chain, then rebuild
    // it without the qualifiers the pattern spells — order-preserving,
    // so `volatile const V` against `const auto*` keeps the
    // `volatile`.
    std::vector<NodePtr> cv;
    while (inferred && inferred->kind == NodeKind::QualifiedType
           && inferred->children.size() == 1) {
        NodePtr inner = std::move(inferred->children[0]);
        cv.push_back(std::move(inferred));
        inferred = std::move(inner);
    }
    for (auto it = cv.rbegin(); it != cv.rend(); ++it) {
        NodePtr& q = *it;
        if (q->keyword_id == KeywordId::Const && want_const) {
            want_const = false;
            continue;
        }
        if (q->keyword_id == KeywordId::Volatile && want_volatile) {
            want_volatile = false;
            continue;
        }
        q->children[0] = std::move(inferred);
        inferred = std::move(q);
    }
    return inferred;
}


// One `return <expr>;` found in a body, together with the scope its
// operand must be inferred in. That scope is NOT always the body's — a
// return nested in an inner block, in an `if` with an init-statement or
// under a `for` header sees names the body scope does not, so inferring
// `return it;` of `for (auto it = …) return it;` against the body scope
// finds nothing.
//
// `top_level` says the `return` is a DIRECT child of the body Block —
// i.e. one of the returns the pre-widening walk (`collect_returns`)
// saw and deduced from. It is what keeps this widening ONE-SIDED: the
// reference return is the first top-level one whenever the body has
// any, so the answer for every body the old walk could answer is
// unchanged, and a nested return can only ADD a deduction where there
// was none (see `resolve_func_def`).
struct ReturnSite {
    const Node* expr = nullptr;
    const Scope* scope = nullptr;
    bool top_level = false;
};

// A node that opens a NEW function (or requirement) context: every
// `return` below it belongs to THAT function, never to the one being
// deduced. A lambda is the live case (`auto f() { auto g = []{ return
// 1; }; }`); the others are the same rule for a local class's members,
// an out-of-line definition parked under the body, and a
// `requires`-expression's opaque body. `lower_lambdas` rewrites a
// LambdaExpr into a closure ClassDecl whose `operator()` is a FuncDef,
// and `synthesize_pack_capture_closures` parks such a ClassDecl as a
// trailing child of the instance it belongs to, so both spellings have
// to be refused.
bool opens_own_return_context(NodeKind k) {
    return k == NodeKind::LambdaExpr
        || k == NodeKind::FuncDef
        || k == NodeKind::FuncDecl
        || k == NodeKind::ClassDecl
        || k == NodeKind::ClassBody
        || k == NodeKind::CtorDef
        || k == NodeKind::DtorDef
        || k == NodeKind::RequiresExpr;
}

// The ONE body walk behind [dcl.spec.auto] return deduction. It
// answers both questions the rule asks, in one pass:
//
//   * WHICH value-returning `return`s does this body have — every one
//     of them, at any statement depth, each paired with the innermost
//     scope enclosing it (`out`).
//   * Is this body a COROUTINE (`co_return` / `co_await` / `co_yield`
//     anywhere)? Then the return type comes from the promise, not from
//     [dcl.spec.auto], and the caller must leave the slot alone.
//
// It used to be two: `collect_returns`, which scanned the body Block's
// DIRECT children only, and a recursive predicate that merely said
// whether a value return existed anywhere. The gap between them WAS a
// bug (#1051 C6 family E): a function whose every `return` sits inside
// an `if` / `switch` / loop / inner block / `try` — `[](PId id) {
// switch (id) { case PId::A: return true; default: return false; } }`,
// the shape `rule_helpers.h` spells 200+ times — collected NOTHING, the
// `auto` slot stayed undeduced, the closure's `operator()` reached the
// IR with no return type, and every CALL through it lowered to a `Call`
// with no type. Collecting them all is [dcl.spec.auto]/9 as written:
// every `return` deduces, and they must all agree.
//
// One shape the walk must NOT read: an `if constexpr` that
// `evaluate_if_constexpr` has not folded. [stmt.if]/2 makes the
// untaken branch a DISCARDED statement, and [dcl.spec.auto]/9 says a
// discarded `return` does not participate in deduction — so until the
// fold has picked a branch, a `return` under either arm is not yet
// known to be one of this function's returns. The live case is the
// uninstantiated PRIMARY of `template <class T> auto pick(T v) { if
// constexpr (sizeof(T) > 100) { return v; } else { g_ = 1; } }`, whose
// condition is dependent and can never fold: reading `return v;` there
// stamps the PRIMARY's slot with `T`, which then substitutes into
// EVERY instance — `pick<int>`, whose branch is discarded and whose
// return type is `void`, silently becomes `int`. So an unfolded `if
// constexpr` that carries a value-returning `return` is NOT collected
// and raises `undecidable`; one that carries none is simply skipped,
// which leaves the [dcl.spec.auto]/8 void arm reachable over it.
//
// `undecidable` is a REFUSAL TO STAMP FROM THOSE RETURNS, not a
// refusal of the function: a body that also has a top-level `return`
// is deduced from that one exactly as it was before this change (the
// `pick<int>` miscompile above has no top-level value return, which is
// what makes it undecidable). The flag therefore does not abort the
// walk either — the returns after it still have to be collected.
struct BodyScan {
    bool has_value_return = false;
    bool coroutine = false;
    bool undecidable = false;
};

bool is_unfolded_if_constexpr(const Node& n) {
    return n.kind == NodeKind::IfStmt
        && n.keyword_id == KeywordId::Constexpr;
}

BodyScan scan_body_for_returns(const Node& n, SymbolTable& st,
                               const Scope* cur,
                               std::vector<ReturnSite>* out) {
    BodyScan result;
    if (n.kind == NodeKind::CoReturnStmt || n.kind == NodeKind::CoAwaitExpr
        || n.kind == NodeKind::CoYieldExpr) {
        result.coroutine = true;
        return result;
    }
    if (n.kind == NodeKind::ReturnStmt && !n.children.empty()
        && n.children[0]) {
        result.has_value_return = true;
        if (out) out->push_back({n.children[0].get(), cur, false});
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        if (opens_own_return_context(c->kind)) continue;
        const Scope* inner = cur;
        if (const Scope* s = st.scope_for(c.get())) inner = s;
        const std::optional<bool> taken = is_unfolded_if_constexpr(*c)
            ? semantics::if_constexpr_condition(*c, st, inner) : std::nullopt;
        if (taken) {
            const std::size_t arm = *taken ? 1 : 2;
            if (c->children.size() <= arm || !c->children[arm]) continue;
            const Node& kept = *c->children[arm];
            const Scope* arm_scope = st.scope_for(&kept);
            BodyScan sub = scan_body_for_returns(kept, st, arm_scope ? arm_scope : inner, out);
            if (sub.coroutine) {
                result.coroutine = true;
                return result;
            }
            result.undecidable |= sub.undecidable;
            result.has_value_return |= sub.has_value_return;
            continue;
        }
        if (is_unfolded_if_constexpr(*c)) {
            // Probe it WITHOUT collecting: a value return under an
            // undecided branch is not known to be one of this
            // function's returns, so it may not be deduced FROM;
            // anything else under it is invisible to the deduction.
            BodyScan probe = scan_body_for_returns(*c, st, inner, nullptr);
            if (probe.coroutine) {
                result.coroutine = true;
                return result;
            }
            if (probe.has_value_return || probe.undecidable) {
                result.undecidable = true;
            }
            continue;
        }
        BodyScan sub = scan_body_for_returns(*c, st, inner, out);
        if (sub.coroutine) {
            result.coroutine = true;
            return result;
        }
        if (sub.undecidable) result.undecidable = true;
        if (sub.has_value_return) result.has_value_return = true;
    }
    return result;
}

// The `void` the rule above deduces, as a fresh BuiltinType node
// stamped with the declaration's own source location so diagnostics and
// the untyped census point at the function, not at nothing.
NodePtr make_void_type(const Node& at) {
    auto void_t = std::make_unique<Node>();
    void_t->kind = NodeKind::BuiltinType;
    void_t->keyword_id = KeywordId::Void;
    void_t->start_loc = at.start_loc;
    void_t->end_loc = at.end_loc;
    return void_t;
}

// True when the inferred type still mentions a name the
// instantiator has marked dependent (an un-substituted template
// parameter, e.g. `transform_view<vector<int>, F>` inferred from the
// PRIMARY `__transform_closure<F>::operator()`'s return type before
// the picker re-pinned the call to the `<__lambda_19>` instance).
//
// Writing that into the `auto` slot is permanent: the slot stops
// being `auto`, so the later resolve hops — which do have the
// substituted instance — never get to correct it, and the lowerer
// ends up with a type it cannot spell a canonical name for
// (`(Local tv ?)` → "member-call on non-class type"). Leaving the
// `auto` in place costs one more hop and keeps the slot open. #268.
bool mentions_dependent_name(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && mentions_dependent_name(*c)) return true;
    }
    return false;
}

// Does `type` name a member type of a class template, `L` of `Tree<K>` as `L lower(const K&)` in it
// says, outside of that template? What it is there, an instance says.
bool names_type_of_other_class_template(const Node& type, const Scope* scope) {
    const Declaration* const d = type.kind == NodeKind::NameRef ? type.resolved_decl : nullptr;
    const Scope* const in = d && d->kind == DeclKind::Type ? d->owning_scope : nullptr;
    if (scope && in && in->kind == ScopeKind::Class && scope_inside_template(in)) {
        const Scope* s = scope;
        while (s && s != in) s = s->parent;
        if (!s) return true;
    }
    // Of `Tree<int>::L` only the arguments.
    const bool path = type.kind == NodeKind::QualifiedName;
    return std::any_of(type.children.begin(), type.children.end(), [&](const NodePtr& c) {
        return c && !(path && c->kind == NodeKind::NameRef && c != type.children[0])
            && names_type_of_other_class_template(*c, scope);
    });
}

// Does the type `t`, seen through aliases, have a pointer at its top, under its cv? Then `t` is written
// with it. `auto* b = std::begin(v);` infers `iterator`, a member alias of `T*` (c6f4 of #1496).
static bool expose_pointer(NodePtr& t, SymbolTable& st, const Scope* scope, const InstanceRegistry* reg) {
    NodePtr* core = &t;
    const auto below_cv = [](NodePtr* n) {
        while (*n && (*n)->kind == NodeKind::QualifiedType && (*n)->children.size() == 1) n = &(*n)->children[0];
        return n;
    };
    core = below_cv(core);
    if (!*core) return false;
    if ((*core)->kind != NodeKind::PointerType) {
        const Node* const named = peel_type_alias_chain(core->get(), st, scope, reg);
        const Node* const bare = named && named != core->get() ? ast_helpers::peel_cv(named) : nullptr;
        if (!bare || bare->kind != NodeKind::PointerType) return false;
        *core = deep_copy(*named);
        core = below_cv(core);
    }
    return *core && (*core)->kind == NodeKind::PointerType && !(*core)->children.empty();
}

// A type that is known to be no pointer: a built-in one, a class, an enumeration, ….
static bool known_no_pointer(const Node& t, SymbolTable& st, const Scope* scope, const InstanceRegistry* reg) {
    const Node* const named = peel_type_alias_chain(ast_helpers::peel_cv(&t), st, scope, reg);
    const Node* const core = named ? ast_helpers::peel_cv(named) : nullptr;
    if (!core || tree_has_dependent_name_ref(*core)) return false;
    switch (core->kind) {
    case NodeKind::BuiltinType:
        return !is_auto_builtin(*core);
    case NodeKind::ArrayType: case NodeKind::FunctionType: case NodeKind::MemberPointerType:
        return true;
    case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId: {
        if (semantics::enumeration_named(*core)) return true;
        const Declaration* const cls = class_instance_for_type(*core, st, scope, reg);
        return cls && cls->kind == DeclKind::Type && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl;
    }
    default:
        return false;
    }
}

// What `auto` is in `pattern`, a chain of `*` and cv over it (`auto*`, `const auto* const*`), for the type
// `t` ([dcl.type.auto.deduct], [temp.deduct.type]/8): each `*` takes one pointer off `t`. The cv that the
// pattern spells at a level is matched against that of `t`, not stacked on top of it (#1453); one that only
// `t` has is part of `auto` below the last `*` and no match above it. Null when `t` is no such pointer;
// `refused` says that it is known to be none.
static NodePtr match_pointer_pattern(const Node& pattern, NodePtr t, SymbolTable& st, const Scope* scope,
                                     const InstanceRegistry* reg, bool* refused = nullptr) {
    const Node* p = &pattern;
    for (;;) {
        const Node* const level = p;
        p = ast_helpers::peel_cv(p);
        if (!p || !t) return nullptr;
        if (p->kind != NodeKind::PointerType) return strip_pattern_cv(level, std::move(t));
        if (p->children.empty()) return nullptr;
        if (!expose_pointer(t, st, scope, reg)) {
            if (refused) *refused = known_no_pointer(*t, st, scope, reg);
            return nullptr;
        }
        t = strip_pattern_cv(level, std::move(t));
        if (!t || t->kind != NodeKind::PointerType) {
            if (refused && t) *refused = true;
            return nullptr;
        }
        hoist_child(t, 0);
        p = p->children[0].get();
    }
}

// What `auto` is in a reference to it, `auto&`, or to a pointer to it, `auto* const&`, for an operand of
// the type `inferred`. The referent does not decay ([temp.deduct.call]/3).
static NodePtr referent_for_reference_pattern(const Node& type, NodePtr inferred, SymbolTable& st,
                                              const Scope* scope, const InstanceRegistry* reg,
                                              bool* refused = nullptr) {
    inferred = strip_top_reference(std::move(inferred));
    const Node* const below = anchor_chain_below_reference(type);
    if (below && wrapper_chain_has_pointer(*below))
        return match_pointer_pattern(*below, std::move(inferred), st, scope, reg, refused);
    return strip_reference_pattern_cv(type, std::move(inferred), st, scope, reg);
}

// The same for an object of the type `type`, `auto*`, that a value of the type `inferred` initializes
// ([dcl.spec.auto.deduct]/(5.1)): an array and a function are the pointer that they decay to, and the cv of
// the value itself is dropped ([temp.deduct.call]/2). Asked for a variable and for a return.
static NodePtr pointee_for_pointer_pattern(const Node& type, NodePtr inferred, SymbolTable& st,
                                           const Scope* scope, const InstanceRegistry* reg,
                                           bool* refused = nullptr) {
    inferred = decay_auto_inference(std::move(inferred));
    if (!inferred) return nullptr;
    if (expose_pointer(inferred, st, scope, reg))
        while (inferred->kind == NodeKind::QualifiedType) hoist_child(inferred, 0);
    return match_pointer_pattern(type, std::move(inferred), st, scope, reg, refused);
}

}  // namespace

bool typed_by_a_dependent_call(const Node& e, int depth) {
    switch (e.kind) {
        case NodeKind::NameRef: {   // `auto r = f(t); return r;`
            const Node* const v = e.resolved_decl && e.resolved_decl->kind == DeclKind::Variable ? e.resolved_decl->ast_node.get() : nullptr;
            return v && depth < 16 && v->kind == NodeKind::VarDecl && v->children.size() > 2 && v->children[0] && v->children[2]
                && contains_auto_anchor(*v->children[0]) && typed_by_a_dependent_call(*v->children[2], depth + 1);
        }
        case NodeKind::LambdaExpr: case NodeKind::RequiresExpr: case NodeKind::SizeofExpr: case NodeKind::SizeofType:
        case NodeKind::NoexceptExpr: case NodeKind::NamedCast: case NodeKind::DecltypeExpr:
            return false;
        default: break;
    }
    if (e.kind == NodeKind::CallExpr && e.children.size() >= 2 && e.children[0] && e.children[1]) {
        const Node& callee = *e.children[0];
        const Declaration* const d = callee.resolved_decl;
        const bool by_arguments = callee.kind == NodeKind::NameRef && !callee.is_global_qualified
            && (!d || (d->kind == DeclKind::Function && !scope_pred::is_class(d->owning_scope)));
        if (by_arguments && std::any_of(e.children[1]->children.begin(), e.children[1]->children.end(),
                                        [](const NodePtr& a) { return a && expr_is_dependent_in_pattern(*a); })) return true;
    }
    return std::any_of(e.children.begin(), e.children.end(),
                       [&](const NodePtr& c) { return c && typed_by_a_dependent_call(*c, depth); });
}

namespace {

// ... of a `return` in `n`, the body of a function?
bool returns_a_dependent_call(const Node& n) {
    if (n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::ClassDecl) return false;
    if (n.kind == NodeKind::ReturnStmt) return !n.children.empty() && n.children[0] && typed_by_a_dependent_call(*n.children[0]);
    return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && returns_a_dependent_call(*c); });
}

// #577 — both resolvers report whether they actually deduced
// something, so the CB-200 residual loop can count auto-progress in
// its break condition. Once deduced, the type no longer contains an
// auto anchor, so a re-walk reports false — the count is monotone
// and cannot keep the fixpoint loop alive spuriously. That monotony
// holds ONLY because of the contains_auto_anchor guard on the
// inferred type below: without it, `auto v = g();` with g's own
// `auto` return still undeduced infers to `auto`, the splice swaps
// `auto` for `auto`, and the site "succeeds" again every round —
// the exact self-confirming counter that made the first #577 landing
// non-convergent on big std TUs (night-7).
bool resolve_var_decl(Node& vd, SymbolTable& st, const Scope* scope,
                      const InstanceRegistry* reg) {
    if (vd.children.size() < 3) return false;
    Node& type = *vd.children[0];
    if (!contains_auto_anchor(type)) return false;
    const Node& init = *vd.children[2];
    const long guesses = undecided_alias_pick_count();
    NodePtr inferred = infer_type(init, st, scope, reg);
    static const bool dbg = std::getenv("CPPLET_DBG_PICK") != nullptr;
    if (dbg) {
        const Node* nm = vd.children.size() > 1 ? vd.children[1].get() : nullptr;
        std::fprintf(stderr, "[resolve-auto] var %s @%u: inferred=%d dep=%d anchor=%d\n",
                     nm && nm->kind == NodeKind::NameRef ? std::string(nm->text).c_str() : "?",
                     vd.start_loc.line, inferred ? (int)inferred->kind : -1,
                     inferred ? (int)mentions_dependent_name(*inferred) : -1,
                     inferred ? (int)contains_auto_anchor(*inferred) : -1);
    }
    if (!is_decltype_auto(type))
        inferred = qualify_member_expression_type(std::move(inferred), init,
            DecltypeCategoryContext{&st, scope, reg});
    if (!inferred) return false;
    if (mentions_dependent_name(*inferred) || names_type_of_other_class_template(*inferred, scope)) return false;
    // #1122 — the inferred spelling may still name an alias template
    // (`remove_reference_t<vector<P>&>&&` from `std::move`). Reduce it
    // here, before the deduction rules read the shape.
    reduce_inferred_alias_ids(inferred, st);
    // `auto c = a.v;` with `cond_t<is_same<B, Box<int>>::value, R2, R1> a;`, where `B` has no type yet: a type on a guess is
    // taken when no later round knows better.
    if (undecided_alias_pick_count() != guesses && st.instance_registry() && !st.instance_registry()->arguments_are_final()) {
        st.instance_registry()->note_argument_without_verdict();
        return false;
    }
    // #577 — an inferred type that still contains an `auto` anchor is
    // a non-answer (e.g. the initializer calls a function whose own
    // return type hasn't been deduced yet). Splicing it would swap
    // `auto` for `auto` while reporting progress — the CB-200 loop's
    // break condition counts that as forward motion forever (the
    // night-7 non-convergence). Leave the slot open for a later hop.
    if (contains_auto_anchor(*inferred) || semantics::has_undeduced_argument(*inferred, scope)) return false;
    // `auto b = B(vt<T>);` where the arguments of `B` are deduced in an instance.
    if (semantics::is_undeduced_class(*inferred, scope)) return false;
    // #3134 — a string literal is an lvalue of type `const charT[N]`
    // ([expr.prim.literal]/1), which `infer_type` reports decayed: a
    // reference placeholder or `decltype(auto)` deduces from the array
    // lvalue itself (`auto&& r = "ab";` is `const char (&)[3]`).
    if (is_decltype_auto(type) || wrapper_chain_has_reference(type)) {
        if (NodePtr lit = string_literal_lvalue_type(init)) inferred = std::move(lit);
    }
    bool fwd_slot = false;    // a cv-free `auto&&` (#2740)
    bool fwd_lvalue = false;  // ... over an lvalue: the slot became `&`
    // Template-style deduction per [dcl.spec.auto.deduct]:
    //   - bare `auto` / non-reference wrapper (`const auto`): full
    //     decay — strip top-level ref + cv, decay arrays / functions.
    //   - reference wrapper (`auto&`, `const auto&`): strip outer
    //     reference only — the wrapper supplies the binding and cv
    //     of the referent is preserved.
    //   - `decltype(auto)`: preserve value category — wrap the
    //     inferred type in `ReferenceType` when init is an lvalue
    //     (and the inference didn't already produce a reference).
    if (is_decltype_auto(type)) {
        // [dcl.type.decltype]/1, same rule as the return-type leg
        // (#628, #818, #765): a bare id-expression / member access
        // NAMES an entity, so the deduced type is that entity's
        // declared type — `const int` for `decltype(auto) d = ci;`,
        // not `const int&`. A non-naming lvalue (`(ci)`, `arr[0]`,
        // `*p`, `static_cast<int&>(i)`) yields `T&`, an xvalue
        // (`static_cast<int&&>(i)`) yields `T&&`.
        inferred = apply_decltype_category(
            std::move(inferred), init,
            DecltypeCategoryContext{&st, scope, reg});
    } else if (wrapper_chain_has_reference(type)) {
        // #2740 — a cv-free `auto&&` variable is a FORWARDING reference
        // ([dcl.type.auto.deduct]/2.1 → [temp.deduct.call]/3): an
        // LVALUE initializer deduces `auto = A&` and the declared type
        // collapses to `A&` ([dcl.ref]/6). The splice below kept the
        // written `&&`, so `decltype(r)` of `auto&& r = i;` read `int&&`
        // and `std::forward<decltype(r)>(r)` moved from the lvalue.
        // Asked BEFORE the top reference is stripped (an `int&`-typed
        // call is an lvalue); the early reader `infer_through_auto_init`
        // (deduce_names.cpp) asks the same predicate, so the two agree.
        // Anything not proven an lvalue keeps the written `&&`.
        fwd_slot = is_forwarding_placeholder(type);
        inferred = expose_reference_alias(std::move(inferred), st, scope, reg);
        if (forwarding_auto_deduces_lvalue_ref(
                type, inferred.get(), init,
                DecltypeCategoryContext{&st, scope, reg})) {
            type.punct_id = PunctuatorId::Amp;
            fwd_lvalue = true;
        } else {
            // d15 — `auto&& x = mki();` is `int&&` ([expr.type]/2).
            inferred = forwarding_auto_prvalue_type(
                type, std::move(inferred), init,
                DecltypeCategoryContext{&st, scope, reg});
        }
        inferred = referent_for_reference_pattern(type, std::move(inferred), st, scope, reg);
        if (!inferred) return false;
    } else if (wrapper_chain_has_pointer(type)) {
        inferred = pointee_for_pointer_pattern(type, std::move(inferred), st, scope, reg);
        // Initializer didn't yield a pointer type — leave the
        // declaration un-deduced so downstream lowering surfaces
        // a clean diagnostic instead of an internally-consistent
        // wrong type.
        if (!inferred) return false;
    } else {
        inferred = decay_auto_inference(std::move(inferred));
    }
    if (inferred && g_check_placeholders) {
        const Node* nm = vd.children[1].get();
        const std::string what = nm && nm->kind == NodeKind::NameRef
            ? "type of '" + std::string(nm->text) + "'"
            : std::string("variable type");
        // [dcl.type.auto.deduct]/2 constrains the type deduced FOR THE
        // PLACEHOLDER, not the referent the splice below stores:
        // `C auto&& x = lvalue;` deduces `U&`.
        // #2740: the slot already reads `&` once `fwd_lvalue` is set.
        if (fwd_slot) {
            NodePtr lref = lvalue_reference_to(*inferred);
            if (fwd_lvalue)
                check_placeholder_constraint(type, *lref, nullptr, vd, what,
                                             st, scope);
            else
                check_placeholder_constraint(type, *inferred, lref.get(), vd,
                                             what, st, scope);
        } else {
            check_placeholder_constraint(type, *inferred, nullptr, vd, what,
                                         st, scope);
        }
    }
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        vd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
    return true;
}

// `new auto(e)` makes an object of the type that `auto x(e);` declares ([dcl.type.auto.deduct]/2).
bool resolve_new_type(Node& e, SymbolTable& st, const Scope* scope, const InstanceRegistry* reg) {
    const std::size_t at = e.is_pack ? 1 : 0;   // behind the arguments of a placement form
    if (e.children.size() != at + 2 || !e.children[at] || !e.children[at + 1]
        || !contains_auto_anchor(*e.children[at])) return false;
    NodePtr* init = &e.children[at + 1];
    if ((*init)->kind == NodeKind::ParenExpr || (*init)->kind == NodeKind::ArgList
        || (*init)->kind == NodeKind::InitList) {
        if ((*init)->children.size() != 1 || !(*init)->children[0]) return false;
        init = &(*init)->children[0];
    }
    if ((*init)->kind == NodeKind::CommaExpr) return false;   // `new auto(1, 2)`: two initializers
    Node variable;
    variable.kind = NodeKind::VarDecl;
    variable.start_loc = e.start_loc;
    variable.end_loc = e.end_loc;
    variable.children.push_back(std::move(e.children[at]));
    variable.children.push_back(std::make_unique<Node>());
    variable.children.push_back(std::move(*init));
    const bool resolved = resolve_var_decl(variable, st, scope, reg);
    e.children[at] = std::move(variable.children[0]);
    *init = std::move(variable.children[2]);
    return resolved;
}

// [dcl.spec.auto]/9's "deduced ... same type" is TYPE identity, not
// SPELLING identity: `using MyInt = int; auto f(int n) { MyInt m = n;
// return m; return n; }` has two returns of ONE type, and an alias is
// not a type. `types_equal` is structural and never peels an alias, so
// it answered "different" and the whole function lost its return type
// — on a body the pre-widening walk already looked at, which is why
// this is a widening of its own and not a detail of the one above.
//
// The second opinion is the registry-KEY contract, the one speller
// whose job is "two semantically equivalent type spellings produce
// identical output" (it peels every non-dependent alias at any depth)
// — the same instrument `same_canonical_type` (overload_types.cpp, #1385)
// uses for the same question one phase later, with the same two
// escape hatches refused so that two UNSPELLABLE types never collapse
// into one. It is only ever consulted after `types_equal` has said no,
// so it can add agreement, never remove it.
bool same_deduced_type(const Node& a, const Node& b, const target::TargetInfo& ti) {
    if (types_equal(a, b)) return true;
    std::string sa;
    if (!canonical::spell(a, sa, ti) || sa.empty()) return false;
    std::string sb;
    if (!canonical::spell(b, sb, ti) || sb.empty()) return false;
    if (sa != sb) return false;
    if (sa.find("<expr>") != std::string::npos) return false;
    if (sa.find(canonical::kAliasDepthExceeded) != std::string::npos) {
        return false;
    }
    return true;
}

// [dcl.spec.auto]/9 deduces a TYPE; `infer_type` hands back the
// SPELLING the returned entity was declared with. When that spelling
// is a name introduced INSIDE the body — a function-local `using` /
// `typedef` — the deduced slot it is spliced into sits OUTSIDE the
// body, where the name is not visible. In a NON-template that is
// invisible (the pin on the copied NameRef still reaches the one
// alias Declaration, and every consumer follows the pin); in a
// function TEMPLATE it is fatal, because the primary's return slot is
// deduced once and then COPIED into each instance, where the pin
// names the PRIMARY's body-local alias and no instance scope contains
// it: `lower_type` resolves nothing, the instance is emitted with NO
// `(Returns …)` at all, and every call to it lowers untyped. With a
// scalar that only shows up in the census (`std::visit`'s `using __R
// = decltype(vis(…)); __R out{}; return out;`, std/variant:339-342 —
// the 2 NON-EXEMPT operands left on cpplet's own compiler.cpp); with
// a CLASS it traps (`member-call on non-class type: <untyped>.get`).
//
// So reduce every body-local ALIAS spelling to the alias TARGET
// before the slot is stamped, chasing an alias whose target is itself
// a body-local alias. A body-local name that is NOT an alias (a local
// class) is left exactly as it is: that name IS the type, not a
// spelling of one, and the instance carries its own copy of the
// declaration. An alias that cannot be reduced refuses the deduction
// (returns false) rather than stamping a name the return slot cannot
// see — the same one-sidedness the rest of this function keeps.
//
// Matching is by the PIN when there is one. Inside an uninstantiated
// TEMPLATE there often is not: `using R = T;` marks both its name and
// its target `dependent` and `build_scopes` pins neither, so the pin
// alone misses exactly the alias-to-a-template-parameter shape. For an
// unpinned NameRef the fallback is the NAME, and only when the body
// declares exactly ONE alias by that name — a shadowed name has no
// single answer here, and a wrong reduction would stamp the wrong
// type rather than none.
struct LocalAlias {
    const Declaration* decl = nullptr;  // the pin, when there is one
    std::string_view name;              // the alias name
    const Node* decl_node = nullptr;    // the UsingAliasDecl/TypedefDecl
    bool name_is_unique = true;         // false once a second one appears
};
using LocalAliasSet = std::vector<LocalAlias>;

// A type DECLARED in the body (a local class / enum). Round 2 left
// these out of the picture and that was door 2 of the review's REJECT:
// `using R = S;` with a body-local `struct S` shadowing a namespace
// `S` reduced to the bare name `S`, which at the return slot binds to
// the NAMESPACE one — a silent wrong type (a 3-int object read as
// `struct{char;}`). A local class is the declared boundary of this
// whole fix: its name IS the type and nothing outside the body can
// spell it, so a reduction that lands on one REFUSES (the base's loud
// untyped stays; the real answer is the instance's own copy of the
// declaration, #1367 territory).
struct LocalTypeDecl {
    const Declaration* decl = nullptr;
    std::string_view name;
};
using LocalTypeSet = std::vector<LocalTypeDecl>;

void collect_body_local_aliases(const Node& n, LocalAliasSet& out,
                                LocalTypeSet& types) {
    if (n.kind == NodeKind::UsingAliasDecl
        || n.kind == NodeKind::TypedefDecl) {
        if (const Node* nm = ast_helpers::alias_name_of(n)) {
            if (nm->kind == NodeKind::NameRef && !nm->text.empty()) {
                LocalAlias a;
                a.decl = nm->resolved_decl;
                a.name = nm->text;
                a.decl_node = &n;
                for (auto& prev : out) {
                    if (prev.name == a.name) {
                        prev.name_is_unique = false;
                        a.name_is_unique = false;
                    }
                }
                out.push_back(a);
            }
        }
    }
    if (n.kind == NodeKind::ClassDecl) {
        for (const auto& c : n.children) {
            if (c && c->kind == NodeKind::NameRef && !c->text.empty()) {
                types.push_back(LocalTypeDecl{c->resolved_decl, c->text});
                break;
            }
        }
    } else if (n.kind == NodeKind::EnumDecl) {
        // The NAME slot through the one layout reader: an unnamed
        // `enum : u64 {…}` puts its enum-BASE where a name would be,
        // and recording `u64` as a body-local type made every alias
        // reduction through `u64` stop at Overrun (n1).
        const Node* c = ast_helpers::enum_decl_parts(n).name;
        if (c && c->kind == NodeKind::NameRef && !c->text.empty()) {
            types.push_back(LocalTypeDecl{c->resolved_decl, c->text});
        }
    }
    // A nested function / class body declares aliases of its OWN, not
    // of this one — and `opens_own_return_context` already names that
    // boundary for the return walk. Reuse it so the two agree.
    for (const auto& c : n.children) {
        if (!c) continue;
        if (opens_own_return_context(c->kind)) {
            // A local CLASS is one of the kinds this walk does not
            // descend into — but its NAME is precisely what must be
            // recorded, so record it here and still do not descend.
            if (c->kind == NodeKind::ClassDecl) {
                for (const auto& g : c->children) {
                    if (g && g->kind == NodeKind::NameRef && !g->text.empty()) {
                        types.push_back(LocalTypeDecl{g->resolved_decl, g->text});
                        break;
                    }
                }
            }
            continue;
        }
        collect_body_local_aliases(*c, out, types);
    }
}

// Does this spelling name one of the body's OWN type declarations?
bool names_body_local_type(const Node& n, const LocalTypeSet& types) {
    if (n.kind == NodeKind::NameRef && !n.text.empty()) {
        for (const LocalTypeDecl& t : types) {
            if (n.resolved_decl && t.decl) {
                if (n.resolved_decl == t.decl) return true;
            } else if (t.name == n.text) {
                return true;
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && names_body_local_type(*c, types)) return true;
    }
    return false;
}

// Does `type` name the closure class of a lambda in `body`?
bool names_closure_of(const Node& type, const Node& body) {
    if (type.kind == NodeKind::NameRef && !type.text.empty() && type.text.rfind("__lambda", 0) == 0) {
        const std::function<bool(const Node&)> holds = [&](const Node& n) {
            return (n.kind == NodeKind::LambdaExpr && n.text == type.text)
                || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && holds(*c); });
        };
        return holds(body);
    }
    return std::any_of(type.children.begin(), type.children.end(),
                       [&](const NodePtr& c) { return c && names_closure_of(*c, body); });
}

// The body-local alias a NameRef denotes, or null.
const LocalAlias* body_local_alias_for(const Node& nr,
                                       const LocalAliasSet& s) {
    if (nr.kind != NodeKind::NameRef) return nullptr;
    if (nr.resolved_decl) {
        for (const LocalAlias& a : s) {
            if (a.decl && a.decl == nr.resolved_decl) return &a;
        }
        // A pin that names something else is an answer: this NameRef
        // is not one of the body's aliases, whatever it is spelled.
        return nullptr;
    }
    if (nr.text.empty()) return nullptr;
    for (const LocalAlias& a : s) {
        if (a.name == nr.text) return a.name_is_unique ? &a : nullptr;
    }
    return nullptr;
}

bool contains_decltype_expr(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    for (const auto& c : n.children) {
        if (c && contains_decltype_expr(*c)) return true;
    }
    return false;
}

// false = a body-local alias was found that could not be reduced.
//
// The alias TARGET has to be visible at the return slot too, and one
// shape never is: a `decltype(<expr>)`, whose operand names the body's
// own parameters and locals. `std/variant:339` is exactly that
// (`using __R = decltype(vis(v.__store_.head_));`), and splicing the
// `decltype` verbatim into the PRIMARY's return slot is strictly worse
// than the alias name it replaced — it made `std::visit(lambda, v)`
// unresolvable (`tests/std/variant/visit_basic`, caught by the std
// gate). So a `decltype` target is put through `infer_decltype_type`,
// the ONE authority for what a `decltype` denotes, in the scope the
// return was inferred in: inside the uninstantiated primary it cannot
// answer (the operand is dependent) and the deduction is refused, which
// leaves the primary's slot `auto` — and that is what lets
// `resolve_func_def` run again on the INSTANCE, where the operand IS
// concrete and the answer is a real type.
//
// Three answers, not two (the round-2 review's doors 1 and 3):
//   Ok      — nothing to reduce, or every reduction succeeded.
//   Refuse  — a body-local alias was found that cannot be reduced, or
//             the reduction lands on a body-local TYPE. The deduction
//             is refused: the base's loud untyped is better than a
//             name the slot resolves to something ELSE.
//   Overrun — the hop bound was hit. NOT a refusal: a 10-hop alias
//             chain in a non-template is a program the base compiles
//             and RUNS (the pin on the copied NameRef reaches the
//             alias), so the caller keeps the ORIGINAL spelling and
//             the deduction stands. The bound exists to stop a cycle,
//             not to delete a valid return type.
enum class Reduce { Ok, Refuse, Overrun };

Reduce reduce_body_local_aliases(NodePtr& t, const LocalAliasSet& s,
                                 const LocalTypeSet& types, SymbolTable& st,
                                 const Scope* scope, int hops = 0) {
    if (!t) return Reduce::Ok;
    // Door 1: a component of a QualifiedName is NOT this spelling to
    // reduce. `typename T::S` asks QUALIFIED lookup for `S` in `T`,
    // and an unrelated body-local `using S = int;` has no bearing on
    // it — round 2 rewrote that component by bare name and turned a
    // valid program into a trap (run/local/c6k2rv-o.in). Leaving the
    // subtree alone is exactly the base's behaviour for it, so this
    // stays one-sided: we neither reduce nor refuse in there.
    if (t->kind == NodeKind::QualifiedName) return Reduce::Ok;
    if (const LocalAlias* a = body_local_alias_for(*t, s)) {
        if (hops >= 8) return Reduce::Overrun;  // cycle / pathological chain
        const Node* decl_node = a->decl_node;
        if (!decl_node && a->decl) decl_node = a->decl->ast_node;
        const Node* tgt =
            decl_node ? ast_helpers::alias_target_of(*decl_node) : nullptr;
        if (!tgt) return Reduce::Refuse;
        NodePtr rep;
        if (tgt->kind == NodeKind::DecltypeExpr) {
            rep = infer_decltype_type(*tgt, st, scope);
            if (!rep || contains_decltype_expr(*rep)
                || contains_auto_anchor(*rep)) {
                return Reduce::Refuse;
            }
        } else {
            rep = deep_copy(*tgt);
        }
        if (!rep) return Reduce::Refuse;
        // Door 2: the replacement must be spellable at the slot. A
        // body-local class/enum name is not — outside the body it
        // binds to whatever else carries that name. KEEP the original
        // spelling (Overrun), never refuse: the base stamped the alias
        // and in a non-template the pin resolves it to the local class
        // (the program runs); in a template it stays the base's loud
        // untyped instead of a silently WRONG outer class (round-3
        // review: `struct S{…}; using R = S; R out; return out;` ran on
        // the base and trapped on a Refuse).
        if (!types.empty() && names_body_local_type(*rep, types)) {
            return Reduce::Overrun;
        }
        t = std::move(rep);
        return reduce_body_local_aliases(t, s, types, st, scope, hops + 1);
    }
    for (auto& c : t->children) {
        Reduce r = reduce_body_local_aliases(c, s, types, st, scope, hops);
        if (r != Reduce::Ok) return r;
    }
    return Reduce::Ok;
}

// Reduce on a COPY and commit only on Ok, so an Overrun leaves the
// inferred tree byte-identical to what the base would have stamped.
// Returns false only for a real refusal.
bool reduce_or_keep(NodePtr& inferred, const LocalAliasSet& s,
                    const LocalTypeSet& types, SymbolTable& st,
                    const Scope* scope) {
    if (s.empty() || !inferred) return true;
    NodePtr work = deep_copy(*inferred);
    if (!work) return true;
    switch (reduce_body_local_aliases(work, s, types, st, scope)) {
        case Reduce::Ok:
            inferred = std::move(work);
            return true;
        case Reduce::Overrun:
            return true;  // keep the original spelling
        case Reduce::Refuse:
            return false;
    }
    return false;
}

// `decltype(l(x)) r = 5; return r;`: the operand names what only the body can see.
// false = the type is not known yet.
bool reduce_decltypes(NodePtr& type, SymbolTable& st, const Scope* scope) {
    if (!type || !contains_decltype_expr(*type)) return true;
    if (type->kind == NodeKind::DecltypeExpr) {
        NodePtr named = infer_decltype_type(*type, st, scope);
        if (!named || contains_decltype_expr(*named)) return false;
        type = std::move(named);
        return true;
    }
    return std::all_of(type->children.begin(), type->children.end(),
                       [&](NodePtr& c) { return reduce_decltypes(c, st, scope); });
}

// Does `type` hold a dependent name that nothing around `scope` declares,
// or (`R<auto>`, of an argument not deduced yet) a placeholder?
bool names_foreign_parameter(const Node& type, const Scope* scope) {
    if (is_auto_builtin(type)) return true;
    if (type.kind == NodeKind::NameRef && type.is_dependent && !type.resolved_decl) {
        bool declared = false;
        for (const Scope* s = scope; s && !declared; s = s->parent) {
            const auto* found = s->find_direct(type.text);
            declared = found && !found->empty();
        }
        if (!declared) return true;
    }
    return std::any_of(type.children.begin(), type.children.end(),
                       [&](const auto& c) { return c && names_foreign_parameter(*c, scope); });
}

// Does `type` name a template parameter of a function template that `expr`
// calls?
bool names_callee_parameter(const Node& type, const Node& expr) {
    if (!tree_has_dependent_name_ref(type)) return false;
    if (expr.kind == NodeKind::CallExpr && !expr.children.empty() && expr.children[0]) {
        const Node* callee = expr.children[0].get();
        const Declaration* d = callee->resolved_decl;
        while ((callee->kind == NodeKind::MemberAccess || callee->kind == NodeKind::QualifiedName)
               && !callee->children.empty() && callee->children.back()) callee = callee->children.back().get();
        if (callee->kind == NodeKind::TemplateId && !callee->children.empty() && callee->children[0])
            callee = callee->children[0].get();
        if (callee->resolved_decl) d = callee->resolved_decl;
        const Node* tmpl = d && d->is_template && d->kind == DeclKind::Function ? d->template_decl_node.get() : nullptr;
        if (tmpl && tmpl->kind == NodeKind::TemplateDecl && !tmpl->children.empty() && tmpl->children[0]) {
            std::unordered_set<std::string_view> names;
            for (const auto& p : tmpl->children[0]->children)
                if (p) for (const auto& c : p->children) if (c && c->kind == NodeKind::NameRef) names.insert(c->text);
            const std::function<bool(const Node&)> named = [&](const Node& n) {
                if (n.kind == NodeKind::NameRef && n.is_dependent && names.count(n.text) != 0) return true;
                return std::any_of(n.children.begin(), n.children.end(), [&](const auto& c) { return c && named(*c); });
            };
            if (named(type)) return true;
        }
    }
    return std::any_of(expr.children.begin(), expr.children.end(),
                       [&](const auto& c) { return c && names_callee_parameter(type, *c); });
}

NodePtr infer_func_def_return(const Node& fd, SymbolTable& st, const Scope* outer_scope,
                      const InstanceRegistry* reg) {
    if (fd.children.size() < 4) return nullptr;
    if (!contains_auto_anchor(*fd.children[0])) return nullptr;
    NodePtr type_copy = deep_copy(*fd.children[0]);
    Node& type = *type_copy;
    // #2723 — whether the slot is a forwarding `auto&&` and whether the
    // #994 arm below proved its operand an lvalue (deduced `U&`).
    bool fwd_slot = false;
    bool fwd_lvalue = false;
    const Node& body = *fd.children[3];
    const Scope* body_scope = st.scope_for(&body);
    if (!body_scope) body_scope = outer_scope;
    std::vector<ReturnSite> returns;
    const BodyScan scan =
        scan_body_for_returns(body, st, body_scope, &returns);
    // A coroutine's return type is the promise's business, not
    // [dcl.spec.auto]'s — leave the slot exactly as written.
    if (scan.coroutine) return nullptr;
    // Which of the collected sites are the ones the pre-widening walk
    // saw: the `return`s that are DIRECT children of the body Block.
    // Marked here rather than in the walk because that is exactly the
    // old `collect_returns`, spelled once, next to the rule it serves.
    std::size_t top_level_count = 0;
    // A bare top-level `return;` is a top-level site too — one that
    // deduces `void` ([dcl.spec.auto]/9); next to any value-returning
    // `return` the body is ill-formed, so it must not fall through to
    // "no top-level site" and deduce from a NESTED one (round-3
    // review: `auto f(int k){ if (k) { return 7; } return; }`).
    bool top_level_void = false;
    if (body.kind == NodeKind::Block) {
        for (const auto& c : body.children) {
            if (!c || c->kind != NodeKind::ReturnStmt) continue;
            if (c->children.empty() || !c->children[0]) {
                top_level_void = true;
                continue;
            }
            for (auto& site : returns) {
                if (site.expr == c->children[0].get()) {
                    site.top_level = true;
                    ++top_level_count;
                }
            }
        }
    }
    if (top_level_void && !returns.empty()) return nullptr;
    if (returns.empty()) {
        // [dcl.spec.auto]/8: a body with no value-returning `return`
        // deduces `void`. Before this the slot stayed `auto` forever,
        // so EVERY call to such a function lowered with a null type —
        // the `throw 0;` stubs the std/ house rule prescribes are
        // exactly this shape, and an `auto operator<=>(…) { throw 0; }`
        // left the `<=>` operand of every relational rewritten from it
        // untyped (`[untyped] operator< …: binary-operand:
        // `operator<=>` has no type`, C6 family B).
        //
        // Only the bare placeholders can name `void`: `auto*` / `auto&`
        // / `Concept auto` around a returnless body are ill-formed, not
        // void, so they keep the unresolved slot.
        if (body.kind != NodeKind::Block) return nullptr;
        if (!is_auto_builtin(type) && !is_decltype_auto(type)) return nullptr;
        // A value return DOES exist, it just isn't one this deduction
        // may read (an undecided `if constexpr` branch). `void` is a
        // claim about the body, so it may not be made here either: the
        // slot stays unresolved, which is what the pre-widening walk's
        // recursive "has a value return anywhere" predicate did.
        if (scan.undecidable || scan.has_value_return) return nullptr;
        return make_void_type(type);
    }
    // [dcl.spec.auto]/9 — every return deduces the SAME type, so the
    // REFERENCE may be any of them, and taking the first TOP-LEVEL one
    // whenever the body has one reproduces the pre-widening answer
    // exactly. That is the whole one-sidedness argument: on a body the
    // old walk could answer, this deduces from the same return it did;
    // a nested return only ever becomes the reference for a body the
    // old walk answered with NOTHING.
    std::size_t ref = 0;
    for (std::size_t i = 0; i < returns.size(); ++i) {
        if (returns[i].top_level) { ref = i; break; }
    }
    // With no top-level return to fall back on, an undecided `if
    // constexpr` leaves the deduction genuinely undecidable: which of
    // the body's returns are discarded is not known yet, so nothing
    // may be stamped (the pre-widening answer for such a body, and the
    // `pick<int>` miscompile's shape).
    if (top_level_count == 0 && scan.undecidable) return nullptr;
    NodePtr inferred =
        infer_type(*returns[ref].expr, st, returns[ref].scope, reg);
    // #3153 — [dcl.spec.auto.general]/11: once a non-discarded `return`
    // has been seen, the type it deduces may be used in the REST of the
    // function, a recursive call included. `auto fact(int n) { if (n <=
    // 1) return 1L; return n * fact(n - 1); }`: the top-level reference
    // above is the recursive return, which infers through fact's own
    // still-`auto` slot and can never deduce, so the slot stayed `auto`
    // in every round. When it does not infer to a concrete type, the
    // FIRST return in source order (the walk's pre-order) becomes the
    // reference — the one /11 names; every other return is then checked
    // with the slot tentatively stamped (`recursive_ref`, below the
    // decay). The consistency loop enters the same mode when the
    // reference already is the first return and a later one cannot be
    // typed yet. An undecided `if constexpr` may hide an earlier
    // return, so it keeps the old answer.
    bool recursive_ref = false;
    if (ref != 0 && !scan.undecidable
        && (!inferred || contains_auto_anchor(*inferred))) {
        NodePtr first =
            infer_type(*returns[0].expr, st, returns[0].scope, reg);
        if (first && !contains_auto_anchor(*first)) {
            ref = 0;
            inferred = std::move(first);
            recursive_ref = true;
        }
    }
    if (!inferred) return nullptr;
    // The deduced slot lives OUTSIDE the body — reduce every spelling
    // that only the body can see (see `reduce_body_local_aliases`).
    LocalAliasSet body_aliases;
    LocalTypeSet body_types;
    collect_body_local_aliases(body, body_aliases, body_types);
    if (!reduce_or_keep(inferred, body_aliases, body_types, st,
                        returns[ref].scope)
        || !reduce_decltypes(inferred, st, returns[ref].scope)) {
        return nullptr;
    }
    // #1052 (from the #1122 review) — the same alias reduction the
    // var-decl leg applies to its inferred slot, before the decay reads
    // the shape (the reference the decay strips can be INSIDE the alias
    // body). Without it `auto f() { return std::move(v); }` stamped the
    // alias-spelled `remove_reference_t<V&>` on the RETURN slot.
    reduce_inferred_alias_ids(inferred, st);
    // #577 — same guard as resolve_var_decl: `return g();` where g's
    // own `auto` return isn't deduced yet infers to `auto` — splicing
    // that is a self-confirming no-op that keeps the fixpoint loop
    // reporting progress forever.
    if (contains_auto_anchor(*inferred) || semantics::is_undeduced_class(*inferred, returns[ref].scope)
        || semantics::has_undeduced_argument(*inferred, returns[ref].scope)) return nullptr;
    // [dcl.spec.auto.general]/12: in a template, `return mk(b.f());` types
    // as `mk`'s own `R<I>` while its argument has no type yet. That `I` is
    // `mk`'s parameter, not this template's: each instance deduces instead.
    if (names_foreign_parameter(*inferred, returns[ref].scope)
        || names_type_of_other_class_template(*inferred, returns[ref].scope)
        || names_callee_parameter(*inferred, *returns[ref].expr)) return nullptr;
    // Consistency: every additional return statement must infer to the
    // same type. If one disagrees we leave the `auto` unresolved —
    // that surfaces the conflict in downstream consumers instead of
    // silently picking the first one.
    //
    // WHICH sites get that veto is the second half of the
    // one-sidedness rule. A TOP-LEVEL site always does: that is the
    // pre-widening check, unchanged. A NESTED site does only when it
    // is all the body has (`top_level_count == 0`), where refusing
    // means "no deduction" — the pre-widening answer. A nested site
    // next to a top-level one must NOT veto, because the pre-widening
    // walk never saw it and deduced anyway: the live shapes are a
    // nested return whose operand cannot be inferred YET (this runs
    // inside the CB-200 resolve fixpoint, so "not yet" is the normal
    // state of a round) and one whose inference needs machinery this
    // phase does not have (`return c ? arr : nullptr;` — no composite
    // pointer type from an array). Letting either veto is how round 2
    // of this family LOST two deductions the base made on valid code.
    //
    // A site that cannot veto is not inferred at all: its answer has
    // no consumer, and `infer_type` is not free of consequences (it
    // reaches lookup and can materialise an instance).
    // `return r; return v;` with `int& r` and `int v`: each deduces as `auto x = r;` does.
    const bool by_value = !is_decltype_auto(type) && !wrapper_chain_has_reference(type);
    const NodePtr value_type = by_value ? decay_auto_inference(deep_copy(*inferred)) : nullptr;
    for (std::size_t i = 0; i < returns.size(); ++i) {
        if (recursive_ref) break;   // checked under the stamp, below
        if (i == ref) continue;
        if (!returns[i].top_level && top_level_count != 0) continue;
        NodePtr other =
            infer_type(*returns[i].expr, st, returns[i].scope, reg);
        // #3153 — the reference is the first return in source order and
        // this later one cannot be typed without the slot (`return
        // fib(n - 1) + fib(n - 2);` after `return n;`): check it, and
        // every other return, under the stamp below.
        if (ref == 0 && !scan.undecidable
            && (!other || contains_auto_anchor(*other))) {
            recursive_ref = true;
            break;
        }
        if (!other) return nullptr;
        // Same reduction before the comparison, or a second return
        // spelled through the SAME body-local alias reads as a
        // different type than the reduced reference and vetoes.
        if (!reduce_or_keep(other, body_aliases, body_types, st,
                            returns[i].scope)
            || !reduce_decltypes(other, st, returns[i].scope)) {
            return nullptr;
        }
        reduce_inferred_alias_ids(other, st);
        if (by_value) other = decay_auto_inference(std::move(other));
        const Node* const first = by_value ? value_type.get() : inferred.get();
        if (!first || !other || !same_deduced_type(*first, *other, st.target_info())) return nullptr;
    }
    // #3153 — the reference's type as the other returns must match it,
    // kept before the decay below (the comparison above reads the same).
    const NodePtr recursive_ref_type =
        recursive_ref ? deep_copy(*inferred) : nullptr;
    // A string literal is an lvalue of its array type, as for a variable (#3134): `auto& f()
    // { return "ab"; }` returned a reference to a temporary pointer. Two literals of
    // different lengths deduce two types.
    if (is_decltype_auto(type) || wrapper_chain_has_reference(type)) {
        if (NodePtr lit = string_literal_lvalue_type(*returns[ref].expr)) {
            for (const auto& site : returns) {
                const NodePtr other = string_literal_lvalue_type(*site.expr);
                if (other && !types_equal(*lit, *other)) return nullptr;
            }
            inferred = std::move(lit);
        }
    }
    // Same decay rule as for var-decl auto.
    // A member of a const object is const ([expr.ref]/6.2), also the elements of an array.
    if (!is_decltype_auto(type)) {
        inferred = qualify_member_expression_type(std::move(inferred), *returns[ref].expr,
                                                  DecltypeCategoryContext{&st, returns[ref].scope, reg});
        if (!inferred) return nullptr;
    }
    if (is_decltype_auto(type)) {
        // `decltype(auto) f() { return (g); }` deduces `int&` — the
        // parenthesized operand is an lvalue, not an entity name, so
        // [dcl.type.decltype]/1 gives `T&`. `return g;` (bare
        // id-expression) stays `int` (#628). `return
        // static_cast<T&&>(t);` — the return of every perfect-
        // forwarding wrapper — is an xvalue and gives `T&&` (#765).
        inferred = apply_decltype_category(
            std::move(inferred), *returns[ref].expr,
            DecltypeCategoryContext{&st, returns[ref].scope, reg});
        if (!inferred) return nullptr;
    } else if (wrapper_chain_has_reference(type)) {
        // #994 — a cv-free `auto&&` return is a FORWARDING reference
        // ([dcl.spec.auto.deduct]/4 → [temp.deduct.call]/3): an LVALUE
        // operand deduces `auto = A&` and the slot collapses to `A&`
        // ([dcl.ref]/6). The splice below kept the written `&&`, so
        // `auto&& get() { return (gs); }` read as returning `const
        // S&&` — an xvalue — and `f(get())` bound `f(const S&&)`
        // (review t03), and the [over.ics.rank]/3.2.3 arm then trusted
        // it (r01 / s02 / t02). #2740 (#1052): asked of the SAME
        // predicate the variable leg asks, BEFORE the top reference is
        // stripped, so `auto&& f() { return lref(); }` (an `int&` call,
        // an lvalue) reads `int&` exactly as `auto&& v = lref();` does.
        // An operand not proven an lvalue keeps the written `&&`.
        // `this` is a prvalue ([expr.prim.this]).
        fwd_slot = is_forwarding_placeholder(type);
        inferred = expose_reference_alias(std::move(inferred), st,
                                          returns[ref].scope, reg);
        if (forwarding_auto_deduces_lvalue_ref(
                type, inferred.get(), *returns[ref].expr,
                DecltypeCategoryContext{&st, returns[ref].scope, reg})) {
            type.punct_id = PunctuatorId::Amp;
            fwd_lvalue = true;
        } else {
            inferred = forwarding_auto_prvalue_type(      // d15
                type, std::move(inferred), *returns[ref].expr,
                DecltypeCategoryContext{&st, returns[ref].scope, reg});
        }
        inferred = referent_for_reference_pattern(type, std::move(inferred), st, returns[ref].scope, reg);
        if (!inferred) return nullptr;
    } else if (wrapper_chain_has_pointer(type)) {
        inferred = pointee_for_pointer_pattern(type, std::move(inferred), st, returns[ref].scope, reg);
        if (!inferred) return nullptr;
    } else {
        inferred = decay_auto_inference(std::move(inferred));
    }
    if (inferred && g_check_placeholders) {
        const Node* nm = fd.children[1].get();
        const std::string what = nm && nm->kind == NodeKind::NameRef
            ? "return type of '" + std::string(nm->text) + "'"
            : std::string("return type");
        // Same forwarding rule as the variable leg: an lvalue operand of
        // an `auto&&` return deduces `U&`; one not proven an lvalue may
        // deduce either, and both must fail.
        NodePtr lref = fwd_slot ? lvalue_reference_to(*inferred) : nullptr;
        if (fwd_lvalue)
            check_placeholder_constraint(type, *lref, nullptr, fd, what, st,
                                         outer_scope);
        else
            check_placeholder_constraint(type, *inferred, lref.get(), fd,
                                         what, st, outer_scope);
    }
    NodePtr result;
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        result = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
        result = std::move(type_copy);
    }
    // #3153 — every other return, recursive calls included, must infer
    // to the reference's type with the slot stamped as deduced, which is
    // what /11 lets the rest of the function read. Stamped by swapping
    // the deduced node itself into the declaration (and back): a return
    // that still cannot infer (a call to another undeduced function) or
    // that disagrees ([dcl.spec.auto.general]/9) leaves the slot `auto`.
    if (recursive_ref && result) {
        Node& owner = const_cast<Node&>(fd);
        NodePtr written = std::move(owner.children[0]);
        owner.children[0] = std::move(result);
        bool agree = true;
        for (std::size_t i = 1; agree && i < returns.size(); ++i) {
            NodePtr other =
                infer_type(*returns[i].expr, st, returns[i].scope, reg);
            agree = other
                && reduce_or_keep(other, body_aliases, body_types, st,
                                  returns[i].scope);
            if (agree) {
                reduce_inferred_alias_ids(other, st);
                if (is_decltype_auto(type)) {
                    // d15 — a `decltype(auto)` slot deduces each return's
                    // `decltype` ([dcl.type.decltype]/1), its value
                    // category included: `return (gv);` deduces `int&`
                    // and the recursive `return dref(n - 1);` reads that
                    // stamped `int&` back, so the two are compared with
                    // the category applied to both — not the category-
                    // free reference type against a call's `int&`.
                    other = apply_decltype_category(
                        std::move(other), *returns[i].expr,
                        DecltypeCategoryContext{&st, returns[i].scope,
                                                reg});
                    agree = other
                        && same_deduced_type(*owner.children[0], *other,
                                             st.target_info());
                } else {
                    // An `auto&` / `auto&&` slot stamps a REFERENCE the
                    // recursive call reads back (`aref(n - 1)` infers
                    // `int&` after `return gv;`), while the reference
                    // return's type is an expression's, never a
                    // reference ([expr.type]/1): both are deduced from
                    // the referent, so the referents are compared, cv-
                    // unqualified (`const auto& cref` reads `const int&`
                    // back after `return gv;`).
                    NodePtr want = strip_top_reference(
                        deep_copy(*recursive_ref_type));
                    other = strip_top_reference(std::move(other));
                    const Node* w =
                        want ? ast_helpers::peel_cv(want.get()) : nullptr;
                    const Node* o =
                        other ? ast_helpers::peel_cv(other.get()) : nullptr;
                    agree = w && o
                        && same_deduced_type(*w, *o, st.target_info());
                }
            }
        }
        result = std::move(owner.children[0]);
        owner.children[0] = std::move(written);
        if (!agree) return nullptr;
    }
    return result;
}

// `struct S { auto f(); }; auto S::f() { return 1; }`: the declaration in the class, which a
// call finds, has the type that `def` deduced.
void deduce_declaration_in_class(const Node& def, SymbolTable& st) {
    const Node& name = *def.children[1];
    const Node* const leaf = name.kind == NodeKind::QualifiedName && !name.children.empty() ? name.children.back().get() : nullptr;
    if (!leaf || leaf->kind != NodeKind::NameRef) return;
    Declaration definition;
    definition.name = leaf->text;
    definition.kind = DeclKind::Function;
    definition.ast_node = &def;
    for (const SymbolTable::OutOfLineFunction& written : st.out_of_line_functions_named(leaf->text)) {
        const auto* const declared = written.fn == &def && written.owner ? written.owner->find_direct(leaf->text) : nullptr;
        if (!declared) continue;
        for (const Declaration* const d : *declared) {
            const Node* const in_class = d && d->kind == DeclKind::Function && !d->is_template ? d->ast_node.get() : nullptr;
            if (!in_class || in_class->kind != NodeKind::FuncDecl || in_class->children.empty() || !in_class->children[0]
                || !contains_auto_anchor(*in_class->children[0]) || in_class->keyword_id != def.keyword_id
                || in_class->punct_id != def.punct_id || in_class->is_volatile_method != def.is_volatile_method
                || !overload_internal::function_param_lists_equal(&definition, d, &st.target_info(), false)) continue;
            const_cast<Node*>(in_class)->children[0] = deep_copy(*def.children[0]);
            st.deduced_returns.insert(in_class);
        }
    }
}

// `in_template`: `fd` is a template's own declaration, not an instance.
bool resolve_func_def(Node& fd, SymbolTable& st, const Scope* outer_scope,
                      const InstanceRegistry* reg, bool in_template) {
    const long guesses = undecided_alias_pick_count();
    NodePtr inferred = infer_func_def_return(fd, st, outer_scope, reg);
    if (!inferred) return false;
    // `auto c = a.v; return c;` where the type of `a` is a guess: `resolve_var_decl` waits, and so does the result.
    if (undecided_alias_pick_count() != guesses && st.instance_registry() && !st.instance_registry()->arguments_are_final()) {
        st.instance_registry()->note_argument_without_verdict();
        return false;
    }
    if (in_template) {
        if (returns_a_dependent_call(*fd.children[3])) return false;
        // `auto f() { enum E { a }; return a; }`: every specialization has an
        // `E` of its own ([temp.spec.general]/2), so each deduces its own; so has it
        // a closure ([expr.prim.lambda.closure]/1).
        LocalAliasSet aliases;
        LocalTypeSet types;
        collect_body_local_aliases(*fd.children[3], aliases, types);
        if (names_body_local_type(*inferred, types) || names_closure_of(*inferred, *fd.children[3])) return false;
    }
    fd.children[0] = std::move(inferred);
    st.deduced_returns.insert(&fd);
    if (!in_template) deduce_declaration_in_class(fd, st);
    return true;
}

// Walk threads the enclosing scope down so VarDecls (which aren't
// scope-bound themselves) can look up names in their containing
// Block / FuncDef / NamespaceDecl scope. Whenever a node carries its
// own scope binding (Block, FuncDef body, ClassDecl, …), that scope
// becomes the enclosing scope for its children.
int walk(Node& n, SymbolTable& st, const Scope* current,
         const InstanceRegistry* reg, bool in_template = false) {
    int changed = 0;
    if (n.kind == NodeKind::TemplateDecl) in_template = true;
    if (n.kind == NodeKind::VarDecl) {
        // `[v = 1.5, w = v]`: the initializer of a closure's member is written
        // outside of the lambda, where `v` is another variable.
        const Scope* const outside = current && current->kind == ScopeKind::Class
            ? current->lambda_enclosing : nullptr;
        if (outside) {
            const ReadThroughCaptures around;
            if (resolve_var_decl(n, st, outside, reg)) ++changed;
        } else if (!(in_template && n.children.size() > 2 && n.children[0] && contains_auto_anchor(*n.children[0]) && n.children[2]
                     && typed_by_a_dependent_call(*n.children[2]))
                   && resolve_var_decl(n, st, current, reg)) {
            ++changed;
        }
    } else if (n.kind == NodeKind::NewExpr) {
        if (resolve_new_type(n, st, current, reg)) ++changed;
    } else if (n.kind == NodeKind::FuncDef) {
        if (resolve_func_def(n, st, current, reg, in_template)) ++changed;
    } else if (n.kind == NodeKind::StructuredBindingDecl) {
        // #1231 — a structured binding's per-binding type is a DEDUCED
        // type like any other `auto`, and belongs in the same fixpoint.
        // `build_scopes` gets the first attempt, but the range-for shape
        // `for (auto& [k, v] : c)` is unanswerable there: the
        // synthesized initializer is `*__it_K` over an `auto` iterator
        // that nothing has deduced yet, so every binding stayed
        // TYPELESS for the whole run and each `auto`/`auto&` deduced
        // from the NAME (the inner `for (T x : v)`'s `__range`)
        // collapsed to the half type `(Reference ?)`. Here the
        // iterator is already resolved (its VarDecl is an earlier
        // sibling, and the loop re-runs anyway) and `reg` reaches the
        // instance whose members are substituted.
        changed += type_structured_binding_names(n, st, current, reg);
    }
    const Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    // #2723 — a template's body is not checked (g_check_placeholders).
    PlaceholderCheckScope no_check_in_template(
        g_check_placeholders && n.kind != NodeKind::TemplateDecl);
    for (auto& c : n.children) {
        if (c) changed += walk(*c, st, child_scope, reg, in_template);
    }
    return changed;
}

}  // namespace

// #2679 — the #1453 rule against a `T&` pattern: `const auto& x =
// <const P lvalue>;` deduces `auto = P`, never the `const const P` no
// speller can spell (an unresolvable `std::get<1>(x)` behind it).
NodePtr strip_reference_pattern_cv(const Node& pattern, NodePtr referent,
                                   SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* reg) {
    const Node* below = anchor_chain_below_reference(pattern);
    // The referent's cv may sit behind an alias (`using CT = const T;`):
    // matched against the pattern's, it is the type the alias names
    // that counts, so a cv-qualified alias target replaces the alias
    // spelling. Asked only when the pattern spells a cv to match.
    if (below && below->kind == NodeKind::QualifiedType && referent
        && referent->kind != NodeKind::QualifiedType) {
        const Node* un = peel_type_alias_chain(referent.get(), st, scope, reg);
        if (un && un != referent.get() && un->kind == NodeKind::QualifiedType)
            referent = deep_copy(*un);
    }
    return strip_pattern_cv(below, std::move(referent));
}

// #1529 (round 2) — see resolve_auto.h.
NodePtr expose_reference_alias(NodePtr inferred, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* reg) {
    // `const typename Id<A>::type&` with `A` = `const S&`, what `std::get<1>(t)` returns, is `const S&`.
    if (inferred && inferred->kind == NodeKind::ReferenceType && inferred->children.size() == 1 && inferred->children[0]
        && inferred->children[0]->kind == NodeKind::QualifiedType)
        if (NodePtr collapsed = collapsed_reference_argument(*inferred, st, scope)) return collapsed;
    if (!inferred || inferred->kind == NodeKind::ReferenceType)
        return inferred;
    const Node* inner = ast_helpers::peel_cv(inferred.get());
    if (!inner || (inner->kind != NodeKind::NameRef
                   && inner->kind != NodeKind::QualifiedName
                   && inner->kind != NodeKind::TemplateId))
        return inferred;
    const Node* un = peel_type_alias_chain(inner, st, scope, reg);
    if (!un || un == inner) return inferred;
    un = ast_helpers::peel_cv(un);
    if (!un || un->kind != NodeKind::ReferenceType || un->children.size() != 1)
        return inferred;
    return deep_copy(*un);
}

NodePtr infer_auto_return_type(const Node& fn, SymbolTable& st,
                               const Scope* scope, const InstanceRegistry* registry) {
    // Early closure conversion inference may revisit itself through a
    // return expression. Preserve an unknown answer for recursive cycles.
    static thread_local int depth = 0;
    if (depth >= 8) return nullptr;
    ++depth;
    // #2723 — a query about ANY function (an instance's included) from
    // a caller's deduction: not a reached declaration, never checked.
    PlaceholderCheckScope query(false);
    NodePtr result = infer_func_def_return(fn, st, scope, registry);
    --depth;
    return result;
}


// `auto*`, `const auto* const&`, as it is written.
static std::string pattern_spelling(const Node& t) {
    if (is_auto_builtin(t) || t.children.empty() || !t.children[0]) return "auto";
    const std::string of = pattern_spelling(*t.children[0]);
    switch (t.kind) {
    case NodeKind::PointerType: return of + "*";
    case NodeKind::ReferenceType: return of + (t.punct_id == PunctuatorId::LogicalAnd ? "&&" : "&");
    case NodeKind::QualifiedType: {
        const std::string cv = t.keyword_id == KeywordId::Volatile ? "volatile" : "const";
        return of.back() == '*' ? of + " " + cv : cv + " " + of;
    }
    default: return of;
    }
}

static bool pointer_pattern(const Node& t) {
    if (t.kind == NodeKind::PointerType) return true;
    return (t.kind == NodeKind::ReferenceType || t.kind == NodeKind::QualifiedType)
        && !t.children.empty() && t.children[0] && pointer_pattern(*t.children[0]);
}

bool pointer_placeholder_refuses(const Node& type, const Node& init, SymbolTable& st, const Scope* scope,
                                 const InstanceRegistry* reg, std::string& why) {
    if (!pointer_pattern(type) || !contains_auto_anchor(type)) return false;
    // `auto* p{q};` and `auto* p = {q};` are one tree: what the one refuses the other does.
    if (init.kind == NodeKind::InitList) {
        if (init.children.size() == 1 && init.children[0] && init.children[0]->kind != NodeKind::InitList)
            return pointer_placeholder_refuses(type, *init.children[0], st, scope, reg, why);
        why = "'" + pattern_spelling(type) + "' is not deduced from a braced list";
        return true;
    }
    if (tree_has_dependent_name_ref(init)) return false;
    NodePtr of = qualify_member_expression_type(infer_type(init, st, scope, reg), init,
                                                DecltypeCategoryContext{&st, scope, reg});
    if (!of || mentions_dependent_name(*of)) return false;
    reduce_inferred_alias_ids(of, st);
    if (contains_auto_anchor(*of) || semantics::is_undeduced_class(*of, scope)
        || semantics::has_undeduced_argument(*of, scope)) return false;
    std::string spelled;
    const Node* const plain = of->kind == NodeKind::ReferenceType && !of->children.empty() ? of->children[0].get() : of.get();
    if (!canonical::spell(*plain, spelled, st.target_info())) spelled.clear();
    bool refused = false;
    if (wrapper_chain_has_reference(type)) {
        if (NodePtr lit = string_literal_lvalue_type(init)) of = std::move(lit);
        referent_for_reference_pattern(type, expose_reference_alias(std::move(of), st, scope, reg), st, scope, reg, &refused);
    } else {
        pointee_for_pointer_pattern(type, std::move(of), st, scope, reg, &refused);
    }
    if (!refused) return false;
    why = "'" + pattern_spelling(type) + "' is not deduced from a value"
        + (spelled.empty() ? std::string() : " of type '" + spelled + "'");
    return true;
}

bool placeholder_return_without_value(const Node& fn, SymbolTable& st, const Scope* scope, std::string& why) {
    if (fn.kind != NodeKind::FuncDef || fn.children.size() < 4 || !fn.children[0] || !fn.children[3]
        || fn.children[3]->kind != NodeKind::Block || !contains_auto_anchor(*fn.children[0])
        || (!pointer_pattern(*fn.children[0]) && !wrapper_chain_has_reference(*fn.children[0]))) return false;
    const Scope* const body = st.scope_for(fn.children[3].get());
    const BodyScan scan = scan_body_for_returns(*fn.children[3], st, body ? body : scope, nullptr);
    if (scan.has_value_return || scan.coroutine || scan.undecidable) return false;
    why = "return type '" + pattern_spelling(*fn.children[0]) + "' is not deduced where the function returns no value";
    return true;
}

int resolve_auto_types(SymbolTable& st, Node& root) {
    const semantics::FoldMapWindow fold_maps(st, "resolve_auto_types");
    PlaceholderCheckScope non_template(true);  // #2723 — the main tree
    return walk(root, st, &st.root(), nullptr);
}

bool resolve_auto_var_decl(Node& vd, SymbolTable& st, const Scope* scope) {
    return resolve_var_decl(vd, st, scope, nullptr);
}

bool type_has_auto_placeholder(const Node& t) {
    return contains_auto_anchor(t);
}

void reset_resolve_auto_process_state() {
    g_unsatisfied_placeholders.clear();
}

void report_unsatisfied_placeholders(Diagnostics& diagnostics) {
    std::unordered_set<std::string> seen;
    for (const UnsatisfiedPlaceholder& u : g_unsatisfied_placeholders) {
        std::string key = std::to_string(u.loc.tu_index) + ":"
            + std::to_string(u.loc.line) + ":"
            + std::to_string(u.loc.column);
        if (!seen.insert(std::move(key)).second) continue;
        diagnostics.error(u.loc, u.message);
    }
    g_unsatisfied_placeholders.clear();
}

namespace {
// #2678 — a structured binding whose initializer only now has a type
// (a call overload resolution has pinned, a source in an instance body)
// is decided tuple-like vs member-wise HERE, before the walk deduces
// anything from it: the tuple-like rewrite turns it into ordinary
// VarDecls the same walk then types (desugar_tuple_like_bindings.h).
int walk_tree(Node& tree, SymbolTable& st, const InstanceRegistry* reg) {
    name_functions_of_objects(tree, st);
    int changed = desugar_tuple_like_bindings_late(st, tree, reg);
    return changed + walk(tree, st, &st.root(), reg);
}
}  // namespace

int resolve_auto_types_with_instances(SymbolTable& st, Node& root,
                                        InstanceRegistry& registry) {
    const semantics::FoldMapWindow fold_maps(st, "resolve_auto_types_with_instances");
    int changed = 0;
    {
        // #2723 — only the main tree's non-template code is checked;
        // instance trees below run with the flag at its default, off.
        PlaceholderCheckScope non_template(true);
        changed += walk_tree(root, st, &registry);
    }
    // Snapshot the size up front — a walk that triggers new
    // instantiation could extend the registry; mirrors
    // `mark_dependent_names_with_instances`.
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        changed += walk_tree(*inst->tree, st, &registry);
    }
    return changed;
}

int resolve_auto_types_in_registry_tail(SymbolTable& st,
                                        InstanceRegistry& registry,
                                        std::size_t from) {
    PlaceholderCheckScope instances_only(false);  // #2723
    const semantics::FoldMapWindow fold_maps(st, "resolve_auto_types_in_registry_tail");
    int changed = 0;
    for (std::size_t i = from; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        changed += walk_tree(*inst->tree, st, &registry);
    }
    return changed;
}
