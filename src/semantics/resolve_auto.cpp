#include <cstdio>
#include <cstdlib>
#include "semantics/ast_helpers.h"
#include "semantics/resolve_auto.h"

#include "semantics/scope_builder.h"

#include "parser/ast.h"
#include "semantics/canonical_name.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <string_view>
#include <utility>
#include <vector>

namespace {

using ast_helpers::is_auto_builtin;   // #1052 D1 — one definition
using ast_helpers::is_decltype_auto;  // #1052 D1 — one definition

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
// outer reference off a cast target (deduce.cpp, `NamedCast` case:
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

// Conservative AST-shape lvalue classification — covers the common
// shapes that drive `decltype(auto)` deduction. Anything not on the
// list is treated as a prvalue (so the inferred type is taken as-is
// without a reference wrap). Function-call expressions are prvalues
// unless overload resolution annotated them with a reference return
// type, which `infer_type` already surfaces.
bool is_lvalue_expr(const Node& e) {
    if (const Node* r = cast_target_reference(e)) {
        // [expr.static.cast]/1: a cast to `T&` is an lvalue, a cast to
        // `T&&` is an xvalue (see `is_xvalue_expr`). A synthesised
        // ReferenceType carrying no `punct_id` is not pinned either
        // way, so it stays a prvalue rather than guessing.
        return r->punct_id == PunctuatorId::Amp;
    }
    switch (e.kind) {
        case NodeKind::NameRef:
        case NodeKind::SubscriptExpr:
        case NodeKind::ThisExpr:
            return true;
        case NodeKind::UnaryOp:
            // `*p` yields an lvalue. Prefix `++` / `--` too —
            // postfix returns a prvalue.
            if (e.punct_id == PunctuatorId::Star) return true;
            if (e.punct_id == PunctuatorId::PlusPlus
                || e.punct_id == PunctuatorId::MinusMinus) {
                return true;
            }
            return false;
        case NodeKind::ParenExpr:
            return !e.children.empty() && is_lvalue_expr(*e.children[0]);
        case NodeKind::MemberAccess:
            // `obj.field` / `ptr->field` — lvalue when the field
            // resolves to a data member.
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
bool is_xvalue_expr(const Node& e) {
    if (const Node* r = cast_target_reference(e)) {
        // The parser folds a written `&&` into `LogicalAnd`.
        return r->punct_id == PunctuatorId::LogicalAnd;
    }
    // Parentheses do not change the value category. (They do change
    // whether the operand NAMES an entity, but that test is separate —
    // see `decltype_names_an_entity`.)
    if (e.kind == NodeKind::ParenExpr && !e.children.empty()
        && e.children[0]) {
        return is_xvalue_expr(*e.children[0]);
    }
    return false;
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
        || e.kind == NodeKind::MemberAccess;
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

// #1203 — SHARED. `try_reduce_decltype_arg` (instantiate.cpp) used to
// carry its own narrower copy of this rule for the registry KEY: it
// applied the reference wrap only to the PARENTHESISED form, so
// `decltype(*p)` / `decltype(p[0])` keyed as `int` instead of `int&`,
// and the `ReferenceType` it built carried NO `punct_id` — the `&` vs
// `&&` discriminator every consumer reads and two of them default
// OPPOSITE ways. One rule, one definition.
NodePtr apply_decltype_category(NodePtr inferred, const Node& e) {
    if (!inferred) return inferred;
    if (decltype_names_an_entity(e)) return inferred;
    if (inferred->kind == NodeKind::ReferenceType) return inferred;
    PunctuatorId spelling;
    if (is_xvalue_expr(e)) {
        spelling = PunctuatorId::LogicalAnd;
    } else if (is_lvalue_expr(e)) {
        spelling = PunctuatorId::Amp;
    } else {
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

// True when a REDUCED type node cannot be spelled at the USE site.
// The member-alias reducer below is shared with the registry-key
// speller, which reads a key from INSIDE the instance: there a nested
// class filed under its bare name (`Cont<int>::iterator` -> `It`) is a
// perfectly good key. A deduced TYPE SLOT is read where the variable
// is declared, and the qualification WAS the only spelling that
// reached that name (#987 / #997 say the same from the lookup side) —
// so a bare leaf that carries no pin, or one declared directly in a
// CLASS scope, is refused and the alias spelling stands. Anything
// else (a TemplateId, a builtin, a pointer to a namespace-scope
// class — `allocator<T>::value_type -> T`, the shape this issue is
// about) is adopted.
bool reduced_leaf_is_unspellable(const Node& n) {
    const Node* t = &n;
    for (int peel = 0; t && peel < 8; ++peel) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::PointerType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        break;
    }
    if (!t) return true;
    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName) {
        return false;
    }
    const Declaration* d = t->resolved_decl;
    if (t->kind == NodeKind::QualifiedName && !d && !t->children.empty()
        && t->children.back()) {
        d = t->children.back()->resolved_decl;
    }
    if (!d) return true;
    return d->owning_scope
        && d->owning_scope->kind == ScopeKind::Class;
}

// #1122 — reduce every alias-template id inside a freshly INFERRED
// type, in place, before the deduction rules below look at its shape.
//
// This is the declaration-side twin of #818's `reduce_alias_ids_in_type`
// (intrinsics.cpp): a type cpplet INFERS from an instantiated return
// slot still carries the alias spelling the template-argument path
// would have reduced had the same type been WRITTEN. `std::move`'s
// instantiated return type is `ReferenceType(&&) -> remove_reference_t<
// vector<P>&>`, never `vector<P>&&`, so `auto local = std::move(v);`
// stamped `remove_reference_t<vector<P>&>` on the local. That spelling
// lowers fine (lower_type.cpp reduces it), but the SEMANTIC side never
// re-asks: a later `auto it = local.begin();` — the shape
// `desugar_range_for` synthesises for every `for (x : local)` — found
// no class on the receiver and left `it` (and therefore the loop
// variable) untyped, which is how `(Reference ?).first` reaches the
// interpreter as a Placeholder.
//
// Two ordering facts matter. Children first, so a nested alias
// argument is reduced before its parent is asked. And this runs BEFORE
// `decay_auto_inference` / `strip_top_reference`, because the
// reference the decay must strip can be *inside* the alias body
// (`add_lvalue_reference_t<int>` -> `int&` -> `int`).
//
// `try_reduce_alias_template_id` commits only on a fully reduced shape
// and returns null otherwise, so anything it cannot resolve is left
// byte-identical — this never guesses.
void reduce_inferred_alias_ids(NodePtr& slot, SymbolTable& st, int depth) {
    if (!slot || depth > 8) return;
    for (auto& c : slot->children) {
        reduce_inferred_alias_ids(c, st, depth + 1);
    }
    if (slot->kind == NodeKind::TemplateId) {
        if (NodePtr reduced = try_reduce_alias_template_id(*slot, st)) {
            slot = std::move(reduced);
        }
        return;
    }
    // #1428 — the MEMBER-alias half of the same hazard, and the one
    // `desugar_range_for` walks into on every container: a type
    // inferred from an instantiated return slot can be spelled
    // through an UNRELATED class's member alias. `vector<T>::begin()`
    // returns `iterator` = `pointer` =
    // `allocator_traits<allocator<T>>::pointer` = `allocator<T>::
    // value_type*`, so `const auto& m = *__it_K;` stamped
    // `const allocator<unique_ptr<A, default_delete<A>>>::value_type&`
    // on the loop variable. That spelling lowers fine (lower_type.cpp
    // reduces it) but the SEMANTIC side never re-asks: `infer_type`
    // has no route from a member-alias QualifiedName to the class it
    // names, so `*m` came back UNTYPED, `rank_args_vec` skipped its
    // conversion check for that argument (CB-30), and a call with
    // several same-arity candidates fell to the by-name rescue's
    // source order — `pick(const B&, int)` won over
    // `pick(const A&, int)` for an `A`. Same contract as the
    // alias-template arm above: `reduce_member_alias_for_key` refuses
    // a dependent shape (that would be the primary's own body) and a
    // partially reduced one, so anything it cannot resolve is left
    // byte-identical and this never guesses.
    //
    // ONE extra guard on top of that (`reduced_leaf_is_unspellable`
    // above): the reducer is shared with the registry-key speller,
    // which may drop a qualification this slot still needs.
    if (slot->kind == NodeKind::QualifiedName) {
        if (NodePtr reduced = reduce_member_alias_for_key(*slot, st)) {
            if (!reduced_leaf_is_unspellable(*reduced)) {
                slot = std::move(reduced);
            }
        }
    }
}

// Apply [dcl.spec.auto.deduct]/(5.1) deduction rules to a freshly-
// inferred initializer type when the user wrote bare `auto` (no
// reference / cv-qualifier wrappers around it). Strip top-level
// references, strip top-level cv, decay arrays to pointers, decay
// functions to function-pointers. `decltype(auto)` and wrapper
// variants (`auto&` / `const auto` / `const auto&`) bypass this —
// the wrapper itself supplies the binding/qualification.
NodePtr decay_auto_inference(NodePtr t) {
    if (!t) return t;
    // Reference → referent.
    if (t->kind == NodeKind::ReferenceType
        && t->children.size() == 1) {
        return decay_auto_inference(std::move(t->children[0]));
    }
    // CV qualifier → unqualified.
    if (t->kind == NodeKind::QualifiedType
        && t->children.size() == 1) {
        return decay_auto_inference(std::move(t->children[0]));
    }
    // Array T[N] → T*.
    if (t->kind == NodeKind::ArrayType
        && !t->children.empty()) {
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = t->start_loc;
        ptr->end_loc = t->end_loc;
        ptr->children.push_back(decay_auto_inference(
            std::move(t->children[0])));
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

// The node directly under the FIRST `PointerType` of the anchor
// chain — i.e. what the declaration spells on the `auto` anchor
// ITSELF, below the `*`. `const auto*` yields the `QualifiedType
// const` wrapping the anchor; `auto*` yields the anchor.
const Node* anchor_chain_below_pointer(const Node& t) {
    if (t.kind == NodeKind::PointerType) {
        return t.children.empty() ? nullptr : t.children[0].get();
    }
    if ((t.kind == NodeKind::ReferenceType
         || t.kind == NodeKind::QualifiedType)
        && !t.children.empty()) {
        return anchor_chain_below_pointer(*t.children[0]);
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
    if (!inferred) return false;
    if (mentions_dependent_name(*inferred)) return false;
    // #1122 — the inferred spelling may still name an alias template
    // (`remove_reference_t<vector<P>&>&&` from `std::move`). Reduce it
    // here, before the deduction rules read the shape.
    reduce_inferred_alias_ids(inferred, st, 0);
    // #577 — an inferred type that still contains an `auto` anchor is
    // a non-answer (e.g. the initializer calls a function whose own
    // return type hasn't been deduced yet). Splicing it would swap
    // `auto` for `auto` while reporting progress — the CB-200 loop's
    // break condition counts that as forward motion forever (the
    // night-7 non-convergence). Leave the slot open for a later hop.
    if (contains_auto_anchor(*inferred)) return false;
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
        inferred = apply_decltype_category(std::move(inferred), init);
    } else if (wrapper_chain_has_reference(type)) {
        inferred = strip_top_reference(std::move(inferred));
    } else if (wrapper_chain_has_pointer(type)) {
        // `auto* p = …` per [dcl.spec.auto.deduct]/(5.1):
        // deduction proceeds against a `T*` pattern, so we strip
        // one pointer layer from the initializer's inferred type
        // and splice the pointee into the auto slot. The user's
        // `*` (and any surrounding cv) stays on the declaration.
        // #1453 — deduction against a `T*` pattern is BY VALUE, so
        // the initializer's TOP-LEVEL reference and cv are dropped
        // first ([temp.deduct.call]/2): `auto* p = *it;` where `*it`
        // is `W* const` deduces `auto = W`. Without this the arm saw
        // a `QualifiedType`, not a `PointerType`, and bailed — `p`
        // kept its `auto*` slot and `p->v` lowered to a Placeholder.
        // Only the TOP level goes: a `const` on the POINTEE (`auto*
        // p = <const V*>` -> `auto = const V`) is part of A.
        while (inferred
               && (inferred->kind == NodeKind::ReferenceType
                   || inferred->kind == NodeKind::QualifiedType)
               && inferred->children.size() == 1) {
            inferred = std::move(inferred->children[0]);
        }
        if (inferred && inferred->kind == NodeKind::PointerType
            && !inferred->children.empty()) {
            inferred = std::move(inferred->children[0]);
            // #1453 — the cv the declaration spells BELOW the `*` is
            // matched against A's, not stacked on top of it.
            inferred = strip_pattern_cv(anchor_chain_below_pointer(type),
                                        std::move(inferred));
        } else {
            // Initializer didn't yield a pointer type — leave the
            // declaration un-deduced so downstream lowering surfaces
            // a clean diagnostic instead of an internally-consistent
            // wrong type.
            return false;
        }
    } else {
        inferred = decay_auto_inference(std::move(inferred));
    }
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        vd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
    return true;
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
// — the same instrument `same_canonical_type` (overload.cpp, #1385)
// uses for the same question one phase later, with the same two
// escape hatches refused so that two UNSPELLABLE types never collapse
// into one. It is only ever consulted after `types_equal` has said no,
// so it can add agreement, never remove it.
bool same_deduced_type(const Node& a, const Node& b) {
    if (types_equal(a, b)) return true;
    std::string sa;
    if (!canonical::spell(a, sa) || sa.empty()) return false;
    std::string sb;
    if (!canonical::spell(b, sb) || sb.empty()) return false;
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
    if (n.kind == NodeKind::ClassDecl || n.kind == NodeKind::EnumDecl) {
        for (const auto& c : n.children) {
            if (c && c->kind == NodeKind::NameRef && !c->text.empty()) {
                types.push_back(LocalTypeDecl{c->resolved_decl, c->text});
                break;
            }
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

bool resolve_func_def(Node& fd, SymbolTable& st, const Scope* outer_scope,
                      const InstanceRegistry* reg) {
    if (fd.children.size() < 4) return false;
    Node& type = *fd.children[0];
    if (!contains_auto_anchor(type)) return false;
    const Node& body = *fd.children[3];
    const Scope* body_scope = st.scope_for(&body);
    if (!body_scope) body_scope = outer_scope;
    std::vector<ReturnSite> returns;
    const BodyScan scan =
        scan_body_for_returns(body, st, body_scope, &returns);
    // A coroutine's return type is the promise's business, not
    // [dcl.spec.auto]'s — leave the slot exactly as written.
    if (scan.coroutine) return false;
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
    if (top_level_void && !returns.empty()) return false;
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
        if (body.kind != NodeKind::Block) return false;
        if (!is_auto_builtin(type) && !is_decltype_auto(type)) return false;
        // A value return DOES exist, it just isn't one this deduction
        // may read (an undecided `if constexpr` branch). `void` is a
        // claim about the body, so it may not be made here either: the
        // slot stays unresolved, which is what the pre-widening walk's
        // recursive "has a value return anywhere" predicate did.
        if (scan.undecidable || scan.has_value_return) return false;
        fd.children[0] = make_void_type(type);
        return true;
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
    if (top_level_count == 0 && scan.undecidable) return false;
    NodePtr inferred =
        infer_type(*returns[ref].expr, st, returns[ref].scope, reg);
    if (!inferred) return false;
    // The deduced slot lives OUTSIDE the body — reduce every spelling
    // that only the body can see (see `reduce_body_local_aliases`).
    LocalAliasSet body_aliases;
    LocalTypeSet body_types;
    collect_body_local_aliases(body, body_aliases, body_types);
    if (!reduce_or_keep(inferred, body_aliases, body_types, st,
                        returns[ref].scope)) {
        return false;
    }
    // #577 — same guard as resolve_var_decl: `return g();` where g's
    // own `auto` return isn't deduced yet infers to `auto` — splicing
    // that is a self-confirming no-op that keeps the fixpoint loop
    // reporting progress forever.
    if (contains_auto_anchor(*inferred)) return false;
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
    for (std::size_t i = 0; i < returns.size(); ++i) {
        if (i == ref) continue;
        if (!returns[i].top_level && top_level_count != 0) continue;
        NodePtr other =
            infer_type(*returns[i].expr, st, returns[i].scope, reg);
        if (!other) return false;
        // Same reduction before the comparison, or a second return
        // spelled through the SAME body-local alias reads as a
        // different type than the reduced reference and vetoes.
        if (!reduce_or_keep(other, body_aliases, body_types, st,
                            returns[i].scope)) {
            return false;
        }
        if (!same_deduced_type(*inferred, *other)) return false;
    }
    // Same decay rule as for var-decl auto.
    if (is_decltype_auto(type)) {
        // `decltype(auto) f() { return (g); }` deduces `int&` — the
        // parenthesized operand is an lvalue, not an entity name, so
        // [dcl.type.decltype]/1 gives `T&`. `return g;` (bare
        // id-expression) stays `int` (#628). `return
        // static_cast<T&&>(t);` — the return of every perfect-
        // forwarding wrapper — is an xvalue and gives `T&&` (#765).
        inferred = apply_decltype_category(std::move(inferred),
                                           *returns[ref].expr);
    } else if (wrapper_chain_has_reference(type)) {
        inferred = strip_top_reference(std::move(inferred));
    } else {
        inferred = decay_auto_inference(std::move(inferred));
    }
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        fd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
    return true;
}

// Walk threads the enclosing scope down so VarDecls (which aren't
// scope-bound themselves) can look up names in their containing
// Block / FuncDef / NamespaceDecl scope. Whenever a node carries its
// own scope binding (Block, FuncDef body, ClassDecl, …), that scope
// becomes the enclosing scope for its children.
int walk(Node& n, SymbolTable& st, const Scope* current,
         const InstanceRegistry* reg) {
    int changed = 0;
    if (n.kind == NodeKind::VarDecl) {
        if (resolve_var_decl(n, st, current, reg)) ++changed;
    } else if (n.kind == NodeKind::FuncDef) {
        if (resolve_func_def(n, st, current, reg)) ++changed;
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
    for (auto& c : n.children) {
        if (c) changed += walk(*c, st, child_scope, reg);
    }
    return changed;
}

}  // namespace

int resolve_auto_types(SymbolTable& st, Node& root) {
    return walk(root, st, &st.root(), nullptr);
}

int resolve_auto_types_with_instances(SymbolTable& st, Node& root,
                                        InstanceRegistry& registry) {
    int changed = walk(root, st, &st.root(), &registry);
    // Snapshot the size up front — a walk that triggers new
    // instantiation could extend the registry; mirrors
    // `mark_dependent_names_with_instances`.
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        changed += walk(*inst->tree, st, &st.root(), &registry);
    }
    return changed;
}
