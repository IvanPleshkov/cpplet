#pragma once

#include "parser/ast.h"

struct Node;
struct Scope;
class SymbolTable;
class InstanceRegistry;

// [dcl.type.decltype]/1's value-category rule, applied to the type
// `infer_type` produced for `operand`:
//
//   operand names an entity  (unparenthesised id-expression or class
//                             member access) -> declared type, as-is
//   operand is an xvalue                     -> T&&
//   operand is an lvalue                     -> T&
//   operand is a prvalue                     -> T, as-is
//
// The ONE authority for that rule (#1203). Three consumers share it:
// `decltype(auto)`'s two deduction legs (resolve_auto.cpp) and the
// registry-KEY reduction of a `decltype(expr)` template argument
// (`try_reduce_decltype_arg`, instantiate_aliases.cpp). They must not
// disagree: the key a use site spells and the type the declaration
// denotes have to be the same type, or two `decltype` arguments over
// DIFFERENT types collapse onto one instance body.
//
// The synthesised `ReferenceType` carries `punct_id` (`Amp` /
// `LogicalAnd`), which is load-bearing — an unstamped ReferenceType
// is UNDEFINED, not defaulted (lower_type reads it as `&`,
// substitute's [dcl.ref]/6 collapser as `&&`).
//
// w118 r5 (#2136) — the context is what lets the rule tell a BUILT-IN
// operator from a CALL of a user one: `*x`, `++x`, `--x` and `x[i]`
// are lvalues only as built-ins; over an operand of class or
// enumeration type they are calls of the operator overload resolution
// selects ([over.match.oper]/1–2), whose category is their return
// type's ([expr.call]/14) — a by-value `int operator*()` makes
// `decltype(*it)` `int`, never `int&` (`std::iter_reference_t` of
// every proxy / by-value iterator). `st` = null (no context) keeps the
// pinned-operator answer only: an unpinned operator then reads by the
// built-in rule, as it always did.
struct DecltypeCategoryContext {
    SymbolTable* st = nullptr;
    const Scope* scope = nullptr;
    const InstanceRegistry* registry = nullptr;
    // #2586 — where `*this` is read from when `scope` is null: the
    // lexical scope the operand was written in (a DecltypeExpr's
    // `decltype_definition_scope`). Read for the implicit member access
    // only — the cv of the enclosing member function is all it decides.
    const Scope* this_scope = nullptr;
};
// Shared xvalue proof used by decltype and conditional type inference.
bool expression_is_xvalue(const Node& operand, const DecltypeCategoryContext& ctx);
// #3139 — true when `operand`, one result arm of a conditional, is an
// lvalue: a call by its return type, anything else by the decltype
// classifier. The conditional's type inference asks it of each arm
// ([expr.cond]/4.1: two lvalues of one type give an lvalue of it).
bool conditional_arm_is_lvalue(const Node& operand, const DecltypeCategoryContext& ctx);
NodePtr apply_decltype_category(NodePtr inferred, const Node& operand,
                                const DecltypeCategoryContext& ctx = {});

// [expr.ref]/6.2 + [class.mfct.non.static]/2 — the type of the class
// member access `e` (`obj.m`, `p->m`, or a bare member name `m`, which
// is `(*this).m`) given the member's DECLARED type `inferred`
// (`infer_type` answers the declared type): the object expression's
// cv is added — a const object, or a const member function's `*this`,
// makes a non-mutable member const; volatile likewise, mutable or not.
// A reference member is returned as its declared reference. Any other
// `e`, or one whose member / object cannot be typed, returns
// `inferred` unchanged. The ONE place that question is answered:
// `decltype((m))`, an `auto` / `auto&` deduced from a member, and a
// structured binding's source E all ask it.
NodePtr qualify_member_expression_type(NodePtr inferred, const Node& e,
                                        const DecltypeCategoryContext& ctx);

// Bare-auto deduction shared by local/return deduction, early inference,
// and by-value init-captures. Removes top-level references/cv and decays
// arrays/functions once; array element qualifiers and dimensions survive.
NodePtr decay_auto_inference(NodePtr inferred);

// Reference-pattern deduction ([dcl.spec.auto.deduct]/(5.1), #1453 /
// #2679): `referent` is the initializer's type with its top reference
// already peeled; the cv the PATTERN spells on its `auto` anchor below
// the reference (`const auto&`) is matched against it, not stacked on
// top — `const auto&` from `const P` deduces `auto = P`. A qualifier
// the pattern spells and `referent` lacks has nothing to strip.
// An alias whose target is cv-qualified is matched as that target.
NodePtr strip_reference_pattern_cv(const Node& pattern, NodePtr referent,
                                   SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* reg);

// #1529 (round 2) — [dcl.typedef]/2 + [dcl.ref]/1: an initializer's
// inferred type that is a reference only through an alias (`GR`,
// `volatile GR`, a `typedef G& GRT;`) is returned as the reference the
// alias names, the cv over it dropped, so a reference placeholder's
// "strip the top reference" step (`auto&` / `auto&&` / `const auto&`,
// [temp.deduct.call]/3) and the forwarding predicate see it. Anything
// else — a written reference included — comes back unchanged.
NodePtr expose_reference_alias(NodePtr inferred, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* reg);

// #2740 — [dcl.type.auto.deduct]/2.1 + [temp.deduct.call]/3: whether
// the slot `pattern`, a cv-free `auto&&` (a FORWARDING reference),
// deduces `auto = A&` from `init` — an lvalue — so the declared type
// collapses to `A&` ([dcl.ref]/6). `inferred` is the initializer's
// type BEFORE its top reference is stripped (an `A&` there is an
// lvalue: `lref()`). False for any other pattern and for an
// initializer not proven an lvalue — including one whose category
// depends on a template argument (an unbound dependent name: a
// `template <int N>`'s `N` is a prvalue, [temp.param]/8) — so the
// written `&&` stands. The ONE answer for the variable leg
// (`resolve_var_decl`), the return leg (`deduce_return_type`, #994)
// and the early reader (deduce_names.cpp `infer_through_auto_init`) — #1052.
bool forwarding_auto_deduces_lvalue_ref(const Node& pattern,
                                        const Node* inferred,
                                        const Node& init,
                                        const DecltypeCategoryContext& ctx);

// d15 — the other half of the same forwarding rule, [expr.type]/2: for a
// forwarding placeholder (`auto&&`) whose initializer is a PRVALUE of
// cv-qualified non-class, non-array type, that type without its cv
// (`auto&& x = mki();` with `CI mki();`, `using CI = const int;`, is
// `int&&`; overload.h `non_class_prvalue_type`). `inferred` unchanged for
// any other pattern or initializer. Asked by the same three legs.
NodePtr forwarding_auto_prvalue_type(const Node& pattern, NodePtr inferred,
                                     const Node& init,
                                     const DecltypeCategoryContext& ctx);

// M5 (narrow): infer `auto` types from initializers and rewrite the
// type slots in place. Runs after overload resolution so call sites
// have their `resolved_decl` populated and `infer_type` can see
// through `CallExpr` shapes.
//
// Two cases handled:
//   - VarDecl whose type slot is `BuiltinType auto` and that has an
//     initializer: type slot is replaced with `infer_type(init)`.
//   - FuncDef whose return-type slot is `BuiltinType auto`: scans
//     the body for the first `ReturnStmt` with an operand and infers
//     from that, then replaces the return-type slot.
//
// Single-pass top-down — chains of `auto` decls where one
// initializer references another work as long as the referenced
// decl appears earlier in source order. Mutually recursive `auto`
// would require fixed-point iteration; deferred until a real case
// asks for it.
// Both walks return the number of declarations they actually deduced
// this pass (#577) — the CB-200 residual loop counts that as progress
// in its break condition, or a round whose ONLY signal was an
// auto-deduction stopped the fixpoint one round early. A deduced slot
// no longer contains an auto anchor, so the count is monotone and
// cannot keep the loop alive spuriously.
int resolve_auto_types(SymbolTable& st, Node& root);

// #3240 — the same deduction for ONE VarDecl, read from `scope`: a
// declaration whose initializer only becomes typeable after a later
// desugar (a coroutine's `auto w = co_await e;`, whose `co_await` is the
// awaiter's `await_resume()` call only once lower_coroutines has built the
// protocol). True when the placeholder was replaced. `type_has_auto_placeholder`
// is the walk's own "still a placeholder" test (`auto`, `const auto&`,
// `auto*`, `decltype(auto)`).
bool resolve_auto_var_decl(Node& vd, SymbolTable& st, const Scope* scope);
bool type_has_auto_placeholder(const Node& t);

// Is the type of `e`, an expression in a template, the one of a call `f(t)` whose function each specialization finds by its
// arguments ([temp.dep.candidate])? What the name finds here is one candidate, and may be another function.
bool typed_by_a_dependent_call(const Node& e, int depth = 0);

// `auto* p = 1;`, `auto* f() { return 1; }`: is there known to be no `auto` that makes a pointer of
// `type`, as long as the type of `init` has none where the pattern has a `*` ([dcl.type.auto.deduct]/3)?
// `why` names both. False for a pattern without a `*` and while the type of `init` is not known.
bool pointer_placeholder_refuses(const Node& type, const Node& init, SymbolTable& st, const Scope* scope,
                                 const InstanceRegistry* reg, std::string& why);
// `auto* f() { }`, `auto& f() { return; }`: `void` is no such type ([dcl.spec.auto.general]/10).
bool placeholder_return_without_value(const Node& fn, SymbolTable& st, const Scope* scope, std::string& why);

// #2723 — every `C auto` variable / return whose deduced type the walk
// above proved NOT to satisfy `C` ([dcl.type.auto.deduct]/2), as an
// error in `diagnostics` (one per declaration); clears the record.
// Drained once the resolve fixpoint has converged, like
// `report_unviable_calls`. ONE-SIDED: only declarations in NON-TEMPLATE
// code of the main tree are checked — never a template primary, an
// instance tree (a discarded `if constexpr` branch, an unused member of
// a class-template instance) or a re-entrant `infer_auto_return_type`
// query — and a forwarding `C auto&&` is checked with `U&` for an
// lvalue initializer ([temp.deduct.call]/3).
class Diagnostics;
void report_unsatisfied_placeholders(Diagnostics& diagnostics);
// #291 — drops records a previous compilation in this process left
// behind (a stop stage before the drain, the non-convergence exit, or a
// late resolve walk after it); called at the start of run_pipeline.
void reset_resolve_auto_process_state();

// CB-63 — same auto-deduction walk, plus a second pass over every
// instance tree in the registry. Required for `auto`-typed locals
// inside template-function instances: the substituted instance
// bodies live in the registry, not in the root AST that
// `resolve_auto_types` walks, so a `template<class It> void g(It,
// It) { auto n = b - a; f(first, n - n, n - 1); }` instance kept
// `n` untyped — every downstream call-site deduction through `n`
// rejected its candidates and the call lowered to "call target
// unresolved". Mirrors the `mark_dependent_names_with_instances`
// pattern that already exists for the same reason.
class InstanceRegistry;
int resolve_auto_types_with_instances(SymbolTable& st, Node& root,
                                       InstanceRegistry& registry);

// The same walk over the instance trees of registry entries
// `[from, end)` only — the completion step for instances born AFTER
// run_pipeline's auto fixpoint (ir/lower_class_init.cpp
// `instantiate_member_template_late`, #1606 R1: a per-instance closure
// synthesized into a constructor-template instance at lowering time kept
// its `operator()`'s `auto` return, so every call of it was untyped).
// Entries appended while it walks are walked too.
int resolve_auto_types_in_registry_tail(SymbolTable& st,
                                        InstanceRegistry& registry,
                                        std::size_t from);

// The same function-return deduction as the auto walk, without rewriting
// the function. Used when a closure conversion needs its return type early.
NodePtr infer_auto_return_type(const Node& fn, SymbolTable& st,
                               const Scope* scope, const InstanceRegistry* registry);
