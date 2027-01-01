#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "semantics/constraint.h"
#include "semantics/ref_binding.h"
#include "semantics/substitute.h"
#include "semantics/fold_constants.h"

class SymbolTable;
class InstanceRegistry;
class Diagnostics;
struct Node;
struct Scope;
struct Declaration;

// #682 — point-of-declaration filtering of an UNQUALIFIED call's
// function set (overload_candidates.cpp, where the full contract is written):
// a namespace-scope candidate declared after `call_site` is dropped
// when an earlier one is visible (a late DEFINITION of an earlier-
// declared function is kept). The picker and validate_ambiguous_calls
// both filter through it, so the validator never ranks a candidate the
// picker cannot see (#2573 review).
// What it does when NOTHING in the set was declared before the use point.
enum class NoneVisible {
    KeepAll,   // #682 for a call: cpplet accepts a later-only callee
    DropLate,  // c2-r2 for an operator expression: see resolve_operator
};

void drop_declarations_after(std::vector<const Declaration*>& functions,
                              const Node& call_site,
                              NoneVisible none_visible = NoneVisible::KeepAll,
                              const std::unordered_set<const Node*>*
                                  exempt = nullptr);

// Overload resolution — the "pin a declaration, instantiate what the
// pin needs" half of `run_pipeline`'s resolve cascade. Subsystem map:
// docs/maps/resolve.md (read it before opening overload.cpp or one of
// the overload_*.cpp files; it says what is in which).
//
// The pass post-order-walks the AST and dispatches by node shape;
// each shape assembles its OWN candidate list (there is no shared
// "overload set" type):
//   - `CallExpr` with a `MemberAccess` callee → `resolve_member_call`
//   - any other `CallExpr`                    → `resolve_callee`
//   - operator expressions                    → `resolve_operator`
//     (member `operator@` first, then the `==` / `<=>` rewrites)
//   - literal suffixes                        → `resolve_udl`
//   - constructor calls additionally route through
//     `maybe_instantiate_template_ctor`, which instantiates a ctor
//     template WITHOUT going through `pick_best` and never writes a
//     `resolved_decl`.
//
// Candidates are ranked by the full standard-conversion-sequence
// ranker (`conversion_rank`), not by arity: a template candidate goes
// through `rank_template_candidate` → `deduce_template_args`
// (deduce.h) → `evaluate_constraint` (constraint.h), and on a win the
// picker instantiates the body on demand (instantiate.h) before the
// pin is written to `callee.resolved_decl`. `pick_best` owns the
// tie-breaks only — non-template beats template, more-specialised
// beats less (`is_more_specialized`), more-constrained beats less
// (`is_more_constrained`) — so a wrong pick is usually a wrong RANK
// upstream, not a wrong tie-break. Namespace-scope candidates
// declared after the call site are filtered out first, by
// `NodePayload::tu_order` (two-phase lookup, #682); the ADL merge
// stays unfiltered because ADL is the point-of-instantiation half.
// A tie with no winner leaves `resolved_decl` null and the dump
// renders the callee with an `overloads(N)` chip.
//
// Return value = "something happened this round", and BOTH halves are
// load-bearing (#330): true when at least one node had its
// `resolved_decl` newly set OR at least one new instance was appended
// to the registry. Several paths create an instance while pinning
// nothing, so dropping the instance half makes an instantiation-only
// round read as "no progress"; `run_pipeline`'s fixed point then
// stops one hop early and the lowerer silently falls back to the
// first same-arity overload. `run_pipeline` chains
// (resolve_overloads, resolve_auto_types) pairs and short-circuits
// once a round returns false; `CPPLET_DBG_CHAIN=1` prints the
// per-call `resolve_overloads pins=N inst_created=M` progress line.
//
// `ResolveScope::Unsettled` passes over the functions where the last walk left nothing open
// and which have not changed since. An answer found with less than all instances may still
// be another one now, so only a walk over `Everything` ends a fixpoint.
enum class ResolveScope { Everything, Unsettled };
bool resolve_overloads(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& root, ResolveScope what = ResolveScope::Everything);

// #1394 — the viability VERDICT. `pick_best` drops every candidate the
// ranker refuses and returns no winner when none survives; the pin site
// in `resolve_callee` used to do nothing in that case, so a call NO
// candidate can accept kept the pin ORDINARY LOOKUP gave it
// (declaration order) and lowered and ran — `int b = 3; g(b);` against
// `int g(A&)`, and every #1394 probe. The refusal cannot be reported
// where it happens, because a candidate that is not viable YET can
// become viable after a later instantiation round; so each
// `resolve_overloads` walk RECORDS its refusals (clearing the previous
// walk's) and `run_pipeline` calls this once the resolve fixpoint has
// converged — the round after which no instance was created, no
// callsite was pinned and no `auto` was deduced. What survives there is
// "never", not "not yet".
//
// The verdict is deliberately one-sided (SILENCE IS NOT VALIDITY): it
// fires only when the callee NAMES its candidate set (NameRef /
// QualifiedName, not a callable object), the call is written at the TU
// ROOT (never inside a template instance's body: cpplet instantiates
// every member of a class template while C++ instantiates one only on
// use, #1398, so a never-called member's ill-formed-for-this-T call is
// not an error), the call is outside every uninstantiated template
// body, at least one candidate matched the
// ARITY (a wrong-arity call keeps its #294-family diagnostic), every
// candidate that reached the ranker was refused (an ambiguity is
// `validate_ambiguous_calls`' verdict), and EVERY argument carries a
// concrete, canonically spellable, non-dependent type — one unreadable
// argument abandons the whole call.
void report_unviable_calls(Diagnostics& diagnostics);

// #855 — the same walk, restricted to instance trees appended to
// `registry` at or after index `first_entry` (plus everything the walk
// itself appends, so nested chains drain transitively). No TU root is
// visited and no pre-existing instance is re-walked.
//
// Why it exists: `resolve_overloads` above is what pins
// `resolved_decl` on the call sites INSIDE a materialised instance
// body, and `run_pipeline` only reaches instances that already existed
// when its resolve fixpoint ran. Instances born LATER — the IR layer's
// `try_instantiate_ctor_template` + `drain_pending_instances` pair —
// never saw it, so every call in their bodies arrived at the lowerer
// unpinned and `resolve_call_target_free`'s bare-name fallback
// re-resolved it by UNQUALIFIED lookup from the enclosing scope. For
// a recursive static walker (`tget<U, Head, Tail...>::at` calling
// `tget<U, Tail...>::at`) that fallback finds the enclosing class's
// own `at` and the walker self-recurses (#855). Calling this right
// after the drain gives those instances the one completion step the
// phase-time path already gave their siblings.
//
// Return value has the same "something happened" meaning as
// `resolve_overloads`.
//
// `objects`: the specializations of variable templates declared after the root
// was walked, each with the scope it stands in; their initialisers are walked too.
struct LateObject {
    Node* declaration = nullptr;
    Scope* scope = nullptr;
};
bool resolve_overloads_in_new_instances(SymbolTable& st,
                                        InstanceRegistry& registry,
                                        Diagnostics& diagnostics,
                                        std::size_t first_entry,
                                        const std::vector<LateObject>& objects = {});

// SFINAE-style constructibility probe: `bool` answer to "is the
// expression `T(declval<Args>()...)` well-formed?". Used by the
// `__is_constructible(T, Args...)` family of intrinsics and their
// `_trivially` / `_nothrow` variants.
//
// Semantics:
//   * Built-in `T`: empty args → `true` (default-init). Single arg →
//     true iff `conversion_rank(arg, T)` is not `kRankIncompat`. Two
//     or more args → `false`.
//   * Class `T`: walks the class's introduced scope for ctors and
//     reports `true` if any one ctor's parameter list ranks
//     compatibly against `arg_types`. Aggregates with no user-written
//     ctor and an empty arg list also report `true` (aggregate-init).
//   * Pointer `T`: empty args → `true` (zero-init); single arg →
//     conversion-rank check.
//
// `require_trivial` constrains the matched ctor to one with no
// user-written body / no member-init list (a stand-in for "trivial"
// since cpplet doesn't yet track triviality precisely).
// `require_nothrow` constrains the matched ctor to one with
// `Node::is_noexcept` set.
// #1385 — "are these two spellings ONE type?", asked of a NAMED type
// shape (NameRef / QualifiedName / TemplateId; wrappers reach it
// peeled) through the canonical registry-key speller, the one engine
// whose contract is "two equivalent spellings produce identical
// output". Strictly narrower than `types_equal` (deduce_types.cpp), which is
// structural and reads neither the pin nor an alias: a bare `K` written
// inside `namespace ir` and the `ir::K` the same entity is spelled as
// elsewhere are ONE type here and two there. Hoisted to this header by
// #1495 for `infer_type`'s conditional arm.
//
// H3 root 1 — widened past the named shapes by STRUCTURE (overload_types.cpp
// `same_type_by_structure`): wrappers compared level by level, aliases
// peeled at every position, named leaves by declaration identity. It
// only ever confirms.
bool same_canonical_type(const Node& a, const Node& b, const target::TargetInfo& ti);

// #2967 — [class.conv.fct]/1: a conversion-function-id names the
// conversion function to the TYPE its conversion-type-id denotes; the
// spelled name (`spell_conversion_target`) is only the key the symbol
// table files it under. `name` is a member-name NameRef; when it carries
// a conversion target (`d.operator SV()`), answers the `by_name` key of
// the conversion function to the same type (`same_canonical_type`) in
// the nearest class of `cls`'s hierarchy — `cls` itself first, then its
// bases nearest-first — so `operator BSV<char>` finds `operator SV`
// (`using SV = BSV<char>`) and `operator N::SV<char>` finds `operator
// N::SV<char, N::tr<char>>` (a defaulted argument written out). A
// conversion function TEMPLATE is matched by its spelling only. Answers
// `name.text` itself when it is no conversion-function-id or no class
// declares a function to that type.
std::string_view conversion_function_member_key(const Scope* cls,
                                                const Node& name,
                                                const target::TargetInfo& ti);

// Structural equality with #1454's declaration-identity veto: unlike
// types_equal, this refuses identical trees pinned to provably different
// types. Unresolved/unspellable shapes retain the structural answer.
// Shared by conversion ranking and repeated partial-spec bindings (#2209).
bool types_equal_with_identity(const Node& a, const Node& b, const target::TargetInfo& ti);


// H3 root 1 — true when `n` names a class / enum, or a class-template-
// id, DIRECTLY: its pin (the head's, for a template-id) is the class's
// own declaration, so no alias, member typedef, alias template or
// `decltype` reduction can rewrite it at the top. The cheap guard the
// two at-any-position reducers (`same_type_by_structure`, specialize.cpp
// `reduce_deep`) ask before handing a node to the environment's
// reductions.
bool type_names_class_directly(const Node& n);

// c6f4b — [over.call.object]/1: the `operator()` a call THROUGH the
// variable `var` (an object of class type: a lambda, a function
// object, a CPO / niebloid such as `ranges::begin`) with arguments
// `args` selects. Same candidate collector and picker as
// `resolve_callee`'s callable-object arm; a template winner answers
// only through the instance already in the registry for its key
// (`find_existing_instance` — nothing is materialised). Null when
// `var` is not an object of class type with `operator()`, when no
// candidate wins, or when the winning specialisation was never filed.
// c6f4b r2 — [basic.def]/1: the declarations of ONE function a lookup
// returned collapse to one candidate — the same rule (and the same
// code, `drop_forward_redeclarations`) every overload-resolution
// lookup applies through `filter_functions`: a forward declaration
// onto its definition, duplicate definitions, and bodyless
// redeclarations whose return types agree (literally, or through one
// alias-template hop, [temp.alias]/2). Default arguments move to the
// survivor ([dcl.fct.default]/4). `functions` must hold Function
// declarations of one name. #1601 r2 — `call_site` non-null first
// applies the #682 point-of-declaration filter for an UNQUALIFIED
// lookup made at that node, exactly as `filter_functions` does.
void collapse_function_redeclarations(
    std::vector<const Declaration*>& functions,
    const Node* call_site = nullptr);

// #1786 — [basic.def]/1 with [temp.over.link]/4: `def` (a function
// template DEFINITION) defines the template the body-less `decl`
// declares. It is the collapse above folding `decl` onto `def` AND the
// two spelling the same return type and equivalent associated
// constraints (head and trailing requires-clauses), which that
// collapse's forward-declaration arm does not check: two SFINAE arms
// `enable_if<C, R>::type f(T)`, or `requires Big<T> int f(T)` beside an
// unconstrained `int f(T)`, share a parameter list and are still
// distinct templates.
bool function_template_definition_of(const Declaration* decl,
                                     const Declaration* def);

// Is `d` a function of the C library (std/ defines them in `std::__c`)? The program's own
// definition in the global namespace replaces it: a lookup that finds both keeps that one.
bool of_the_c_library(const Declaration* d);
void drop_replaced_c_functions(std::vector<const Declaration*>& functions);

// #1734 — [dcl.link]/6: is `d` a non-template namespace-scope function
// with external linkage whose language linkage is C — spelled on `d`
// itself or inherited from a redeclaration in the same scope
// ([dcl.link]/5)? Two such declarations of one name declare ONE
// function whatever namespaces they sit in. The same predicate the
// redeclaration collapse above uses; `function_namespace_owner` is the
// namespace (or global) scope a free function lives in, null otherwise.
const Scope* function_namespace_owner(const Declaration* d);
bool external_c_function(const Declaration* d,
                         const target::TargetInfo* ti = nullptr);

// #1821 — [over.match.best] for member-template CONSTRUCTORS: the
// function-template picker (`pick_best`: per-argument conversion
// ranking, then [temp.func.order] partial ordering through
// `is_more_specialized`, then [temp.constr.order]) run over ctor
// templates of ONE class. Every candidate must be a ctor TEMPLATE
// Declaration (anything else answers null). Returns the winning
// template's Declaration, or null when none is viable or no unique
// best exists — the caller keeps its own fallback for that. Nothing
// is instantiated.
const Declaration* pick_ctor_template(
    const std::vector<const Declaration*>& candidates,
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* scope,
    const InstanceRegistry* registry);
// Is an argument no initializer of the parameter of the constructor template `d` whose type is a member of a type they
// deduce, `S(R& r, typename R::value_type e)`? False: it is one, there is no such parameter, or that is not known.
bool ctor_template_member_type_refuses(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st,
                                       const Scope* scope, const InstanceRegistry* registry);


// The constructor TEMPLATE that is the best function among ALL constructors
// of `cls` for `args` ([over.match.best]), or null: a plain constructor
// wins, there is no unique best, or the ranking could not decide. The
// implicit copy and move constructors take no part, nor do the explicit ones
// without `allow_explicit`. Nothing is instantiated.
const Declaration* best_constructor_if_template(
    const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
    const Scope* scope, const InstanceRegistry* registry, bool allow_explicit = true);
// The same ranking, when a PLAIN constructor is the best function.
const Declaration* best_constructor_if_plain(
    const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
    const Scope* scope, const InstanceRegistry* registry, bool allow_explicit = true);

const Declaration* call_operator_for_object_call(
    const Declaration& var,
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* scope,
    const InstanceRegistry* registry);

// #2661 — the same question for a call whose callee is an object
// EXPRESSION of class type rather than a named variable — a data member
// `s.fobj(args)` / `p->fobj(args)` ([over.call.object]/1: the call is
// `s.fobj.operator()(args)`). Candidates from the expression's type
// (the collector `resolve_object_expression_call` pins such a call
// with), the implied object argument's cv / value category from the
// expression itself, a template winner answered as above. Never
// mutates; null when the expression is not of class type or no single
// operator() wins.
const Declaration* call_operator_for_object_expression(
    const Node& object,
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* scope,
    const InstanceRegistry* registry);

// #1618 — the deferred request door of `call_operator_for_object_call`:
// a template `operator()` winner with a fully concrete key and no filed
// instance is RECORDED on the SymbolTable (once per key, ever — a
// failed materialisation is never re-raised), and
// `drain_object_call_requests` files the recorded requests through the
// ONE request path (`instantiate_on_demand`, as the resolver's
// `materialise_pick_with_outer` does), returning the number of
// registry entries it added. Called by the resolve fixpoint
// (compiler.cpp) at a point no walk iterates the registry; inference
// itself never materialises (#854).
// True while the request is PENDING — recorded now, or recorded
// earlier and not drained yet; false for a key that was drained
// already (materialised or refused) or that has no identity.
// #3163 — ONE explicit template argument against ONE template
// parameter, by KIND ([temp.arg]/1-3, [temp.deduct]/2): a template
// template parameter takes a template's name, a type parameter a type,
// a value parameter a value. The function-template picker
// (`rank_template_candidate`) and the request scanner's choice among a
// name's overloaded arms (instantiate_requests.cpp `scan_for_requests`) both ask
// it, so the scanner files no instance of an arm the picker rejects.
// `injected` says whether a class template's name may be the
// injected-class-name at the use site (a type there, [temp.local]/1):
// `No` outside every class, `Maybe` inside one or where it is unknown.
enum class InjectedName { No, Maybe };
InjectedName injected_name_at(const Scope* scope);
enum class ExplicitArgFit { Fits, Misfits, Unknown };
ExplicitArgFit explicit_template_arg_fit(const Node& tp, const Node& arg,
                                         InjectedName injected,
                                         const target::TargetInfo& ti);

bool defer_object_call_request(SymbolTable& st,
                               const Node& template_decl,
                               const SubstitutionMap& mapping,
                               const SubstitutionPackMap& pack_mapping,
                               const Declaration* outer);
int drain_object_call_requests(SymbolTable& st,
                               InstanceRegistry& registry,
                               Diagnostics& diagnostics);
bool has_object_call_requests(SymbolTable& st);

// #2031 — overload resolution for an UNEVALUATED call (a `decltype`
// operand, an `auto` initialiser typed before the call is pinned): the
// candidate set a real call ranks, the same `pick_best`, nothing
// materialised. `decl` is the winner (a template's PRIMARY, with
// `is_template` set); `return_type` its return type: the declared one,
// or — for a template whose return type names its parameters — that
// type with the ranker's own deduced bindings substituted, owned by
// `owned_return`. Null when no type answers without materialising (an
// `auto` / `decltype` return, a pack, a binding left dependent). An
// empty pick when there is no single best. `require_usable_parameters`
// additionally requires proven parameter initialization/destruction without
// materializing bodies; unknown refuses the newly enabled default argument.
namespace overload_internal { struct PickResult; }
struct UnevaluatedPick {
    const Declaration* decl = nullptr;
    bool is_template = false;
    const Node* return_type = nullptr;
    NodePtr owned_return;
};
// The definition of the constexpr function `call`, a call or an operator expression, selects
// (`SelectedDefinition`, fold_constants.h). None when no constexpr function
// is selected or a template argument is a pack or still dependent.
semantics::SelectedDefinition constexpr_definition_of_call(SymbolTable& st, const Node& call,
                                                           Scope* scope);
// The same for the constructor of `cls` that `args` select.
semantics::SelectedDefinition constexpr_constructor(SymbolTable& st, const Declaration& cls, const std::vector<const Node*>& args,
                                                    Scope* scope);
// Of the functions that `operand` (`f`, `&n::f`) names at `scope`, the one of the type `type`,
// written at `type_scope`, points or refers to ([over.over]/1); a template when only that has it.
const Declaration* function_of_type(SymbolTable& st, const Node& operand, const Node& type,
                                    const Scope* type_scope, const Scope* scope);
UnevaluatedPick pick_unevaluated_call(SymbolTable& st,
                                      const Node& callee,
                                      Scope* scope,
                                      const Node& args,
                                      bool require_usable_parameters = false);
// The non-member operator function `name` that an operator expression with the operands
// `args` calls, asked from a class whose own members of that name hide the others from a
// call by name ([over.match.oper]/3.2: the lookup ignores all member functions).
UnevaluatedPick pick_unevaluated_operator(SymbolTable& st, std::string_view name, Scope* scope, const Node& args);
// The member call `member_access(args)`: `hit` is the class scope's
// same-name set, ranked as `resolve_member_call` ranks it.
// `min_candidates` (w118 r4): below it the pick is empty; 1 ranks even a
// lone member, so a NON-VIABLE one is no pick (the operator arm of
// deduce_operators.cpp, where a lone member answered regardless turned an
// expression-SFINAE default silent).
UnevaluatedPick pick_unevaluated_among(
        const std::vector<Declaration*>& hit, const Node& member_access,
        bool recv_is_const, const Node& args, SymbolTable& st,
        const Scope* scope, std::size_t min_candidates = 2,
        std::optional<bool>* nothrow = nullptr, overload_internal::PickResult* picked = nullptr);

// The function `call` selects, for either form of a call: by name or through a
// class object (`x.f(a)`, `p->f(a)` with a pointer `p`). Empty when unknown. `nothrow`, of
// a member: what its exception specification says for this call, when that is known.
UnevaluatedPick pick_unevaluated_callee(SymbolTable& st, const Node& call, Scope* scope,
                                        std::optional<bool>* nothrow = nullptr, overload_internal::PickResult* picked = nullptr);

// Is the object that `member_access` names its member in PROVABLY const?
// Through `->` of a class too (`p->` with `p` a `shared_ptr<const C>`).
bool member_object_is_const(const Node& member_access, const Scope* scope, SymbolTable& st);

// [dcl.fct.default]/4, /6 — the default arguments an out-of-line definition
// adds (`int S::f(int x = 42) { … }`) belong to the member it defines: they
// are copied to its declaration, which is what overload resolution reads.
void carry_out_of_line_default_args(SymbolTable& st);

// #2235 — a call by name whose explicit template-argument list is
// longer than EVERY candidate's (pack-free) template-parameter list:
// ill-formed by count alone ([temp.deduct]/2), so every SFINAE context
// reads it as a substitution failure through `expression_well_formed`.
// False = well-formed or unknown.
bool call_has_excess_explicit_template_args(SymbolTable& st,
                                            const Node& call,
                                            Scope* scope);

// The associated classes of an argument of type `type`, the class and its bases, are complete
// where a call is resolved: their friends are candidates ([basic.lookup.argdep]/3, [temp.inst]/2).
// Asks for the specialisations with no instance yet; true when one was asked for.
bool request_associated_classes(const Node& type, SymbolTable& st, const Scope* scope, int depth = 0);

// #2150 — the DECIDED "no viable candidate" answer for a call (an empty
// pick conflates it with "unknown"): true only when `call` is a
// qualified, non-dependent call whose whole candidate set is provably
// not viable (arity, or a fundamental / pointer mismatch no conversion
// can bridge). Read as a substitution failure by every SFINAE context
// through `expression_well_formed` (constraint.cpp); false = typed or
// unknown. #2790: an UNQUALIFIED call too, when `definition_scope` (the
// scope the requirement is written in — its ordinary lookup context)
// is given and argument-dependent lookup provably adds nothing more.
// #2894: a MEMBER call `r.m(args)` / `p->m(args)` on a complete
// non-template class whose own declarations of `m` (no deleted one) are
// each provably not viable — the set #2786's
// `expression_provably_selects_deleted` reads.
// #2895: or no BEST viable function — the call (free, static or member)
// is provably AMBIGUOUS by `validate_ambiguous_calls`' own ranking
// (`arithmetic_call_provably_ambiguous`), equally ill-formed.
// `waits` is set where the answer needs the class of an argument that has no
// instance yet; it has been asked for.
bool call_provably_has_no_viable_candidate(SymbolTable& st,
                                           const Node& call,
                                           Scope* scope,
                                           const Scope* definition_scope = nullptr,
                                           bool* waits = nullptr, bool throwing = false);

// The type of the object that `x.~T` or `p->~T` destroys, null when it is not known.
NodePtr destroyed_type(const Node& destructor_name, SymbolTable& st, const Scope* scope);

// Is the callee an expression of an object, `f(1)` of a variable `f` or `X{}(1)`, and not
// the name of a function, a type or a member?
bool callee_is_object(SymbolTable& st, const Node& name, const Scope* scope, const Declaration** named = nullptr);

// Is the unevaluated `expr` provably potentially-throwing ([except.spec]/6): does it hold a
// throw-expression, or a call, an operator or an initialization that selects a function which
// may throw? The parameters are those of `call_provably_has_no_viable_candidate`, which with
// `throwing` answers whether the best viable function is deleted, may throw, or does not exist.
bool expression_proven_throwing(const Node& expr, SymbolTable& st, const Scope* scope,
                                const Scope* definition_scope);

// `decltype(e)(x)`, `decltype(e){x}` and the casts to it, with the type that stands for. Null for any other expression, and
// where the type is not known: `unknown` is set then.
NodePtr with_type_of_decltype(const Node& expr, SymbolTable& st, const Scope* scope, bool& unknown);

// Does the initialization of an object of the class `type` from the expressions of `list`, with
// the destruction of the object, a `temporary`, call no function that may throw? Null for any
// other type and where it is not known; `waits` as below.
std::optional<bool> construction_nothrow(const Node& type, const Node& list, SymbolTable& st,
                                         const Scope* scope, bool* waits, bool temporary = true);

// Do the allocation function that the new-expression `expr` selects ([expr.new]/12, /20) and the
// initialization of the object promise not to throw? Null: not known; `waits` as below.
std::optional<bool> new_nothrow(const Node& expr, SymbolTable& st, const Scope* scope, bool* waits);

// The constructor that `cls` inherits ([namespace.udecl]/16) and calls without arguments, if there is one such, and its
// base; an implicit one has no declaration.
struct InheritedDefaultConstructor {
    const Declaration* base = nullptr;
    const Declaration* constructor = nullptr;
    bool has_parameters = false;   // each with a default argument
    bool waits = false;            // a base that is named has no instance yet: no answer
};
InheritedDefaultConstructor inherited_default_constructor(const Declaration& cls, SymbolTable& st);

// Does `T()` for a class whose default constructor is implicit or defaulted on its first
// declaration call no function that is known to throw? Null for any other type, and, with
// `waits` set, while a part of the class is not known yet.
std::optional<bool> default_construction_nothrow(const Node& type, SymbolTable& st, const Scope* scope,
                                                 bool* waits);

// #2790 — `e(args)` where `e` is an EXPRESSION of object type (a
// variable, a cast, a temporary — not a function name) whose type can
// supply nothing to call ([expr.call]/1, [over.call.object]/1-2): a
// fundamental type, a pointer to an object, a pointer to member, an
// array, an enumeration, or a complete non-template class with no
// `operator()` and no conversion function (no surrogate call function)
// in itself or any base. Ill-formed whatever the arguments; false =
// callable or unknown.
bool object_call_provably_ill_formed(SymbolTable& st, const Node& call,
                                     const Scope* scope);

// #3068 — `static_cast<T>(e)` (a NamedCast) where `T` is a (cv) scalar
// type spelled structurally — a pointer, a pointer to member or a
// fundamental type other than `void` — and `e` is of a complete
// non-template class type with no conversion function in itself or any
// base. For a class operand and a non-reference, non-void, non-class
// target only [expr.static.cast]/4 applies: the direct-initialisation
// `T t(e);`, which for a non-class `T` needs a conversion function
// ([dcl.init.general]/16.7, [over.match.conv]). False = valid or unknown.
bool static_cast_provably_ill_formed(SymbolTable& st, const Node& cast,
                                     const Scope* scope);

// `X(args)` naming a non-aggregate class `X` no constructor of which takes
// the arguments ([expr.type.conv]/2). False = valid or unknown.
bool construction_provably_ill_formed(SymbolTable& st, const Node& call, const Scope* scope);
// The class that the name of the class template `primary` stands for with the initializer `args`, a list of values:
// the one that the best of all its guides gives ([over.match.class.deduct]/1, /3). `Copy`: of `C c = e;`, `C c = {e};`.
enum class ClassInit { Direct, Copy };
struct DeducedClass {
    bool known = false;       // without a `type`: no guide takes the values, or
    bool ambiguous = false;   // two are equally good
    bool waits = false;       // not known before a class that a guide asks about is made, in the next round
    NodePtr type;
};
DeducedClass deduce_class(SymbolTable& st, const Declaration& primary, const Node& args, bool braced, ClassInit init,
                          const Scope* scope);
// Why `type x = e;`, `return e;` or `throw e;` does not copy the object `e`, a glvalue of the class `type` (null: that of
// `e`) or of one derived from it: the constructor that overload resolution finds is deleted, not accessible from `scope`,
// or there is none ([class.copy.ctor]). `moved`: the name `e` is an xvalue there; null: not known. `direct`: an explicit one
// takes part, and nothing is said of a deleted one, whose call the lowering refuses. Null: not proven, or no such `e`.
// `known`: the answers so far, by the classes and the type of the object.
// `base`: it is made as a base, by a protected constructor too.
using CopyErrors = std::unordered_map<std::string, const char*>;
const char* object_copy_error(const Node* type, const Scope* type_scope, const Node& e, std::optional<bool> moved, bool direct,
                              SymbolTable& st, const Scope* scope, CopyErrors& known, bool base = false);
// The constructor of `cls` that `args` choose, if a constructor of the class has an object of a class as a parameter. Null:
// none, or not known.
const Declaration* constructor_with_objects(const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
                                            const Scope* scope);
// Is no constructor of `cls` the best for the arguments `args`, none of them a braced list ([over.match.best]/2)?
// Without `allow_explicit` the one argument is a value of no class, and the class is copy-initialized from it.
// `known`: the answers so far, by the class and the types of the arguments.
bool constructor_call_is_ambiguous(const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st, const Scope* scope,
                                   bool allow_explicit, std::unordered_map<std::string, bool>& known);
// `a = b` for an object `a` of a class: no operator takes the two, a const `a` for example, or the best one is deleted,
// not accessible from `scope`, or ambiguous. False = valid or not proven.
bool object_assignment_refused(const Node& e, SymbolTable& st, const Scope* scope);
// `a = b`: no assignment operator, built-in or declared, takes `b`
// ([expr.assign], [over.assign]); `a += b`, `++a`, `a++`, `&a`: built in,
// and `a` is an rvalue. False = valid or unknown.
bool assignment_provably_ill_formed(SymbolTable& st, const Node& e, const Scope* scope);

// A selected call's braced argument is provably ill-formed (including
// narrowing). Null means valid or not yet decidable; shared with SFINAE.
// An array and not a `const char*`, because it is compared by its address: each file may have its own copy of a literal.
inline constexpr char kNoConstructorForList[] = "no viable constructor for the initializer list";
const char* call_braced_initialization_error(SymbolTable& st,
                                             const Node& call, Scope* scope);

// Is `type` a std::initializer_list, through any alias?
bool is_initializer_list(const Node& type, SymbolTable& st, const Scope* scope);

// `object.name(argument)`, placed at `at`, for an operator function `name`, which the caller keeps; none for a null argument.
NodePtr member_operator_call(const Node& at, NodePtr object, std::string_view name, const Node* argument);
// `object.operator->()`, placed at `at`: what `object->m` calls first where `object` is of a
// class type ([over.ref]/1).
NodePtr class_arrow_call(const Node& at, NodePtr object);

// `X::m(x, args)` for the member call `x.m(args)` where every function that `m` names has an
// explicit object parameter: the object is its argument ([over.match.funcs.general]/3), and the
// function is called as a static one. Null for any other call and while the class of `x` is not
// known.
NodePtr explicit_object_call(const Node& call, SymbolTable& st, const Scope* scope);

// `x.f` that is no callee, where `f` is a static member function: `X::f` ([expr.ref]/6.3.1), a function and not
// what a call of it returns. Notes the names in `root` that may be one; the second function replaces them in `tree`.
void note_functions_of_objects(const Node& root, SymbolTable& st);
void name_functions_of_objects(Node& tree, SymbolTable& st);
// Null when `f` is no static member function, or the class of `x` is not known. `evaluated`: `x` is, too.
NodePtr static_function_of_object(const Node& access, SymbolTable& st, const Scope* scope, bool evaluated);

// The type of the pointer that `object->` goes through, no reference, cv-qualifier or alias
// around it: that of `object`, or what the `operator->` of its class gives, asked again while
// that is a class ([over.ref]/1). Null when it is not read.
NodePtr arrow_pointer_type(const Node& object, SymbolTable& st, const Scope* scope);

// `T&` or `T&&` for an expression of type `T`, by its value category; null for what is more
// than its type (`{}`, `0`, an overloaded name) or not known. `prvalue`: is it one, for an
// expression whose type is given?
NodePtr probed_operand_type(const Node& e, SymbolTable& st, const Scope* scope, bool* prvalue = nullptr);
// Could `X{…}` be made by a constructor that takes the list as a whole?
bool class_may_take_a_list(const Declaration& cls, SymbolTable& st);
// Is no conversion function of the class one to a pointer to an object or to `void`?
bool class_provably_converts_to_no_object_pointer(const Declaration& cls, SymbolTable& st);

// Is there provably no built-in comparison of an object of `cls` with an operand of the type `other`, a scalar one:
// no conversion function to a pointer for a pointer, to a number or to that enumeration for another?
bool class_provably_converts_to_no_operand_with(const Declaration& cls, const Node& other, SymbolTable& st,
                                                const Scope* scope);

// refbind S5 (#2275) — the IR constructor picker's questions, asked of
// the ONE semantic answer instead of a second set of binding rules.
//
// `IrOperandShape` is the shape of the LOWERED operand the caller will
// pass: its class's ClassDecl, or its scalar kind.
struct IrOperandShape {
    enum class Kind { Unknown, Class, Integer, Bool, Floating, Pointer, MemberPointer, Array };
    Kind kind = Kind::Unknown;
    const Node* class_ast = nullptr;   // Kind::Class: the class's ClassDecl
};
// `argument_binding_type`: the argument expression's type as the
// overload ranker reads it (`infer_operand_type`), or null when no
// binding verdict may rest on it — a braced list, a
// closure capture (#2281), anything dependent, or a type that does not
// agree with `operand` (the caller's AST is then not the operand it
// lowered: a cast whose subject was lowered, a statement node).
NodePtr argument_binding_type(const Node& arg, IrOperandShape operand,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry);
// `argument_value_category`: the argument expression's value category as
// the overload ranker reads it (`arg_category`: the lvalue shape rule,
// `member_access_category`'s [expr.ref]/6.2 proof, a proven xvalue /
// prvalue); `inferred` is its type from `argument_binding_type`.
refbind::Category argument_value_category(const Node& arg,
                                          const Node* inferred,
                                          SymbolTable& st,
                                          const Scope* scope);
// The category of a cast whose target does not show it: `decltype(r)&&`, an alias
// of a reference. `Unknown` for any other expression.
refbind::Category cast_value_category(const Node& cast, SymbolTable& st, const Scope* scope);
// [expr.cond]/4: the arm of the conditional `e` that is converted to match the other one,
// where the arms are objects of a class and of a base of it, or of one type with more or
// less cv. `first` and `second` are the types of the arms with the cv of their objects.
struct ConditionalConversion {
    int arm = 0;             // the child of `e`; 0 where none is, or it is not known
    NodePtr type;            // `cv T&`, `cv T&&`, or `cv T` for a prvalue
    bool to_base = false;
    bool ill_formed = false; // a class and its base, and neither arm can be converted
    refbind::Category category() const;
};
ConditionalConversion conditional_conversion(const Node& e, const Node& first, const Node& second,
                                             SymbolTable& st, const Scope* scope, int depth = 0);
// `non_class_prvalue_type`: [expr.type]/2 — the type a PRVALUE whose
// type is `t` has: when `t` is cv-qualified (directly or through
// aliases: `using CI = const int;`) and names a builtin, pointer,
// pointer-to-member or enumeration type, that type without its cv; null
// otherwise (no cv, a class or an array — whose prvalues keep their cv —
// or an end that is not concrete). The ONE answer the reference-binding
// ranker, call deduction and `decltype` / `auto&&` deduction read; the
// caller decides the expression is a prvalue.
NodePtr non_class_prvalue_type(const Node& t, SymbolTable& st,
                               const Scope* scope);
// `reference_param_refuses_argument`: true when the reference parameter
// type `param_ref` (a stamped ReferenceType from the parameter's
// declaration) provably cannot bind an argument of type `arg_type` and
// `category` — `refbind::ref_binding`'s HARD `NotViable` for one of the
// BINDING reasons of [dcl.init.ref]/5 (cv drop, a temporary to a
// non-const `T&`, an lvalue to a related `T&&`, an rvalue to a
// non-const `T&`). Type mismatches, a dependent parameter and every
// `Unknown` answer false: the caller keeps its own score.
bool reference_param_refuses_argument(const Node& param_ref,
                                      const Node& arg_type,
                                      refbind::Category category,
                                      SymbolTable& st, const Scope* scope,
                                      const Scope* param_scope);
// refbind S6 — the same question with its third answer kept:
// `Refuses` is exactly `reference_param_refuses_argument`; `Binds` is
// `ref_binding`'s Direct / ViaTemporary verdict (the reference binds the
// argument, or a temporary copy-initialised from it); `Unknown` is every
// other answer — a type mismatch, a soft or undecidable verdict, a
// dependent or unstamped parameter. The IR method / operator pickers
// (callable_select.h `BindingVeto`) read `Binds` as "the semantic
// predicate decided, keep no rule of your own".
enum class ReferenceParamAnswer { Unknown, Binds, Refuses };
ReferenceParamAnswer reference_param_binding(const Node& param_ref,
                                             const Node& arg_type,
                                             refbind::Category category,
                                             SymbolTable& st,
                                             const Scope* scope,
                                             const Scope* param_scope);
// #2593 — the rank `rank_args_vec` gives ONE argument of type `arg_type`
// and category `category` at the parameter declared `param_type`: the
// by-value top-level cv views (#1818) and `conversion_rank`, the very
// code path a function call ranks through. Lower is better; -1 = not
// convertible. Ranks of two candidates' parameters for the SAME
// argument compare directly ([over.ics.rank]: `int* -> int*` Exact
// beats `int* -> const int*` (/3.2.5), `D* -> B*` beats `D* -> void*`
// (/4.4.2), `nullptr -> nullptr_t` Exact beats `nullptr -> T*`). The
// IR constructor picker asks it through `BindingVeto::standard_rank`.
int argument_standard_rank(const Node& arg_type, const Node& param_type,
                           refbind::Category category, SymbolTable& st,
                           const Scope* scope, const Scope* param_scope);

// [over.ics.list]/6: does the braced `list` convert to a parameter declared
// `param`, a `std::initializer_list` or a reference to one? A narrowing element
// converts; it makes the call ill-formed later. `rank` is that of its worst
// element, a lower one is better ([over.ics.list]/6).
struct ListArgument {
    enum class Taken { Unknown, No, Yes };
    static constexpr int kByUser = 40;
    Taken taken = Taken::Unknown;
    int rank = kByUser;
};
ListArgument list_argument_taken(const Node& list, const Node& param, SymbolTable& st,
                              const Scope* scope, const Scope* param_scope);

// Is there known to be no implicit conversion sequence from the braced `list` to
// the parameter declared `param` ([over.ics.list])? `{nullptr}` to a `const float&`.
// `ill_formed`: a conversion that is ill-formed where it is chosen (it narrows, its function is deleted)
// is none either.
bool list_provably_unconvertible(const Node& list, const Node& param, SymbolTable& st,
                                 const Scope* scope, const Scope* param_scope, bool ill_formed = false);

// Is it known that one constructor of the class of the parameter declared `param`, or of the
// class it refers to, makes an object of the braced `list` ([over.ics.list]/7)?
bool list_converts_to_class(const Node& list, const Node& param, SymbolTable& st,
                            const Scope* scope, const Scope* param_scope);

// `T({…})` of the class `cls`, with the one argument `list`: what overload resolution is
// known to choose.
struct ListTaker {
    // Copy: the constructor that copies or moves a `T`, which the list then initializes.
    // Constructor: `ctor`, which is no template. None: no constructor is viable. (Unknown
    // for an aggregate that the list initializes none of: `Z({1, 2})` of `struct Z { P p;
    // int n; }` with `P(int, int)` gives it to `p`, [dcl.init.general]/16.6.2.)
    enum class By : std::uint8_t { Unknown, Copy, Constructor, None, Ambiguous };
    By by = By::Unknown;
    const Declaration* ctor = nullptr;
    // Copy: of a `T` made by an explicit constructor, which is ill-formed ([over.match.list]/1).
    bool by_explicit = false;
};
// `nested`: `T{{…}}`, whose inner `list` makes no `T` to copy ([over.best.ics.general]/4).
ListTaker constructor_taking_list(const Node& list, const Declaration& cls, SymbolTable& st,
                                  const Scope* scope, bool nested = false);

// The constructor of the class `cls` that overload resolution chooses for the one argument
// `arg`, an object of another class. Null: none is best, or that is not known.
struct ConvertingConstructor {
    bool is_template = false;
    bool converts = false;             // `arg` not by an identity: `T(const B&)` for a class derived from `B`
    bool reference = false;            // the parameter is one, to a const type, an rvalue reference
    bool to_const = false;
    bool to_rvalue = false;
    const Declaration* chosen = nullptr;   // the constructor or its template
};
std::optional<ConvertingConstructor> converting_constructor_for(const Node& arg, const Declaration& cls,
                                                               SymbolTable& st, const Scope* scope,
                                                               bool allow_explicit);

// `T x = e;`, `e` of another class: that constructor of `T` against a conversion function of `e`
// ([over.match.copy]/1). The object argument of a function is always an identity
// ([over.match.funcs]/5), so it is better than a constructor that converts `e` to a base. Of two
// bindings to `e` the one that adds no const is better ([over.ics.rank]/3.2.6), and for an rvalue
// the rvalue reference, where the function has a ref-qualifier (/3.2.3). Otherwise what is no
// template wins ([over.match.best]/2.5). Tie: neither. `T x(e);`: the constructor wins a tie
// (CWG2327, as g++ and clang++ do).
struct ObjectBinding {
    enum class Ref : std::uint8_t { None, Lvalue, Rvalue };
    bool adds_const = false;
    Ref ref = Ref::None;
    bool is_template = false;
};
// > 0: `a` is the better one.
int compare_object_bindings(const ObjectBinding& a, const ObjectBinding& b, bool rvalue);
enum class CopyRoute : std::uint8_t { Constructor, Function, Tie };
CopyRoute constructor_against_function(const ConvertingConstructor& ctor, const ObjectBinding& function,
                                       bool const_operand, bool rvalue, bool direct);

// Why is `T{…}` of the class `cls`, no aggregate, known to be ill-formed: no constructor
// is viable or none is the best ([over.match.list])? Null where it is not known to be.
const char* list_initialization_error(const Node& list, const Declaration& cls, SymbolTable& st,
                                      const Scope* scope);

// [over.ics.user]: does the argument `arg` convert to the class of the parameter
// declared `param`, or a reference to one, by exactly one of the class's own
// converting constructors, a template included? Whether the reference then binds
// is `reference_param_binding`'s question. No value: not known, or several do.
std::optional<bool> converting_constructor_takes(const Node& arg, const Node& param, SymbolTable& st,
                                                 const Scope* scope, const Scope* param_scope);

// [conv.qual]/3 alone: do the cv-qualifiers of the pointer (pointer to
// member, array) types `arg_type` and `param_type` rule a conversion out,
// whatever the two point to? `const int*` to `int*`, `int**` to `const int**`.
bool qualification_rules_out(const Node& arg_type, const Node& param_type,
                             SymbolTable& st, const Scope* scope,
                             const Scope* param_scope);

// [variant.ctor]/14, [variant.assign]/11 — the alternative a converting
// `variant(T&&)` / `operator=(T&&)` holds: overload resolution over the
// imaginary functions FUN(T_i), one per alternative `alternatives[i]`,
// for the argument `std::forward<T>(t)` (`source` is T as deduced for
// the forwarding reference: `U&` names an lvalue, `U` / `U&&` an
// xvalue), where FUN(T_i) is considered only if
// `T_i x[] = {std::forward<T>(t)};` is valid — no narrowing conversion
// ([dcl.init.list]/7; the argument is never a constant expression, and a
// conversion FUNCTION's result is what can narrow). Each FUN is ranked by
// `argument_standard_rank`, the code path a call ranks a by-value
// parameter through, and two user-defined sequences compare as
// `pick_best` compares them ([over.ics.rank]/3.3). `Undecided` when a
// fact does not fold yet (an enumeration's values, a conversion
// function's result type); the caller must not guess.
struct VariantFunSelection {
    enum class Kind { Undecided, Selected, None, Ambiguous };
    Kind kind = Kind::Undecided;
    std::size_t index = 0;
};
VariantFunSelection variant_fun_select(const Node& source,
                                       const std::vector<const Node*>& alternatives,
                                       SymbolTable& st, const Scope* scope);

// #1939 — the user-defined leg of `is_convertible` ([meta.rel]/5):
// the ONE best non-explicit conversion function of `from_cls` callable
// on the source expression (value category `src_lvalue`, constness
// `src_const`) whose result standard-converts to `to_type`, or the one
// best converting constructor of `to_cls` for that expression — a
// deleted best answers false. `from_cls` / `to_cls` are the resolved
// class Declarations of the cv/ref-stripped sides (null when that side
// is not a class). `to_lvalue_ref`: To is a non-const `to_type&`, bound
// only by a conversion function returning an lvalue reference. Shares
// the converting-ctor statement with overload ranking. When requested, a
// unique winner supplies its declaration and second standard rank. A
// conversion-template winner additionally supplies its substituted return
// type and canonical argument identity; primary identity alone is insufficient.
// Ranking-only viability does not produce this metadata. overload_selection.cpp.
bool user_conversion_exists(const Node& from_type,
                            const Declaration* from_cls,
                            const Node& to_type,
                            const Declaration* to_cls,
                            SymbolTable& st,
                            const Scope* scope,
                            bool src_lvalue,
                            bool src_const,
                            bool to_lvalue_ref,
                            bool allow_explicit = false,
                            const Declaration** selected_conversion = nullptr,
                            bool ranking = false,
                            int* second_standard_rank = nullptr,
                            NodePtr* selected_result = nullptr,
                            std::string* specialization_identity = nullptr,
                            bool* undecided = nullptr);

// Does an object of `cls`, a closure without captures and of the type `from` (`written` with its reference and
// qualifiers), convert to `to`, a pointer to function or `bool`
// ([expr.prim.lambda.closure]/8)? The class declares no such function, `user_conversion_exists` has none to name.
// `*waits`: the return type of a generic one is not known before its `operator()` for `to` is made, which is asked for.
bool closure_converts_to(const Node& from, const Node& written, const Declaration& cls, const Node& to, SymbolTable& st,
                         const Scope* scope, bool* waits = nullptr);

// [over.match.copy]/1 — the conversion function `fn` of `from_cls` and the
// converting constructors of `to_cls` are candidates of ONE choice, which
// `user_conversion_exists` does not make: whether a constructor taking the
// source expression ties with `fn` or beats it (then `*ctor`). One-sided:
// `None` for a set with no single best.
enum class ConstructorRival { None, Ambiguous, Better };
ConstructorRival converting_ctor_rival(const Declaration& fn, const Node& from_type,
                                       const Declaration& from_cls, const Declaration& to_cls,
                                       SymbolTable& st, const Scope* scope,
                                       bool src_lvalue, bool src_const,
                                       const Declaration** ctor);

bool has_constructor_template(const Declaration& cls, SymbolTable& st);

// A selected user-deleted assignment makes a requirement/substitution
// ill-formed. Unknown implicit special-member competition stays unjudged.
bool assignment_provably_deleted(const Node& expr, SymbolTable& st, const Scope* scope,
                                 const Scope* access_from = nullptr, bool throwing = false);

// #2786 — `expr` (not its subexpressions) provably selects a DELETED
// function, so it is ill-formed ([dcl.fct.def.delete]/2) and every
// SFINAE context reads it as a substitution failure through
// `expression_well_formed`. Two shapes: a member call `r.m(args)` /
// `p->m(args)` on a complete non-template class, and a built-in-spelled
// operator (`a @ b` arithmetic / bitwise / shift / logical / compound
// assignment, unary `+ - ~ ! * &`, the comma) whose complete candidate
// set (`operator_candidates`) holds a deleted function while every
// non-deleted one is provably not viable (arity, or
// `param_provably_unreachable`) and no built-in candidate can take the
// operands. `=` is decided by `assignment_provably_deleted`. False = well-formed or unknown.
// With `access_from`, the scope the requirement is written in, a member not accessible
// from there counts as a deleted one, comparisons included.
// With `throwing`, so does one that may throw.
bool expression_provably_selects_deleted(const Node& expr, SymbolTable& st, const Scope* scope,
                                         const Scope* access_from = nullptr, bool throwing = false);

// What the operator expression `expr` calls ([over.match.oper], [over.match.best.general]), of the
// members of the first operand's class, the functions that lookup finds and, for a comparison, the
// rewritten candidates: `function`, or none where the expression is `ill_formed`, because no candidate is viable,
// none is the best, or that one is deleted. `built_in`: a built-in candidate is the best one, or no function is viable and
// a built-in operator may take the operands. None of these: not known. `definition_point` as for `operator_candidates`.
struct OperatorChoice {
    bool ill_formed = false;
    bool ambiguous = false;   // ill-formed, because none of the viable candidates is the best
    bool built_in = false;
    bool none_viable = false;   // of the functions
    const Declaration* function = nullptr;
    bool member = false;      // called for the first operand
    bool rewritten = false;   // `operator==` for `a != b`, or with the operands exchanged
    bool reversed = false;    // with the operands exchanged
};
OperatorChoice choose_operator(const Node& expr, SymbolTable& st, const Scope* scope,
                               const Node* definition_point = nullptr);

// `named` is `packs` with an entry for each function parameter pack `A... a` of `function` that one of `where` names
// (a requires-clause, a return type, an exception specification): `*static_cast<int*>(nullptr)`, an object of the type,
// for the element `int` ([temp.variadic]/5). False where they name none. `storage` owns the objects.
bool name_own_parameter_packs(const Node& function, const std::vector<const Node*>& where, const SubstitutionMap& mapping,
                              const SubstitutionPackMap& packs, SubstitutionPackMap& named,
                              std::vector<std::unique_ptr<Node>>& storage, SymbolTable& st);

// `copy_init` (#1939) asks for a COPY-initialisation of a class from a
// single argument of that class or of a class derived from it
// ([dcl.init]/17.6.2, [over.match.ctor]/1): only CONVERTING
// (non-explicit) constructors are candidates. `is_convertible` sets it;
// `is_constructible` (direct-init) never does.
// Query a preserved exception specification in the function's own scope.
// The same answer feeds nothrow traits and runtime exception enforcement.
// `mapping` / `packs` — the deduced template arguments when `function`
// is a function TEMPLATE an overload resolution picked: its condition is
// that of the specialisation ([except.spec]/13 — instantiated when
// needed, with the deduced arguments), never the primary's, which still
// names the template's own parameters and is undecidable.
bool function_is_nothrow(const Node& function, SymbolTable& st,
    const Scope* enclosing_scope, bool* undecided = nullptr,
    const SubstitutionMap* mapping = nullptr,
    const SubstitutionPackMap* packs = nullptr);

// The same of a call that passes `given` arguments: the default arguments that it evaluates, and the
// initialization of their parameters, are part of it ([intro.execution]/4). `enclosing_scope` is where
// `function` is declared.
bool call_is_nothrow(const Node& function, std::size_t given, SymbolTable& st, const Scope* enclosing_scope,
                     bool* undecided = nullptr, const SubstitutionMap* mapping = nullptr,
                     const SubstitutionPackMap* packs = nullptr);

// #2872 — the `operator()` the call `declval<Object>()(declval<Args>()
// ...)` selects ([over.call.object]), asked over TYPES alone by the
// `__is_invocable` / `__is_nothrow_invocable` builtins: the class's own
// function call operators (or, when it declares none, its bases'),
// ranked by the one picker with the implied object argument's cv and
// value category. Nothing is instantiated. `op` names another member
// operator of the object instead (`operator*` with no argument).
struct CallOperatorPick {
    enum Kind : unsigned char {
        None,       // no viable / no single best / a deleted or
                    // non-public winner: the call is ill-formed
        NoOperator, // neither the class nor a base declares one
        Winner,
        Undecided,  // the class (or a fact the ranking read) waits
    };
    Kind kind = None;
    // None: for want of access, which a member or a friend may have.
    bool barred = false;
    // Winner only. The parameter types the conversions go to, the
    // deduced template arguments substituted, a pack's one entry per
    // element; null where the parameter is an ellipsis or could not be
    // spelled. One entry per argument.
    std::vector<NodePtr> params;
    // Winner with an explicit object parameter: that parameter's type.
    NodePtr object_param;
    // Winner: its return type, the template arguments substituted; null
    // while it is a placeholder (`auto`) or could not be spelled.
    NodePtr result;
    // The winner's own exception specification, and that no default
    // argument the call leaves to it is proved to throw.
    bool nothrow = false;
    bool nothrow_undecided = false;
    // Without a winner: the non-explicit conversion functions usable on
    // the object — one to a pointer or reference to function is a
    // surrogate call function ([over.call.object]/2), and the call runs
    // the conversion function too.
    struct Conversion {
        NodePtr type;
        bool nothrow = false;
        // A conversion function template: `type` is its pattern.
        bool is_template = false;
        const Declaration* function = nullptr;   // of a closure, its `operator()`
    };
    std::vector<Conversion> conversions;
};
CallOperatorPick pick_call_operator_of_type(
        const Node& object_type, const std::vector<const Node*>& arg_types,
        SymbolTable& st, const Scope* scope,
        std::string_view op = "operator()",
        const std::vector<const Node*>* expressions = nullptr);   // the arguments themselves
// Do the constraints of the function `d`, or its signature after deduction, refuse a call with `args`?
bool constraints_refuse(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st, const Scope* scope);
// Is the conversion function `d`, which is no template, no candidate for its constraints?
bool conversion_refused(const Declaration& d, SymbolTable& st);
// Is a call through `type`, a pointer or a reference to a function, refused for these arguments?
// `home` is where its parameters are named.
bool function_type_refuses(const Node& type, std::vector<const Node*> args, const std::vector<NodePtr>& arg_types,
                           SymbolTable& st, const Scope* scope, const Scope* home);

// The constructor template of the class `cls` (`assign`: the template of its `operator=`)
// that takes an xvalue of `cls`, const for `is_const`, best of its templates. By an rvalue
// reference, `template <class U> M(U&&)`, it is better than `M(const M&)`
// ([over.ics.rank]/3.2.3), so the implicit move of a class with an `M` in it calls it
// ([class.copy.ctor]/14, [class.copy.assign]/12) unless `M` has a move of its own.
// Null: none (`*none`), or not known. The arguments point into `storage`.
struct MovingTemplate {
    const Declaration* function = nullptr;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> storage;
    bool ambiguous = false;             // `function` is one of several, none of them better
    bool by_rvalue_reference = false;   // its parameter is one, to an object of the cv
    unsigned parameter_cv = 0;          // (1: const)
    // Ambiguous, deleted or not accessible in the class of the scope `from`: the move is deleted.
    bool unusable_from(const Scope* from) const;
};
std::optional<MovingTemplate> template_taking_own_xvalue(const Declaration& cls, bool assign,
                                                         bool is_const, SymbolTable& st, bool* none = nullptr);
namespace semantics {
// The same, or null where a function that is no template is chosen.
std::optional<MovingTemplate> moving_template(const Declaration* cls, bool assign, bool is_const,
                                              SymbolTable& st);
}

// `c(args)`, `c` an object of a class none of whose `operator()` takes `args`: the conversion
// function to a pointer or a reference to function that the call goes through, `c.f()(args)`
// ([over.call.object]/2; a surrogate takes `c` by a user-defined conversion, so it is not
// better than a viable `operator()`). Null: another call, none is best, or not known.
const Declaration* conversion_for_object_call(const Node& object, const Node& args, SymbolTable& st,
                                              const Scope* scope, const InstanceRegistry* registry);
// The expression `object.f()` of the conversion function `f`; for the `operator()` of a closure `object.operator()`.
NodePtr call_of_conversion_function(NodePtr object, const Declaration& f);

// `declval<T>()` as an expression of type and value category `type`
// names (a `static_cast<T&&>`), for a question asked of types alone.
NodePtr declval_expression(const Node& type);

// `derived_to_base_convertible` over the CONCRETE base graph: `base` is
// an instance (`Wr<int>` of `struct DW : Wr<int>`), which
// `Declaration::bases` records as its primary.
bool concrete_base_convertible(const Declaration* cls, const Declaration* base,
                               SymbolTable& st);
// The same walk, telling a class that is no base at all from one that is
// inaccessible or ambiguous.
enum class BaseRelation { None, Convertible, Inaccessible, Ambiguous };
BaseRelation concrete_base_relation(const Declaration* cls, const Declaration* base,
                                    SymbolTable& st);
// `is_derived_from`, a base that is an instance (`struct D : B<int>`) included.
bool derives_from(const Declaration* derived, const Declaration* base, SymbolTable& st);
// There is no conversion to the base `base` ([conv.ptr]/3): it is ambiguous, or `from`, a place without
// more access than any other, cannot name it.
bool base_conversion_refused(const Declaration* cls, const Declaration* base, SymbolTable& st,
                             const Scope* from);
// May an object of `derived` initialize one of its base `cls` by a constructor that takes no `cls`? A template,
// or `B(const D&)`: such a one is better than the copy of the base.
bool constructor_may_take_derived(const Declaration& cls, const Declaration& derived, SymbolTable& st);
// The same for a pointer, a reference or an object of the type `from` that converts to the type `to`.
bool converts_to_a_barred_base(const Node& from, const Scope* from_scope, const Node& to, const Scope* to_scope,
                               SymbolTable& st, const Scope* access);

// The direct bases of class `cd` with every base written as a
// template-id mapped to its INSTANCE (`Declaration::bases` records the
// primary template for one, the CB-211 approximation). A base whose
// instance is not materialised yet stays the primary. Shared by member
// lookup and the special-member analysis (intrinsics.cpp, #2902).
std::vector<const Declaration*> concrete_member_bases(const Declaration* cd,
        SymbolTable& st, const InstanceRegistry* registry);

// The member a `Cls<args>::member` (or `ns::Cls::member`) type name
// names, looked up in the head's MATERIALISED instance: a nested class,
// enumeration or member alias. Null when the instance is not
// materialised or holds no such type member. `qualified_name_has_
// template_id` says when ordinary lookup cannot walk the name (#2898);
// `qualified_name_head_unmaterialized`, when the name's head is a
// concrete template-id whose instance does not exist YET (a trait fold
// before instantiate_all must wait for it, not answer).
const Declaration* qualified_member_type_decl(const Node& qname,
                                              SymbolTable& st,
                                              const Scope* scope);
bool qualified_name_has_template_id(const Node& name);
bool qualified_name_head_unmaterialized(const Node& name, SymbolTable& st,
                                        const Scope* scope);

// `class_decl_for_type`, and when that answers nothing or a class
// template's primary, the same question over the type with its
// alias-template ids and instance member aliases reduced
// (`reduce_inferred_alias_ids`): `ANC<int>` names `NC<int>`. The
// instance when one is materialised; otherwise the first answer.
const Declaration* class_instance_for_type(const Node& type, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry);

// Asked where `can_construct_type`, which takes each argument for an xvalue, says no: may the class
// `cls` be constructed of arguments some of which are `prvalues`? `X()` makes a parameter `X` in
// place ([dcl.init.general]/16.6.1), though `X` can be neither copied nor moved.
bool constructs_of_prvalues(const Node& type, const Declaration& cls, const std::vector<const Node*>& types,
                            const std::vector<bool>& prvalues, SymbolTable& st, const Scope* scope, bool copy_init = false);

// Does the literal `zero`, which a constructor may take for a number and another one for a null pointer,
// initialise an object of the class `cls`? No value when the constructors are not all read.
std::optional<bool> constructs_of_zero(const Node& type, const Declaration& cls, const Node& zero, SymbolTable& st,
                                       const Scope* scope, bool copy_init);

// The member that `V<int>::m`, or `VI::m` with `using VI = V<int>;`, names in the instance, where
// a pin set before the instance was made is the member of the template. Null for any other name;
// while there is no instance, null or the member of the template.
const Declaration* member_in_instance(const Node& name, SymbolTable& st, const Scope* scope);

bool can_construct_type(const Node& target_type,
                        const std::vector<const Node*>& arg_types,
                        SymbolTable& st,
                        const Scope* scope,
                        bool require_trivial = false,
                        bool require_nothrow = false,
                        bool copy_init = false,
                        bool* undecided = nullptr,
                        bool* unread = nullptr);

// SFINAE-style assignability probe: `bool` answer to
// "is `declval<T>() = declval<U>()` well-formed?". Used by the
// `__is_assignable(T, U)` family.
//
// Built-in `T`: convertible-from-`U` via `conversion_rank`.
// Class `T`: walks for a member `operator=` whose param accepts `U`
// (a copy / move assignment through an implicit conversion to `T` too).
// References / pointers: source-to-target conversion-rank.
// `undecided` (optional): set, and false returned, while a class
// template-id on either side is not materialised yet — the answer then
// waits for a later pass, as `can_construct_type`'s does.
bool can_assign_type(const Node& target_type,
                     const Node& source_type,
                     SymbolTable& st,
                     const Scope* scope,
                     bool require_trivial = false,
                     bool require_nothrow = false,
                     bool* undecided = nullptr);

// #731 — registry-key speller for MemberAccess receiver lookups in
// deduce_expressions.cpp: spells `receiver_tid` completing missing trailing args
// from the head template's parameter defaults, recursively — the
// form the instantiator registers instances under. Only consulted
// after the as-written spellings missed.
bool spell_receiver_key_fill_defaults(const Node& receiver_tid,
                                      std::string& out, const target::TargetInfo& ti);

// While one is alive, the types these oracles probe are part of the
// declaration of a template written in the scope `written_in` (null: as
// before): an unqualified call is looked up from there ([temp.dep.candidate]),
// and access is checked there, as part of the substitution
// ([temp.deduct.general]/8). Without one neither is judged.
class SubstitutionContext {
public:
    explicit SubstitutionContext(const Scope* written_in);
    ~SubstitutionContext();
    SubstitutionContext(const SubstitutionContext&) = delete;
    SubstitutionContext& operator=(const SubstitutionContext&) = delete;

private:
    const Scope* saved_;
};
const Scope* current_substitution_scope();

// #2150 — `signature_type_prunes` on a type with nothing left to
// substitute: true when it is provably ill-formed (one-sided). `wanted`: what `A::m` has to
// be where it stands.
bool type_provably_ill_formed(const Node& type, SymbolTable& st,
                              const Scope* scope, MemberWanted wanted = MemberWanted::Any);
// `A::B::m` provably names nothing that is wanted there. Asks for an instance only when what
// the class template declares does not settle it.
bool names_no_member(const Node& name, MemberWanted wanted, SymbolTable& st, const Scope* scope);
// Is `e` a call, an operator, a member access or a cast, and so neither a name nor what may be read as a type?
bool is_an_operation(const Node& e);
// #2135 — the same oracle on a PATTERN under bindings (a partial
// specialisation's argument with its matched mapping): only what the
// pattern itself writes is judged, never a bound argument.
bool type_provably_ill_formed_under(const Node& pattern,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st, const Scope* scope,
                                    MemberWanted wanted = MemberWanted::Any, bool* waits = nullptr);

// A type that the expression `e` names in a template argument, `is_same_v<iter_t<T>, int>`,
// is provably ill-formed once the mapping is substituted.
bool expression_names_ill_formed_type(const Node& e, const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope);

// Is `e` the name `f`, `&f`, `f<int>` of one function or function template or of several?
bool names_overload_set(const Node& e, SymbolTable& st, const Scope* scope, bool* with_template = nullptr,
                        std::vector<const Declaration*>* functions = nullptr);

// #2150 — [temp.deduct]/5,8: an UNNAMED defaulted type parameter — or
// the explicit argument given in its slot — is substituted with
// `mapping`; true when the result is provably ill-formed
// (`signature_type_prunes`, one-sided — e.g. a `decltype` of a
// qualified call with no viable candidate). The ranker
// (`rank_template_candidate`) and the ctor-template selector
// (lower_class_init.cpp) drop such a template.
bool used_template_default_prunes(const Node& template_decl,
                                  const SubstitutionMap& mapping,
                                  const SubstitutionPackMap& pack_mapping,
                                  SymbolTable& st, const Scope* scope,
                                  const Node* explicit_template_args = nullptr);

// #742: [temp.deduct]/8 signature probe, shared with the instantiation
// scanner. True when substituting `mapping` into `template_decl`'s
// SIGNATURE (return type, parameter types, non-type template-parameter
// types) provably fails — a qualified member that does not exist
// (`typename enable_if<false, int>::type`, `typename Plain::value_type`,
// `int::value_type`). One-sided: every shape it cannot introspect
// passes. `scope` is where unresolved names in the signature are looked
// up; the template's own scope or the root.
bool function_template_signature_prunes(const Node& template_decl,
                                        const SubstitutionMap& mapping,
                                        const SubstitutionPackMap& pack_mapping,
                                        SymbolTable& st,
                                        const Scope* scope);

// Punctuator -> operator-function name (`PlusPlus` -> "operator++");
// empty for a punctuator that names no overloadable operator. The ONE
// spelling the operator resolver uses (overload_operators.cpp); w118 r4 (#2136)
// shares it with deduce_operators.cpp's unevaluated operator arm.
enum class PunctuatorId;
std::string_view op_name_for_punct(PunctuatorId p);

// Post-selection list-initialization errors. The lowerer reports these through
// its existing deferred-diagnostic funnel, so unused eager template bodies do
// not reject a valid program. A null result is not a proof of viability.
const char* braced_argument_initialization_error(
    const Node& argument, const Node& target, SymbolTable& st,
    const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry);

// Return the unique ordinary free-function entity represented by lookup's
// redeclarations, respecting point of declaration. Declines genuine overloads,
// templates, member functions and unknown identity. Does not mutate the AST.
const Declaration* single_ordinary_function(
    const std::vector<const Declaration*>& candidates, const Node& use, const target::TargetInfo& ti);

// #2217/#2214: numeric UDL protocol failures share the candidate classifier.
// Unresolved candidate types keep the result unknown. Lowering reports failures with
// its existing per-body ownership so unused eager instances stay silent.
const char* numeric_literal_operator_error(const Node& literal, SymbolTable& st,
                                            const Scope* scope);

// #2214: numeric literal protocols share one source-to-argument builder.
// Raw arguments retain the exact token body; character packs use CharLit
// template arguments. Cooked and raw return ArgList; packs TemplateArgList.
enum class NumericLiteralProtocol { Unknown, Other, Cooked, Raw, CharacterPack };
NumericLiteralProtocol numeric_literal_protocol(const Declaration& function,
    const Node& literal, SymbolTable& st, const Scope* scope);
NodePtr numeric_literal_arguments(const Node& literal, NumericLiteralProtocol protocol);

// Shared array list/appertainment proof for the final declaration validator.
const char* array_initialization_error(const Node& argument, const Node& target,
    SymbolTable& st, const Scope* scope);

// `deleted_constructor`: set where a deleted constructor converts, which every initialization
// reports by the name of its class. `result`: what the chosen conversion function returns, null for a
// constexpr one, whose value is not read. `none`: no conversion function of the argument's class gives
// what converts to a target that is no class, and one of them is for an object of other qualifiers.
const char* implicit_conversion_access_error(const Node& argument, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope, bool* deleted_constructor = nullptr,
    NodePtr* result = nullptr, bool* none = nullptr);

// Shared receiver cv proof, including member chains and reference/mutable
// exceptions. False includes an unknown receiver.
bool expression_object_provably_const(const Node& expr, SymbolTable& st, const Scope* scope);

// #2542 — the call argument's reference-binding verdict (refbind S4)
// for a reference DECLARATION `T& r = init;` / `T&& r = init;` of the
// variable `var` in `scope`: a parameter is copy-initialised from its
// argument exactly as a variable from its initializer
// ([dcl.init.general]/15, [dcl.init.ref]/5 is one rule for both). True
// only on a PROVEN refusal, with `why` in words; `ref_type` must be the
// written declarator type (no alias, no `auto`, nothing dependent —
// anything the verdict cannot read is silence).
bool reference_init_provably_ill_formed(const Node& ref_type, const Node& init,
                                        const Declaration& var, SymbolTable& st,
                                        const Scope* scope, std::string& why);

// #1483 — no conversion function ([class.conv.fct]) anywhere in `cls`
// or its bases, so a call through an object of the class has no
// surrogate call function ([over.call.object]/2). A closure (a
// captureless one converts to a function pointer), a member template,
// an unresolved base or a missing body answers false.
bool class_provably_has_no_conversion_function(const Declaration& cls, SymbolTable& st);
// Is a conversion function of the class or of a base of it a template, or is a base not known?
bool class_may_convert_by_template(const Declaration& cls, SymbolTable& st);

// Has `cls` a constructor template not declared `explicit`, which could
// convert an operand of another type to it?
bool class_has_converting_constructor_template(const Declaration& cls, SymbolTable& st);

// Compare implicit copy/move assignments with an already-selected assignment
// template through the ordinary candidate ranker. None means no proven
// implicit winner (including unsupported class analysis).
struct ImplicitAssignmentPick {
    enum Kind { None, Copy, Move } kind = None;
    bool is_deleted = false;
    bool known = false;
    bool ambiguous = false;   // neither the implicit nor the declared one is better
};
ImplicitAssignmentPick pick_implicit_assignment(const Node& expr,
    const Declaration* selected, SymbolTable& st, const Scope* scope);

// #2785 — the same comparison for an UNPINNED class assignment `x = y`,
// selecting the declared half itself (the member ranker's winner among
// the class's `operator=`, or none) at the use site `scope`: Copy / Move
// when the implicit copy / move assignment is the function the
// expression calls — beside a declared `operator=` it beats, or alone,
// reached through a converting constructor (`p = k` with `P(K)`). None
// for a pinned node, no scope, a cv-qualified receiver, an undecided or
// ambiguous declared set, or a declared winner.
ImplicitAssignmentPick select_implicit_assignment(const Node& expr,
    SymbolTable& st, const Scope* scope);

// #2509 — the user-declared candidates of an operator expression `@x` /
// `x @ y` ([over.match.oper]/3.1-3.2), assembled by the SAME lookup the
// operator resolution runs: the first operand's class (and bases) members
// named `name`, and the non-member candidates (unqualified lookup from
// `scope` minus class members, plus ADL over the operands — associated
// namespaces and hidden friends). `complete` is false when the set cannot
// be known here (an untyped or dependent operand, an unresolved class or
// base, a class template); an empty set then proves nothing.
struct OperatorCandidates {
    std::vector<const Declaration*> members;
    std::vector<const Declaration*> non_members;
    bool complete = true;
    // Some candidate is not PROVABLY non-viable for these operands (the
    // resolver's own argument ranking, `rank_args_vec`; a template always
    // counts). A caller deciding "no user operator applies" needs
    // `complete && !any_viable`.
    bool any_viable = false;
    // #2869 — the same proof over each half alone.
    bool any_member_viable = false;
    bool any_non_member_viable = false;
    bool any() const { return !members.empty() || !non_members.empty(); }
};
// #2537 (f15) — `definition_point`: the operator expression as WRITTEN
// in a template's definition (a requirement of a requires-expression).
// The non-member half is then cut there as `resolve_operator` cuts an
// operator inside a template: the unqualified lookup is made at that
// point ([temp.res.general]/1, [basic.lookup.unqual]), and the ADL half,
// the point-of-instantiation lookup of [temp.dep.candidate], is not cut.
// Null (every other caller): the whole set, positions ignored.
OperatorCandidates operator_candidates(SymbolTable& st,
                                       const std::vector<const Node*>& args,
                                       const Scope* scope,
                                       std::string_view name,
                                       const InstanceRegistry* registry,
                                       const Node* definition_point = nullptr);
// `y == x` and `!(x == y)` are made of the `operator==` `eq` ([over.match.oper]/4): not where its
// namespace, or for a member the class `object` of the first operand, declares the `operator!=`
// that has its parameters.
bool is_rewrite_target(const Declaration& eq, const Declaration* object, SymbolTable& st);
// Is `d` made beside a defaulted comparison (derive_comparison_ops.cpp)?
bool is_derived_comparison(const Declaration& d);
// The candidates of `c`, asked for `operator==` with `first` as the first operand, that are.
void keep_rewrite_targets(OperatorCandidates& c, const Node& first, SymbolTable& st,
                          const Scope* scope, const InstanceRegistry* registry);
// No non-member of `c` (`operator_candidates` over the same `args`) can be
// called with them: a template's deduction and constraints are asked too.
// One-sided: false is "not proven".
bool operator_non_members_provably_unviable(SymbolTable& st, const OperatorCandidates& c,
                                            const std::vector<const Node*>& args,
                                            const Scope* scope,
                                            const InstanceRegistry* registry);
// Is a conditional with arms of these two types a prvalue because they are two types, cv at the top aside,
// and neither is a class ([expr.cond]/4, /6)? `size_t` and `int` are, `const int` and `int` are not. False
// for an array, a function and a type that is not read.
bool conditional_of_two_scalar_types(const Node* then_type, const Node* else_type, SymbolTable& st, const Scope* scope);

// #3037 — does the candidate set of `args[0] @ args[1]` as WRITTEN in
// this operand order (`operator_candidates`: the members of the first
// operand's class and its bases, the non-member lookup and ADL) PROVABLY
// hold no viable candidate? A non-template candidate is refused as
// `operator_candidate_may_be_viable` refuses it; a non-member template
// only by the resolver's own ranking (`pick_best`: deduction and
// associated constraints), decided; a member template never is. False
// when the set is not complete or anything is unknown.
bool operator_order_provably_unviable(SymbolTable& st,
                                      const std::vector<const Node*>& args,
                                      const Scope* scope,
                                      std::string_view name,
                                      const InstanceRegistry* registry);
// #3033 round 2 — is the NON-MEMBER operator function template `d`
// provably no viable candidate for the operands `args` (in this order)?
// Asked of the resolver's own ranking (`pick_best`): deduction, the
// substituted signature and the template's associated constraints — a
// `requires` clause decided false refuses it ([over.match.viable]/3).
// False when the operands are not fully typed, the pick is undecided, or
// `d` is not a template.
bool operator_template_provably_unviable(SymbolTable& st, const Declaration* d,
                                         const std::vector<const Node*>& args,
                                         const Scope* scope,
                                         const InstanceRegistry* registry);
// Does the operator function template `d`, a member or not, provably not take the operands `args`: a
// template parameter has two values or none ([temp.deduct.type]/2, `T` in `operator*(T, V<T>)` for an
// `int` and a `V<long>`), or an operand does not reach its parameter?
bool operator_template_refuses(SymbolTable& st, const Declaration& d, bool member,
                               const std::vector<const Node*>& args, const Scope* scope);
std::vector<const Declaration*> operator_non_member_candidates(
        SymbolTable& st, const std::vector<const Node*>& args,
        const Scope* scope, std::string_view name,
        const InstanceRegistry* registry,
        const Node* definition_point = nullptr);
// Can the implicit object parameter of the member function `d` not bind an object that is `const`,
// `volatile` or an rvalue ([over.match.funcs.general]/4-5)?
bool member_refuses_object(const Declaration& d, bool is_const, bool is_volatile, bool is_rvalue);
// #3027 — the per-candidate half of `operator_candidates`' `any_viable`:
// false only when the resolver's own argument ranking PROVES the
// user-declared candidate `d` (a member of the first operand's class when
// `member`) not viable for the operands `args`. A template, a declaration
// without an AST, or an operand / parameter type the ranker does not read
// fully answers true.
bool operator_candidate_may_be_viable(SymbolTable& st, const Declaration* d,
                                      bool member,
                                      const std::vector<const Node*>& args,
                                      const Scope* scope);

// #2869 — may the operator expression over `args` select a user
// `operator@` (`name`) whose result is not `bool`? True when the
// candidate set `operator_candidates` assembles is not known here, or
// holds a candidate that is not provably non-viable and whose declared
// return type is not provably (cv) `bool` (`operator_returns_bool`).
// False proves that whatever overload resolution selects among the
// written-name candidates, the expression's type is `bool`.
bool operator_may_select_non_bool(SymbolTable& st,
                                  const std::vector<const Node*>& args,
                                  const Scope* scope, std::string_view name,
                                  const InstanceRegistry* registry);

// #2869 — is the DECLARED return type of the function `d` (a template's
// wrapped declaration) provably `bool`, cv-qualified or not ([expr.type]/2
// drops a non-class prvalue's cv)? An `auto` / `decltype` / dependent /
// alias spelling is not a proof.
bool operator_returns_bool(const Declaration& d);

// [over.match.oper]/1-3 — how may the operator expression `op` (`@x` /
// `x @ y`, operands `args`) be read, when none of its operands has class
// type and at least one is of ENUMERATION type? The set is the one
// `operator_candidates` assembles, cut by the resolver's own rules — a
// declaration after the operator is not visible, a non-member taking no
// parameter of an operand's enumeration is no candidate (/3.2).
//   `Builtin`    PROVABLY no user `operator@` is selected: nothing in the
//                set is viable by the resolver's argument ranking (a
//                template's through its deduction and constraints) or, for
//                a comparison of two operands of one enumeration, as good
//                as the built-in `operator@(T, T)`;
//   `User`       a candidate is PROVABLY viable — fully read and ranked —
//                and the built-in cannot beat it: the expression calls a
//                user function (or is ambiguous), so the built-in reading's
//                type (an enumeration's PROMOTED type) is not its type;
//   `Undecided`  neither is known here (a parameter type the ranker does
//                not read, an undecided deduction, a template whose
//                signature computes its type through `decltype` / `auto`);
//   `NotEnumOnly` an operand of class or unknown type, or no enumeration
//                operand: not this rule's question.
//
// `selected` (optional, residue 289): on a `User` answer, the ONE user
// candidate that answer rests on, when it is the only candidate that is
// provably viable and every other one is provably not — the function
// overload resolution selects, which an unevaluated operand (nothing
// pins it) may read its type from. Null when that is not proven.
enum class EnumOperatorReading { NotEnumOnly, Builtin, User, Undecided };
EnumOperatorReading enum_operator_reading(SymbolTable& st, const Node& op,
                                          const std::vector<const Node*>& args,
                                          const Scope* scope, std::string_view name,
                                          const InstanceRegistry* registry,
                                          const Declaration** selected = nullptr);

// The type of the function that `tid`, `f<int, char>`, names where its arguments bind every
// parameter of `head`, the one function template found: read from the signature, for a
// question that comes before the instance. Null when they do not, and for a deduced return type.
NodePtr type_of_named_specialization(const Node& tid, const Declaration* head, SymbolTable& st);
