#pragma once

// One shared syntactic value-category classifier for call arguments.
//
// Several callers need the same answer to "is this argument expression
// an lvalue?" and used to keep private copies that drifted apart:
//   * `deduce.cpp`   — feeds forwarding-reference deduction
//                      ([temp.deduct.call]/3: an lvalue argument makes
//                      `T&&` deduce `T = U&`).
//   * `overload_conversions.cpp` — feeds the reference-binding tie-break
//                      ([over.ics.rank]).
//   * `lower_class_init.cpp` — feeds the IR ctor picker's copy-vs-move
//                      choice; its private copy lacked the CallExpr and
//                      cast cases, so `S a(get());` with `S& get()` ran
//                      the move ctor (#526).
//   * `callable_select.cpp` — feeds the IR method re-pick scorer's
//                      value-category rank and its `T&&`-vs-lvalue
//                      reject (#541 review).
//   * `intrinsics.cpp` — feeds `decltype((expr))` argument
//                      normalisation for the type-trait intrinsics:
//                      [dcl.type.decltype]/4 wraps the inferred type
//                      in `T&` exactly when the parenthesised operand
//                      is an lvalue. Its private copy knew only the
//                      named-source shapes, so `decltype((N::v))` and
//                      `decltype((static_cast<int&>(x)))` answered
//                      `int` (#527).
// The copies disagreeing is a real bug source: overload.cpp had grown
// the `CallExpr` (CB-72) and `NamedCast`/`CastExpr` (#404) cases while
// deduce.cpp had not, so call-site ranking and deduction classified the
// same argument differently (#347).
//
// Deliberately NOT merged in: `resolve_auto.cpp`'s narrower classifier
// (`is_lvalue_expr`). It answers a different question —
// `decltype(auto)` category preservation — and stays conservative on
// purpose. The boundary is "deduction of a declared type"
// (resolve_auto, narrow) vs "the value category of an argument or
// operand expression" (this header). #527 closed every OTHER copy;
// this one is the documented exception.
//
// #765 update: that classifier has since grown the CAST shapes, which
// this comment used to say would move a committed resolved-ast golden
// — it does not (the full unit suite is green with them). It had to:
// `decltype(auto) f() { return static_cast<T&&>(t); }`, the return of
// every perfect-forwarding wrapper, deduced a BY-VALUE type and the
// caller then read the address bits as the value. resolve_auto also
// grew the XVALUE leg that this header still does not model — it
// distinguishes lvalue from "everything else", while
// [dcl.type.decltype]/1 needs all three categories to pick between
// `T&`, `T&&` and `T`. Merging the two would therefore mean teaching
// THIS classifier about xvalues first; until then they stay separate.
//
// This is a *syntactic* approximation, not a full [basic.lval]
// implementation: it answers "lvalue" only for shapes it can pin, and
// falls back to prvalue when a callee is unresolved. Silence is not
// validity — see the CLAUDE.md diagnostics note.

#include "parser/ast.h"
#include "parser/rule_helpers.h"   // is_assign_punct (#2500)
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"

#include <functional>

namespace value_category {

// #793 — optional alias-template reducer.
//
// The const half of the classifier reads cv-qualification straight
// off a type NODE, which works only while the const is spelled
// where the walk looks. It is not, for the single most important
// case: `std::move`'s instantiated return type is
//
//     ReferenceType(&&) -> TemplateId remove_reference_t<
//                              ReferenceType(&) -> QualifiedType const -> S >
//
// The const sits inside the alias's ARGUMENT, so the walk lands on
// an opaque TemplateId and answers "not known to be const" — and
// the IR ctor picker then moved out of a const object.
//
// Reducing that TemplateId needs the SymbolTable (the alias body,
// the matching partial specialization, its member typedef), which a
// header-only classifier cannot have. So the caller supplies the
// engine instead of the classifier growing a private copy of it:
// `Lowerer::ctor_pick_arg_type` passes
// `try_reduce_alias_template_id` (instantiate.h), the same
// reduction the canonical-name hook uses. Callers with no
// SymbolTable pass nothing and get exactly the previous answers.
//
// Returning a null NodePtr means "cannot reduce" — never a guess.
using AliasReducer = std::function<NodePtr(const Node&)>;

// w12-r2 (#1740 review) — the TYPE half of [expr.cond]/4: a
// conditional is an lvalue only when its two arms are glvalues of the
// SAME type (cv aside); `c ? e : i` with `E e; int i;` is a prvalue
// `int` ([expr.cond]/7.2), and binding `auto&&` to it must bind a
// TEMPORARY, never `e`. The category classifier below is syntactic and
// the IR compares LOWERED types (an unscoped enum lowers to its
// underlying integer), so neither can see that difference alone. The
// answer needs `infer_type` and the canonical speller, which a
// header-only classifier cannot have — so, like the alias reducer
// above, the pipeline supplies the engine: `compiler.cpp` installs a
// `TernaryArmTypeOracleScope` whose callback is deduce_operators.cpp's
// `ternary_arm_types_provably_differ`. With nothing installed the
// answer is "not provably different" and every caller keeps its
// previous reading. ONE predicate, asked by BOTH consumers — this
// classifier's TernaryExpr arm and the IR's lvalue-conditional arm
// (lower_expr.cpp).
// The callback receives the whole conditional (arms = children 1, 2).
using TernaryArmTypeOracle = bool (*)(void* ctx, const Node& ternary);
struct TernaryArmTypeOracleState {
    TernaryArmTypeOracle fn = nullptr;
    void* ctx = nullptr;
};
inline TernaryArmTypeOracleState& ternary_arm_type_oracle_state() {
    static TernaryArmTypeOracleState s;
    return s;
}
class TernaryArmTypeOracleScope {
public:
    TernaryArmTypeOracleScope(TernaryArmTypeOracle fn, void* ctx)
        : prev_(ternary_arm_type_oracle_state()) {
        ternary_arm_type_oracle_state() = {fn, ctx};
    }
    ~TernaryArmTypeOracleScope() { ternary_arm_type_oracle_state() = prev_; }
    TernaryArmTypeOracleScope(const TernaryArmTypeOracleScope&) = delete;
    TernaryArmTypeOracleScope& operator=(const TernaryArmTypeOracleScope&) = delete;
private:
    TernaryArmTypeOracleState prev_;
};
// True iff the conditional `e`'s two result arms PROVABLY have
// different types (cv-qualification and a reference wrapper aside).
// A throw arm is not a result arm and never differs.
inline bool ternary_arms_provably_differ_in_type(const Node& e) {
    if (e.kind != NodeKind::TernaryExpr || e.children.size() < 3
        || !e.children[1] || !e.children[2]) {
        return false;
    }
    if (e.children[1]->kind == NodeKind::ThrowExpr
        || e.children[2]->kind == NodeKind::ThrowExpr) {
        return false;
    }
    const TernaryArmTypeOracleState& s = ternary_arm_type_oracle_state();
    return s.fn && s.fn(s.ctx, e);
}

// Return the return-type slot of a function declaration node, peeling a
// `DeclModifierList` wrapper (`constexpr`/`static` etc. ride on the
// modifier list, not the FuncDef — see the `constexpr` landmine in
// CLAUDE.md). Returns null when `fa` is not a function shape.
inline const Node* func_return_slot(const Node& fa) {
    if ((fa.kind == NodeKind::FuncDef || fa.kind == NodeKind::FuncDecl)
        && !fa.children.empty()) {
        return fa.children[0].get();
    }
    if (fa.kind == NodeKind::DeclModifierList
        && !fa.children.empty()
        && fa.children.back()) {
        const Node& inner = *fa.children.back();
        if ((inner.kind == NodeKind::FuncDef
              || inner.kind == NodeKind::FuncDecl)
            && !inner.children.empty()) {
            return inner.children[0].get();
        }
    }
    return nullptr;
}

// The return-type slot of the function `d` declares — and, #2185 /
// #1523, when that slot is a member ALIAS the resolver has not pinned
// yet when it asks (an instance's `using reference = value_type&;` in
// `vector<T>::front()`, `using reference = T&&;` in
// `move_iterator<It>::operator*`), the alias's target: the name can only
// mean the alias of the function's own class, and its `&` / `&&` decides
// the call's category whatever the template argument is. Unread, the
// call fell to "prvalue" (`a = v.front()` MOVED out of the live element)
// or to the operator's shape rule (`c = *it` copied). Every reader of a
// FUNCTION's declared return type asks this, never `func_return_slot`.
inline const Node* decl_return_slot(const Declaration& d) {
    const Node* rt = d.ast_node ? func_return_slot(*d.ast_node) : nullptr;
    if (rt && rt->kind == NodeKind::NameRef && !rt->resolved_decl
        && d.owning_scope) {
        auto it = d.owning_scope->by_name.find(rt->text);
        if (it != d.owning_scope->by_name.end()) {
            for (const Declaration* a : it->second) {
                if (!a || a->kind != DeclKind::Type || !a->ast_node) continue;
                if (const Node* t = ast_helpers::alias_target_of(*a->ast_node)) {
                    return t;
                }
            }
        }
    }
    return rt;
}

// #2741 r3 — the return-type slot of a call through a VARIABLE of
// pointer-to-function or reference-to-function type (`M& (*fp)() =
// getref; fp()`, `using RFn = M& (*)(); RFn fq; fq()`): the declared
// type is walked through cv, `*` / `&` and PINNED alias hops down to its
// FunctionType, whose first child is the return type. A variable of
// class type (a functor) or an unpinned spelling has none — null, the
// historical prvalue answer — so `d = fp()` no longer reads the
// `M&`-returning call as a prvalue and MOVES out of the referent.
inline const Node* alias_hop_through_pin(const Node* t);
inline const Node* function_type_return_slot(const Node* t);
inline const Node* callee_variable_return_slot(const Declaration& d) {
    const Node* t = nullptr;
    if (d.ast_node
        && (d.ast_node->kind == NodeKind::VarDecl
            || d.ast_node->kind == NodeKind::ParamDecl)
        && !d.ast_node->children.empty()) {
        t = d.ast_node->children[0].get();
    }
    return function_type_return_slot(t);
}

// The return type of the function type the TYPE node `t` denotes —
// walked through cv, `*` / `&` and PINNED alias hops down to its
// FunctionType, whose first child is the return type. Anything else (a
// class type, an unpinned spelling) has none: null.
inline const Node* function_type_return_slot(const Node* t) {
    for (int hops = 0; t && hops < 16; ++hops) {
        if (t->kind == NodeKind::FunctionType) {
            return t->children.empty() ? nullptr : t->children[0].get();
        }
        if ((t->kind == NodeKind::QualifiedType
             || t->kind == NodeKind::PointerType
             || t->kind == NodeKind::ReferenceType)
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        t = alias_hop_through_pin(t);
    }
    return nullptr;
}

// #2789 — true iff the CallExpr `e` calls through the RESULT of another
// call (`chooser()()` with `int& (*chooser())()`, `(mk())()`): `e` is
// unpinned and its callee, through parentheses, is itself a CallExpr.
// Then the called function is the one that result points or refers to,
// and the outer call's category is THAT function type's return type
// ([expr.call]/14) — `slot` receives it, or null when the inner call's
// result type does not reduce to a function type (a functor, an
// unpinned spelling: the historical prvalue answer). The inner call's
// own pin is the wrong declaration to read: `chooser` returns a
// pointer, so the outer call read as a prvalue, `k(chooser()())` picked
// `k(int&&)` and `d = chooser()()` MOVED out of the live referent.
inline bool call_through_call_result(const Node& e, const Node*& slot) {
    slot = nullptr;
    if (e.kind != NodeKind::CallExpr || e.resolved_decl
        || e.children.empty() || !e.children[0]) {
        return false;
    }
    const Node* c = e.children[0].get();
    while (c && c->kind == NodeKind::ParenExpr && !c->children.empty()) {
        c = c->children[0].get();
    }
    if (!c || c->kind != NodeKind::CallExpr) return false;
    // The inner call's declared return type: through its own nested
    // call, or through its pin — the call node's, else its callee's (a
    // member-access callee's member name), exactly as the category arm
    // of `is_lvalue_expr_shape` reads it.
    const Node* inner = nullptr;
    if (!call_through_call_result(*c, inner)) {
        const Declaration* d = c->resolved_decl;
        if (!d && !c->children.empty() && c->children[0]) {
            const Node& callee = *c->children[0];
            d = callee.resolved_decl;
            if (!d && callee.kind == NodeKind::MemberAccess
                && callee.children.size() == 2 && callee.children[1]) {
                d = callee.children[1]->resolved_decl;
            }
        }
        if (d && d->ast_node) {
            inner = d->kind == DeclKind::Variable
                ? callee_variable_return_slot(*d) : decl_return_slot(*d);
        }
    }
    slot = function_type_return_slot(inner);
    return true;
}

// True iff `t` is an lvalue-reference type node (`T&`, not `T&&`).
// The parser folds the written punctuator into `punct_id`, so `&&`
// reads back as `LogicalAnd`; a synthesised ReferenceType carrying no
// `punct_id` answers false rather than guessing.
inline bool is_lvalue_ref_type(const Node* t) {
    return t != nullptr
        && t->kind == NodeKind::ReferenceType
        && t->punct_id == PunctuatorId::Amp;
}

// #1171 — one hop of a NON-template type alias, through the PINNED
// declaration.
//
// `typedef const C CC;` / `using CU = const C;` put the `const` on the
// ALIAS's target, not on the use: the type node at `CC c(5);` is a bare
// `NameRef CC`, which the cv walk below reads as "not known to be
// const". #793 taught the walk to reduce an alias TEMPLATE (the
// `remove_reference_t<const S&>` of an instantiated `std::move`), but a
// plain typedef never reaches that reducer — so the const veto of
// #648/#793 did not fire, `C&&` outranked `const C&`, and
// `C d(static_cast<CC&&>(c));` MOVED OUT OF A LIVE CONST OBJECT
// (#1171 probe r3; `ir::Field::is_const` read the same node the same
// way, so a `CC` member was writable and moveable too — probe r2).
//
// The hop is the declaration's, never a by-name lookup (#1417): the
// resolver has already pinned this spelling to ONE `Declaration`, and
// `alias_target_of` reads the target off that declaration's own AST
// node — so a class-scope alias inside an instance peels to the
// INSTANCE's grafted copy (C-2), and an unpinned or ambiguous spelling
// hops nowhere and keeps the previous answer.
//
// Deliberately NOT applied to a `TemplateId`: that node is #793's, and
// hopping it here would hand the reducer a substituted body instead of
// the id it knows how to reduce (`template<class T> using Id = T;`
// would peel to the bare `T` and lose the argument's const).
inline const Node* alias_hop_through_pin(const Node* t) {
    if (!t) return nullptr;
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    const Declaration* d = t->resolved_decl;
    if (!d || d->kind != DeclKind::Type || !d->ast_node) return nullptr;
    return ast_helpers::alias_target_of(*d->ast_node);
}

// True iff the type node `t` carries the requested cv qualifier at the
// top level. One leading ReferenceType is peeled first — the const in
// `const S&&` sits on the REFERRED-TO type, which is exactly the
// qualification [dcl.init.ref] compares against a reference parameter.
// Nested QualifiedType wrappers (`const volatile S`) are walked, and a
// type ALIAS is peeled through its pinned declaration (#1171) — a
// leading ReferenceType on the alias's own target (`using CR = const
// C&;`) is peeled exactly like a written one. A POINTER is never
// peeled: `typedef const C* PC;` makes the POINTEE const, not the
// pointer, so `PC` is not a const-qualified type and moving one is
// fine.
inline bool is_cv_qualified_type(const Node* t, KeywordId qualifier,
                                 const AliasReducer& reduce) {
    // Bounded: a cyclic alias chain is ill-formed but must not hang a
    // predicate this many phases call. Real chains are 1-2 hops.
    for (int hops = 0; ; ++hops) {
        // #1050 r2 — [dcl.ref]/1: a cv-qualifier applied to a REFERENCE
        // type is IGNORED (it can only arrive through a typedef or a
        // template argument: `static_cast<const T>(x)` with `T = C&&`,
        // which substitution leaves as `QualifiedType(const,
        // ReferenceType)`). It never makes the referent const, so it is
        // peeled to the reference exactly as the category half's cast
        // arm peels it (#1052, `is_lvalue_expr_shape`); reading it as
        // const made that xvalue select the COPY assignment
        // (tree_interp/cast_cv_reference_target check 51).
        {
            const Node* q = t;
            for (int peel = 0; q && peel < 16; ++peel) {
                if (q->kind == NodeKind::QualifiedType && !q->children.empty()) {
                    q = q->children[0].get();
                    continue;
                }
                if (const Node* alias = alias_hop_through_pin(q)) {
                    q = alias;
                    continue;
                }
                break;
            }
            if (q && q->kind == NodeKind::ReferenceType) t = q;
        }
        if (t && t->kind == NodeKind::ReferenceType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
        }
        while (t && t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == qualifier) return true;
            t = t->children.empty() ? nullptr : t->children[0].get();
        }
        if (hops >= 8) break;
        const Node* next = alias_hop_through_pin(t);
        if (!next) break;
        t = next;
    }
    // #793 — the referent may still be an unreduced alias-template
    // TemplateId (`remove_reference_t<const S&>`). Ask the caller's
    // reducer once; the engine commits only on a FULLY reduced
    // shape, so the result is a concrete type node and one hop is
    // enough — the recursive call therefore passes no reducer,
    // which also makes non-termination impossible.
    if (t && t->kind == NodeKind::TemplateId && reduce) {
        if (NodePtr reduced = reduce(*t)) {
            return is_cv_qualified_type(reduced.get(), qualifier, AliasReducer{});
        }
    }
    return false;
}

// Qualification sets order by inclusion, not by the number of bits.
inline bool cv_qualifiers_incomparable(const Node* a, const Node* b) {
    const auto bits = [](const Node* t) {
        return (is_cv_qualified_type(t, KeywordId::Const, {}) ? 1u : 0u)
            | (is_cv_qualified_type(t, KeywordId::Volatile, {}) ? 2u : 0u);
    };
    const unsigned aq = bits(a), bq = bits(b);
    return (aq & ~bq) && (bq & ~aq);
}

inline bool is_const_qualified_type(const Node* t, const AliasReducer& reduce) {
    return is_cv_qualified_type(t, KeywordId::Const, reduce);
}

inline bool is_const_qualified_type(const Node* t) {
    return is_const_qualified_type(t, AliasReducer{});
}

// #1129 — [expr.ref]/6 needs one datum this header cannot see.
//
// `E1.E2` is an lvalue if E1 is an lvalue and otherwise an XVALUE, with
// three exceptions that are lvalues whatever E1 is: `E1->E2` (it means
// `(*E1).E2`, and a dereference is always an lvalue), a STATIC data
// member (it names an object independent of E1), and a REFERENCE-typed
// member (the reference names its referent). The first exception is on
// the node (`punct_id`); the other two need E2's DECLARATION — and
// cpplet stamps no `resolved_decl` on a data-member NameRef (measured:
// it is null at every MemberAccess the ownership funnel asks about),
// so this header cannot tell an ordinary member from a static or a
// reference one.
//
// So the caller supplies the proof, the way #793's `AliasReducer`
// supplies the alias engine: `MemberProof::PlainDataMember` means
// "I have PROVED E2 is a non-static, non-reference data member", and
// only then does the arm below apply the paragraph's ordinary rule and
// take E1's category. `Unknown` — the default, and every caller that
// cannot prove it — keeps the historical `true`. That is C5's rule
// (never widen on Unknown) and it is why deduction, overload ranking,
// `rhs_value_category` (docs/design/consolidation/dups.md D8) and the
// `decltype((...))` intrinsics all keep byte-identical answers.
//
// The one caller with the proof is the IR ownership funnel: the
// LOWERED value settles what the AST cannot, because only a non-static,
// non-reference data member of a `.` access lowers to a `FieldAccess`
// over the object value (a static lowers to a `GlobalRef` — [expr.ref]
// /3's discarded object expression sequenced in front of it — and a
// reference member's `FieldAccess` is Reference-typed).
//
// The proof applies to `e` ITSELF only — unless the caller proved the
// whole CHAIN (`PlainDataMemberChain`, #1506 below). A nested member
// access reached through the recursion below is otherwise asked as
// `Unknown`, so `makeW().a.b` keeps the lvalue answer: conservative,
// never the other way.
// #1506 — a proof can extend DOWNWARD, for a BOUNDED number of hops:
// `static_cast<S&&>(s).n.m` is an xvalue by [expr.ref]/6.2 applied at
// BOTH hops, but the classifier may only apply the paragraph at a hop
// it has a proof for, and the AST-side recursion has none. Only the IR
// can prove a hop (the `FieldAccess` walk in `member_proof_of`), so the
// proof carries the NUMBER of further hops that walk verified: `hops`.
// `nested()` spends one per descent and answers `Unknown` at 0, so the
// paragraph applies for exactly as many `.` hops as the IR proved and
// not one more — the depth bound is the whole point, because the AST
// can be arbitrarily deeper than the IR chain the walk could see
// through (a static data member mid-chain lowers to a `GlobalRef`, one
// IR link for two AST hops, and licensing the unproven hop moves out of
// an object with static storage duration).
// A link that is a reference member, a const member or anything the
// walk cannot see through simply does not add a hop: the recursion
// reaching it asks `Unknown` and gets the conservative historical
// lvalue (an inner access read as an lvalue makes the outer one an
// lvalue too — a copy, in BOTH halves).
// #1613 r2 — `ObjectLValue` is the THIRD answer, for a caller that asks
// "is `e` PROVABLY an lvalue" rather than "may `e` be moved from": the
// `decltype((e))` reader ([dcl.type.decltype]/1.5), where a wrong `true`
// names `T&` for an xvalue and binds `k(int&)` silently. It needs no
// knowledge of E2: by [expr.ref]/6 `E1.E2` is an lvalue for EVERY data
// member kind (plain, static, reference) whenever E1 is one, and `E1->E2`
// is `(*E1).E2` — so the member access is an lvalue iff the object is
// PROVEN one, asked again under the same proof at every hop. A prvalue or
// xvalue object (`C{}.m`, `mk().m`, `static_cast<C&&>(c).m`) and an
// object nothing here can classify both answer `false` — "not known to
// be an lvalue", the caller's safe side (for a static or reference
// member of a prvalue object that is conservative, never a guess). The
// Ternary / Comma arms hand this proof on too (`sibling()`); the other
// two kinds reach them as `Unknown`, exactly as before.
//
// `ProvenXValue` is `argument_value_category`'s verdict on the whole expression where the
// lowered value has none (`c ? mv(s).m : mv(t).m`, `mv(a)[0]`, `(o.*p).m`): an xvalue of a
// type without `const`. Both halves answer from it alone.
struct MemberProof {
    enum Kind : unsigned char { Unknown, PlainDataMember, ObjectLValue, ProvenXValue };
    Kind kind = Unknown;
    // Nested `.` hops BELOW `e` that the supplier also proved clean.
    int hops = 0;
    constexpr MemberProof(Kind k = Unknown, int h = 0) : kind(k), hops(h) {}
    // The proof to hand a nested object expression: one hop is spent.
    // `ObjectLValue` asks the same question at every hop and spends none.
    constexpr MemberProof nested() const {
        if (kind == ObjectLValue) return *this;
        return hops > 0 ? MemberProof(PlainDataMember, hops - 1)
                        : MemberProof(Unknown, 0);
    }
    // The proof to hand a Ternary arm / the Comma result, which are the
    // expression's own value: only `ObjectLValue` carries through.
    constexpr MemberProof sibling() const {
        return kind == ObjectLValue ? *this : MemberProof(Unknown, 0);
    }
};

constexpr bool operator==(MemberProof a, MemberProof::Kind b) {
    return a.kind == b;
}
constexpr bool operator!=(MemberProof a, MemberProof::Kind b) {
    return a.kind != b;
}

// True iff the expression `e` is known to have a `const`-qualified
// type, judged syntactically from the shapes that carry a readable
// type node. Used to answer the reference-binding half of
// [dcl.init.ref]/5: an rvalue-reference parameter (`S&&`) binds only a
// NON-const rvalue, so `static_cast<const S&&>(x)` — and `std::move`
// of a const object, whose instantiated return type spells the same
// thing — must fall back to the `const S&` copy constructor (#648).
//
// Same contract as `is_lvalue_expr_shape`: it answers true only for
// shapes it can pin, and false ("not known to be const") otherwise.
inline bool is_const_qualified_expr_shape(
        const Node& e, const AliasReducer& reduce,
        MemberProof proof = MemberProof::Unknown) {
    if (proof == MemberProof::ProvenXValue) return false;
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return !e.children.empty() && e.children[0]
                && is_const_qualified_expr_shape(*e.children[0], reduce, proof);
        case NodeKind::MemberAccess:
            // #1129 round 3 — the const half of [expr.ref]/6, and it has
            // to move in LOCKSTEP with the value-category half above:
            // that arm turns `static_cast<const W&&>(q).m` from an
            // lvalue into an XVALUE, and the moment it does, #648 /
            // #793's const veto is the only thing left standing between
            // a `const C&` copy and a `C&&` move. Without this arm the
            // veto could not see the const — the access has no readable
            // type node of its own — and `G(const W& q)
            // : c(static_cast<const W&&>(q).m)` MOVED OUT OF A LIVE
            // CONST OBJECT ([dcl.init.ref]/5: a `const W&&` binds only
            // `const C&`, so clang copies).
            //
            // The rule is the same one, read for cv instead of category:
            // `E1.E2` is const-qualified when E1 is (a const object's
            // non-mutable subobject is const, [basic.type.qualifier]/1).
            // The member's OWN `const` would qualify it too, and
            // `E1->E2` follows the POINTEE's constness — neither is
            // readable here (no `resolved_decl` on a data-member
            // NameRef, and no pointee type node on the object
            // expression), so both keep the historical `false` =
            // "not known to be const", which is what this predicate's
            // contract calls the safe answer. Same `MemberProof` gate,
            // same `Unknown` default, and a nested access recurses as
            // `Unknown` exactly like the category half.
            if (proof == MemberProof::Unknown) return false;
            if (e.punct_id != PunctuatorId::Dot) return false;
            if (e.is_destructor_name) return false;
            if (e.children.size() < 2 || !e.children[0]) return false;
            return is_const_qualified_expr_shape(*e.children[0], reduce,
                                                 proof.nested());
        case NodeKind::SubscriptExpr:
            // #2913 — the const half of the subscript arm of
            // `is_lvalue_expr_shape`, in lockstep with it: an element of
            // a const object's array member is const, so
            // `std::move(cs).arr[0]` copies.
            if (proof == MemberProof::PlainDataMember
                && !e.children.empty() && e.children[0]) {
                const Node* base = e.children[0].get();
                while (base->kind == NodeKind::ParenExpr
                       && !base->children.empty() && base->children[0]) {
                    base = base->children[0].get();
                }
                if (base->kind == NodeKind::MemberAccess
                    || base->kind == NodeKind::SubscriptExpr) {
                    return is_const_qualified_expr_shape(*base, reduce, proof);
                }
            }
            return false;
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            // Both node kinds keep the target type in `children[0]`.
            return !e.children.empty()
                && is_const_qualified_type(e.children[0].get(), reduce);
        case NodeKind::CoAwaitExpr:
            return e.resolved_decl
                && is_const_qualified_type(decl_return_slot(*e.resolved_decl), reduce);
        case NodeKind::CallExpr: {
            // Read the const off the callee's declared return type,
            // the same pin `is_lvalue_expr_shape` uses for the
            // value-category half — #2789: through a call's RESULT, its
            // function type's return.
            if (const Node* via = nullptr; call_through_call_result(e, via)) {
                return is_const_qualified_type(via, reduce);
            }
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children[0]) {
                d = e.children[0]->resolved_decl;
            }
            if (!d || !d->ast_node) return false;
            return is_const_qualified_type(decl_return_slot(*d), reduce);
        }
        default:
            return false;
    }
}

inline bool is_const_qualified_expr_shape(const Node& e) {
    return is_const_qualified_expr_shape(e, AliasReducer{});
}


// #1405 — an OPERATOR expression that overload resolution bound to a
// user-defined `operatorX` is a FUNCTION CALL ([over.match.oper]/2),
// so its value category is the call's ([expr.call]/1): an lvalue for a
// `T&` return type, an xvalue for `T&&`, a prvalue otherwise. The
// BUILT-IN operator's own category says nothing about it — built-in
// prefix `++`, `*p` and `a[i]` are lvalues, but `C&& operator++()`
// makes `++b` an XVALUE and `C operator++()` (std::atomic's signature)
// makes it a prvalue. Reading such an operand as an lvalue is what
// selected the DELETED copy assignment for `a = ++b;`.
//
// `Builtin` means "no user-defined operator is pinned here" — a
// built-in `int` `++y`, an unresolved operand, and a return type that
// is an UNSTAMPED ReferenceType (undefined per the CLAUDE.md landmine,
// never defaulted) all answer it, and every caller then keeps exactly
// its historical answer.
enum class OpCallCategory { Builtin, LValue, XValue, PRValue };

// #782 — a comma expression the resolver DISPATCHED to a user-defined
// `operator,` ([over.match.oper]/2-3): `overload.cpp`'s CommaExpr arm
// left-folds an N-operand `a, b, c` into binary pairs and pins each pair
// a user candidate won as a TWO-operand CommaExpr whose `resolved_decl`
// is that `operator,`. Every other CommaExpr — unpinned, or never seen
// by the resolver — is the BUILT-IN comma ([expr.comma]), whose type and
// category are its right operand's. The one spelling of that question.
// `names_comma_operator` is the pin half: a function named `operator,`
// — or an instance of an `operator,` TEMPLATE, which the registry files
// under its key: `operator,<long int>`, `M::operator,<int>` of a member.
inline bool names_comma_operator(const Declaration* d) {
    if (!d || d->kind != DeclKind::Function) return false;
    constexpr std::string_view kMember = "::operator,";
    constexpr std::string_view kComma = kMember.substr(2);
    std::size_t end = kComma.size();
    if (d->name.substr(0, end) != kComma) {
        const std::size_t at = d->name.find(kMember);
        if (at == std::string_view::npos) return false;
        end = at + kMember.size();
    }
    return d->name.size() == end || d->name[end] == '<';
}
inline bool is_overloaded_comma(const Node& e) {
    return e.kind == NodeKind::CommaExpr && e.children.size() == 2
        && names_comma_operator(e.resolved_decl);
}

inline OpCallCategory return_type_category(const Node* rt);
inline bool type_provably_non_reference(const Node* t);
// #1613 — defined below `is_lvalue_expr_shape`, which it recurses into.
inline bool decltype_names_lvalue_ref(const Node* slot);

// Does `d` declare an operator function? A specialization of a member template is named with
// its class: `D::operator[]<int>`.
inline bool declares_operator(const Declaration& d) {
    const Declaration& named = d.is_specialization && d.specialization_of ? *d.specialization_of : d;
    return named.name.rfind("operator", 0) == 0;
}

// The operator function that the expression `e` is a call of; null for a built-in operator.
inline const Declaration* called_operator(const Node& e) {
    switch (e.kind) {
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp:
        case NodeKind::BinaryOp:
        case NodeKind::SubscriptExpr:
        case NodeKind::CommaExpr:   // #782 — only a dispatched pair pins
            break;
        default:
            return nullptr;
    }
    const Declaration* d = e.resolved_decl;
    if (!d || d->kind != DeclKind::Function || !d->ast_node) return nullptr;
    // Only an `operatorX` pin describes THIS expression's result; any
    // other pin on an operator node is something else's bookkeeping.
    return declares_operator(*d) ? d : nullptr;
}

inline OpCallCategory operator_call_result_category(const Node& e) {
    const Declaration* const d = called_operator(e);
    return d ? return_type_category(decl_return_slot(*d)) : OpCallCategory::Builtin;
}

// #2043 r2 — the value category of a CALL whose declared return type is
// the type node `rt` ([expr.call]/14): `T&` → LValue, `T&&` → XValue, a
// provably non-reference type → PRValue, and anything not provable (a
// still-dependent spelling, a `TemplateId` that may be an alias template,
// a `decltype` it cannot read, `auto`, an unstamped reference) →
// `Builtin`, read by every caller as UNKNOWN. The one reader of a return
// type's category: the
// operator arm above and a member call's RECEIVER (overload_calls.cpp
// `receiver_value_category`) both ask it.
inline OpCallCategory return_type_category(const Node* rt) {
    // The return type is judged only when it can be PROVEN: a spelling
    // that might still be an alias FOR a reference must answer
    // `Builtin`, never `PRValue`. `std::vector<T>::operator[]` returns
    // `reference`, i.e. `using reference = value_type&;` — a bare
    // `NameRef`, not a `ReferenceType` — so reading an unfollowed name
    // as a prvalue turns `v.push_back(v[0])` into a MOVE out of a live
    // element. Alias hops (#1171, through the PINNED declaration) and
    // `QualifiedType` wrappers are peeled first; the loop is bounded
    // because a cyclic alias chain is ill-formed but must not hang a
    // predicate this many phases call.
    for (int hops = 0; rt && hops < 8; ++hops) {
        if (rt->kind == NodeKind::ReferenceType) {
            if (rt->punct_id == PunctuatorId::Amp) {
                return OpCallCategory::LValue;
            }
            if (rt->punct_id == PunctuatorId::LogicalAnd) {
                // #994 — a cv-free `auto&&` / `Concept auto&&` slot
                // not yet DEDUCED is a forwarding reference: an lvalue
                // operand makes it `A&` ([dcl.spec.auto.deduct]/4), so
                // the written `&&` proves nothing. Once deduced the
                // slot holds the collapsed type (resolve_auto.cpp
                // `resolve_func_def`) and is read like any other.
                // `auto&` stays LValue — every deduction of it is one.
                const Node* c = rt->children.empty() ? nullptr
                                                     : rt->children[0].get();
                if (c && ((c->kind == NodeKind::BuiltinType
                           && c->keyword_id == KeywordId::Auto)
                          || c->kind == NodeKind::ConstrainedAutoType)) {
                    return OpCallCategory::Builtin;
                }
                // #2627 — [dcl.ref]/6: `R&&` where `R` names an LVALUE
                // reference type (`using LR = C&;`, `typedef C& LR;`, cv
                // on the alias's target ignored, [dcl.ref]/1) IS `C&`,
                // so `static_cast<LR&&>(x)` is an lvalue and `take(C&&)`
                // is not viable for it. Read the referent through the
                // same pinned alias hops and cv wrappers as the outer
                // walk; a written `&&` over anything else stays `&&`.
                for (int inner = 0; c && inner < 8; ++inner) {
                    if (c->kind == NodeKind::ReferenceType) {
                        if (c->punct_id == PunctuatorId::Amp)
                            return OpCallCategory::LValue;
                        break;
                    }
                    if (c->kind == NodeKind::QualifiedType
                        && !c->children.empty()) {
                        c = c->children[0].get();
                        continue;
                    }
                    c = alias_hop_through_pin(c);
                }
                return OpCallCategory::XValue;
            }
            return OpCallCategory::Builtin;  // unstamped: undefined
        }
        if (rt->kind == NodeKind::QualifiedType && !rt->children.empty()) {
            rt = rt->children[0].get();
            continue;
        }
        const Node* next = alias_hop_through_pin(rt);
        if (!next) break;
        rt = next;
    }
    if (!rt) return OpCallCategory::Builtin;
    switch (rt->kind) {
        // Shapes that cannot themselves BE an alias: what is written is
        // what the type is, and none of them is a reference.
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ArrayType:
            return OpCallCategory::PRValue;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // A name the resolver pinned to a TYPE that the alias hop
            // above declined to follow is a class / enum / a built-in
            // spelling — a real prvalue (`C operator++()`, and
            // `std::atomic<T>`'s by-value `T operator++()`). An
            // UNPINNED name, or one still dependent, is unknown.
            const Declaration* td = rt->resolved_decl;
            if (td && td->kind == DeclKind::Type && !td->is_dependent) {
                return OpCallCategory::PRValue;
            }
            return OpCallCategory::Builtin;
        }
        case NodeKind::TemplateId:
            // #3009 — a specialisation of a CLASS template (its head
            // pinned to one: `type_provably_non_reference`) is a class
            // type, never a reference: `const std::variant<int, M> cf()`
            // is a prvalue, so `get(const variant&&)` beats `get(const
            // variant&)` for `cf()` ([over.ics.rank]/3.2.3). An alias
            // template's id, or an unpinned / dependent one, stays
            // unknown.
            return type_provably_non_reference(rt) ? OpCallCategory::PRValue
                                                   : OpCallCategory::Builtin;
        case NodeKind::DecltypeExpr: {
            // wave-d11 — `decltype(e)` ([dcl.type.decltype]/1.3): an
            // unparenthesised id-expression naming a variable or
            // parameter is its DECLARED type, so a provably
            // non-reference one is a prvalue's — `decltype(s)(s)` with
            // `S s` is a prvalue ([expr.type.conv]/2), and `h(const
            // T&&)` beats `h(const T&)` for it. A dependent, `auto` or
            // reference declared type and every other operand (the
            // lvalue half has its own reader, `decltype_names_lvalue_
            // ref`) stay unknown, so the caller keeps its historical
            // answer.
            //
            // #3036 — and a REFERENCE declared type is that reference's
            // category: `decltype(t)(t)` with `S& t` is an lvalue and with
            // `S&& t` an xvalue ([expr.type.conv]/2 → [expr.static.cast]
            // /1), so the forwarding idiom `h(decltype(t)(t))` binds
            // `h(S&)` for an lvalue instead of MOVING out of it. The
            // declared type is read exactly as a return type is (a pinned
            // alias for `S&` included; an undeduced `auto&&` stays
            // unknown); a non-reference answer it is not proven for (an
            // `auto` / `decltype(auto)` spelling) stays unknown. Any other
            // operand that is an lvalue is `T&` ([dcl.type.decltype]
            // /1.5), the question `decltype_names_lvalue_ref` answers —
            // `decltype((s))(s)` is an lvalue. A dependent decltype (a
            // primary template's body, where `T&& t` may still collapse to
            // `S&`) is never read.
            if (rt->is_dependent) return OpCallCategory::Builtin;
            const Node* op = rt->children.size() == 1
                ? rt->children[0].get() : nullptr;
            if (!op) return OpCallCategory::Builtin;
            if (op->kind != NodeKind::NameRef) {
                return decltype_names_lvalue_ref(rt) ? OpCallCategory::LValue
                                                     : OpCallCategory::Builtin;
            }
            const Declaration* d = op->resolved_decl;
            const Node* decl = d ? d->ast_node.get() : nullptr;
            if (!decl
                || (decl->kind != NodeKind::VarDecl
                    && decl->kind != NodeKind::ParamDecl)
                || decl->children.empty() || !decl->children[0]) {
                return OpCallCategory::Builtin;
            }
            // #3036 r2 — two pins whose slot is NOT the entity's declared
            // type stay unknown: a tuple-like structured binding's VarDecl
            // holds the hidden reference `Ti&` (desugar_tuple_like_
            // bindings), while `decltype(b)` is `Ti` ([dcl.type.decltype]
            // /1.1); and a name inside a lambda pinned to its CLOSURE
            // member (`[&i]`'s `int& i`, `[ri]`'s `int ri`) is the
            // captured entity's, whose declared type `decltype(i)`
            // names ([expr.prim.id.unqual]/3) — the member's type says
            // nothing of it. (The closure test is
            // `is_closure_class_decl`'s, bind_capture_types.cpp.)
            if (decl->is_tuple_like_binding) return OpCallCategory::Builtin;
            if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class
                && d->owning_scope->ast_node
                && d->owning_scope->ast_node->kind == NodeKind::ClassDecl
                && !d->owning_scope->ast_node->children.empty()
                && d->owning_scope->ast_node->children[0]
                && d->owning_scope->ast_node->children[0]->kind
                       == NodeKind::NameRef
                && d->owning_scope->ast_node->children[0]->text.rfind(
                       "__lambda_", 0) == 0) {
                return OpCallCategory::Builtin;
            }
            const Node* declared = decl->children[0].get();
            if (type_provably_non_reference(declared)) {
                return OpCallCategory::PRValue;
            }
            // `T&& t` over a still-dependent `T` (a pin that reached a
            // primary's parameter) may collapse to `U&`: not provable.
            if (declared->kind == NodeKind::ReferenceType
                && declared->punct_id == PunctuatorId::LogicalAnd
                && !declared->children.empty() && declared->children[0]
                && declared->children[0]->is_dependent) {
                return OpCallCategory::Builtin;
            }
            const OpCallCategory c = return_type_category(declared);
            return c == OpCallCategory::LValue || c == OpCallCategory::XValue
                ? c : OpCallCategory::Builtin;
        }
        default:
            // A still-dependent spelling: not provable here, so the
            // caller keeps its historical answer.
            return OpCallCategory::Builtin;
    }
}

// `vt<args>`: the head is pinned to a variable template, so the template-id
// names a variable.
inline bool names_variable_template(const Node& e) {
    if (e.kind != NodeKind::TemplateId || e.children.empty() || !e.children[0])
        return false;
    const Node* head = e.children[0].get();
    const Declaration* d = head->resolved_decl;
    if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty()
        && head->children.back()) {
        d = head->children.back()->resolved_decl;
    }
    return d && d->kind == DeclKind::Variable && d->is_template;
}

// Expressions whose category is their operands': `E1.E2` ([expr.ref]/6), `E1[E2]`
// ([expr.sub]/2), `E1.*E2` ([expr.mptr.oper]/6), `a ? b : c` ([expr.cond]/4) and `a, b`
// ([expr.comma]/1). The shape rule below reads a member and an element as an lvalue
// whatever the object is; `argument_value_category` (overload.h) reads the object.
inline bool has_category_of_operands(const Node& e) {
    const Node* x = &e;
    while (x->kind == NodeKind::ParenExpr && !x->children.empty() && x->children[0])
        x = x->children[0].get();
    switch (x->kind) {
        case NodeKind::MemberAccess: case NodeKind::SubscriptExpr:
        case NodeKind::TernaryExpr: case NodeKind::CommaExpr:
            return operator_call_result_category(*x) == OpCallCategory::Builtin;
        case NodeKind::BinaryOp: return x->punct_id == PunctuatorId::DotStar;
        default: return false;
    }
}

// True iff the expression `e` is an lvalue, judged syntactically.
//
// Named sources (NameRef, subscript, `*p`, prefix `++`/`--`, parens
// around an lvalue) are lvalues. A member access follows [expr.ref]/6
// as described above. A call is an lvalue
// iff its callee's declared return type is an lvalue reference
// ([expr.call]/14). A cast is an lvalue iff its target type is an
// lvalue reference ([expr.static.cast]/1), so `static_cast<T&>(x)` is
// an lvalue while `static_cast<T&&>(x)` stays an xvalue. Everything
// else (literals, BinaryOp, prvalue calls) is a prvalue.
inline bool is_lvalue_expr_shape(const Node& e,
                                 MemberProof proof = MemberProof::Unknown) {
    if (proof == MemberProof::ProvenXValue) return false;
    // #1405 — a user-defined operator answers before the built-in
    // shape rules below, because the call's return type, not the
    // operator token, decides the category.
    switch (operator_call_result_category(e)) {
        case OpCallCategory::LValue:  return true;
        case OpCallCategory::XValue:
        case OpCallCategory::PRValue: return false;
        case OpCallCategory::Builtin: break;
    }
    switch (e.kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // H6 r3 — an ENUMERATOR is a PRVALUE ([expr.prim.id.unqual]/3:
            // only a function, variable, structured binding, data member
            // or template parameter object names an lvalue). Read off the
            // name's pin (a QualifiedName's leaf when the node itself is
            // unpinned); an unpinned name keeps the historical lvalue.
            // Before this `g(Color&&)` refused `g(red)` and `rr(int)` won
            // over `rr(Color&&)`.
            const Declaration* d = e.resolved_decl;
            if (!d && e.kind == NodeKind::QualifiedName
                && !e.children.empty() && e.children.back()) {
                d = e.children.back()->resolved_decl;
            }
            if (d && d->kind == DeclKind::Enumerator) return false;
            return true;
        }
        // `v<int>`: a specialisation of a variable template is a variable.
        case NodeKind::TemplateId: {
            const Node* const head = e.children.empty() ? nullptr : e.children[0].get();
            const Declaration* d = head ? head->resolved_decl : nullptr;
            if (!d && head && head->kind == NodeKind::QualifiedName && !head->children.empty()
                && head->children.back()) d = head->children.back()->resolved_decl;
            return d && d->kind == DeclKind::Variable;
        }
        case NodeKind::SubscriptExpr:
            // #2913 — [expr.sub]/2: a subscript of an ARRAY has that
            // array operand's category, so an element of an xvalue array
            // member (`std::move(s).arr[0]`, `std::move(s).grid[0][1]`)
            // is an xvalue. Only under the IR's `PlainDataMember` proof,
            // which `member_proof_of` gives a subscript chain down to the
            // ARRAY data member written as each first operand (a pointer,
            // `0[a]`, anything unproven keeps the historical lvalue).
            if (proof == MemberProof::PlainDataMember
                && !e.children.empty() && e.children[0]) {
                const Node* base = e.children[0].get();
                while (base->kind == NodeKind::ParenExpr
                       && !base->children.empty() && base->children[0]) {
                    base = base->children[0].get();
                }
                if (base->kind == NodeKind::MemberAccess
                    || base->kind == NodeKind::SubscriptExpr) {
                    return is_lvalue_expr_shape(*base, proof);
                }
            }
            return true;
        case NodeKind::ThisExpr:
            // #1052 — `this` is a PRVALUE ([expr.prim.this]/2): it names
            // no object, so `f(this)` against `f(P const&)` / `f(P&&)`
            // binds the rvalue overload and `g(this)` deduces `T = S*`,
            // never `S*&`. (`*this` is the lvalue — the `UnaryOp *` arm
            // below; `this->m` never reaches here, `->` answers first.)
            return false;
        case NodeKind::MemberAccess:
            // [expr.ref]/6 — see the note above. `->`, an unstamped
            // `punct_id` (an unstamped node is UNDEFINED, not `.`), a
            // pseudo-destructor name and a malformed shape all keep the
            // historical answer, as does every `Unknown` caller.
            if (proof == MemberProof::Unknown) return true;
            if (proof == MemberProof::ObjectLValue) {
                // #1613 r2 — lvalue iff PROVEN (see `MemberProof`): `->`
                // always, `.` iff the object is; an unstamped `punct_id`,
                // a pseudo-destructor name or a malformed shape is not
                // proven.
                if (e.is_destructor_name) return false;
                if (e.punct_id == PunctuatorId::Arrow) return true;
                if (e.punct_id != PunctuatorId::Dot) return false;
                if (e.children.size() < 2 || !e.children[0]) return false;
                return is_lvalue_expr_shape(*e.children[0], proof.nested());
            }
            if (e.punct_id != PunctuatorId::Dot) return true;
            if (e.is_destructor_name) return true;
            if (e.children.size() < 2 || !e.children[0]) return true;
            return is_lvalue_expr_shape(*e.children[0], proof.nested());
        case NodeKind::UnaryOp:
            if (e.punct_id == PunctuatorId::Star) return true;
            if (e.punct_id == PunctuatorId::PlusPlus
                || e.punct_id == PunctuatorId::MinusMinus) return true;
            return false;
        case NodeKind::BinaryOp:
            // #2500 — a BUILT-IN assignment, simple or compound, is its
            // left operand: an lvalue ([expr.ass]/1). (A user-defined
            // `operator=` / `operatorX=` answered above by its return
            // type.) `g(x = 2)` against `g(int&)` / `g(int&&)` picked the
            // rvalue overload.
            //
            // #780 — [expr.mptr.oper]/6: `E1->*E2` is an lvalue and
            // `E1.*E2` has E1's category, for EVERY data member E2 may
            // point to (there is no pointer to a static or a reference
            // member), so neither needs a `MemberProof`.
            if (e.punct_id == PunctuatorId::ArrowStar) {
                return !e.resolved_decl;
            }
            if (e.punct_id == PunctuatorId::DotStar) {
                return e.children.size() == 2 && e.children[0]
                    && is_lvalue_expr_shape(*e.children[0], proof.nested());
            }
            return rules::is_assign_punct(e.punct_id);
        case NodeKind::ParenExpr:
            // The proof was taken from the LOWERED value, and a paren
            // lowers to the same value — so it carries through, exactly
            // as it does in the const half.
            return !e.children.empty() && e.children[0]
                && is_lvalue_expr_shape(*e.children[0], proof);
        case NodeKind::CoAwaitExpr: {
            // [expr.await]/5: the call of the awaiter's `await_resume`,
            // which `resolve_overloads` pins on the node.
            const Node* rt = e.resolved_decl ? decl_return_slot(*e.resolved_decl) : nullptr;
            return is_lvalue_ref_type(rt) || decltype_names_lvalue_ref(rt)
                || return_type_category(rt) == OpCallCategory::LValue;
        }
        case NodeKind::CallExpr: {
            // The call node itself is usually pinned; when it is not,
            // fall back to the callee child, and through a member-access
            // callee to its member name. An unresolved callee keeps the
            // historical prvalue answer. #2789 — a callee that is itself
            // a call is read through its RESULT's function type.
            if (const Node* via = nullptr; call_through_call_result(e, via)) {
                return is_lvalue_ref_type(via) || decltype_names_lvalue_ref(via)
                    || return_type_category(via) == OpCallCategory::LValue;
            }
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children[0]) {
                d = e.children[0]->resolved_decl;
                if (!d
                    && e.children[0]->kind == NodeKind::MemberAccess
                    && e.children[0]->children.size() == 2
                    && e.children[0]->children[1]) {
                    d = e.children[0]->children[1]->resolved_decl;
                }
            }
            if (!d || !d->ast_node) return false;
            const Node* ret = d->kind == DeclKind::Variable
                ? callee_variable_return_slot(*d) : decl_return_slot(*d);
            // #1613 — a `decltype(e)` return slot (`auto f(C& c) ->
            // decltype((c.m))`) denotes `T&` by the operand's own
            // rules; reading only a written ReferenceType called the
            // call a prvalue and `k(f(s))` picked `k(int&&)`. #1523 — and
            // a return type spelled through an ALIAS (`reference
            // front()`) is read through it, as the operator arm does.
            return is_lvalue_ref_type(ret) || decltype_names_lvalue_ref(ret)
                || return_type_category(ret) == OpCallCategory::LValue;
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            // Both node kinds keep the target type in `children[0]`.
            //
            // #1052 — a cv-qualifier on a REFERENCE target is ignored
            // ([dcl.ref]/1: it can only arrive through a typedef or a
            // template argument), so `static_cast<const T>(x)` with
            // `T = C&` is an lvalue exactly like `static_cast<C&>(x)`.
            // Substitution leaves that as `QualifiedType(const,
            // ReferenceType)`, and the cast is read through the
            // reference underneath — the peel bind_callsites.cpp's
            // `rhs_value_category` used to carry privately.
            //
            // #1530 — and a target spelled through an ALIAS (`using R =
            // C&; static_cast<R>(s)`) is read through it: the target type
            // is judged exactly as a call's return type is
            // (`return_type_category` follows pinned aliases and cv
            // wrappers), so the cast is an lvalue and `d =
            // static_cast<R>(s)` no longer MOVES out of `s`.
            if (e.children.empty()) return false;
            {
                const Node* t = e.children[0].get();
                while (t && t->kind == NodeKind::QualifiedType
                       && !t->children.empty()) {
                    t = t->children[0].get();
                }
                return is_lvalue_ref_type(t)
                    || return_type_category(t) == OpCallCategory::LValue;
            }
        case NodeKind::TernaryExpr:
            // [expr.cond]/4 — a conditional whose two RESULT arms are
            // both lvalues of the same type is itself an lvalue; one
            // prvalue arm makes the whole thing a prvalue. Children are
            // (cond, then, else). Without this arm `sink(c ? a : b)` at
            // a by-value class parameter classified as a prvalue and
            // picked the MOVE constructor, emptying the caller's `a`
            // (#965).
            //
            // w12-r2 — and of the SAME type: an unscoped-enum lvalue arm
            // against an `int` lvalue arm is a prvalue `int`
            // ([expr.cond]/4 → /7.2), so `take(c ? e : i)` binds
            // `int&&` (`ternary_arms_provably_differ_in_type`, above).
            //
            // #1853 — [expr.cond]/2.1: when exactly ONE arm is a
            // throw-expression the result has the type and value
            // category of the OTHER operand, so `c ? k : throw 1` is the
            // lvalue `k` (`(c ? k : throw 1) = 16`, `k(c ? x : throw 1)`
            // against `k(int&)` / `k(int&&)`). Two throw arms are a void
            // prvalue.
            if (e.children.size() >= 3 && e.children[1] && e.children[2]
                && (e.children[1]->kind == NodeKind::ThrowExpr)
                       != (e.children[2]->kind == NodeKind::ThrowExpr)) {
                const Node& other =
                    e.children[1]->kind == NodeKind::ThrowExpr
                        ? *e.children[2] : *e.children[1];
                return is_lvalue_expr_shape(other, proof.sibling());
            }
            return e.children.size() >= 3 && e.children[1] && e.children[2]
                && is_lvalue_expr_shape(*e.children[1], proof.sibling())
                && is_lvalue_expr_shape(*e.children[2], proof.sibling())
                && !ternary_arms_provably_differ_in_type(e);
        case NodeKind::CommaExpr:
            // #782 — a DISPATCHED `operator,` is a call: its category is
            // its return type's, answered above when provable; an
            // unprovable one keeps the answer every other overloaded
            // binary operator gets (not an lvalue), never the built-in
            // right-operand reading below.
            if (is_overloaded_comma(e)) return false;
            // [expr.comma]/1 — the result IS the right operand, value
            // category included, so `sink((b, a))` copies from the
            // lvalue `a`.
            return !e.children.empty() && e.children.back()
                && is_lvalue_expr_shape(*e.children.back(), proof.sibling());
        default:
            return false;
    }
}

// #1613 — true iff the type node `slot` is a `decltype(e)` that denotes
// an LVALUE-reference type, by [dcl.type.decltype]/1:
//   (1.3/1.4) an UNPARENTHESIZED id-expression names the entity's
//     DECLARED type — an lvalue reference iff that declaration's written
//     type is one (`int& r; decltype(r)`); read only through the
//     operand's pin to a variable / parameter, whose type is its first
//     child. An unpinned name, a member access (whose member NameRef
//     carries no pin in a template body) and a declared type spelled
//     through an alias or a template parameter keep the historical
//     `false` — "not known to be an lvalue reference", never a guess;
//   (1.5) any OTHER operand — a parenthesized one included — is `T&`
//     iff it is an lvalue, which is exactly the question
//     `is_lvalue_expr_shape` answers for the same node (a paren
//     carries its operand's category through).
// `decltype(auto)` is not a DecltypeExpr operand this reads (the slot
// has no expression child) and answers false.
inline bool decltype_names_lvalue_ref(const Node* slot) {
    if (!slot || slot->kind != NodeKind::DecltypeExpr
        || slot->children.size() != 1 || !slot->children[0]) {
        return false;
    }
    const Node& op = *slot->children[0];
    switch (op.kind) {
        case NodeKind::NameRef: {
            const Declaration* d = op.resolved_decl;
            if (!d || !d->ast_node) return false;
            const Node& decl = *d->ast_node;
            if ((decl.kind != NodeKind::ParamDecl
                 && decl.kind != NodeKind::VarDecl)
                || decl.children.empty()) {
                return false;
            }
            return is_lvalue_ref_type(decl.children[0].get());
        }
        case NodeKind::QualifiedName:
        case NodeKind::MemberAccess:
            return false;
        default:
            // #1613 r2 — asked under `ObjectLValue`: a parenthesised
            // member access is `T&` only when its object is PROVEN an
            // lvalue ([expr.ref]/6); `(C{}.m)` is an xvalue (`int&&`),
            // and `Unknown`'s historical lvalue answer would have named
            // it `int&`.
            //
            // `decltype(f()) f();` — the call in the return type of a redeclaration is pinned to that
            // redeclaration, so the question comes back to this slot, which is no answer (#2868).
            struct Asked {
                const Node* slot;
                const Asked* outer;
            };
            static thread_local const Asked* innermost = nullptr;
            for (const Asked* a = innermost; a; a = a->outer)
                if (a->slot == slot) return false;
            const Asked asked{slot, innermost};
            innermost = &asked;
            const bool lvalue = is_lvalue_expr_shape(op, MemberProof::ObjectLValue);
            innermost = asked.outer;
            return lvalue;
    }
}

// #1818 — true iff the TYPE node `t` provably denotes a NON-reference
// type: a fundamental type other than a placeholder (`auto`,
// `decltype(auto)`), a pointer or pointer-to-member, or a concrete
// class / enumeration — through cv and through PINNED non-template
// aliases (`alias_hop_through_pin`; `using ER = E&` is a reference). A
// class-template specialisation counts when its head pins to a class
// template (an ALIAS template does not: its target decides). Anything
// dependent, unpinned or unreadable answers false — "not known", never
// a guess. Two readers: `is_rvalue_expr_shape_proven` (a call / cast
// to such a type is a prvalue) and overload_conversions.cpp's by-value parameter
// arm ([dcl.fct]/5: a by-value parameter's top-level cv is not part of
// the conversion).
inline bool type_provably_non_reference(const Node* t) {
    for (int guard = 0; t && guard < 16; ++guard) {
        switch (t->kind) {
            case NodeKind::QualifiedType:
                if (t->children.empty()) return false;
                t = t->children[0].get();
                continue;
            case NodeKind::ReferenceType:
                return false;
            case NodeKind::PointerType:
            case NodeKind::MemberPointerType:
                return true;
            case NodeKind::BuiltinType:
                return t->keyword_id != KeywordId::Auto
                    && t->keyword_id != KeywordId::Decltype;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                if (t->is_dependent) return false;
                if (const Node* next = alias_hop_through_pin(t)) {
                    t = next;
                    continue;
                }
                const Declaration* d = t->resolved_decl;
                if (!d || d->kind != DeclKind::Type || !d->ast_node) {
                    return false;
                }
                return d->ast_node->kind == NodeKind::ClassDecl
                    || d->ast_node->kind == NodeKind::EnumDecl;
            }
            case NodeKind::TemplateId: {
                if (t->is_dependent || t->children.empty()
                    || !t->children[0]) {
                    return false;
                }
                // #3009 — a qualified head (`std::variant<…>`) carries
                // its pin on the QualifiedName itself or on its last
                // component; either names the template.
                const Node* h = t->children[0].get();
                const Declaration* hd = h->resolved_decl;
                if (!hd && h->kind == NodeKind::QualifiedName
                    && !h->children.empty() && h->children.back()) {
                    hd = h->children.back()->resolved_decl;
                }
                if (!hd || !hd->ast_node) return false;
                const Node* dn = hd->ast_node;
                if (dn->kind == NodeKind::TemplateDecl) {
                    dn = template_wrapped_decl(*dn);
                }
                return dn && dn->kind == NodeKind::ClassDecl;
            }
            default:
                return false;
        }
    }
    return false;
}

// wave-d10 — the target TYPE of an explicit type conversion in
// functional notation ([expr.type.conv]): a CallExpr `T(…)` / `T{…}`
// whose callee is a TYPE — a built-in type keyword, a name the resolver
// pinned to a type, or a template-id whose head it pinned to one
// (`W<int>{}`, `std::vector<int>()`). Null for every other call; the
// result's category is the target's ([expr.type.conv]/2: a
// parenthesised single expression is the cast `(T)e`, otherwise a
// prvalue of the non-reference type `T`), read by `return_type_category`.
inline const Node* functional_cast_target(const Node& e) {
    if (e.kind != NodeKind::CallExpr || e.children.size() != 2
        || !e.children[0] || !e.children[1]
        || (e.children[1]->kind != NodeKind::InitList
            && e.children[1]->kind != NodeKind::ArgList)) {
        return nullptr;
    }
    const Node* c = e.children[0].get();
    auto names_type = [](const Node& n) {
        const Declaration* d = n.resolved_decl;
        if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
            && n.children.back()) {
            d = n.children.back()->resolved_decl;
        }
        return d && d->kind == DeclKind::Type;
    };
    switch (c->kind) {
        case NodeKind::BuiltinType:
        // wave-d11 — `decltype(s)(s)`: a decltype-specifier is always a
        // type (`return_type_category` reads its category).
        case NodeKind::DecltypeExpr:
            return c;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            return names_type(*c) ? c : nullptr;
        case NodeKind::TemplateId:
            return !c->children.empty() && c->children[0]
                    && names_type(*c->children[0])
                ? c : nullptr;
        default:
            return nullptr;
    }
}

// #994 — the OTHER half of the category question, for [over.ics.rank]
// /3.2.3 (an rvalue reference binding an rvalue beats an lvalue
// reference binding it): true iff `e` is PROVABLY an rvalue (prvalue or
// xvalue). `is_lvalue_expr_shape` answering false is NOT that proof — an
// unresolved call, a `->` member and every shape it does not model read
// "not an lvalue" there. This one is one-sided the other way: a literal
// other than a string literal, an enumerator, `this`, a cast or a
// pinned call whose (return / target) type is `T&&` or provably not a
// reference, a user-defined operator whose return type says so, and a
// parenthesised one of those. Everything else answers false, and a
// caller asking it never prunes on false.
inline bool is_rvalue_expr_shape_proven(const Node& e) {
    switch (operator_call_result_category(e)) {
        case OpCallCategory::XValue:
        case OpCallCategory::PRValue: return true;
        case OpCallCategory::LValue:  return false;
        case OpCallCategory::Builtin: break;
    }
    // #994 — a call's / a cast's category is its (return / target)
    // type's, asked of THE one reader, `return_type_category`: `Builtin`
    // (not provable — an undeduced `auto&&`, a TemplateId, decltype) is
    // not a proof.
    auto rvalue_type = [](const Node* t) {
        const OpCallCategory c = return_type_category(t);
        return c == OpCallCategory::XValue || c == OpCallCategory::PRValue;
    };
    switch (e.kind) {
        case NodeKind::IntegerLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
        case NodeKind::NullPtrLit:
        case NodeKind::FloatLit:
        case NodeKind::ThisExpr:
        // wave-d10 — a lambda-expression ([expr.prim.lambda.general]/2),
        // `sizeof` / `sizeof...` ([expr.sizeof]/6), a new-expression
        // ([expr.new]/1) and `noexcept(e)` ([expr.unary.noexcept]/1) are
        // prvalues.
        case NodeKind::LambdaExpr:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::SizeofPack:
        case NodeKind::NewExpr:
        case NodeKind::NoexceptExpr:
            return true;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            const Declaration* d = e.resolved_decl;
            if (!d && e.kind == NodeKind::QualifiedName
                && !e.children.empty() && e.children.back()) {
                d = e.children.back()->resolved_decl;
            }
            return d && d->kind == DeclKind::Enumerator;
        }
        case NodeKind::ParenExpr:
            return !e.children.empty() && e.children[0]
                && is_rvalue_expr_shape_proven(*e.children[0]);
        case NodeKind::CoAwaitExpr:
            return e.resolved_decl && rvalue_type(decl_return_slot(*e.resolved_decl));
        case NodeKind::CallExpr: {
            // #2789 — through a call's RESULT: its function type's return.
            if (const Node* via = nullptr; call_through_call_result(e, via)) {
                return rvalue_type(via);
            }
            // wave-d10 — `W<int>{}`, `S()`, `int{}`: a functional cast
            // is its target type's category (`using R = S&; R(s)` is an
            // lvalue, an alias template's id is not read).
            if (const Node* t = functional_cast_target(e)) {
                return rvalue_type(t);
            }
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children[0]) {
                d = e.children[0]->resolved_decl;
            }
            // wave-d10 — `(x.*pmf)()` / `(p->*pmf)()` through a VARIABLE
            // of pointer-to-member-function type: the member function
            // type's return ([expr.call]/14).
            if (!d && !e.children.empty() && e.children[0]) {
                const Node* c = e.children[0].get();
                while (c && c->kind == NodeKind::ParenExpr
                       && !c->children.empty()) {
                    c = c->children[0].get();
                }
                if (c && c->kind == NodeKind::BinaryOp
                    && (c->punct_id == PunctuatorId::DotStar
                        || c->punct_id == PunctuatorId::ArrowStar)
                    && c->children.size() == 2 && c->children[1]) {
                    const Declaration* pm = c->children[1]->resolved_decl;
                    const Node* t = pm && pm->kind == DeclKind::Variable
                            && pm->ast_node
                            && (pm->ast_node->kind == NodeKind::VarDecl
                                || pm->ast_node->kind == NodeKind::ParamDecl
                                || pm->ast_node->kind == NodeKind::FieldDecl)
                            && !pm->ast_node->children.empty()
                        ? pm->ast_node->children[0].get() : nullptr;
                    for (int hops = 0; t && hops < 16; ++hops) {
                        if (t->kind == NodeKind::QualifiedType
                            && !t->children.empty()) {
                            t = t->children[0].get();
                            continue;
                        }
                        if (t->kind == NodeKind::MemberPointerType) break;
                        t = alias_hop_through_pin(t);
                    }
                    if (!t || t->kind != NodeKind::MemberPointerType
                        || t->children.empty() || !t->children[0]
                        || t->children[0]->kind != NodeKind::FunctionType) {
                        return false;
                    }
                    return rvalue_type(function_type_return_slot(t->children[0].get()));
                }
            }
            if (!d || !d->ast_node) return false;
            // wave-d10 — a call through a VARIABLE of pointer- or
            // reference-to-function type (`W<int> (*fp)() = make;
            // fp()`) is its function type's return type's category,
            // read as `is_lvalue_expr_shape` reads it; a functor
            // variable has no such slot and stays unproven.
            if (d->kind == DeclKind::Variable) {
                return rvalue_type(callee_variable_return_slot(*d));
            }
            if (d->kind != DeclKind::Function) return false;
            return rvalue_type(decl_return_slot(*d));
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            return !e.children.empty() && rvalue_type(e.children[0].get());
        case NodeKind::BinaryOp:
            // #780 — [expr.mptr.oper]/6: a data member of a proven
            // rvalue object is an xvalue (`S{}.*pm`).
            return e.punct_id == PunctuatorId::DotStar
                && e.children.size() == 2 && e.children[0]
                && is_rvalue_expr_shape_proven(*e.children[0]);
        default:
            return false;
    }
}

}  // namespace value_category
