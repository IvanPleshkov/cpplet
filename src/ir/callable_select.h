#pragma once

// callable_select — the IR layer's single overload/ctor selection
// engine (#471).
//
// Before this module, candidate selection was re-implemented seven
// times across src/ir/ and the copies drifted (the #108 night fix
// touched one copy and broke a 13-test std cluster in another —
// revert f42a610). This header is the characterization record for
// that consolidation: every behavioral difference between the old
// sites is written down here, and load-bearing differences carry a
// NAMED POLICY below (a09d620/CB-105 precedent: never silently pick
// one site's behavior as "obviously right").
//
// ============================================================
// Site inventory (pre-#471 homes; see the issue for history)
// ============================================================
//  1. Lowerer::find_method                 lower_operators.cpp
//  2. Lowerer::pick_constructor(arity)     lower_class_init.cpp
//  3. Lowerer::pick_constructor(types)
//       + Lowerer::ctor_param_score        lower_stmt.cpp
//  4. try_instantiate_ctor_template's
//       arity gates (inner_arity/ctor_meta) lower_class_init.cpp
//  5. synthesize_implicit_constructors'
//       pick_effective / `effective`       lower_collect.cpp
//  6. lower_call_expr's ambiguity-recovery
//       re-pick (candidate_arity_ok +
//       inline arg scorer)                 lower_call.cpp
//  7. bind_callsites' free-call arity_ok
//       + postfix/unary find_method probes bind_callsites.cpp
//
// Out of scope, by design: src/semantics/overload*.cpp (the semantic
// authority) and the interpreter's dynamic_method_lookup (virtual
// dispatch at runtime). This engine only serves AST→IR lowering.
//
// ============================================================
// Named policies (the differences that are load-bearing)
// ============================================================
//
// [P1] MissingParamList — what to do with a candidate whose source-
//      AST ParamList is unreadable (synthesized/inherited methods,
//      defaulted ctors):
//        - KEEP (sites 1, 7): treat the candidate as arity-matching.
//          Prefers a possibly-wrong dispatch over a hard "method not
//          found".
//        - PARAM_COUNT_UPPER_BOUND (site 6): fall back to
//          `params.size()-1` as an UPPER bound only (no lower
//          bound — trailing defaults may fill the gap).
//        - EXACT_ARITY (sites 2, 3, 5): `ctor_trailing_defaults`
//          returns 0 without an AST, so synthesized / `= default`
//          ctors must match arity exactly.
//
// [P2] SoftArityFilter (site 1 only) — the arity filter is applied
//      only if it leaves >= 1 candidate; an emptied set reverts to
//      the unfiltered one. Sites 3 and 6 filter hard per candidate.
//
// [P3] ConstReceiverFallback (site 1 only) — candidates are ranked
//      by const-qualifier match against the receiver; a non-const
//      receiver falls back to a const overload. >1 candidate in the
//      winning tier => ambiguous (out-param), not a silent pick.
//
// [P4] RefQualifierFilter (site 1 only, CB-162) — `&`/`&&`-qualified
//      members are filtered by receiver value category, but only
//      when at least one candidate is ref-qualified, and softly
//      (an emptied set reverts).
//
// [P5] OwnShadowsInherited (sites 1, 6) — name gathering is two-tier:
//      methods with owning_class == cls shadow inherited same-name
//      methods entirely. Site 6 followed it only since #541 (before,
//      it restricted to owning_class == cls, so an overload set
//      declared in a base had NO candidates to re-pick from and the
//      [P3] tie stood as an "ambiguous member" error); it takes the
//      inherited tier only when the tie is rankable rather than a
//      [P5b]/[P5c] subobject verdict — see `repick_candidates`. Sites
//      2 and 3 still restrict to owning_class == cls.
//
// [P5a] UsingDeclUnhidesBase (site 1, #545; keyed by #560) — a
//      `using Base::f;` in the body makes THAT base's `f` overloads
//      members of this class's lookup set ([namespace.udecl]/14), so
//      [P5]'s wholesale shadowing becomes per-signature: only a
//      derived declaration with the same signature hides its base
//      counterpart, while a different-arity base overload survives.
//      The merge is keyed on the base the declaration NAMES — the
//      other bases' same-name overloads stay hidden — and the keying
//      is applied only when every qualifier is spelled exactly like
//      one of the candidate owners; a template-id, dependent or
//      aliased qualifier, or a base that merely inherited the name,
//      reverts to merging the whole inherited tier rather than
//      dropping a legitimate overload on a guess. Runs BEFORE the
//      hiding filters and returns directly, so it also bypasses the
//      [P5b]/[P5c] subobject verdicts (still open in #560).
//
// [P5b] DerivedMostOwnerShadows (site 1, #492; refined by #515) —
//      the same hiding rule applied between bases. Among the
//      inherited candidates, one whose owning_class is a proper
//      ancestor of another candidate's owning_class is a hiding
//      SUSPECT — but hiding is path-sensitive
//      ([class.member.lookup]/2: a derived declaration hides the
//      base's only along the inheritance paths that run through
//      it), so the ancestor is dropped only when EVERY subobject
//      of its owner inside the receiver class sits under some
//      suspect's owner. Computed on the subobject lattice
//      (`owner_hidden_on_all_paths`), where a route's identity is
//      its suffix from the last VIRTUAL base edge: virtual bases
//      collapse to one shared subobject (so the non-redeclaring
//      arm of the `basic_iostream` diamond is not a bypass), while
//      non-virtual routes each denote a distinct copy. An owner
//      reachable along a route that bypasses every suspect keeps
//      its declaration in the merged lookup set and the call
//      reports ambiguous — `struct D : L, R` over `L, R : GB`
//      where only `L` redeclares (#515: plain dominance ran
//      `L::f` instead). Candidates sharing an owner (overload
//      sets) and diamond duplicates (one owner reached twice)
//      survive, so real ambiguity still reports. Route
//      enumeration is budgeted; overflow answers "hidden", i.e.
//      falls back to the lenient pre-#515 dominance result rather
//      than inventing an ambiguity.
//
// [P5c] SameOwnerMultipleSubobjects (site 1, #528) — [P5b] compares
//      candidates with DIFFERENT owners only, and method flattening
//      dedups by `Function*` identity, so an owner reached through
//      two distinct non-virtual routes arrives as ONE candidate and
//      dispatched silently. Name lookup is unambiguous there, but a
//      non-static member call needs an implicit object argument and
//      the derived→base conversion forming it is ambiguous over two
//      subobjects (`struct D : L, R` over `L, R : H` — g++ lists
//      `int H::f()` twice). So the PICK is re-checked on the same
//      subobject lattice: >1 UNHIDDEN subobject of its owner sets
//      `out_ambiguous`. Hiders are taken from the pre-arity /
//      pre-ref-qualifier candidate set (a dropped hider would
//      un-hide a subobject and invent an ambiguity). Virtual bases
//      collapse to one subobject, static members are exempt (no
//      object argument), and budget overflow answers "one".
//
// [P6] RequireRuntimeBody (site 5 only) — a POST-pick filter:
//      the picked ctor must not be deleted and must have a body or
//      be a CtorDef whose body lowers later this pipeline
//      (`ctor_has_runtime_body`). Sites 2/3 can and do return
//      body-less or deleted ctors — their callers have their own
//      downstream handling (e.g. build_class_ctor_call_block's
//      is_deleted check), so the filter must NOT be pushed into
//      the shared pickers.
//
// [P7] Two disjoint scoring engines. They share helper predicates
//      but their scales are NOT comparable and must not be merged:
//        - ctor_param_score (site 3): same-class copy/move band
//          110/100/90/80 driven by param `&&`-ness
//          (param_is_rvalue_ref) x arg Reference-wrapping; AST-peek
//          fallback tiers 90/70/50/1 for unlowered param types;
//          same-kind scalar band 60/61/65/66 (CB-115 exact-width,
//          CB-88 `&&` tiebreaks); hard rejects: cross-class struct
//          (CB-49), struct<->scalar, pointer->arithmetic (CB-165),
//          nullptr_t param vs non-nullptr arg (CB-130), self-class
//          param vs non-struct arg (CB-180); template-instance
//          candidates additionally require an exact score-0 match
//          (CB-155 — no direct band produces 0, so this reads as
//          "never crown a template-ctor instance here"); the
//          opt-in #544 user-defined-conversion rank IS 0, and is
//          therefore below every direct accept and kept away from
//          template instances explicitly; +1 for a candidate that
//          reaches no ellipsis ([over.ics.rank]/2 — never an arity
//          bonus, #2593);
//          strict-best else nullptr (tie == ambiguous).
//        - the method re-pick scorer (site 6): value-category
//          +10/+5 with a hard reject of `T&&` param vs lvalue arg;
//          InitList arg vs initializer_list param +100 (CB-111) —
//          UNLESS that param is provably not a candidate, in which
//          case -20 instead (#797: [over.ics.list]/2 needs every
//          element to convert to E, and a numeric literal element
//          against a class E whose whole ctor set refuses one — the
//          `initializer_list<pair<K,V>>` vs `{1, 2}` case — provably
//          cannot; scored DOWN rather than merely un-boosted so the
//          rejected param can't tie the `const E&` overload into a
//          bogus ambiguity);
//          NON-InitList arg vs an initializer_list param that the arg
//          is not already the exact type of -20, the mirror of that
//          arm per [over.ics.list] (#763); multi-element InitList arg
//          (no pre-lowerable type) vs a class/array param +40 and vs
//          a pointer/scalar param -20, per [dcl.init.list] on the
//          param side alone (#763); structural type match +40; array
//          arg decayed per [conv.array] +40/+20 against a pointer or
//          array param, -20 against anything else (#591); same-kind
//          scalar +15; kind-mismatch penalties -20; strict-best else
//          the call stays ambiguous. This scale spans NEGATIVE
//          totals — see [P11].
//
// [P8] ONE lvalue-argument classifier now: both the ctor-arg site
//      (#526) and site 6's method re-pick scorer call
//      `value_category::is_lvalue_expr_shape`, shared with
//      deduce.cpp / overload_conversions.cpp / intrinsics.cpp, so they answer
//      lvalue alike for `get()` returning `T&`, for `f((x))` and for
//      `static_cast<T&>(x)`. The one surviving private copy is
//      resolve_auto.cpp's deliberately narrower `decltype(auto)` one
//      — see value_category.h for why that boundary stands (#527).
//
// [P9] Two "required arity" derivations that DIFFER: sites 1/6/7
//      count every non-defaulted ParamDecl (position-independent);
//      the ctor sites count the TRAILING run of defaulted params
//      (`ctor_trailing_defaults` — a defaulted param followed by a
//      non-defaulted one resets the run). Identical for legal C++
//      signatures, different on ill-formed (a=1, b) shapes the
//      parser tolerates. Both derivations are kept; `arity_window`
//      implements the former, `ctor_trailing_defaults` the latter.
//
// [P10] FlagBlindRRefPeek — RESOLVED, no longer a divergence. The
//      re-pick scorer (site 6) used to read ONLY the ParamDecl AST
//      for its `T&&`-param test, so a synthesized special member —
//      which has no ParamDecl AST and carried its form in the
//      `is_rvalue_ref_param` flag — scored as non-rref there while
//      every other site called it rref. That split existed because
//      the question had two incompatible spellings. It now has one:
//      the parameter's TYPE (`Type::ref_is_rvalue`), and every site
//      including this one asks `param_is_rvalue_ref`.
//
//      The flip the old note feared IS observable — and it is the
//      FIX, not a regression. A class that INHERITS a base whose
//      copy/move assignment is synthesized carries `operator=` in
//      two subobjects; flag-blind, the `T&&` candidate was never
//      rejected for an lvalue argument, both subobject operators
//      stayed viable, and the call died with "ambiguous member
//      'operator=' … non-virtual inheritance yields multiple
//      subobjects" (exit 1) instead of running. Pinned by
//      tests/unit/tree_interp/rvalue_reference_form_is_carried.in
//      checks 12-15, which exit 1 on the pre-change binary. This is
//      also where the ladder's `member-call on non-class type`
//      259 -> 248 drop comes from.
//
// [P11] NoAbsoluteScoreFloor (site 6 only) — the re-pick's running
//      best is seeded by a separate "have we scored anyone yet" flag,
//      NEVER by a numeric sentinel the first candidate must beat. Its
//      scale hands out real negative totals (the -20 "no conversion
//      exists" penalties outweigh the +5/+10 value-category band on
//      their own), so any seed doubles as an absolute floor and
//      silently discards whole overload sets whose BEST member still
//      scores below it — the call then reports a bogus ambiguity.
//      That is exactly what killed
//      `vector<unique_ptr<T>>::push_back(nullptr)`: `(T&&)` at -10
//      correctly outranked `(const T&)` at -15 and the old
//      `best_score = -1` seed threw the winner away (#763). Site 3's
//      ctor picker may keep its -1 seed: `ctor_param_score` returns
//      only >= 0 or the -1 reject, so no accepted candidate there can
//      total below zero.
//
// Site 4 note: the member-template ctor picker's candidate GATES
// (arity + pack windows) delegate here; its deduction / partial-
// ordering / instantiation plumbing stays in Lowerer — that part is
// template instantiation, not candidate selection, and leans on
// semantics helpers (deduce_template_args, is_more_specialized).

#include "ir/ir.h"
#include "parser/ast.h"
#include "target/target.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ir {
namespace detail {
namespace callable_select {

// Shared recognition for initializer-list construction and overloads.
bool is_initializer_list_type(const Type* t);

// Arg-count window read off a callable's source-AST ParamList.
// Handles FuncDef/FuncDecl (ParamList at children[2]) and
// CtorDef/CtorDecl (ParamList at children[1]); nullopt when the
// AST shape is unreadable (policy [P1] is the caller's choice).
// `required` counts non-defaulted ParamDecls ([P9], first
// derivation); `total` counts all; `has_pack` reports any
// `is_pack` ParamDecl.
struct ArityWindow {
    std::size_t required = 0;
    std::size_t total = 0;
    bool has_pack = false;
};
std::optional<ArityWindow> arity_window(const Node* fn_ast);

// Trailing-run count of defaulted user-params on a ctor ([P9],
// second derivation). 0 when the AST is unreadable — synthesized /
// `= default` ctors require exact arity ([P1] EXACT_ARITY).
std::size_t ctor_trailing_defaults(const Function& ctor);
bool ctor_has_c_ellipsis(const Function& ctor);
// Does an ellipsis of `ctor` take one of `count` arguments? Null → false.
bool ctor_ellipsis_takes_one_of(const Function* ctor, std::size_t count);
bool ctor_accepts_arity(const Function& ctor, std::size_t count);
// [class.copy.ctor]/1-2 (#3319) — is `ctor` a copy or move constructor of
// `cls`: its own, no template's instance, the first parameter a reference to
// `cls` and every other one with a default argument (`K(const K&, int = 2)`)?
enum class CopyMoveCtor {
    No,
    Copy,
    Move,
    Unlowered,   // only as far as arity goes: the first parameter's type, or
                 // what it refers to, has no IR type (CB-180)
};
CopyMoveCtor copy_move_ctor(const Function& ctor, const Class* cls);
inline bool is_copy_or_move_ctor(const Function& ctor, const Class* cls) {
    const CopyMoveCtor k = copy_move_ctor(ctor, cls);
    return k == CopyMoveCtor::Copy || k == CopyMoveCtor::Move;
}

// Does this Function stand for a DEFINITION (a body exists in the
// source) rather than a bare forward declaration?
//
// `fn.body` cannot answer this before `lower_bodies` has walked the
// function: bodies are attached one at a time, so a definition later
// in the module still reads `body == nullptr` while an earlier
// function is being bound (#763). The AST kind is settled at collect
// time, so it is the reliable signal at every point in the pipeline;
// `fn.body` is still honoured for synthesised functions that have no
// `ast_back` at all.
bool is_definition(const Function& fn);

// Do these two Functions stand for the SAME function — i.e. are they
// a declaration/definition pair (or two re-declarations) rather than
// two overloads? Name + owning_class + home namespace scope (#1411,
// when both sides know it) + ctor/dtor role + arity +
// param-type identity (arena-interned TypePtrs compare by identity).
// Used to reunite the IR Functions that one source function is split
// across when it is declared once and defined again (#763, CB-167).
bool same_signature(const Function& a, const Function& b);

// The cv-qualifiers the written type `t` carries at every level, outermost
// first (`conversion_declared_cv` says what an entry is).
std::vector<unsigned> declared_cv_levels(const Node* t);

// The default-argument expression for parameter `index` of `fn`, or
// null when that parameter has none.
//
// C++ lets the defaults for one function accumulate across its
// declarations ([dcl.fct.default]/4) — the usual spelling puts them
// on the forward declaration and leaves the out-of-line definition
// bare. cpplet collects each declaration into its own IR Function,
// so the default lives on whichever one happened to spell it; a call
// bound to the other saw a bare parameter and silently dropped the
// argument (#763). This looks past the bound Function to every
// same-signature sibling in `module`, so the default is found no
// matter which declaration the call ended up pinned to.
//
// #1734 — but only the declarations in ONE scope: [dcl.fct.default]/4
// gives declarations in different scopes completely distinct sets of
// default arguments, even when they declare the same function (the
// `extern "C"` function of [dcl.link]/6 declared in two namespaces,
// which `same_signature` reads as one entity). `scope` is the
// namespace of the declaration the call NAMED — the call may have
// been redirected to a definition living elsewhere — and null means
// `fn`'s own home namespace.
const Node* default_arg_for_param(const Module& module, const Function& fn,
                                  std::size_t index,
                                  const ::Scope* scope = nullptr);

// Shared `T&&`-param probe. Reads the parameter's IR TYPE
// (`Type::ref_is_rvalue`) — the single source of truth for the
// `T&` / `T&&` distinction. Falls back to the ParamDecl-AST
// ReferenceType(`&&`) peek ONLY when the parameter's type failed to
// lower (the self-referential `const vector&`-inside-`vector` case).
// Superseded the `is_rvalue_ref_param` flag (#466) and the four
// inline AST peeks that predated it.
bool param_is_rvalue_ref(const Variable& pv);

// Site 2 — arity-only ctor pick over own ctors; exact arity, no
// default-arg window; two same-arity matches => nullptr.
Function* pick_constructor_by_arity(Class* cls, std::size_t arg_count);

// #776 — does the class DEFINITION declare a constructor template?
// Purely an AST scan: such a ctor owns no `Function` on the class
// until it is instantiated, so every `cls->methods` picker is blind to
// it. Cheap gate in front of `try_instantiate_ctor_template`.
bool class_declares_ctor_template(const Class* cls);

// #2800 — the ONE answer to "is this class-body member a constructor
// TEMPLATE?": a `TemplateDecl` wrapping a constructor, or a constructor
// with a placeholder parameter (`M(auto&& u)`), which [dcl.fct]/22 makes
// an abbreviated function template although no `TemplateDecl` wraps it.
// Either may sit under a `DeclModifierList` (`explicit`, `constexpr`).
// On true, `*ctor` (if non-null) is the constructor node and `*tparams`
// (if non-null) the written `TemplateParamList`, or null for a purely
// abbreviated one.
bool member_is_ctor_template(const Node& member, const Node** ctor = nullptr,
                             const Node** tparams = nullptr);

// refbind S5 review R1 — true when EVERY constructor template `cls`
// declares is free of a SFINAE-able guard, so a deduction that succeeds
// is a viable candidate: every template parameter is an undefaulted
// type parameter (a pack included) — no non-type parameter (the
// `enable_if_t<…, int> = 0` guard; a type-constraint also parses as
// one), no default (`class = decltype(…)`) — no requires-clause or
// other unread trailing part, and no defaulted function parameter whose
// type names a template parameter (`enable_if_t<…>* = nullptr`; an
// `int = 0` is no guard). `try_instantiate_ctor_template` evaluates none
// of those guards, so a caller that would prefer its result over a
// viable concrete constructor must ask this first. One-sided: an unread
// shape answers false. A type-constraint scope_builder already rewrote
// into a plain `typename U` is visible only on the Declaration
// (`associated_constraints`); the caller asks that half.
bool ctor_templates_provably_unguarded(const Class* cls);
// The same of one constructor template (true for any other member).
// `but_clause`: its requires-clause is evaluated by the caller.
bool ctor_template_provably_unguarded(const Node& member, bool but_clause = false);

// The class body's constructor TEMPLATES split by `explicit` (a false
// `explicit(cond)` counts as plain). A late instance's own declaration
// node carries no `DeclModifierList` — the wrapper is the PARENT of the
// template's declaration — so its `Function::is_explicit` cannot say;
// the class body, where the specifier is written, can.
// The constructor template `member` (a TemplateDecl) is `explicit`, its
// condition not proven false. `conditional`: whether it has a condition,
// whose value may hang on the arguments of the template.
bool ctor_template_is_explicit(const Node& member, const target::TargetInfo& ti, bool* conditional = nullptr);
void count_ctor_templates_by_explicitness(const Class* cls,
                                          std::size_t& explicit_n,
                                          std::size_t& plain_n, const target::TargetInfo& ti);

// Site 3 — per-arg compatibility score against a ctor's user param
// at `param_idx` (skipping the synth `this`). Higher = better;
// -1 rejects. Scales documented at [P7].
// `allow_udc` (#544) opens ONE level of user-defined conversion at a
// class-typed parameter reached by a non-class argument: viable at
// score 0, i.e. strictly below every direct match (the lowest direct
// accept is the AST-peek "conservative" 1). Off by default — a caller
// may only pass true when it also runs `maybe_convert_arg_via_ctor` on
// the argument, or the callee would read the unconverted value.
// `arg_is_null_constant` says the argument EXPRESSION is the `nullptr`
// literal, which no `TypePtr` can say on its own: the literal lowers to
// `NullPtrConst` typed `Pointer(Void)` (lower_expr.cpp), the same type a
// real `void*` value carries. Only the callers holding the IR node know
// the difference, and the `nullptr_t`-parameter arm needs it — `nullptr`
// binds to a `nullptr_t` parameter by the identity conversion, a `void*`
// value does not bind to it at all. #1157.
// `arg_is_const` (#2160 r3) says the argument EXPRESSION is a const
// glvalue (`ast_receiver_is_const`): the UDC tier asks
// `pick_scalar_conversion` with it, the SAME constness the emitter
// (`apply_user_conversion`) asks with — unknown reads non-const.
// `arg_category`: `ScalarConversionQuery::src_category` of a class argument.
int ctor_param_score(const ::target::TargetInfo& ti, const Function& ctor, std::size_t param_idx,
                     const TypePtr& arg_type, bool allow_udc = false,
                     bool arg_is_null_constant = false,
                     bool arg_is_const = false, int arg_category = 0);

// refbind S5 (#2275) / S6 — the [dcl.init.ref]/5 veto on a candidate.
// The IR pickers compare LOWERED types, which carry no cv and (for a
// scalar) no value category, so they cannot tell `O(int&&)` from
// `O(const int&)` for an `int` lvalue; the caller that holds the
// argument EXPRESSIONS answers the binding question through the ONE
// semantic predicate (`refbind::ref_binding`, behind
// `reference_param_binding`, overload.h) and the picker skips a
// candidate it refuses — the same as a -1 score. A null veto (every
// caller without the argument ASTs) keeps the historical scores.
//
// S5 asked it of constructors only (`refuses`). S6 widened it to the
// method / free / operator re-picks (`repick_method_by_score`, the
// `operator=` tie-breaks of bind_callsites.cpp), which also need the
// third answer: `Binds` means the predicate DECIDED that the parameter
// binds the argument, so the picker's own category rule has nothing
// left to say; `Unknown` (a synthesized special member with no
// ParamDecl, an argument the semantic side cannot type, a soft or
// type-mismatch verdict) leaves the picker where it was.
enum class BindingAnswer { Unknown, Binds, Refuses };
struct BindingVeto {
    virtual ~BindingVeto() = default;
    // The answer for argument `arg_idx` against `fn.params[param_idx]`
    // (`param_idx` counts the implicit object parameter, when `fn` has
    // one, at 0).
    virtual BindingAnswer answer(const Function& fn, std::size_t arg_idx,
                                 std::size_t param_idx) const = 0;
    // True when user parameter `arg_idx` of constructor `ctor` is a
    // reference that provably cannot bind argument `arg_idx`.
    bool refuses(const Function& ctor, std::size_t arg_idx) const {
        return answer(ctor, arg_idx, arg_idx + 1) == BindingAnswer::Refuses;
    }
    // #2593 — the semantic rank of argument `arg_idx` at the BY-VALUE
    // non-class parameter `fn.params[param_idx]`: overload_initialization.cpp's
    // `argument_standard_rank`, the rank a function call gives it (lower
    // is better, -1 = not convertible), or `kRankUnknown`. The scorer's
    // bands flatten what it orders — the pointee cv (/3.2.5), `B*` vs
    // `void*` (/4.4.2), `nullptr_t` vs `T*` — so the constructor
    // picker's tie-break asks it instead of growing a ranking of its own.
    // A reference is ranked as its referent, whether it binds or not.
    static constexpr int kRankUnknown = -2;
    virtual int standard_rank(const Function&, std::size_t,
                              std::size_t) const {
        return kRankUnknown;
    }
    // Do the cv-qualifiers of the two pointer types alone rule the conversion
    // of argument `arg_idx` out (`const int*` at an `int*`)?
    virtual bool cv_rules_out(const Function&, std::size_t, std::size_t) const {
        return false;
    }
    // The rank category ([over.ics.scs], lower is better) of argument
    // `arg_idx` at the non-class parameter `fn.params[param_idx]`, by value
    // or a reference it provably binds: 0 exact match, 1 promotion,
    // 2 conversion, 3 a pointer to `bool` (/4.1); -1 = unknown.
    virtual int standard_tier(const Function&, std::size_t,
                              std::size_t) const {
        return -1;
    }
    // Is argument `arg_idx`, an integer, known not to be the literal `0`? Then
    // no pointer takes it ([conv.ptr]/1).
    virtual bool never_null(std::size_t) const { return false; }
    // Is the argument a zero literal, a null pointer constant ([conv.ptr]/1)?
    virtual bool zero_literal(std::size_t) const { return false; }
    // Is user parameter `arg_idx` of constructor `ctor` a class, or a
    // reference to one, that a converting constructor of its own, a template
    // included, makes from argument `arg_idx` ([over.ics.user])? The scorer
    // sees the constructors that have a `Function` only, and not whether a
    // reference of theirs binds. `Refuses`: none is known to.
    virtual BindingAnswer class_converts_from(const Function&, std::size_t) const {
        return BindingAnswer::Unknown;
    }
    // Is the argument an object of a class with no conversion function, own or inherited?
    virtual bool class_without_conversions(std::size_t) const { return false; }
    // The one of the constructors `tied` of `cls` that overload resolution
    // on the declarations selects, or null. The IR types have no cv, so two
    // user-defined conversions through one function that only the referent's
    // cv orders ([over.ics.rank]/3.3, /3.2.6) tie in the scorer.
    virtual Function* best_of_tied(const Class&,
                                   const std::vector<Function*>&) const {
        return nullptr;
    }
    // Does overload resolution on the declarations select the constructor `ctor`? False where that is
    // not known. The scorer does not see a constructor template.
    virtual bool selects(const Function& ctor, bool allow_explicit) const {
        (void)ctor; (void)allow_explicit;
        return false;
    }
};

// #2497 — [dcl.init.ref]/5 for an argument known to be a CONST glvalue
// of the parameter's class (the source member of an implicit copy /
// move constructor when that member is declared `const`,
// [class.copy.ctor]/14: `static_cast<const C&&>(x.m)`). A reference
// parameter binds it only when its referent is `const` — `C(C&&)` and
// `C(C&)` refuse, `C(const C&)` / `C(const C&&)` bind. The implicitly
// declared copy constructor's parameter is `const C&` and the move
// constructor's `C&&` ([class.copy.ctor]/7-8). A `volatile` referent,
// or a declaration this cannot read, answers Unknown.
struct ConstSourceVeto final : BindingVeto {
    BindingAnswer answer(const Function& fn, std::size_t arg_idx,
                         std::size_t param_idx) const override;
};

// #2160 r2 — the ONE answer to "which conversion function converts an
// object of class `cls` to the scalar type `dst`" ([over.match.conv]/1
// + [over.match.best]/2.2), asked by the constructor scorer's UDC tier
// (viability) AND by `Lowerer::apply_user_conversion` (the emitter), so
// the two cannot disagree (#1052). Candidates: the conversion functions
// of `cls` and its bases that a nearer class does not hide (same
// destination), non-explicit unless `allow_explicit` and the function
// yields `dst` exactly, viable on a `src_const` object. Best =
// [over.match.best]/2 compares the implicit-object conversion FIRST
// (r3): on a non-const object a non-const member binds `S&` better
// than a const one binds `const S&` ([over.ics.rank]/3.2.6), so a
// viable non-const function beats every const one whatever its
// return type; among the survivors the best SECOND standard
// conversion wins (`rank`: exact > promotion > conversion >
// pointer-to-bool; a pointer to `void*` or to a base is a
// conversion, to any other pointer type none); then a non-template
// beats a template; still several → `ambiguous`, no `fn`. The
// four-argument form asks with an lvalue source and no template
// specialisations (see `ScalarConversionQuery` for the full one, which
// `Lowerer::apply_user_conversion` asks); conversion-function
// TEMPLATES own no `Function` until instantiated — see
// `class_declares_conversion_template`.
constexpr int kScalarConvPointerToBool = 1;
constexpr int kScalarConvConversion = 2;
constexpr int kScalarConvPromotion = 3;
constexpr int kScalarConvExact = 4;
struct ScalarConversionPick {
    Function* fn = nullptr;
    int rank = 0;
    bool ambiguous = false;
    // H5 r1 — `ambiguous` and every tied candidate yields ONE IR type
    // (`operator long` + `operator long long` at a destination whose
    // declared spelling the asker could not supply): the tie may be an
    // artifact of the identity the IR type cannot carry, so it is not a
    // PROVEN ambiguity. `first` is the tied candidate declared first —
    // the pre-H5 answer, kept on the accepting side.
    bool unproven = false;
    Function* first = nullptr;
    // H5 r3 — `ambiguous` because a `&`- and a `&&`-qualified function
    // tie and the source's value category could not be proven: never
    // resolved by declaration order.
    bool category_undecided = false;
    std::vector<Function*> tied;     // of an `unproven` answer
};
// H5 r1 — the full question. `src_category` is the SOURCE expression's
// value category (1 lvalue, 2 rvalue, 0 unknown — read as an lvalue,
// the historical preference): a `&`-qualified non-const conversion
// function is no candidate for an rvalue, a `&&`-qualified one none for
// an lvalue ([over.match.funcs]/4-5), and between two ref-qualified
// functions the one whose qualifier matches the category binds better
// ([over.ics.rank]/3.2.3). `template_specs` are the specialisations of
// conversion-function TEMPLATES deduced for `dst` ([temp.deduct.conv];
// the filed ones in `methods` are skipped) — a non-template beats one
// on an otherwise indistinguishable pair ([over.match.best]/2.4).
// `not_exact` lists conversion functions whose return type lowers to
// `dst` exactly but whose DECLARED type is another fundamental type or
// an enum (`long` vs `long long`, `E` vs `int`): ranked as a
// conversion, never as exact.
struct ScalarConversionQuery {
    // #2300 T3 — the module's target: the promotion rank is the ONE
    // [conv.prom] rule over kinds, which asks it for widths.
    const ::target::TargetInfo& ti;
    explicit ScalarConversionQuery(const ::target::TargetInfo& t) : ti(t) {}
    const Class* cls = nullptr;
    TypePtr dst;
    bool allow_explicit = false;
    bool src_const = false;
    bool src_volatile = false;
    int src_category = 0;
    std::vector<Function*> template_specs;
    std::vector<const Function*> not_exact;
    // #2534 — the members of `not_exact` that are an UNSCOPED
    // enumeration whose promoted type is `dst` itself ([conv.prom]/3-4:
    // `operator E()` of an `enum E : bool` at `bool`): ranked as a
    // PROMOTION — below the identity, above a conversion.
    std::vector<const Function*> not_exact_promotion;
    // wave-d10 r2 — a POINTER `dst` whose declared pointee cv the asker
    // read (IR types carry none). `qualification`: functions yielding
    // `dst` exactly by IR type whose declared result reaches the
    // declared destination only by a qualification conversion (`int*`
    // to `const int*`) — Exact Match category, below the identity
    // ([over.ics.rank]/3.2.1), ranked as `kScalarConvPromotion` (nothing
    // promotes to a pointer, so the band is free and sits between the
    // identity and a pointer conversion), and open to an `explicit`
    // function in direct-initialisation ([over.match.conv]/1.1).
    // `not_viable`: functions whose declared result cannot reach it at
    // all (`volatile int*` to `const int*`) — no candidate.
    std::vector<const Function*> qualification;
    std::vector<const Function*> not_viable;
};
// An unscoped enumeration converts to every arithmetic type, a scoped one to none.
bool is_unscoped_enumeration(const TypePtr& t);

int second_standard_conversion_rank(const ::target::TargetInfo& ti,
                                    const TypePtr& from, const TypePtr& to);
ScalarConversionPick pick_scalar_conversion(const ScalarConversionQuery& q);
// #2421 — does an object of class `src` (or of a base) convert to class `dst`
// through a non-explicit conversion function returning `dst` or a
// reference to it ([over.match.copy]/1.2)? The constructor scorer's
// user-defined tier and the argument funnel ask it alike.
bool class_converts_to_class(const Class* src, const Class* dst);
ScalarConversionPick pick_scalar_conversion(const ::target::TargetInfo& ti,
                                            const Class* cls,
                                            const TypePtr& dst,
                                            bool allow_explicit,
                                            bool src_const);
// H5 r1 — the conversion functions of `cls` and its bases that name
// lookup finds ([over.match.conv]/1, [class.member.lookup]): nearest
// class first, a base's function hidden by a nearer one to the same
// destination type (`pick_scalar_conversion`'s hiding rule).
std::vector<Function*> conversion_functions_in_hierarchy(const Class* cls);
// `class_yielding_only` (the copy-initialisation question of
// [over.match.copy]/1.2 — can a template yield a CLASS?): a template
// whose conversion-type-id carries a pointer declarator (`template<class
// X> operator X*()`, `operator X*&()`) yields a pointer for every
// deduction and is not counted. An explicit one counts with `explicit_too`:
// only a direct-initialization asks it ([over.match.copy]/1.2).
bool class_declares_conversion_template(const Class* cls, int depth = 0,
                                        bool class_yielding_only = false,
                                        bool explicit_too = false);
// Is `base` a (direct or indirect) base class of `derived`?
bool class_is_base_of(const Class* base, const Class* derived);
// The constructor `ctor` names in the end: an inherited constructor stands
// for the one its base declares, through any number of using-declarations
// (`Function::inherited_from`); any other is itself.
const Function& declared_constructor(const Function& ctor);

// [over.match.funcs.general]/9: "A constructor inherited from class type
// C that has a first parameter of type 'reference to cv1 P' (including
// such a constructor instantiated from a template) is excluded from the
// set of candidate functions when constructing an object of type cv2 D
// if the argument list has exactly one argument and C is
// reference-related to P and P is reference-related to D." Answers the
// type half for `base` = C, `derived` = D and the inherited
// constructor's `first_param` type: true when it is a reference to a
// class P with C reference-related to P and P to D ([dcl.init.ref]/4:
// the same class or a base of it; cv ignored). The caller owns the
// one-argument half.
bool inherited_ctor_excluded_for_one_argument(const Class* base,
                                              const Class* derived,
                                              TypePtr first_param);
// The same of `ctor`, a constructor `derived` inherits or one of a base's
// that it would: may it be called with one argument, and never is?
bool inherited_ctor_excluded_for_one_argument(const Function& ctor,
                                              const Class* derived);

// #2283 / #1116 — the cv-qualifiers the declared referent of `fn`'s
// reference parameter at `param_idx` (0 = the first user parameter)
// carries, as a two-bit set (1 = const, 2 = volatile), or -1 when the
// parameter is no reference or its declaration is unreadable.
int declared_referent_cv(const Function& fn, std::size_t param_idx);

// How many member using-declarations in `cls`'s body name `name`
// (`using Base::f;`, `using Base::operator();`, `using Base::operator=;`;
// never the inheriting-constructor form `using A::A;`). `out_quals`
// collects each declaration's qualifier spelling, empty when it is not
// a plain name. Contract in callable_select.cpp.
std::size_t count_member_using_decls(
    const Class* cls, std::string_view name,
    std::vector<std::string_view>* out_quals = nullptr);

// #2631 — [over.ics.list]/7 (and /9 for a reference parameter): a
// ONE-element braced-init-list `{x}` at a parameter of AGGREGATE class
// type `P` is a user-defined conversion sequence, AGGREGATE
// initialisation of `P` from the list, when `x` provably initialises
// P's first element (review r1: scored by `ctor_param_score`; an unknown
// type is not viable, a narrowing one is) — unless `x` is a `P` or
// of a class derived from `P` ([over.ics.list]/2: then it is `x`'s own
// conversion). `elem_type` is the lowered element's type (null =
// unknown); `pv` the parameter. A non-const lvalue reference cannot
// bind the temporary, so it answers false; so does a class that is not
// a STAMPED aggregate (its `{x}` goes through its constructors, which
// the element's own type already scores). The ctor picker scores it,
// and `build_deferred_brace_args` builds the argument from the list
// against the parameter instead of passing the element.
//
// Review r2 — the scalar leg is an ALLOWLIST, and the IR type of `x`
// cannot carry it alone: an enumeration lowers to `Int` and a pointer
// drops its pointee's cv. `elem_kind` is what the SPELLING of `x` proves
// (`Lowerer::brace1_elem_kinds`): a non-enum arithmetic type, or a
// pointer to a non-cv object. Anything it cannot prove is `Unknown`, and
// an `Unknown` scalar clause never makes the aggregate slot viable.
// BracedList (#3034): the one element is itself a braced-init-list
// (`{{1, 2}}`), which has no type. UnscopedEnum (#3034): an enumerator
// of an unscoped enumeration (the IR types it as a plain Int). NoElement:
// the argument is `{}`.
enum class Brace1Elem : signed char {
    Unknown = 0, Arithmetic = 1, PlainPointer = 2, BracedList = 3,
    UnscopedEnum = 4, NoElement = 5
};
bool brace1_aggregate_initialises_param(const ::target::TargetInfo& ti,
                                        const Variable& pv,
                                        const TypePtr& elem_type,
                                        Brace1Elem elem_kind);

// Site 3 — type-scored ctor pick: arity window via
// ctor_trailing_defaults, per-arg ctor_param_score, CB-155
// template-instance exact-match rule, +1 for a candidate that
// reaches no ellipsis (#2593: arity itself never ranks);
// strict best or nullptr on tie. See `ctor_param_score` for
// `allow_udc`.
//
// #1062 — `allow_explicit == false` restricts the candidate set to the
// one [over.match.copy]/1 gives COPY-initialisation: an `explicit`
// constructor is not a candidate there. Direct-initialisation
// (`B b(2)`, `B{2}`, `static_cast<B>(2)`) keeps the default `true`.
// The flag is a candidate FILTER, not a tiebreak: a class whose only
// viable ctor is explicit yields nullptr, and the caller decides
// whether that silence is a fallback or a diagnosis.
// `arg_is_null` is the per-argument "this is the `nullptr` literal" bit
// `ctor_param_score` needs (#1157). Null, or shorter than `arg_types`,
// means "not a null constant" for the positions it does not cover — a
// caller that has no IR nodes to look at simply omits it.
// `arg_brace_elems` (#1731) is the per-argument element count of a
// braced-init-list argument (0 for any other argument, and for `{}`):
// a list of two or more elements rejects a scalar / pointer parameter
// ([over.ics.list]/10). Omitted, or shorter, means "not a list".
// `ambiguous` (#2593), when given, is set to whether the null answer is
// a TIE of two or more viable candidates no rule orders — the fact a
// route needs to refuse loudly instead of constructing nothing.
// `brace1_elems` (#2631 r2) is, laid out like the brace counts, what the
// spelling of a ONE-element list's clause proves (`brace1_aggregate_
// initialises_param`); omitted or shorter means `Unknown` everywhere.
//
// `list_of_one_list`: the arguments are the one element of `S x{{a, b}}`,
// itself a list. The parameter of the copy or move constructor would need a
// user-defined conversion and is no candidate ([over.best.ics.general]/4).
Function* pick_constructor_by_types(const ::target::TargetInfo& ti, Class* cls,
                                    const std::vector<TypePtr>& arg_types,
                                    bool allow_udc = false,
                                    bool allow_explicit = true,
                                    const std::vector<bool>* arg_is_null
                                        = nullptr,
                                    const std::vector<std::size_t>*
                                        arg_brace_elems = nullptr,
                                    const std::vector<bool>* arg_is_const
                                        = nullptr,
                                    const BindingVeto* veto = nullptr,
                                    bool* ambiguous = nullptr,
                                    const std::vector<Brace1Elem>*
                                        brace1_elems = nullptr,
                                    bool list_of_one_list = false);

// Site 5 — [P6] RequireRuntimeBody predicate: not deleted, and
// (already has a body) or (is a CtorDef whose body lowers later
// this pipeline). Declared-only and deleted ctors stay uncallable.
bool ctor_has_runtime_body(const Function* f);

// #2020 — [conv.bool]: the ONE exception to the converting-ctor
// funnel's "a pointer argument feeds only a ctor taking that EXACT
// pointer type" rule. A `bool` parameter (by value or through one
// reference layer) takes any pointer by the boolean conversion, so
// `B(bool)` converts an `int*` (`B b = ip;`, the elements of
// `std::vector<B>{ip, ip}`). Shared by `convert_arg_via_ctor` and the
// scorer's `has_converting_ctor` mirror so the two cannot drift.
bool ctor_param_takes_pointer_as_bool(TypePtr param_t);

// #1095 / #1106 — "this ctor can never run in THIS translation unit":
// a `CtorDecl` with no body and no pending out-of-line definition that
// is neither `= delete` (its own report) nor `= default` in either
// spelling (memberwise synthesis leaves a trivial one body-less BY
// DESIGN, and the bitwise routes are right for it). The one predicate
// behind every "declared but not defined" Placeholder: the var-decl
// route (`build_class_ctor_call_block`), the global route
// (`build_global_ctor_construct`), both new-expression sites, the
// prvalue / NSDMI builder (`lower_class_construct`) and the ctor
// mem-init prologue. Whole-program lowering never sees a true answer
// (definitions are merged), so the ladder counts none of them.
bool ctor_is_declared_only(const Function* f);

// The ONE spelling of the reason those Placeholders carry.
std::string declared_only_ctor_reason(const Class* cls, const Function* ctor);

// #1113 — a mem-initializer (delegating or base) whose pick is a DELETED
// ctor: the C8 argument-route report never sees a mem-init, so those two
// sites carry this reason themselves.
std::string deleted_ctor_reason(const Class* cls, const Function* ctor);
bool ctor_is_deleted(const Function* f);

// #2183: closure conversion availability, shared by ranking and emission.
// An unresolved capture pack retains the preexisting empty-layout route;
// concrete per-instance closures carry their own syntax classification.
bool closure_has_function_pointer_conversion(const Class* cls);
// The call operator that the conversion to a pointer to `fnt` takes, or null.
Function* closure_call_operator_of_type(const Class* cls, const Type* fnt);

// #1337 — "this function is deleted", in EITHER spelling: a user
// `= delete` (on the AST node) or a special member the synthesis
// DEFINED as deleted because a subobject's corresponding member is
// ([class.copy.ctor]/10, [class.copy.assign]/7 — `Function::
// implicitly_deleted`). Every site that used to read
// `f->ast_back->is_deleted` directly must ask this instead, or an
// implicitly deleted member reads as merely "absent" and the caller
// falls back to a bitwise image. `ctor_is_deleted` is the same
// question spelled for constructors and delegates here.
bool is_deleted_function(const Function* f);

// #1053 — "the user wrote `= default` for this special member", in
// EITHER spelling. The in-class form (`A() = default;`) puts the flag
// on `ast_back`, the declaration node the Function was built from; the
// out-of-line form (`A::A() = default;`) is a SEPARATE definition node
// that `collect_out_of_line_*` binds afterwards, so it can only report
// itself through `Function::defaulted_out_of_line` (ctors and
// `operator=`; a defaulted out-of-line DTOR keeps its empty body and
// gets member destruction patched in like every dtor). Every memberwise
// synthesis must ask THIS predicate rather than either half, or the two
// spellings get different bodies — the out-of-line one an EMPTY body
// that runs no member constructor at all.
bool is_explicitly_defaulted(const Function* f);

// [class.default.ctor] — does class `c` provably have NO usable default
// constructor (none declared while another constructor is, a deleted one,
// or an implicit / defaulted one deleted by a subobject, /2)? One-sided:
// a constructor template callable with no argument, or anything not
// provable, answers false. Shared by the executor's #1144 bridge (a
// single `new X` of such a class zero-fills its storage) and the
// lowering's `new T[n]` diagnostic (#2300 T7d-2b review r1 B2).
bool class_lacks_default_ctor(const Class* c, int depth = 0);
// #3199 — PROVABLY not const-default-constructible ([dcl.init.general]/8):
// `const N n;` with no initializer is ill-formed.
bool class_not_const_default_constructible(const Class* c, int depth = 0);

// #2300 T7d-2b review r1 B2 — a replaceable global allocation or
// deallocation function ([new.delete]) the program did not define: a
// bodiless namespace-scope `operator new` / `operator new[]` / `operator
// delete` / `operator delete[]` (std/new declares them). The executor
// serves a call of one with raw storage (`global_allocation_function`),
// so it is not a dropped body (#1938, `unexpectedly_bodyless`).
bool is_executor_served_allocation_fn(const Function& f);

// Site 6 — ambiguity-recovery re-pick over same-name member
// overloads (`hits`), scored against the call's arg ASTs +
// pre-lowered arg types. Arity gate: [required, total] window
// with the [P1] PARAM_COUNT_UPPER_BOUND fallback; scoring per
// [P7] (second engine) with the [P10] flag-blind rref peek and the
// [P11] no-absolute-floor rule. Returns the strict-best candidate —
// which may be a NEGATIVE total — or nullptr when the call stays
// ambiguous (tie or no candidate). `CPPLET_DBG_PICK=1` traces every
// arg shape, per-candidate total and the verdict.
//
// `has_implicit_this` says whether the candidates carry the implicit
// receiver at `params[0]` (a member overload set — the historical and
// default case) or not (a FREE-function overload set, #1420). It is
// the ONLY difference between the two: the scoring arms are identical,
// they just index `params[i + 1]` vs `params[i]`. A mixed set must not
// be passed — split it or leave the call unranked.
Function* repick_method_by_score(const ::target::TargetInfo& ti,
                                 const std::vector<Function*>& hits,
                                 const Node& args_ast,
                                 const std::vector<TypePtr>& arg_types,
                                 bool has_implicit_this = true,
                                 const std::vector<std::vector<TypePtr>>*
                                     list_elem_types = nullptr,
                                 const BindingVeto* veto = nullptr);

// Site 6 — candidate gather for the re-pick above (#541). Follows
// [P5] OwnShadowsInherited: own methods when the receiver class
// declares any, else the inherited same-name set — but the inherited
// tier is offered ONLY when the tie is a rankable overload set (>= 2
// candidates, one shared owner, that owner reached by exactly one
// unhidden subobject). The [P5b] / [P5c] verdicts are ambiguities
// scoring cannot legitimately break, so those return an empty set and
// the call keeps reporting ambiguous.
std::vector<Function*> repick_candidates(Class* cls,
                                         std::string_view name);

// Site 1 — name + receiver method lookup. Two-tier gather per
// [P5] OwnShadowsInherited, then [P5b] DerivedMostOwnerShadows on
// the inherited tier; arity gate via `arity_window` with
// the [P1] KEEP fallback, applied softly per [P2] (and disabled
// entirely by `call_arg_count < 0`); ref-qualifier viability per
// [P4] (CB-162, soft); const-receiver ranking per [P3], where a
// >1-candidate winning tier sets `out_ambiguous` instead of
// picking silently. `Lowerer::find_method` delegates here.
Function* find_method(Class* cls, std::string_view name,
                      bool& out_ambiguous,
                      bool receiver_is_const,
                      int call_arg_count,
                      bool receiver_is_rvalue);

// A type-id node with its alias names resolved; null for a name that
// resolves to nothing.
const Node* peel_type_alias_node(const Node* t);
// Is `std::nullptr_t` what a declared type names (cv and references left
// out)? Its IR type is that of `void*`.
bool names_nullptr_t(const Node* t);
// Is an object of type `t`, declared `decl`, one or an array of them?
bool stores_nullptr_t(TypePtr t, const Node* decl);

}  // namespace callable_select
}  // namespace detail
}  // namespace ir
