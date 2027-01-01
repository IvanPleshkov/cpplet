#pragma once

// Internal-only header for the AST -> Tree IR lowering pass.
// Not for use outside src/ir/ — the public entry point is
// `ir::lower_to_ir` declared in `ir/lower.h`. This header carries
// the `Lowerer` class so the implementation can be split across
// multiple .cpp files in src/ir/.

#include "ir/constant_evaluator.h"
#include "ir/lower.h"

#include "diagnostics/diagnostics.h"
#include "ir/callable_select.h"
#include "ir/ir.h"
#include "ir/object_init.h"
#include "ir/result_lend.h"
#include "ir/require_typed.h"
#include "ir/use_units.h"
#include "parser/ast.h"
#include "parser/literal_value.h"
#include "semantics/builtin_kinds.h"
#include "semantics/builtin_operand_conversion.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/value_category.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ir {
namespace detail {

// #2300 T7d-2a — a dynamic class (a virtual function, own or inherited,
// or a virtual base): lower_collect.cpp.
bool class_declares_dynamic(const Class* c, int depth = 0);
// A dynamic class, or one holding a dynamic member (array elements
// included): its image carries vptrs.
bool class_holds_vptr(const Class* c, int depth = 0);

// `tree_has_dependent_name_ref` — "any descendant NameRef still
// denotes a template parameter". Used by the class-scope alias-chase
// gate in `lower_type` (primary-template bodies carry a dependent
// `T`; the substituted instance carries the concrete leaf) and by
// `lower_collect`'s requires-clause gate. It now lives at global
// scope in `semantics/constraint.h` (#876) so the `if constexpr`
// fold shares the one predicate; ADL on `const Node&` finds it from
// here unqualified.

bool is_lvalue_kind(IrKind k);

// #2500 — a BUILT-IN operator whose result is its (left) operand as an
// LVALUE: prefix `++` / `--` ([expr.pre.incr]/1-2) and an assignment
// ([expr.ass]/1 — a compound assignment's lowered `ExprBlock` ends in
// the store through its once-evaluated `*__ca`, and the callers'
// [expr.comma] tail recursion asks this of that tail). In a
// value context these nodes still evaluate to the stored value (nothing
// wraps them in `LValueToRValue`); as a PLACE the interpreter performs
// the operation and yields the operand's place (cps_interp `eval_place`).
// A placement new's store (`trivial_bitwise` 3) is no expression.
// `bind_ref`, the conditional-arm category and
// `materialize_if_class_prvalue` ask it, so `int& r = ++x;` binds `x`
// instead of a materialised copy of its new value.
bool yields_operand_lvalue(const IrNode& n);

// docs/design/on-use-units.md — "is this body DEFINED only when
// odr-used": an implicitly-declared special member, or one defaulted on
// its first declaration ([class.copy.ctor]/12, [class.dtor]/7,
// [dcl.fct.def.default]/5), in any class.
bool is_defined_on_use(const Function* f);
// `__<key>_resume`, the name of a desugared coroutine's body.
bool is_coroutine_resume_name(std::string_view name);

// c8 r4 (#1735) — THE reach walker, one for both consumers of the
// on-use origin (`Function::on_use`): `Lowerer::flush_deferred_deleted_diags` (roots:
// the entry + unconditional globals / static-local destructors) and
// `drop_unreferenced_instance_bodies` (roots: every body that can
// still be NAMED). Seed with `root` / `root_tree`, then `run()`.
//
// INVARIANT: the reachable set OVER-approximates what runs from the
// roots. The census's `deferred-error` bucket exempts a body only
// because its pending diagnostic's owner is NOT in this set; an
// under-reach would let an ill-formed body that RUNS escape both the
// diagnostic and the census. Edges, each an over-approximation:
//   * a tree: every `callee` (Call / VirtualCall / Construct / New /
//     FuncAddr share the one field) over `children` AND `cleanup`
//     (a Block's scope-exit destructor calls live only there);
//   * a GlobalRef reaches its initializer and object type, transitively;
//     on-use template static definitions are not unconditional roots;
//   * a class is LIVE only where an object of it is CREATED: a
//     reached constructor, a `Construct` / `Materialize` / `VarDecl`
//     node of that type, a `New` of it, a `Throw` operand of it, a
//     reached function's local (c8 r7: NOT its by-value parameter /
//     return types — a function reached only through a live vtable
//     creates neither; the call site's Construct / Materialize does),
//     a reached global's type, and —
//     transitively below — a live class's fields / bases / virtual
//     bases. c8 r6: NEVER from an arbitrary node's type — an lvalue
//     `*p` / `p->m` of class type names an object another edge
//     created, so a class reached only through a pointer, a
//     reference, `sizeof`, `decltype` or a template argument is NOT
//     live and its vtable is never rooted ([temp.inst]/11);
//     a live class makes its destructors, its vtable, its NSDMI trees
//     and, transitively, its bases' / virtual bases' / class-typed
//     fields' classes live (`run_complete_destruction` /
//     `dynamic_method_lookup` enter those without a `callee` edge);
//   * a `VirtualCall` reaches its static target (the `callee` edge)
//     and, through LIVENESS alone, the overriders of it that can run:
//     an override runs only through an object whose dynamic type is a
//     live class derived from the target's, and that class's vtable —
//     each slot "the most-derived override visible to this class"
//     (ir.h `Class::vtable`) — is rooted when the class becomes live;
//     a virtual destructor call likewise reaches the live classes'
//     destructors. c8 r5: never by NAME across unrelated hierarchies —
//     r4's by-name fan-out reached `H<Box>::f` for `a->f()` on an
//     unrelated `A` and emitted a diagnostic [temp.inst]/3 forbids.
class ReachWalker {
public:
    explicit ReachWalker(const Module& m);
    void root(Function* f);
    void root_globals(const Module& m);
    void root_global(const GlobalVar* g);
    void root_tree(const IrNode* n);
    void root_type(TypePtr t) { live_type(t); }
    // docs/design/on-use-units.md — code instantiated WITH `owner`'s body
    // (a local class's member bodies and default member initializers,
    // CWG1484) is reached whenever `owner` is.
    void attach(const Function* owner, Function* member) {
        attached_fns_[owner].push_back(member);
    }
    void attach_nsdmis(const Function* owner, const Class* c) {
        attached_nsdmis_[owner].push_back(c);
    }
    void run();
    // A coroutine's resume function has no `callee` edge: it is reached with
    // its frame object, whose class its last parameter points to.
    void attach_to_frame(Function* resume) {
        TypePtr t = resume->params.empty() ? nullptr : resume->params.back()->type;
        if (t && t->kind == TypeKind::Pointer && t->pointee
            && t->pointee->kind == TypeKind::Struct && t->pointee->class_def) {
            frame_resume_[t->pointee->class_def] = resume;
        }
    }
    // Reach only what the program provably instantiates ([temp.inst]/3, /11):
    // not an arm of an `if constexpr` that is, or may be, a discarded
    // statement (`If::int_value`, stamped by `Lowerer::lower_if`), nor an
    // instance's default member initializer outside a constructor that uses
    // it. The caller seeds it narrowly; in doubt a body stays unreached.
    bool instantiated_only = false;
    // With it: an object of an instance class whose storage build evaluates
    // the default member initializers (no constructor owns them) uses them.
    bool storage_uses_nsdmis = false;
    bool reached(const Function* f) const { return reached_.count(f) != 0; }
    bool reached(const GlobalVar* g) const { return globals_.count(g) != 0; }
    bool live(const Class* c) const { return live_.count(c) != 0; }
    // docs/design/on-use-units.md — root every OWN default member
    // initializer of `c` (a class whose NSDMIs are always instantiated).
    void root_own_nsdmis(const Class* c) {
        if (!c) return;
        for (std::size_t i = 0; i < c->field_init_ir.size(); ++i) {
            if (i >= c->field_origin.size() || c->field_origin[i] == c) {
                reach_nsdmi(c, i);
            }
        }
    }
    // docs/design/on-use-units.md — was the default member initializer of
    // OWN slot `slot` of `c` evaluated by what the walk reached?
    bool nsdmi_reached(const Class* c, int slot) const {
        return nsdmis_.count({c, slot}) != 0;
    }
private:
    struct NsdmiKeyHash {
        std::size_t operator()(const std::pair<const Class*, int>& k) const {
            return std::hash<const void*>{}(k.first) * 31u
                   + static_cast<std::size_t>(k.second);
        }
    };
    std::unordered_set<std::pair<const Class*, int>, NsdmiKeyHash> nsdmis_;
    void reach_nsdmi(const Class* c, std::size_t slot);
    void tree(const IrNode& n);
    void live_type(TypePtr t);
    void live_class(const Class* c);

    std::unordered_set<const Function*> reached_;
    std::unordered_map<const Function*, std::vector<Function*>> attached_fns_;
    std::unordered_map<const Function*, std::vector<const Class*>>
        attached_nsdmis_;
    std::unordered_set<const Class*> live_;
    std::unordered_map<const Class*, Function*> frame_resume_;
    std::vector<Function*> work_;
    std::unordered_set<const GlobalVar*> globals_;
    std::vector<const GlobalVar*> global_work_;
};

// The predicate `to_rvalue` uses to decide an expression is an lvalue
// and therefore needs an `LValueToRValue` wrap. Shared with
// `peel_lvalue_to_rvalue`, the exact inverse (#900).
bool to_rvalue_wraps(const IrNode& n);

// #1706 (lower_call.cpp) — does evaluating the Reference-typed `n`
// already yield the referent's value (`to_rvalue`'s own wrap)? And is
// `n` a node whose payload IS a bound address (`AddrOf` of
// `static_cast<T&&>(e)`, a reference-returning call, a glvalue
// conditional)?
bool reads_through_reference(const IrNode& n);
bool carries_bound_address(const IrNode& n);

// #2300 T7c review r2 — the VALUE of a Reference-typed expression:
// relabelled when evaluating it already reads the referent, else
// `LValueToRValue(Deref(inner))` when it carries the bound address
// ([conv.lval]: a glvalue of type `C*` is read before any pointer
// conversion applies to it). Non-reference input is returned as is.
IrNodePtr referent_value(IrNodePtr inner);

// #1895 — the POINTER operand of a built-in `*`, `->` or `[]`
// ([expr.unary.op]/1, [expr.ref]/2, [expr.sub]/2) is a prvalue: a
// glvalue of pointer type is read first ([conv.lval]). `to_rvalue`
// reads a variable / field / `*p` / reference-returning call, but a
// REFERENCE CAST of a pointer (`static_cast<int*&&>(p)`,
// `static_cast<int*&>(p)`, the C-style / const_ / reinterpret_ forms —
// `bind_ref`'s Reference-typed `AddrOf`) or a reference conditional
// over them carries the bound ADDRESS, so a `Deref` of it named the
// pointer object `p` instead of `*p`. Call it on the operand AFTER
// `to_rvalue`; anything that is not such a bound pointer address
// passes through unchanged (`referent_value` is the one reader).
IrNodePtr pointer_operand_value(IrNodePtr e);

// Did `lower_expr` build this Ternary in its glvalue form
// ([expr.cond]/4)? Mirrors the predicate used there: both arms
// glvalue and of the same lowered type. Such a node names one of
// its operands rather than a value, so it must NOT be materialised
// into a temp (#610) — a write through `(c ? s1 : s2).m` has to
// land in the chosen operand.
bool is_glvalue_ternary(const IrNode& n);

// #1000 — is EVERY arm of this conditional (a non-conditional node: the
// node itself) a class prvalue built in, or copied into, ONE slot of
// type `t` (lower_stmt.cpp): a temporary `Construct` / `Materialize`, a
// block owning its slot, a by-value call, a throw-expression (#3178).
// The gate of `elide_conditional_into_slot`, and of a conditional in
// `same_class_prvalue`.
bool ternary_arms_all_elidable(const IrNode& n, const TypePtr& t);
// The right operand of a comma that is a built object, in place (null for any
// other block), and the initializer behind every such comma and read:
// `(f(), S(3))` and `(f(), c ? S(1) : S(2))` ARE their right operand
// ([expr.comma]/1), so whoever asks what builds the object asks it.
IrNodePtr* comma_prvalue_tail(IrNode& n);
IrNode& prvalue_behind_commas(IrNode& n);

// #1890 — the ONE leaf rule for "this conditional ARM is a glvalue"
// ([expr.cond]/4): an lvalue kind, a `Deref`, or a REFERENCE-typed
// node (a call returning `C&` / `C&&` yields the bound storage as a
// `Value*`, #965). `lower_expr`'s TernaryExpr arm, `bind_ref`'s
// distribution and `is_glvalue_ternary` each ask it and add only their
// own nested-Ternary policy. Before it they were three hand copies and
// only the first knew the reference arm, so `c ? bx.get() : *p` — an
// lvalue Ternary built by `lower_expr` — was MATERIALISED when bound
// to a `const Node&` (a copy of a class whose copy ctor may even be
// deleted; the self-interp trap of mechanism 9).
bool is_glvalue_ternary_arm_leaf(const IrNode& arm);

// #1890 r2 — the arm's VALUE CATEGORY, the half the leaf above is
// blind to. [expr.cond]/4–5: a conditional is a glvalue only when both
// arms are glvalues of the SAME category — two lvalues make an lvalue,
// two xvalues an xvalue; an lvalue arm against an xvalue arm (`c ? a :
// std::move(b)`) fails /4 both ways and is a PRVALUE (/6), whose
// result object is copy-initialised from the lvalue arm and
// move-initialised from the xvalue arm. The AST authority says the
// same (`value_category::is_lvalue_expr_shape`'s TernaryExpr arm), so
// overload resolution picks `N(N&&)` for it; calling it a glvalue here
// handed the move constructor the live lvalue's ADDRESS. The rule: an
// lvalue kind or a `Deref` is an lvalue; a REFERENCE-typed node is an
// xvalue iff its type is `T&&` (`Type::ref_is_rvalue` — a call
// returning `N&&`; a named `N&&` variable is a `VarRef`, an lvalue
// kind, and answers first); a nested `Ternary` has its arms' common
// category, PRValue when they differ; anything else is a prvalue.
enum class TernaryArmCategory { PRValue, LValue, XValue };
TernaryArmCategory ternary_arm_category(const IrNode& arm);

// #1853 — [expr.cond]/2.1: the arm of the conditional `n` that is NOT a
// throw-expression when exactly one of its two arms is one (an
// `IrKind::Throw`), else null. Such a conditional has the type and value
// category of that other arm, so `(c ? k : throw 1) = 16` assigns `k`.
const IrNode* ternary_other_than_throw_arm(const IrNode& n);

// The ONE "same type" test of two glvalue conditional arms
// ([expr.cond]/4): their object types with a reference wrapper peeled
// (#1337/#1890: `(Reference (Struct N))` against `(Struct N)` is one
// type), equal — or, #2391, two bit-fields (or a bit-field and an
// object) of one declared integer type, whose IR types differ only in
// `field_bits`. Returns the type the glvalue conditional takes (the
// wider bit-field), or null when the arms do not share one type.
TypePtr glvalue_arms_object_type(TypePtr a, TypePtr b);

// True iff both arms are glvalues and their categories DIFFER (lvalue
// against xvalue) — the one test every "is this conditional a glvalue"
// site (`lower_expr`'s builder, `bind_ref`'s distribution,
// `is_glvalue_ternary`) adds to its own glvalue-arm policy.
bool ternary_arms_differ_in_glvalue_category(const IrNode* then_arm,
                                             const IrNode* else_arm);

// #965 — can the Value this node produces still ALIAS a live object?
// `LValueToRValue` of a glvalue yields a bitwise copy of the object's
// Value, heap pointers included; a `Ternary` does so if either result
// arm does; a block does so if its tail does. A real prvalue —
// `Construct`, a by-value call result, an arithmetic temporary — never
// does. `make_materialize` refuses such an image a destructor and
// `init_by_value_param` copies from it instead of adopting it.
bool value_aliases_glvalue(const IrNode& n);

// A brace list initialising a class-typed slot picks a real
// constructor when the class has a user-declared ctor the list's
// element count can reach ([dcl.init.aggr]/4.2); otherwise the slot
// decomposes as an aggregate. Shared between the class-member
// aggregate builder (lower_class_init.cpp) and the top-level array
// aggregate builder (lower_stmt.cpp's `emit_array_assigns`).
bool class_needs_ctor_call(Class* c, std::size_t argc);

// Constructors of `c` whose arity window accepts `argc`, skipping the
// implicit copy/move carve-out (#466). `class_needs_ctor_call` is the
// "is this list non-empty" question.
std::vector<Function*> ctors_accepting(const Class* c, std::size_t argc);

// #882 — the ONE constructor a list `args` of `argc` elements must run
// when type-based resolution could not pick one: a stamped
// NON-AGGREGATE with exactly one arity-fitting ctor that has a body.
// Null whenever the answer is not forced. See the definition comment
// in lower_class_init.cpp for why each leg is required.
Function* sole_ctor_for_arity(Class* c, const Node& args, std::size_t argc);

// #1271 — [dcl.init.aggr]/1 leg 1: the class has a user-declared (or
// inherited) constructor, so it is NOT an aggregate and a brace list
// on it is [dcl.init.list]/3.6 constructor overload resolution
// ([over.match.list] phase 1 then phase 2), NEVER a member-wise
// positional write. Reads the ONE aggregate predicate's stamp
// (`stamp_aggregate_verdicts`, `semantics::classify_aggregate`) — leg
// 1 is tested first there, so verdict `DeclaredCtor` is exactly this
// question and no leg of it is re-derived here. Verdict 0 ("the stamp
// pass never reached this Class": synth closures, alias-reached
// instances) answers FALSE — unknown is not a licence to refuse.
bool class_has_declared_ctor(const Class* c);

// #1278 — the ONE gate for "this brace list is [over.match.list]
// constructor selection, not an aggregate write". Every route that can
// hand a brace list to `lower_class_construct` asks this first and runs
// the shared prvalue selector (`build_class_init_prvalue`, phase 1 then
// phase 2) when it answers true; `lower_class_construct`'s own #1271
// refusal is the same predicate, so a route that forgets to ask still
// gets a LOUD Placeholder rather than a silent positional field write.
// Carries #1271's two measured exemptions (empty list, nested-brace
// element) — see the definition in lower_class_init.cpp.
bool brace_list_is_ctor_selection(const Class* cls, const Node& init_list);

// #2300 T7d-2a review r5 / #2283 — the three facts the class-into-slot
// checks are one-sided on, shared by the post-lowering verifier
// (`verify_class_into_scalar_stores`, lower_byval.cpp) and the
// no-viable-constructor proof (`no_ctor_provably_viable`,
// lower_class_init.cpp) so the two cannot disagree (#1052).
// `ir_value_type_is_certain`: the node's own shape fixes its type (a
// construction, or a read of a variable / global / member / element
// declared with it) — a call result's declared type is never trusted
// (#2462). `class_converts_somehow`: the class has ANY conversion
// function, own, inherited or a template, to any type.
// `class_is_lambda_closure`: a lambda's closure type.
bool ir_value_type_is_certain(const IrNode* v);
bool class_converts_somehow(const Class* c);
bool class_is_lambda_closure(const Class* c);
// Declared in namespace `std`, or in one inside it.
bool belongs_to_std(const Declaration& d);
// #810 — file a `Module::deferred_error_sites` entry for each class object
// handed to a slot of an unrelated class at a `return`, a by-value
// argument, a default member initializer or a namespace-scope variable
// (class_slot_check.cpp).
void record_unrelated_class_slots(
    Module& m, const std::function<bool(const Class*)>& origin_unproven);
// #1181 -- and for each destruction of an object whose destructor is deleted or not accessible
// there (destructor_check.cpp). `declaration_of`: that of a variable.
void record_invalid_destructions(
    Module& m, SymbolTable& st, const std::function<const Declaration*(const ::Node&)>& declaration_of);
// ... and for each class that breaks a rule of its bases, or object of an abstract class (class_rules_check.cpp).
void record_broken_class_rules(Module& m, SymbolTable& st);
// Do the return types of an overriding function and of the overridden one differ as [class.virtual]/8 allows?
bool is_covariant_return(TypePtr base_ret, TypePtr derived_ret);
// One name, parameter types and qualifiers, or two destructors ([class.virtual]/2).
bool same_virtual_signature(const Function* a, const Function* b);
// #2828 -- and for each initializer that a class or an array is not made from (initializer_check.cpp).
void record_ill_formed_initializers(Module& m, SymbolTable& st, const ::Node& root);
// #3141 — [class.temporary]/6 and /4: of the temporaries a reference
// declaration's initialiser materialises, only the one the reference
// BINDS (or whose subobject it binds) is extended; every other one —
// a function argument, an operand of a subexpression, a discarded comma
// operand — dies at the end of the full-expression.
// `mark_temps_the_reference_does_not_bind` proves which: it walks the
// operand positions through which the reference reaches an object (the
// bound glvalue, a member / element of it, both arms of a conditional,
// the tail of a comma, an address-preserving cast) to the temporary slot
// found there — closed over that slot's writers, so a temporary whose
// storage may flow into it (a bitwise copy, a copy-constructor source)
// counts as bound too — and marks every OTHER temporary of `frame` as a
// `discarded_operand_temp`, the flag `FullExprFrame::close(extend)`
// destroys. #3347 — where a bound temporary may itself hold a binding (a
// reference or `initializer_list` member), what [class.temporary]/6
// extends in turn is read off its initialiser: the operands of an
// aggregate's reference members and the array of a list; what a
// constructor or a function returned holds nothing this declaration
// extends. It marks nothing — the caller keeps every temporary, the
// previous rule — when a path ends at a node it cannot place (a class
// prvalue that is not a slot, an unknown node kind, a holder whose
// initialiser is not found). Returns whether it marked.
bool mark_temps_the_reference_does_not_bind(const IrNode* init,
                                            const std::vector<Variable*>& frame);
// #3228 — the temporaries a reference initialiser BINDS, through the
// operand positions `wrap_static_local_once` reads (#2175): the bound
// glvalue, a member of it, both arms of a conditional, a comma's tail.
// Any other node ends the walk without an answer (one-sided).
std::vector<Variable*> reference_bound_temps(const IrNode* init);

// May an object of type `t` extend the life of a temporary: it holds a
// reference, an `initializer_list`, or something unknown.
bool type_may_hold_binding(TypePtr t, int depth = 0);

// `static_cast<S&&>(make(1))`, `std::move`-like: the address of a temporary the
// expression built. An object initialised with it is another object. Behind
// `peel_forwarded_addrof` or `to_rvalue` it reads as the prvalue itself, to be
// built in place.
bool xvalue_of_temporary(const IrNode& e);
// The object `e` materialises is a copy, bit by bit, of the temporary an xvalue
// names (`S(static_cast<S&&>(make(1)))` with the implicit copy constructor). It
// shares nothing with that temporary, which ends for itself.
inline bool copies_other_temporary(const IrNode& e) { return e.kind == IrKind::Materialize && e.bool_value; }

// Whether a default member initializer of `c`, or of a class it holds, names
// `this`: not to be run for a value that has yet to get its place.
bool default_initializer_names_this(const Class* c, int depth = 0);
// Does the braced list initialise the elements of the aggregate `cls` with no
// constructor to ask ([dcl.init.list]/3.4): more than one clause, a designator,
// a nested list (#3304)? A lone expression may be a whole object (/3.2).
bool list_is_aggregate_elements(const Class* cls, const Node& list);
// The source that the ownership funnel gets for `arg`, the only argument in `holder`: with `T({x})` and
// `T{{x}}` the holder, for the constructor is called with the list and not with `x`.
inline const Node& source_of_argument(const Node& arg, const Node& holder) {
    return arg.kind == NodeKind::InitList ? holder : arg;
}
// Whether `n` names the variable `v`.
bool ir_uses_var(const IrNode& n, const Variable* v);
// `c ? W{D{1}, D{2}}.a : D{3}` copies the member into the conditional's
// result ([expr.cond]/7), and the `W` dies at the end of the initializer
// ([class.temporary]/4). The class temporaries an arm of a conditional in
// `init` reads a member of, none of which `init` binds.
std::vector<Variable*> conditional_member_owners(const IrNode* init);
// #2283 — no implicit conversion sequence takes an object of class `c`
// (the caller has checked `c` has no conversion function) to class `p`:
// unrelated by derivation, `p` declares no constructor template, and
// none of `p`'s non-explicit converting constructors takes a `c` by a
// standard conversion ([over.best.ics]/4: no second user-defined one).
bool class_unreachable_from(Class* p, const Class* c);

// #1488 — may the direct-initialisation whose argument holder is
// `holder` (`T(e)` / `T t(e)`: an ArgList / ParenExpr; `T{e}` /
// `T t{e}`: an InitList) reach `T`'s copy/move constructor through the
// operand's conversion function (`convert_via_source_conversion_fn`)?
// Parentheses: yes — [dcl.init]/17.6.2 enumerates the constructors
// first and P0960's aggregate reading applies only when none is
// viable. Braces: only when `T` is provably NOT an aggregate, because
// for an aggregate `T{e}` is [dcl.init.list]/3.4 aggregate
// initialisation — `e` initialises the first member and `e`'s
// `operator T()` is never asked.
bool direct_init_reaches_conversion_fn(const Class* cls, const Node& holder);

// #680 / #702 — does this default-member-initializer expression read
// the object under construction (`this`, or a name bound to a
// non-static data member)? Such an initializer has to be evaluated at
// its member's own position in the init sequence rather than through
// the class-wide `field_init_ir` copy, which only ever sees the
// class's own defaults. Shared by the constructor prologue
// (lower_bodies.cpp) and the aggregate brace-init statement path
// (lower_class_init.cpp).
bool reads_class_member(const Node& n);

// #979 — deterministic, bounded spelling for a Placeholder reason's
// tail: what the emission site was looking at when it gave up. Named
// forms (NameRef / QualifiedName / MemberAccess / TemplateId head /
// CallExpr callee) get their natural text; anything else falls back
// to its bare AST NodeKind name (`node_kind_name`). Never prints a
// pointer or serial — `tools/placeholder-census.sh` clusters on the
// full reason string, so this has to stay stable run to run. Capped
// at ~60 chars so one runaway expression can't blow up the reason.
std::string spell_ast_expr(const Node& n);

// #979 — short spelling of an IR type for the same reason tails.
// Reuses `dump.cpp`'s existing `dump_type` S-expression form (NOT a
// new spelling engine) rather than inventing a compact one. Null ->
// "<untyped>".
std::string spell_ir_type_for_reason(TypePtr t);

// The code-unit width/signedness of the lexer's PAYLOAD for a character
// or string literal (phase 5's little-endian encoding), from the
// source-level encoding prefix the lexer stashed on `keyword_id`
// (`wrap_token_as_node`). D12 (#2300 T4): the unit is the TARGET's
// representation of the prefix's character kind (`ast_literals::
// character_kind`; lexer/literal_encoding.h encodes with the same size),
// `bits` its storage bits and `sgn` its signedness — no hand table.
// Shared by the payload decoders (`string_lit_units`,
// `string_lit_array_cells`, the StringConst materialiser) so all agree
// (#607 / #618). The literal's TYPE is `semantics::
// character_literal_kind_of` on the same target
// (`Lowerer::character_literal_type`).
inline void char_lit_element_shape(const ::target::TargetInfo& ti,
                                   const Node& n, int& bits, bool& sgn) {
    const ::target::IntKind k = ast_literals::character_kind(n);
    bits = static_cast<int>(ti.int_rep(k).size) * 8;
    sgn = ti.is_signed(k);
}

// Number of code units a `StringLit`'s decoded payload holds, NOT
// counting the terminating null. `text` is raw little-endian bytes,
// one cell per `bits / 8` of them.
inline std::size_t string_lit_units(const ::target::TargetInfo& ti,
                                    const Node& n) {
    int bits = 8;
    bool sgn = true;
    char_lit_element_shape(ti, n, bits, sgn);
    const std::size_t stride = static_cast<std::size_t>(bits) / 8;
    return stride ? n.text.size() / stride : n.text.size();
}

// [dcl.init.string] — the code-unit VALUES a string literal writes
// into an array of `len` elements. ONE decoder for every route that
// can meet the shape (#1205): the local `char a[4] = "abc"` VarDecl,
// an aggregate class FIELD (`S a{"abc"}`), an element of an array of
// arrays (`char n[2][4] = {"ab","cd"}`), the prvalue `S{"abc"}` /
// namespace-scope value list. Exactly `len` entries come back: the
// literal's units, each reassembled from the raw little-endian bytes
// `text` holds and sign-extended the way the element type reads it
// back, then zeros for the terminator and any slack
// ([dcl.init.string]/3 value-initialises the rest). A literal too
// long for the array is truncated here — the ill-formed case
// ([dcl.init.string]/2) has no validate pass yet.
inline std::vector<std::int64_t> string_lit_array_cells(
        const ::target::TargetInfo& ti, const Node& lit, std::size_t len) {
    int bits = 8;
    bool sgn = true;
    char_lit_element_shape(ti, lit, bits, sgn);
    const std::size_t stride = static_cast<std::size_t>(bits) / 8;
    const std::size_t units = string_lit_units(ti, lit);
    std::vector<std::int64_t> cells(len, 0);
    for (std::size_t k = 0; k < units && k < len; ++k) {
        std::uint64_t raw = 0;
        for (std::size_t b = 0; b < stride; ++b) {
            raw |= static_cast<std::uint64_t>(
                       static_cast<std::uint8_t>(lit.text[k * stride + b]))
                   << (8 * b);
        }
        std::int64_t value = static_cast<std::int64_t>(raw);
        if (sgn && bits < 64 && (raw >> (bits - 1)) & 1u) {
            value -= (static_cast<std::int64_t>(1) << bits);
        }
        cells[k] = value;
    }
    return cells;
}

// The string literal that initialises the array type `target`
// element-wise ([dcl.init.string]), or null when `val_ast` is not
// that shape. The one predicate every route asks before reaching for
// the two emitters below — storing the `StringConst` itself into an
// array slot leaves a POINTER there and the first subscript traps
// ("Subscript base isn't an array value", #618 / #1205).
// [dcl.init.string]/1 admits the BRACED spelling as well
// (`char a[4] = {"abc"}`, `S a{{"abc"}}`), so a single-element
// `InitList` wrapper is peeled here — once, rather than at each of
// the six routes.
inline const Node* string_lit_for_array_init(const Node& val_ast,
                                             TypePtr target) {
    if (!target || target->kind != TypeKind::Array
        || !target->array.elem
        || target->array.elem->kind != TypeKind::Int) {
        return nullptr;
    }
    const Node* v = &val_ast;
    if (v->kind == NodeKind::InitList && v->children.size() == 1
        && v->children[0]) {
        v = v->children[0].get();
    }
    while (v->kind == NodeKind::ParenExpr && v->children.size() == 1 && v->children[0])
        v = v->children[0].get();
    return v->kind == NodeKind::StringLit ? v : nullptr;
}

// ---- #1050 B2 — the ownership funnel's vocabulary ------------------
// docs/design/consolidation/ownership.md §Target design. ONE
// mechanism decides who owns a class value that lands in a slot:
// `Lowerer::own_into` classifies the raw lowered expression
// (`ArgShape`), copies / moves / elides it, and registers the result
// with the lifetime authority the caller's `SlotPolicy` names. It
// hands back an `OwnedValue` — a token only the funnel can mint, so a
// consumer cannot fabricate ownership it never went through.
//
// The three entry points (`init_by_value_param`,
// `own_aggregate_element` + its converting twin, `own_conditional_arm`)
// are thin adapters over it. What used to be three copies of the same
// D2 table is now three parameter sets:
//   * `ConsumerKind` — WHERE the value lands (the `require_typed`
//     position, the diagnostic prefix, whether the base-slicing and
//     forwarded-`&` peels apply);
//   * `SlotPolicy`   — WHO destroys it;
//   * which accessor the adapter asks for — `as_address` (#1004: a
//     parameter slot takes `&temp`), `as_value` (an element slot takes
//     the value) or `release` (a conditional arm takes the object as
//     built). The address-vs-value distinction is a property of the
//     consumer, never a fourth code path.
class Lowerer;

// Where a class value lands. The four `*Arg` positions are the
// CENSUS's refinement of `ByValueParam`: the funnel cannot tell which
// node kind will consume the address it returns, while
// `verify_by_value_args`, walking the finished tree, can. Every other
// value is shared by both — the census counts the slot today, and the
// later steps of #1050 B fill it from the funnel side.
enum class ConsumerKind {
    // Parameter slots — the address invariant.
    CallArg, VirtualCallArg, CtorArg, NewCtorArg,
    // Value slots — the "constructed, not imaged" invariant.
    AggregateElement, AssignRhs, VarDeclInit, ReturnValue, NewInit,
    MaterializeInit, ThrowObject,
    // Funnel-side kinds with no single IR position of their own.
    // `Discarded` (#1173) is one of them by construction: the object a
    // discarded class prvalue materialises into is read by NOBODY, so
    // the census cannot find it from the consumer side — what it sees
    // is the `Materialize` this kind produces, under the
    // `MaterializeInit` row.
    ByValueParam, CondArm, Discarded,
    Count
};

// Who destroys the object `own_into` produces. Today's five lifetime
// mechanisms (a bool at `mint_temp`, `unregister_temp`,
// `SpeculativeTemps`, `Return::var_ref`, `elide_*`) collapse onto this
// one axis in step B7; B2 expresses the two the three entry points
// already use, and names the other two so the sites that will produce
// them (B4/B5 `ElidedInto`, the `__ginit_` hole `ModuleStatic`) have
// somewhere to land.
enum class SlotPolicy {
    FullExpr,      // registered with the enclosing full-expression
                   // frame: the caller destroys at the `;`
                   // (by-value parameters, conditional arms)
    ConsumerOwns,  // unregistered: the field / aggregate that takes
                   // the value is its one owner (#1004 / #1012)
    ElidedInto,    // the slot IS the consumer's object. Two forms,
                   // told apart by `own_into`'s `into` argument: with
                   // `into` null (B4, a `Return`) the funnel hands
                   // `slot()` back for the consumer to ADOPT and neither
                   // registers a fresh slot nor revokes an existing
                   // registration — the `Return` stamps it as the #460
                   // object the return unwind skips; with `into` set
                   // (B5, a declared object `T t = …;`) the funnel
                   // RETARGETS a prvalue's result slot at `into`
                   // (#662, revoking the temp's registration) or
                   // constructs the copy/move straight INTO it, so the
                   // declaration's own registration is the one owner
    ModuleStatic   // `__ginit_`: never destroyed, by decision (D5 §4)
};

// #1050 B8 step 1 — the SPELLING of a minted slot, so that `mint_temp`
// can be THE one minter without renaming the twelve sites whose custom
// name is what makes `--dump-tree-ir` readable (`__il_arr`,
// `__ctorinit_N`, `__ca_N`, …). The defaults reproduce the `__tmp_N` /
// `__ginit_N` pair exactly, so a plain `mint_temp(t, src, policy)` is
// unchanged.
struct TempSpec {
    // Empty = the scope-chosen default (`__tmp_` inside a function,
    // `__ginit_` at namespace scope).
    std::string_view prefix = {};
    // Append the shared `temp_counter_`. False for the two fixed names
    // (`__il_tmp`, `__il_obj`) and for a caller-supplied whole name
    // (`__il_arr` / `__il_arg_arr`).
    bool numbered = true;
    // `Variable::is_temp` — LOAD-BEARING, not cosmetic: it is what
    // `elide_prvalue_into` (lower_stmt.cpp:536/569/580) and
    // `declared_object_of` (#929) key on, so a site that deliberately
    // leaves it false says so HERE rather than inheriting a default
    // that would silently change elision.
    bool is_temp = true;
};

// #1050 B4 — the value category the funnel scores its copy/move pick
// with. `AsWritten` reads it off the source AST through the shared
// syntactic classifier (`ctor_pick_arg_type`); `Rvalue` is what
// [class.copy.elision]/3 grants a `return` whose operand is a bare
// NAME of an automatic object (a by-value parameter, a block-local,
// a non-const rvalue-reference variable): the copy-initialisation
// first overload-resolves as if the name were an rvalue. It is
// computed ONCE by the consumer that owns the rule and PASSED IN —
// the funnel never re-derives it from the AST, which is why a `const
// S&` parameter returned by value still copies (#469) and a `S&&`
// one moves (#653) without the funnel knowing either rule.
//
// #1391 — `Lvalue` is the mirror image, and it exists for the same
// reason `Rvalue` does: the operand's TYPE is not its category. A
// REFERENCE-typed operand is `pick_constructor`'s spelling of "this
// argument is an xvalue", but [dcl.init.ref]/5 lets an `S&&` parameter
// bind only a NON-const rvalue, so `static_cast<const M&&>(cm)` has
// `C(const M&)` as its only viable candidate and must rank as an
// lvalue (#648's rule, one route over). The var-decl converting-ctor
// leg reads that verdict off `ctor_pick_arg_type` — the ONE syntactic
// classifier that owns the const veto — and passes it in, exactly as
// the `return` route passes `Rvalue`.
//
// #2767 — `ConstRvalue` is [class.copy.elision]/3's answer for an
// implicitly movable entity whose declared type is CONST (`const C c;
// return c;`, a `const S&&` parameter): an xvalue of `const T` (P2266).
// The implicit-move predicate is the one place that knows the entity's
// declared cv, so it says so here instead of every consumer re-reading
// it off whatever node reaches it. Two readings, by consumer:
//   * the converting-ctor pick (`convert_arg_via_ctor`, its template
//     deduction and its [dcl.init.ref]/5 veto) reads an XVALUE of a
//     const type — a forwarding `U&&` deduces `U = const T`, `W(const
//     T&&)` beats `W(const T&)`, and `T&&` / `int*&&` cannot bind it;
//   * the funnel's cv-less same-class / slice copy-or-move pick reads
//     `Lvalue` (#648: a const rvalue is spelled with the lvalue probe),
//     so the COPY constructor is what it selects — never `T(T&&)`.
// `init_category_is_xvalue` is the first reading's one test.
enum class InitCategory { AsWritten, Rvalue, Lvalue, ConstRvalue };

inline bool init_category_is_xvalue(InitCategory c) {
    return c == InitCategory::Rvalue || c == InitCategory::ConstRvalue;
}

// What `own_into` decided about the raw value. The accessors below
// shape the node per this verdict, which is why a Placeholder is never
// wrapped and a declined value is never given an address.
enum class OwnDecision {
    Declined,     // not a by-address class object of `target`'s type:
                  // nothing to own, the raw node passes through
    Refused,      // a Placeholder — the loud form, in or out (#1023)
    Elided,       // [class.copy.elision]/1: the prvalue's result
                  // object IS the slot's object; no constructor runs
    Constructed   // a fresh object in `slot`, copy- or move-constructed
                  // (a `Construct`, or the `Materialize` of a
                  // dtor-only class's bitwise copy)
};

// The funnel's token. Only `Lowerer::own_into` can build one (private
// constructor + friendship), so "this value went through the funnel"
// is a type rather than a convention.
//
// The accessors are deliberately NOT ref-qualified (`&&`): this header
// is part of the self-interpretation corpus and the funnel's own
// vocabulary has to stay inside the subset cpplet lowers — the same
// reason `ByValVerifier` uses a `bool(...)` predicate instead of one
// returning a pointer (#1056). Each of them moves the node out, so an
// `OwnedValue` is spent after the first call either way.
class OwnedValue {
public:
    OwnDecision decision() const { return decision_; }
    SlotPolicy policy() const { return policy_; }
    ConsumerKind consumer() const { return kind_; }
    // The slot the funnel minted (`Constructed`) or adopted
    // (`Elided`); null otherwise.
    Variable* slot() const { return slot_; }

    // The node exactly as the funnel built it: the `Construct` /
    // `Materialize` in `slot`, the elided prvalue, the passed-through
    // raw value, or the Placeholder. What a conditional ARM takes —
    // its consumer decides the value category ([expr.cond]/4).
    IrNodePtr release();
    // The parameter form: the object's ADDRESS, a Reference-typed
    // child of the `Call` / `Construct` / `New`. A declined value
    // decays; a Placeholder passes through untouched.
    IrNodePtr as_address(Lowerer& lw, const Node& src);
    // The element / field form (#1004): the object's VALUE. A
    // `Construct` is wrapped as `ExprBlock{ ExprStmt(Construct);
    // read(slot) }`; a `Materialize` already yields its value.
    IrNodePtr as_value(Lowerer& lw, const Node& src);

private:
    friend class Lowerer;
    OwnedValue(IrNodePtr node, TypePtr target, Variable* slot,
               OwnDecision decision, SlotPolicy policy, ConsumerKind kind)
        : node_(std::move(node)), target_(target), slot_(slot),
          decision_(decision), policy_(policy), kind_(kind) {}

    IrNodePtr node_;
    TypePtr target_ = nullptr;
    Variable* slot_ = nullptr;
    OwnDecision decision_ = OwnDecision::Declined;
    SlotPolicy policy_ = SlotPolicy::FullExpr;
    ConsumerKind kind_ = ConsumerKind::ByValueParam;
};

// #1062 — which initialisation context a converting-constructor
// conversion sits in. [over.match.copy]/1 gives COPY-initialisation
// (a function argument bound to its parameter, an aggregate element
// or base slot, a `T x = e;` initialiser, a `return e;` operand) a
// candidate set that excludes `explicit` constructors;
// DIRECT-initialisation (`B b(2)`, `B{2}`, `static_cast<B>(2)`, a
// functional cast) keeps them. The distinction is a property of the
// CALL SITE, never of the AST shape the funnel is handed, so it is
// threaded as a parameter rather than re-derived inside — the same
// `IrNode` reaches `convert_arg_via_ctor` from both kinds of site.
// `Copy` is the default because all but one of the ~20 funnel entries
// are argument / element / initialiser positions.
enum class ConvInit { Copy, Direct };

// #1150 — the operand positions of a BUILT-IN construct that take a
// non-class value and therefore reach a class operand only through a
// user conversion function ([over.match.conv]). One enumerator per
// DESTINATION CATEGORY, not per syntax: the subscript index and the
// array-new count are the same question ([expr.sub], [expr.new]/8),
// and `delete`'s operand and a placement address are the same one
// again ([expr.delete]/1, and the ordinary argument of
// `operator new(size_t, void*)`).
enum class BuiltinOperand {
    // Contextually IMPLICITLY converted to an integral type: an
    // `explicit` conversion function is NOT a candidate.
    Integral,
    // Contextually converted to `bool` ([conv]/4) — that is a
    // DIRECT-initialisation of a `bool`, so `explicit operator bool`
    // IS a candidate.
    Bool,
    // Contextually implicitly converted to a pointer; `explicit` out
    // again.
    Pointer,
};

inline std::vector<const IrNode*> operands_of(const std::vector<IrNodePtr>& owned) {
    std::vector<const IrNode*> out;
    for (const IrNodePtr& o : owned) out.push_back(o.get());
    return out;
}

// refbind S5 (#2275) — the [dcl.init.ref]/5 veto the constructor
// pickers ask (`callable_select::BindingVeto`): per argument, the
// argument EXPRESSION, the shape of its lowered operand, and its value
// category from ONE producer — `argument_value_category` (the semantic
// classifier the overload ranker reads), with the IR's #1506
// member-access proof on top (`Lowerer::binding_veto`). A
// candidate's reference parameter is refused through
// `reference_param_refuses_argument` (overload.h), the one predicate.
// The argument's type and category are computed on the first question
// about that argument (most picks never ask: a synthesized or by-value
// parameter is answered without them); a null argument (a braced list,
// an unlowered slot) is never vetoed. S6 asks the same object of a
// method / free / operator candidate (`answer` with the candidate's
// own parameter index), and keeps the predicate's `Binds` answer too.
struct SemanticBindingVeto final : callable_select::BindingVeto {
    SymbolTable* st = nullptr;
    const Scope* scope = nullptr;
    const InstanceRegistry* reg = nullptr;
    std::vector<const Node*> args;        // null for a braced list
    std::vector<const Node*> lists;       // which is here
    std::vector<IrOperandShape> shapes;   // the lowered operand's shape
    std::vector<int> proven_xvalue;       // #1506 / [class.copy.elision]/3
    std::vector<bool> never_converts;     // of a class without conversion functions
    // A pointer to member, a function or a pointer to one: no reference
    // verdict rests on it, and `standard_rank` infers its type.
    std::vector<bool> rank_by_inference;
    callable_select::BindingAnswer answer(const Function& fn,
                                          std::size_t arg_idx,
                                          std::size_t param_idx) const override;
    // #2593 — contract in callable_select.h (`BindingVeto::standard_rank`).
    int standard_rank(const Function& fn, std::size_t arg_idx,
                      std::size_t param_idx) const override;
    bool cv_rules_out(const Function& fn, std::size_t arg_idx,
                      std::size_t param_idx) const override;
    int standard_tier(const Function& fn, std::size_t arg_idx,
                      std::size_t param_idx) const override;
    // The rank of argument `arg_idx` at a parameter of the type `pt`, or a
    // reference to it. A parameter's own type is adjusted ([dcl.fct]/5).
    // `cv_only`: -1 where the cv alone rules the conversion out, else 0.
    int rank_at(const Function& fn, std::size_t arg_idx, const Node& pt,
                bool referent, bool cv_only) const;
    int rank_parameter(const Function& fn, std::size_t arg_idx,
                       std::size_t param_idx, bool cv_only) const;
    bool never_null(std::size_t arg_idx) const override {
        return arg_idx < args.size() && args[arg_idx]
            && !ast_helpers::is_zero_literal(*args[arg_idx]);
    }
    bool zero_literal(std::size_t arg_idx) const override {
        return arg_idx < args.size() && args[arg_idx] && ast_helpers::is_zero_literal(*args[arg_idx]);
    }
    callable_select::BindingAnswer class_converts_from(const Function& ctor,
                                                       std::size_t arg_idx) const override;
    bool class_without_conversions(std::size_t arg_idx) const override {
        return arg_idx < never_converts.size() && never_converts[arg_idx];
    }
    Function* best_of_tied(const Class& cls,
                           const std::vector<Function*>& tied) const override;
    bool selects(const Function& ctor, bool allow_explicit) const override;
    const Node* parameter_type(const Function& fn, const Variable& pv) const;

private:
    struct ArgFacts {
        bool done = false;
        NodePtr type;   // null: no verdict rests on this argument
        refbind::Category cat = refbind::Category::Unknown;
    };
    mutable std::vector<ArgFacts> facts_;
    struct Selected { const Class* cls = nullptr; const Node* ctor[2] = {}; bool known[2] = {}; };
    mutable Selected selected_;   // the constructor `selects` found for the class, without and with the explicit ones
    // The argument's type and category, computed on the first question
    // about it; null when no verdict may rest on it.
    const ArgFacts* facts_for(std::size_t arg_idx) const;
    // The arguments for the ranking of the declarations: `m` of `return m;` is an rvalue there
    // ([class.copy.elision]/3), which the name alone does not say. `made` owns what is new.
    std::vector<const Node*> ranked_args(std::vector<NodePtr>& made) const;
    // refbind S6 — the declared type an IMPLICITLY-declared copy / move
    // member would carry (`const X&` / `X&&`, [class.copy.ctor]/7-8,
    // [class.copy.assign]/2-4), built once per Function: it has no
    // ParamDecl for the predicate to read.
    const Node* implicit_param_type(const Function& fn,
                                    const Variable& pv) const;
    mutable std::vector<std::pair<const Function*, NodePtr>> implicit_params_;
};

class Lowerer {
    // The funnel's token reads `to_rvalue` / `bind_ref` / `make_node`
    // and the type arena off the Lowerer that minted it.
    friend class OwnedValue;
    // C1 of #1051 — the shared untyped-operand funnel of
    // require_typed.h mints the Placeholder on its caller's behalf,
    // so it needs the (private) `placeholder` helper. One friend is
    // cheaper than making the whole Placeholder minting public.
    friend IrNodePtr require_typed(Lowerer& lo, const IrNode& operand,
                                   TypePos pos, std::string_view what,
                                   const Class* cls, const Node& src);
    // D4 of #1052 — the funnel's entry guard as one question. It reads
    // the (private, memoised) `class_passed_by_address` to answer "is
    // this slot's class one that has no honest value image at all?".
    friend IrNodePtr reject_if_untyped_by_address(
        Lowerer& lo, const IrNode& val, TypePtr target, TypePos pos,
        std::string_view what, const Node& src);
    // C2 (b) of #1283 — the declaration routes' refusal mints its
    // Placeholder the same way, on the same terms.
    friend IrNodePtr refuse_unlowered_reference(
        Lowerer& lo, bool declared_reference, TypePtr lowered,
        const std::string& what, const Node& src);

public:
    Lowerer(SymbolTable& st, Diagnostics& diag, InstanceRegistry& reg,
            const target::Target& tgt, std::string_view input_path = {})
        : st_(st), diag_(diag), reg_(reg), target_(tgt), input_path_(input_path) {}

    // Is `value` a bit-field, and the parameter `i` of `f` a reference `T&` to a type that is not const?
    static bool is_bit_field_for_nonconst_parameter(const IrNode& value, const Function& f, std::size_t i) {
        return designates_bit_field(value)
            && declared_reference_constness(param_type_node(&f, i)) == RefConst::NonConst;
    }

    // `only`: the bodies of these functions and of what they reach, and no others (`lower_reached_bodies`).
    std::unique_ptr<Module> lower(const Node& root, const std::vector<const Node*>* only = nullptr) {
        module_ = std::make_unique<Module>(target_);
        lower_root_ = &root;
        collect_explicit_instantiations(root);
        // Three sweeps over the AST plus a body sweep:
        //   A1: create empty ir::Class for every ClassDecl
        //   A2: resolve `bases` (now that every class is known)
        //   A3: flatten fields & methods (own + inherited)
        //   B:  collect free functions + methods into Functions
        //   C:  lower function bodies
        // Walk the root and every persistent instance tree once
        // up front to populate `lower_type_cache_eligible_`. The
        // `lower_type` cache keys on node pointers; only nodes
        // proven to outlive the Lowerer can be cached safely.
        // Transient trees produced later by `substitute()` inside
        // alias-template inline expansion are excluded.
        mark_lower_type_cache_eligible(root);
        for (const auto& inst : reg_.entries()) {
            if (inst && !inst->pruned && inst->tree) {
                mark_lower_type_cache_eligible(*inst->tree);
            }
        }
        collect_classes(root);
        // Template instances live in the InstanceRegistry, not under
        // root. Walk their substituted subtrees so generated
        // ClassDecls / FuncDefs get IR alongside source-level ones.
        for (const auto& inst : reg_.entries()) {
            if (inst && !inst->pruned && inst->tree
                && !instance_of_superseded_closure(*inst)) {
                collect_classes(*inst->tree);
            }
        }
        qualify_class_names(0);      // #1037 — the class's name is its
                                     // registry key, not the bare
                                     // identifier; must run BEFORE any
                                     // by-name class lookup.
        resolve_class_bases();
        stamp_aggregate_verdicts();  // #882 — one pass over the symbol
                                     // table; Declaration::ast_node is
                                     // the shared key with
                                     // `class_ast_to_ir_`.
        flatten_class_fields(root);
        collect_functions(root);
        for (const auto& inst : reg_.entries()) {
            if (!inst || inst->pruned || !inst->tree) continue;
            if (instance_of_superseded_closure(*inst)) continue;
            // Member-template-of-class-template instance: when the
            // resolver routed instantiation through
            // `instantiate_on_demand(..., outer_class_inst=...)`,
            // the instance's `decl->owning_scope` points at the
            // substituted class instance's scope. Walk through to
            // the IR Class so the new method gets `owning_class`
            // + a `this` param.
            // Static member templates (e.g. `allocator_traits::
            // construct<T, Args...>`) stay free-function-shaped at
            // IR time — no `this` param. Non-static member templates
            // (e.g. `vector<P>::emplace_back<int, int>`) become real
            // methods of the substituted outer class.
            Class* inst_owning = nullptr;
            const bool inst_is_static_member =
                inst->decl
                && inst->decl->specialization_of
                && inst->decl->specialization_of->is_static_member;
            if (!inst_is_static_member
                && inst->decl && inst->decl->owning_scope
                && inst->decl->owning_scope->kind == ScopeKind::Class
                && inst->decl->owning_scope->owning_decl
                && inst->decl->owning_scope->owning_decl->ast_node) {
                auto it = class_ast_to_ir_.find(NodeKey{
                    inst->decl->owning_scope->owning_decl->ast_node});
                if (it != class_ast_to_ir_.end()) {
                    inst_owning = it->second;
                }
            }
            if (inst_owning
                && (inst->tree->kind == NodeKind::FuncDef
                    || inst->tree->kind == NodeKind::FuncDecl)) {
                collect_one_function(*inst->tree, inst_owning, {});
                // #870 — this arm collects the instance method
                // itself and, unlike the generic `collect_functions`
                // FuncDef case below, never walks its children. A
                // capturing lambda in a MEMBER FUNCTION TEMPLATE
                // leaves its per-instance closure ClassDecl as a
                // trailing child here; `collect_classes` already
                // picked the class up (via its own FuncDef walk), so
                // the struct and its implicit dtor existed while
                // `operator()` did not, and the call lowered to
                // `Placeholder "call target unresolved"`.
                // #1302 — the same asymmetry one step further in: a
                // LOCAL class declared in the member-template
                // INSTANCE's BODY got its ir::Class from
                // `collect_classes` (which walks every instance tree
                // through its own FuncDef arm) but none of its
                // methods, so `G g(21)` with `explicit G(int)` was
                // aggregate-decomposed. `collect_local_defs_in_body`
                // is #1292's ONE helper: it walks the Block / TryStmt
                // body AND the trailing ClassDecl children, so it
                // subsumes the #870 loop above rather than doubling
                // it.
                collect_local_defs_in_body(*inst->tree);
            } else if (inst_owning
                && inst->tree->kind == NodeKind::DeclModifierList) {
                if (const Node* w = wrapped_decl(*inst->tree)) {
                    if (w->kind == NodeKind::FuncDef
                        || w->kind == NodeKind::FuncDecl) {
                        DeclMods mods = collect_mods(*inst->tree);
                        collect_one_function(*w, inst_owning, mods);
                        // #1302 — same gap on the `static` /
                        // `constexpr` member-template instance arm.
                        collect_local_defs_in_body(*w);
                        continue;
                    }
                }
                collect_functions(*inst->tree);
            } else {
                collect_functions(*inst->tree);
            }
        }
        register_cpplet_intrinsic_stubs();   // B3 Tier 2c — synth stub
                                              // Function* for each
                                              // __cpplet_coro_* builtin
                                              // so the tree-interp can
                                              // intercept by Function name.
        synthesize_implicit_constructors(); // #466 — memberwise
                                            // default/copy/move ctor
                                            // bodies for implicit /
                                            // `= default` ctors; must
                                            // precede dtor synthesis
                                            // (its implicit-move gate
                                            // reads user dtors) and
                                            // method flattening.
        mark_nsdmi_ctor_owned();   // #787 — who owns the NSDMIs, the
                                   // ctor prologue or the backend's
                                   // eager storage build; must see the
                                   // synthesized bodies above and be
                                   // seen by body lowering below.
        synthesize_implicit_destructors();  // every class gets one;
                                            // must run AFTER user dtors
                                            // are collected and BEFORE
                                            // method/vtable flattening
                                            // so derived classes inherit
                                            // the synthetic dtor too.
        mark_array_fields_ctor_owned();  // #1012 — who initialises the
                                   // elements of a class-typed ARRAY
                                   // member, the ctor prologues or the
                                   // backend's eager storage build;
                                   // must see the synthesized ctors
                                   // AND dtors above and be seen by
                                   // body lowering below.
        flatten_class_methods();   // inherits methods from bases — must
                                   // run AFTER collect_functions
        build_vtables();           // depends on every class's methods
                                   // being known and on `is_virtual`
                                   // already propagated to Function
        collect_globals(root);                 // namespace-scope VarDecls
                                               // → `module_->globals`; lets
                                               // `lower_name_ref` /
                                               // `lower_qualified_name`
                                               // emit `GlobalRef` for
                                               // user-level globals like
                                               // `std::cout`.
        collect_static_data_members(root);     // class-scope `static T m;`
                                               // storage — must run AFTER
                                               // `collect_globals` so an
                                               // out-of-line definition of a
                                               // NON-template class member
                                               // keeps owning its GlobalVar.
        st_.set_late_object_sink([this](const Node& decl, Scope* scope) {
            collect_globals_inner(decl, scope, false);
            late_objects_.push_back({const_cast<Node*>(&decl), scope});
        });
        complete_synthesized_ctor_calls();     // the default arguments the
                                               // implicit constructors pass
        if (only) {
            lower_reached_bodies(root, *only);
            return std::move(module_);
        }
        lower_bodies();
        lower_global_initializers();           // lower each global's init
                                               // AFTER bodies so an init
                                               // that calls a function
                                               // resolves cleanly.
        stamp_ordered_dynamic_init();          // reads the lowered inits
        lower_global_dtors();                  // #2385 — the exit-time
                                               // destruction of every
                                               // namespace-scope object.
        lower_member_initializers();           // lowers `int x = 5;` /
                                               // `int z{42};` member
                                               // defaults captured at
                                               // flatten time so the
                                               // interpreter can apply
                                               // them when constructing
                                               // fresh class Values.
        lower_bodies();                        // #1092 — RESUME: the two
                                               // passes above can mint a
                                               // ctor-template instance
                                               // (`V g = 5;` beside
                                               // `template<class T>
                                               // V(const T&)`), and its
                                               // body job lands after the
                                               // first drain. No-op when
                                               // nothing new was queued.
        // #2994 — the subobject constructor templates of an odr-used
        // implicit default constructor, instantiated only now that the
        // bodies naming it are lowered; theirs are lowered in turn.
        while (complete_pending_special_members()) lower_bodies();
        // Static asserts: their conditions may reference functions / classes the
        // earlier phases just populated, and may be the only ones to name an object
        // (`S::m` for `static constexpr int m{4};`), whose initializer is lowered below.
        // Instantiated class/function templates live in the
        // InstanceRegistry, not under root (same split as
        // `collect_classes` above). Their member static_asserts are
        // only meaningful post-substitution, so this is where a
        // `static_assert(sizeof(T) > 0)` in a class template body
        // actually gets checked.
        std::size_t asserted_instances = 0;
        const auto lower_static_asserts = [&] {
            for (; asserted_instances < reg_.entries().size(); ++asserted_instances) {
                const Instance* const inst = reg_.entries()[asserted_instances].get();
                if (!inst || inst->pruned || !inst->tree || instance_of_superseded_closure(*inst)) continue;
                std::size_t made = module_->static_asserts.size();
                collect_static_asserts(*inst->tree, &st_.root());
                for (; made < module_->static_asserts.size(); ++made)
                    if (inst->tree->kind == NodeKind::ClassDecl && !inst->explicit_specialization)
                        module_->static_asserts[made].instance = inst->tree.get();
            }
            lower_unread_constants();   // like them; an object that only one of these names gets its initializer below
            lower_bodies();
            while (complete_pending_special_members()) lower_bodies();
        };
        collect_static_asserts(root, &st_.root());
        lower_static_asserts();
        // #2819 — the variable-template objects those bodies named first.
        while (lowered_globals_ < module_->globals.size()) {
            lower_global_initializers();
            stamp_ordered_dynamic_init();
            lower_global_dtors();
            lower_bodies();
            while (complete_pending_special_members()) lower_bodies();
            lower_static_asserts();   // of the instances made since
        }
        // [class.temporary]/6: the default member initializers whose
        // temporaries live until the constructor exits.
        while (lower_extending_initializers()) {
            lower_bodies();
            while (complete_pending_special_members()) lower_bodies();
            lower_static_asserts();
        }
        finish_unlowered_static_locals();      // #3152 — after the LAST
                                               // body drain: a static a
                                               // closure named whose
                                               // declaration no lowered
                                               // body carries.
        append_member_destruction_to_dtors();  // walks every dtor body
                                               // and appends per-field
                                               // dtor calls (in reverse
                                               // declaration order).
                                               // Runs after body lowering
                                               // so user-written `return`
                                               // statements have already
                                               // been wired with their
                                               // local-cleanup tails.
        insert_vptr_stores();                  // #2300 T7d-2b —
                                               // [class.cdtor]/4: the
                                               // vptr stores of every
                                               // ctor / dtor of a class
                                               // with a vptr. BEFORE the
                                               // unwind ladder, which
                                               // regroups the statements
                                               // whose stamps it reads.
        wrap_ctors_for_subobject_unwind();     // [except.ctor]/3 (#764) —
                                               // give every ctor the
                                               // cleanup ladder that
                                               // destroys already-built
                                               // bases/members when a
                                               // later step throws. After
                                               // the pass above: it reuses
                                               // the same dtor-call
                                               // builders.
        end_temporaries_at_constructor_exit();
        // #810 — the positions the next check does not walk
        // (class_slot_check.cpp).
        record_unrelated_class_slots(
            *module_, [this](const Class* c) { return origin_unproven(c); });
        record_invalid_destructions(
            *module_, st_, [this](const Node& n) { return access_declaration_of(n); });
        record_ill_formed_initializers(*module_, st_, root);
        record_broken_class_rules(*module_, st_);
        verify_class_into_scalar_stores();     // always on — a class
                                               // object stored into a
                                               // non-class slot is an
                                               // internal error
                                               // (lower_byval.cpp).
        verify_dynamic_constructions();        // CPPLET_DBG_DYNIMAGE=1 —
                                               // #2300 T7d-2a: every
                                               // dynamic-class object is
                                               // built by a ctor call
                                               // (lower_byval.cpp).
        verify_by_value_args();                // CPPLET_DBG_OWNERSHIP=1 —
                                               // D3 completeness: every
                                               // by-address class
                                               // argument is an address
                                               // (lower_byval.cpp).
        for (const auto& f : module_->functions) {
            if (f && f->name == "main" && !f->owning_class) {
                module_->entry = f.get();
                break;
            }
        }
        // #785 — fill every class's layout cache now, so the backend
        // (which may run guest threads) only reads it.
        precompute_class_layouts(module_->target, module_->classes);
        // #2300 T7d-1 — the C++ ABI's vtable groups (the Virtual form of a
        // member function pointer reads their slot offsets).
        build_abi_vtables();
        // #2300 T7c (#2065) — derived <-> base conversions that move the
        // address become explicit `Convert`s (base_adjust.cpp).
        make_base_adjustments_explicit(
            *module_, [this](IrNodePtr& e, TypePtr want) { select_from_overload_set(e, want); });
        // docs/design/on-use-units.md — the explicit origin flags, read
        // by the flush and by `drop_unreferenced_instance_bodies`.
        stamp_on_use_origin();
        check_unlowered_default_args();
        pass_c_varargs(*module_);              // #2561 — c_varargs.cpp
        // Needs `module_->entry` — see `report_lowering_error`.
        flush_deferred_deleted_diags();
        // CPPLET_DBG_UNTYPED=1 — the untyped-operand census
        // (lower_byval.cpp). LAST, after every lowering-time error this
        // lowering can raise (the deferred deleted-use ones included):
        // a site in a TU whose sink already holds an error is exempt
        // (`after-error`), so the census has to see the final sink.
        verify_typed_operands();
        stamp_run_time_functions(root);
        stamp_module_facts(*module_);
        return std::move(module_);
    }

private:
    // =========================================================================
    // Phase A — classes
    // =========================================================================

    // c6f5 — the ONE question the lowerer asks of a closure class:
    // `Declaration::superseded_pattern_closure`, stamped by
    // `mark_superseded_pattern_closures` (instantiate_closures.cpp). Such a
    // class is a pattern body — never collected, and neither is a
    // member instance of it (`__lambda_N::operator()<int>` filed from
    // the pattern's own call) or an instance keyed on it
    // (`Instance::superseded_closure_decoy`, the same pass's stamp).
    bool is_superseded_pattern_closure(const Node& class_decl) const {
        const Scope* s = st_.scope_for(&class_decl);
        return s && s->owning_decl
            && s->owning_decl->superseded_pattern_closure;
    }
    bool instance_of_superseded_closure(const Instance& inst) const {
        return inst.superseded_closure_decoy;
    }
    // The root `lower()` was handed — the late drain re-closes the
    // decoy set over it (`stamp_superseded_closure_decoys`, c6f5 r2).
    const Node* lower_root_ = nullptr;
    // #2568 — the dead closure set those late re-stamps share, so each
    // reads only the declarations appended since the last one.
    ClosureDecoyIndex closure_decoy_index_;
    // Specializations of variable templates declared since lowering collected the
    // globals, until the late instantiation that named them has resolved them.
    std::vector<LateObject> late_objects_;

    void collect_classes(const Node& n);

    void resolve_class_bases();

    // #882 — copy the semantics aggregate verdict
    // (`semantics::classify_aggregate`) onto every collected
    // `ir::Class` whose Declaration the symbol table knows. One walk
    // over `st_.all_decls()`; classes no Declaration maps to (synth
    // closures) keep verdict 0 = unknown.
    void stamp_aggregate_verdicts();

    // #1037 (A6 of #1049) — an `ir::Class`'s name is its REGISTRY KEY,
    // not the bare identifier `collect_classes` copied out of the
    // ClassDecl's name node. `struct Ctx` at namespace scope and
    // `ns::W::Ctx` nested in a class both spelled `Ctx`, so the IR's
    // class table collided: every by-name class lookup (and every
    // `typeid` identity, which is `Class::name` verbatim through
    // `spell_runtime_type`) answered with whichever of the two came
    // first, and a member access through the loser lowered to
    // `Placeholder "member is not a data field"`.
    //
    // The qualification is NOT hand-rolled here: it is the ONE prefix
    // helper all three spelling contracts share,
    // `canonical::spell_owner_class_prefix` (#657 enclosing classes,
    // #989 enclosing namespaces, #1026 the TU marker, and the `::std`
    // / template-owner / unnamed / inline exclusions that live inside
    // it). POSITION picks the argument, exactly as it does in the
    // engine: a class the registry files under a plain name occupies
    // `Pos::Arg` and takes BOTH prefixes, while a template INSTANCE is
    // filed under its own head at `Pos::Head`, where #989 does not
    // apply — so an instance takes the enclosing-CLASS prefix only and
    // its name stays byte-identical to the key `canonicalize_template_
    // id` probes with.
    //
    // Runs after each `collect_classes` batch (there are two: `lower`'s
    // phase A and the late drain in `materialize_pending_instances`),
    // over `module_->classes[from..]`, so a class is prefixed exactly
    // once.
    void qualify_class_names(std::size_t from);

    void resolve_one_base(Class& cls, const Node& base_spec);
    // #2485 (#2300 T7d-4) — the classes whose bases `resolve_class_bases` has
    // linked. It runs in `lower`'s phase A and again for every late batch
    // of new class trees (lower_class_init.cpp), each time over ALL of
    // `module_->classes`; `resolve_one_base` APPENDS, so a class linked
    // twice had every base twice — a class with no valid layout.
    std::unordered_set<const Class*> bases_resolved_;

    void flatten_class_fields(const Node& /*root*/);
    // #2300 T4 re-review N1 — one class (its bases first), and a class a
    // layout question names while flattening is under way (lower_collect.cpp).
    void flatten_one_class(Class* cls);
    void flatten_for_layout(TypePtr t);
    bool flatten_started_ = false;
    std::unordered_set<const Class*> flattening_;
    std::unordered_set<const Class*> layout_ready_;

    void flatten_class_methods();

    // Two virtuals match for "override" purposes if they share a
    // name, take the same param-type sequence (excluding the
    // implicit `this`, which is `Base*` vs `Derived*`), and have
    // return types that are either identical or COVARIANT per
    // [class.virtual]/8 (#759 — the clone/prototype idiom).
    // `const` qualifiers are still ignored: the IR type system
    // carries no cv bit to compare.
    static bool matches_override(Function* base, Function* derived);

    // #646 — a member OPERATOR reached through a base reference must
    // dispatch on the receiver's dynamic type exactly like the named
    // member-call path (`obj.f()`, lower_call.cpp). Every member-
    // operator emitter builds a plain `Call` first; this retags it as
    // a `VirtualCall` and stashes the vtable slot (computed against
    // `static_recv`, the STATIC class of the receiver expression)
    // when the picked target is virtual. A non-virtual target — and a
    // receiver whose class we couldn't name — is left alone.
    void mark_virtual_operator_call(IrNode& call, Class* static_recv);

    // Build each class's vtable. Classes are iterated in module order;
    // bases appear before derived (collect_classes preserves source
    // order, and C++ forbids inheriting from a not-yet-defined class),
    // so a class's bases are guaranteed to have their vtables ready
    // when we get to it. For multi-inheritance with virtuals we
    // append every base's vtable in BaseSpec order — slot dispatch
    // through the first base stays correct; dispatch through later
    // bases would need multi-vtable + this-pointer adjustment and
    // sits with Phase 5e.
    void build_vtables();
    // #2300 T7d-1 — every dynamic class's `abi_virtuals` and its vtable
    // group through `CXXABI::vtable_layout` (Class::abi_vtables). Runs
    // once, after the layouts are precomputed.
    void build_abi_vtables();
    // #2300 T7d-1 review r1 S3 — P2741: a static_assert message's data() /
    // size() types ([dcl.pre]/12), checked one-sidedly on the desugared
    // message call (a class operand converted through its conversion
    // functions).
    // False (diagnosed) when it is ill-formed.
    bool check_static_assert_message(IrNode* msg, const Node& sa);

    static bool is_data_member_decl(const Node& n);

    // #625 — storage type of a bit-field member: the declared integer
    // type narrowed to the declared width, so the existing
    // narrow-on-store rule truncates writes and reads come back with
    // exactly the field's bits.
    TypePtr narrow_to_bit_field(TypePtr declared, const Node& width,
                                const Node* declared_ast);
    // The width as a constant; -1 when unreachable (#785 layout).
    std::int64_t bit_field_width(const Node& width);
    // `e` has to be a constant, and nothing here computes it: the backend is asked, and `error`, of the body that is
    // being lowered or of a class, stays if it has no value either (`unless_reported`: and nothing else is said there).
    void note_unread_constant(const Node& e, const char* error, bool unless_reported = true);
    void lower_unread_constants();
    // #785 — the alignment an `alignas(…)` argument (the ParenExpr /
    // ParenGroup node) requests; 0 = none / not evaluable.
    std::int64_t alignas_value(const Node& paren);
    // The strictest `alignas(…)` of a variable, 0 when it has none or none
    // can be stated: a VarDecl's hang on its declarator's name
    // (alignas-spec rule), a data member's sit in its DeclModifierList.
    std::int64_t declared_alignment(const Node& decl);
    // `alignas_value` with the names of `scope`; nullopt when it cannot be stated.
    std::optional<std::int64_t> read_alignas_in(const Node& paren, const Scope* scope);
    // `semantics::alignment_of_alias` with the constants of the IR: 0 for none, -1 when it cannot be stated.
    std::int64_t alignment_of_alias(const Node& type);

    static const Node* find_classbody(const Node& cd);

    // =========================================================================
    // Phase B — functions
    // =========================================================================

    void collect_functions(const Node& n);

    // #1292 — walk the BODY of an in-class member definition (FuncDef /
    // CtorDef / DtorDef) so the methods of any LOCAL class declared
    // inside it get collected. The top-level `FuncDef` / `CtorDef` arms
    // of `collect_functions` already do this for free functions; the
    // `ClassDecl` arm did not, which is why a local class of a member
    // function reached the lowerer with no constructors at all.
    void collect_local_defs_in_body(const Node& def);

    // Modifiers a function's DeclModifierList wrapper can carry. Only
    // the ones IR currently models are tracked; others are absorbed
    // silently so adding new modifiers doesn't break the lower.
    struct DeclMods {
        bool is_constexpr = false;
        bool is_consteval = false;
        bool is_inline = false;
        bool is_virtual = false;
        bool is_friend = false;
        // #656 — `explicit` conversion function / constructor.
        bool is_explicit = false;
        // `static` on a class member function suppresses the implicit
        // `this` parameter; allocator_traits's `allocate` /
        // `deallocate` / `construct` / `destroy` are the path
        // exercising this. Without it, a vector ctor's
        // `allocator_traits<Allocator>::allocate(a, n)` lowers as a
        // two-arg call into a three-param IR Function (`this, a, n`)
        // and reads the wrong slot for `n` — yielding either
        // garbage or a segfault.
        bool is_static = false;
    };

    DeclMods collect_mods(const Node& dml);

    // Last non-TokenKw child of a DeclModifierList — the actual
    // wrapped declaration (FuncDef / ClassDecl / etc.). ChildList
    // doesn't expose reverse iterators, so scan from the back via
    // index.
    static const Node* wrapped_decl(const Node& dml);

    void collect_one_function(const Node& fn_ast, Class* owning, DeclMods mods);
    // #2906 — `fn_ast`, an `operator=` of `owning` dropped for its
    // unsatisfied requires-clause: stamp `owning` when it is the copy or
    // the move assignment operator ([class.copy.assign]/1, /3).
    void note_constrained_out_assign(const Node& fn_ast, Class& owning);

    // Destructors don't go through ParamList — `DtorDef` is
    // `(NameRef, Block)`, `DtorDecl` is `(NameRef)`. We synthesise a
    // void-returning Function with the implicit `this` parameter and
    // mark `is_destructor` so override matching can pair `~Base` with
    // `~Derived` despite their differing names. No invocation site
    // exists yet (RAII is Phase 5+); this purely wires the vtable
    // annotation for `virtual ~T()`.
    // Constructor: emit an IR Function with implicit `this` first
    // param and the ctor's source params after. Body lowering picks
    // up the MemInitList + Block via `lower_bodies` (CtorDef shape
    // handled in the function-body dispatcher there). No `this`
    // synth is needed for the source — the existing
    // `seed_param_var_map` walk for FuncDef indexes user params at
    // offset 1 already.
    void collect_one_constructor(const Node& ctor_ast, Class* owning, DeclMods mods);

    void collect_one_destructor(const Node& dtor_ast, Class* owning, DeclMods mods);

    // Out-of-line destructor definition — `S::~S() { … }` at namespace
    // scope. Attaches the body to the dtor Function the in-class
    // `~S();` declaration already produced. #429.
    void collect_out_of_line_destructor(const Node& n);

    // Out-of-line constructor definition — `S::S(...) { … }` at
    // namespace scope. Attaches the body to the ctor Function the
    // in-class `S(...);` declaration already produced. #548.
    void collect_out_of_line_constructor(const Node& n);

    // Resolve the class-name component of an out-of-line member
    // declarator (`Cls` in `Cls::m` / `Cls::~Cls`) to the IR Class
    // built in Phase A. Returns nullptr for shapes we don't handle
    // (deeper qualifier paths, classes with no IR counterpart).
    Class* class_for_qualifier(const Node& class_n);
    // #3164 — the class a MEMBER-QUALIFIED name's qualifier names
    // (`obj.S::f()`, `obj.S::v`, `p->S::f()`): looked up in the class
    // of the object expression first ([basic.lookup.qual.general]/2,
    // C++20 [basic.lookup.classref]/4), where the receiver class's own
    // name finds its injected-class-name. `recv_cls` when the qualifier
    // is a bare, unqualified NameRef spelled as the receiver's source
    // name; `class_for_qualifier`'s call-site answer otherwise.
    Class* member_qualifier_class(Class* recv_cls, const Node& qualifier);
    // #1922 — the class an OUT-OF-LINE member definition belongs to
    // (`int O::F::g() {…}`, `O::F::F() {…}`, `O::F::~F() {…}`), for
    // every out-of-line route through ONE rule. `def` is the
    // definition node; `class_n` the last qualifier component; `qn`
    // the whole QualifiedName when there is one (null for the
    // destructor's own node shape). The binding scope_builder already
    // made is the authority: it nested the definition's Function scope
    // in the OWNER's class scope, looking the qualifier path up from
    // the scope the definition is WRITTEN in — so a nested class in a
    // namespace, a same-named class elsewhere, an inline namespace and
    // a using-directive all resolve exactly as the declaration did.
    // Only when that link is absent does it look the path up itself,
    // from the same place: the namespace the collect walk is inside.
    Class* out_of_line_owner_class(const Node& def, const Node& class_n,
                                   const Node* qn);
    // #1922 — the member of `cands` whose LOWERED parameter types equal
    // the out-of-line definition's; null on none / several. Shared by
    // the constructor and the ordinary-member routes.
    Function* pick_out_of_line_by_param_types(
        Class* cls, const std::vector<Function*>& cands,
        const std::vector<const Node*>& def_params);
    // #1922 — the loud exit of the out-of-line member route, asked
    // only when `out_of_line_unbound_is_ill_formed` holds.
    void report_unbound_out_of_line(const Node& def, const Node& name,
                                    const Class* cls);
    // #1922 — true only where an unbound out-of-line member definition
    // is PROVABLY ill-formed: the owner class declares nothing of that
    // name, or the qualifier path names nothing. Every other unbound
    // shape is cpplet's own gap and stays silent.
    bool out_of_line_unbound_is_ill_formed(const Node& name,
                                           const Class* cls);
    // #1936 — is the member `m` of `cls` the function that the out-of-line
    // definition `def` defines ([class.mfct]/2, [over.load]/2): the same types
    // of the parameters, and the same cv- and ref-qualifier?
    enum class SameMember { Yes, No, Unknown };
    SameMember out_of_line_signature(const Class* cls, const Function& m, const Node& def);
    // Does `m`, which `def` defines, have a definition already? Reported then.
    bool report_second_definition(const Class* cls, const Function& m, const Node& def);
    // Is every member that `cls` declares under the name of `def` provably
    // another one? False where a declaration is none that can be compared
    // (a template, a member declared by a function type, an alias).
    bool out_of_line_matches_no_declaration(const Class* cls, const Node& def,
                                            const Node& name);

    // =========================================================================
    // Implicit destructor synthesis. Every class needs a dtor Function
    // so scope-exit cleanup can call something — classes without a
    // user-defined `~T()` get an empty Function here. Member-wise
    // destruction lands in `append_member_destruction_to_dtors` after
    // body lowering, so both user-written and synthetic dtors share
    // the same per-field-dtor tail.
    // =========================================================================

    // B3 Tier 2c — for each `__cpplet_coro_*` compiler-builtin
    // Declaration that scope-builder injected, synth a stub
    // `ir::Function` and register it in `fn_ast_to_ir_`. The stub's
    // body stays empty — the tree-interp's `Call` evaluator looks
    // at the callee's name and dispatches the intrinsic behaviour
    // before falling through to the body. Without this, lower_call
    // can't resolve a callee for the AST's `__cpplet_coro_*(...)`
    // expressions and emits a "call target unresolved" placeholder.
    void register_cpplet_intrinsic_stubs();

    // Walk the resolved AST for `VarDecl`s sitting at namespace scope
    // (Root / NamespaceDecl bodies). Each one becomes a `GlobalVar`
    // entry in `module_->globals`; the Declaration → GlobalVar*
    // mapping in `global_var_map_` lets later expression lowering emit
    // `IrKind::GlobalRef`. Initializer lowering is deferred to
    // `lower_global_initializers` so functions referenced from the
    // init have already been collected.
    //
    // `parent_scope` carries the scope each child VarDecl is
    // registered in — Root nodes start with the global scope; the
    // NamespaceDecl case descends into its `introduced_scope` so
    // VarDecls inside `namespace ns { … }` look up correctly.
    void collect_globals(const Node& n);
    void collect_globals_inner(const Node& n, Scope* parent_scope,
                                bool is_thread_local = false,
                                bool is_inline = false);
    // #3191 — record, for each static data member declared in the body
    // of a class definition `collect_globals_inner` walks past (nested
    // classes included), where among `module_->globals` its in-class
    // definition belongs (`in_class_static_pos_`).
    void note_in_class_static_positions(const Node& class_decl);
    // [basic.start.dynamic]/2 — stamp `GlobalVar::ordered_dynamic_init`
    // once every initialiser is lowered (`lower_global_initializers`).
    void stamp_ordered_dynamic_init();
    void stamp_run_time_functions(const Node& root);
    // The in-class Declaration a HEAD-LESS out-of-line definition
    // `int X<long>::n = …;` defines: the static data member `n` of the
    // explicit class specialisation the qualifier names (lowered as a
    // type — the same route `lower_qualified_name` walks for a use).
    // Null for any other declarator.
    Declaration* explicit_spec_static_member_of(const Node& qn,
                                                Scope* parent_scope);

    // Static DATA members need namespace-style storage: they don't
    // occupy a field slot in the class layout, so `flatten_class_fields`
    // skips them and `collect_globals` never sees them (they aren't at
    // namespace scope). For a plain class the out-of-line definition
    // `char h::marker = 0;` covers this — scope_builder re-points the
    // in-class Declaration at that namespace-scope VarDecl, so
    // `collect_globals` picks it up. A static member of a class
    // TEMPLATE has no such node: its definition is spelled
    // `template<class T> char h<T>::marker = 0;`, whose qualifier is a
    // TemplateId rather than a plain NameRef, and the instantiated
    // `h<int>` body carries only the declaration. Without storage,
    // every `h<int>::marker` read lowered to a placeholder (CB-145
    // approach C — the per-instantiation tag idiom).
    //
    // This pass walks every collected class and gives each static data
    // member its own `GlobalVar`, keyed by the member's Declaration —
    // which is per-instance, so `h<int>::marker` and `h<double>::marker`
    // are distinct objects with distinct addresses.
    //
    // Deliberately conservative: a member whose initializer we can't
    // locate is left alone, so the old placeholder still fires instead
    // of silently handing back zero-initialised storage.
    // `from`: the first of `module_->classes` to look at (a class instantiated
    // while bodies are lowered is collected on its own).
    void collect_static_data_members(const Node& root, std::size_t from = 0);

    // Find `template<class…> T C<…>::member = init;` at namespace scope
    // whose primary template is `base_name`. Returns the
    // out-of-line VarDecl (whose `children[2]` is the initializer), or
    // null when there is none.
    static const Node* find_out_of_line_member_def(
        const Node& root, std::string_view base_name,
        std::string_view member_name);

    // After bodies are lowered, walk the namespace-scope VarDecls
    // again and lower their initializer expressions. Class-typed
    // brace-init reuses the same machinery as in-body var-decls
    // (`build_class_brace_init_block` — wrapped here to yield a
    // plain rvalue rather than a Block of assigns; for V1 we just
    // store the InitList as `Construct` if the type is a class).
    void lower_global_initializers();
    // The globals `lower_global_initializers` and `lower_global_dtors` have
    // been over; a later one is a global found since (#2819).
    std::size_t lowered_globals_ = 0;
    std::size_t destroyed_globals_ = 0;
    // [basic.start.term]/1 (#2385) — one `Module::static_local_dtors`
    // entry (`global` set) per namespace-scope object with a destructor
    // to run: a class object, or an array of them (last element first).
    void lower_global_dtors();

    // Ctor-running initializer for an object of class type `type`
    // lowered OUTSIDE any function body — a namespace-scope variable
    // (`S g(5);`) or a default member initializer (`R a{1};`, #680).
    // Picks a ctor for `args` and returns the `Construct` shape the
    // interpreter executes (`class_ref` + `callee` + `var_ref`
    // receiver slot; the receiver Variable is owned by
    // `Module::init_temps` since there is no `Function::locals` to
    // put it in). Returns null when no ctor with a body matches, or
    // when the initializer is a same-class prvalue whose copy is
    // elided — the caller then keeps the aggregate / generic-
    // expression lowering.
    // #1092 — `init_ctx` decides the same one thing it decides for
    // `build_class_ctor_call_block`: whether `explicit` constructors
    // are candidates. `ConvInit::Copy` for `V g = e;` and the NSDMI
    // `V m = e;`, `Direct` for `V g(e)` / `V g{e}` / `V m{e}`.
    IrNodePtr build_global_ctor_construct(
        const Node& site, TypePtr type,
        const std::vector<const Node*>& args,
        ConvInit init_ctx = ConvInit::Direct);
    // The `Construct` that builder answers, as an ELEMENT of an array value:
    // the element is the object the constructor builds (its slot is read
    // once, by the relocating read), never an image of it — one that
    // carries a vptr may not be copied into place (#2464).
    IrNodePtr own_constructed_element(IrNodePtr built, TypePtr elem, const Node& src);

    void synthesize_implicit_destructors();
    void decide_implicit_destructor_exception_specs();   // #2633

    // #466 — memberwise ctor synthesis. Implicit and `= default`
    // default/copy/move ctors used to be pure bitwise Value copies:
    // member class ctors never ran, so a ctor-less
    // `struct P { std::string s; };` gave `P b = a;` two strings
    // sharing one buffer. This pass materialises real ctor
    // Functions for such classes (and fills `= default` bodies) so
    // the existing callsite routing — `pick_constructor` +
    // `build_class_ctor_call_block` — finds a callable ctor.
    // Gated on "some member/base actually needs a ctor call": POD
    // classes get nothing and keep their zero-fill/bitwise IR.
    // Must run BEFORE `synthesize_implicit_destructors` (the
    // implicit-move gate reads "class has a user dtor") and before
    // `flatten_class_methods`.
    void synthesize_implicit_constructors();
    void complete_synthesized_ctor_calls();
    // `with_ctor_default_args` for a statement of `fn`'s body.
    IrNodePtr complete_ctor_call_in(Function* fn, IrNodePtr stmt, const Node& src);
    bool synth_default_args_ready_ = false;

    // #2994 — [class.base.init]/9: the default constructor of `c`
    // default-initialises each base, virtual base and member (array
    // elements included) without a default member initializer; these are
    // the ones whose class has no default constructor `Function` but
    // declares a constructor TEMPLATE (`template<class... A> P(A...)`),
    // whose empty-pack specialisation does not exist until something
    // instantiates it.
    std::vector<Class*> template_default_subobjects(Class* c);
    // #2963, #2905 — [class.copy.ctor]/14, [class.copy.assign]/12: the move of a class
    // initialises (assigns) each base and member from an xvalue of its type with the function
    // that overload resolution selects, which is a template where `template <class U> M(U&&)`
    // stands beside `M(const M&)` (semantics `moving_template`). `function` is its instance, made
    // when the move is odr-used, as the constructors above. `is_const`: of a const member.
    struct MovedByTemplate {
        std::optional<MovingTemplate> chosen;
        Function* function = nullptr;
    };
    // Null: a function that is no template is selected, or that is not known.
    MovedByTemplate* moved_by_template(Class* sub, bool assign, bool is_const);
    // Those of the bases and members of `c`.
    std::vector<std::pair<Class*, MovedByTemplate*>> moved_by_templates(Class* c, bool assign);
    // Does the move constructor of `c`, unless it is deleted, call a template for `f`? Then it
    // is not trivial, and the copy constructor keeps a trivial body to be found by.
    bool is_moved_by_template(const Class* c, const Field& f);
    // Gives the move `fn` of `c` an empty body until `complete_pending_moves` when one of
    // them has no instance yet.
    bool wait_for_moving_templates(Class* c, Function* fn, bool assign);
    bool complete_pending_moves();
    bool complete_pending_special_members() {
        const bool defaults = complete_pending_default_ctors();
        return complete_pending_moves() || defaults;
    }
    // #2994 — [class.default.ctor]/4, [temp.inst]/11: an implicit default
    // constructor is DEFINED only when it is odr-used, so the
    // specialisations above are instantiated only for one the program
    // uses: the reach walk over everything always instantiated
    // (`seed_always_instantiated`) names the pending constructors it
    // reaches, their subobjects' constructor templates are instantiated
    // and their bodies rebuilt. True when anything was — the caller
    // lowers the new bodies and asks again.
    bool complete_pending_default_ctors();

    // #787 — set `Class::nsdmi_ctor_owned` where every reachable ctor
    // applies the class's own default member initialisers itself.
    // Must run AFTER `synthesize_implicit_constructors` (it inspects
    // the bodies that pass builds) and BEFORE body lowering (the ctor
    // prologues read the flag).
    void mark_nsdmi_ctor_owned();

    // #1012 — THE predicate for "the lowerer, not the interpreter's
    // eager storage build, initialises the elements of `c`'s own
    // member `i`, an array of class type". Every emitter of per-element
    // ctor calls asks it, and `mark_array_fields_ctor_owned` stamps its
    // answer on the class so the storage build asks the SAME question. A
    // class whose element type has no callable default ctor answers false
    // and stays on the eager path. DESTRUCTION is a separate question
    // (`T a[2]` with a brace-initialised, non-default-constructible `T`
    // still has to be destroyed). An array of more elements than
    // `kArrayMemberUnrollLimit` gets a loop, not a call per element (#1161).
    static constexpr std::size_t kArrayMemberUnrollLimit = 4096;
    bool array_field_lowerable(Class* c, std::size_t i);
    void stamp_array_fields_ctor_owned(Class* c);

    // Stamp `Class::array_field_ctor_owned` from the predicate above
    // and the sticky vetoes emitters raised. Must run AFTER
    // `synthesize_implicit_constructors` (whose memberwise bodies are
    // one of the emitters) and AFTER `synthesize_implicit_destructors`
    // (the dtor side must exist before we promise destruction), and
    // BEFORE body lowering.
    void mark_array_fields_ctor_owned();

    // Lower the AST nodes captured at flatten time for each Field's
    // default member initializer (`int x = 5;` / `int z{42};`) into
    // standalone IR. Runs after function bodies so the existing
    // `lower_expr` machinery has all the type / scope state it needs.
    // The interpreter consults `Class::field_init_ir` when default-
    // constructing a Value of class type — see
    // `Interpreter::default_value` in tree_interp.cpp.
    void lower_member_initializers();
    void lower_reached_bodies(const Node& root, const std::vector<const Node*>& functions);
    const ReachWalker* reached_only_ = nullptr;   // the initializers of the objects and classes that it has reached
    IrNodePtr default_member_initializer_value(Class* cls, std::size_t i, const Node& ast);
    bool lower_extending_initializers();
    void end_temporaries_at_constructor_exit();
    std::vector<IrNodePtr> take_constructor_exit(Function& f, const std::vector<IrNodePtr>& stmts, std::size_t from, std::size_t to);
    // (class, own member) whose default member initializer extends temporaries;
    // the constructors already searched for one; what each destroys at its exit,
    // by the statement that extended it.
    std::set<std::pair<const Class*, std::size_t>> extending_initializers_;
    std::unordered_set<const Function*> extended_constructors_;
    struct ConstructorExit {
        const IrNode* init = nullptr;
        std::vector<IrNodePtr> ends;
    };
    std::unordered_map<Function*, std::vector<ConstructorExit>> constructor_exits_;

    // Lower `{e0, e1, …}` / `{.a = e0, .b = e1, …}` against the class
    // type `cls` into an `IrKind::Construct` node — children are the
    // arg values in the class's own-field declaration order; the
    // interpreter walks `class_ref->fields` and materialises a
    // ValueList. Returns null if any element doesn't lower or the
    // designated form references an unknown field.
    // [dcl.init.list]/3.2 — THE classification every braced-list site
    // asks BEFORE it treats the elements as members: a list of exactly
    // one element (not itself braced, not designated) whose type is
    // `cls` or a class DERIVED from it initialises the WHOLE object
    // from that element (copy / move, slicing a derived one) — it is
    // never member 0's value. Returns that element's AST and hands its
    // lowering back in `out` (lowered once, under a Speculative frame
    // committed only on a match), or null with `out` empty. #2300
    // T7d-2a review r2: the aggregate member route stored `o` into
    // `P::a` for `: P{o}`. A parenthesised holder (`ArgList`,
    // `ParenExpr`) that reaches an aggregate builder is asked the same
    // question: `new P(d)` is the copy constructor, not P0960.
    const Node* list_init_whole_object(const Node& init_list, Class* cls,
                                       IrNodePtr& out);
    // The whole-object VALUE for a match above: the base-class lvalue
    // of a derived element (the slice), then the element funnel — a
    // prvalue elided, a glvalue copy- / move-constructed.
    IrNodePtr list_whole_object_value(IrNodePtr elem, Class* cls,
                                      const Node& src);
    IrNodePtr lower_class_construct(const Node& init_list, Class* cls, TypePtr cls_type);
    // #2300 T7d-2b — `throw C()` for a class the runtime raises (the
    // std::bad_cast of a failed reference `dynamic_cast`, the
    // std::bad_typeid of `typeid(*p)` with `p` null): a `Throw` whose
    // operand CONSTRUCTS the object, so its constructor runs (and stores
    // its vptr) like any thrown object's. Null when the class has no
    // default construction.
    IrNodePtr throw_default_constructed(Class* cls, const Node& src);

    // #882 — the `Construct` that CALLS `ctor` with the brace list's
    // elements (elements lowered against the ctor's PARAMETER types),
    // constructing into a fresh temp. Null when an element refuses to
    // lower. Used by `lower_class_construct` when a non-aggregate has
    // exactly one arity-fitting ctor.
    IrNodePtr build_forced_ctor_construct(const Node& init_list, Class* cls,
                                          TypePtr cls_type, Function* ctor);

    // Same job, but with the BASE SUBOBJECTS taking part as the first
    // positional elements ([dcl.init.aggr]/2) — `X{{3}, 4}` for
    // `struct X : A { int d; }`. The resulting `Construct` carries
    // `construct_covers_bases`, so its children map onto "base slots,
    // then own slots" instead of own members only. Returns null (and
    // `lower_class_construct` keeps its legacy mapping) whenever the
    // base-aware reading doesn't apply — no base slots, a designator,
    // or brace elision into a base (#667).
    IrNodePtr lower_class_construct_with_bases(const Node& init_list,
                                                Class* cls, TypePtr cls_type);

    // `T{args}` / `T(args)` class-init prvalue. Tries the user-ctor
    // path first (a `Construct` carrying `callee` + a temp `var_ref`),
    // then falls back to `lower_class_construct`'s aggregate init.
    // Shared by the functional-cast form (`f(P{2, 3})`) and by the
    // call-argument site's bare brace-init (`f({2, 3})`, #112).
    // Returns null when neither path fires.
    //
    // `allow_il_ctor` (#853) opts into the [over.match.list]/1 arm —
    // a brace list routed through `T`'s `initializer_list<E>` ctor,
    // built in a registered full-expression temp. `lower_new_expr`
    // still passes false at both of its sites: by the time either
    // reaches this builder the IL ctor has already been offered a
    // real construction (`build_il_new_block`, #859) and declined or
    // failed, and what is left is the #118 aggregate route — which
    // copies the returned prvalue's VALUE into the allocated /
    // placement slot (New mode 5, and the placement `*p = …`
    // assign), so an IL-ctor temp landing here would hand the heap
    // object a buffer its own scope-exit dtor frees at the end of the
    // full expression.
    IrNodePtr build_class_init_prvalue(const Node& n, const Node& args,
                                        TypePtr cls_type,
                                        bool allow_il_ctor = true);
    // The constructor-call tail of `build_class_init_prvalue`: `ctor`
    // (crowned, with a body) builds a `cls_type` object in a
    // full-expression temporary from the already-lowered `arg_irs`.
    IrNodePtr emit_ctor_prvalue(const Node& n, TypePtr cls_type,
                                Function* ctor,
                                std::vector<IrNodePtr>& arg_irs,
                                const std::vector<const Node*>& arg_asts,
                                bool needs_conversion);

    // #1290 / #1285 — the ONE brace-list-at-a-PARAMETER route:
    // `f({1, 2, 3})` and `x.operator=({1, 2, 3})` are the same
    // question, so `lower_call_args` and `lower_overloaded_bin_op`
    // both ask it here. `param_full` is the parameter's declared type
    // (references peeled inside); the answer is an `initializer_list`
    // block, an `[over.match.list]` prvalue, a value-initialised zero,
    // or nullptr = "not mine, take your generic path". Definition and
    // the route table: lower_call.cpp.
    // #1731 / #1831 — which ctor-route arguments are DEFERRED to
    // `build_deferred_brace_args`: a braced-init-list that is not a
    // single element — `{}` ([dcl.init.list]/3.4, value-initialises
    // whatever the picked parameter is) and two or more elements (list-
    // initialises it). Neither has a value of its own before the pick
    // (`lower_expr` answers null / a Placeholder). One predicate for
    // every route: var-decl, prvalue `T(…)`, `new T(…)`, namespace scope.
    // A list of one designator and a list of one list are two more.
    static bool is_deferred_brace_arg(const Node& c) {
        return c.kind == NodeKind::InitList
            && (c.children.size() != 1
                || (c.children[0]
                    && (c.children[0]->kind == NodeKind::DesignatedInit
                        || c.children[0]->kind == NodeKind::InitList)));
    }
    void build_deferred_brace_args(std::vector<IrNodePtr>& arg_irs,
                                   const std::vector<const Node*>& arg_asts,
                                   const Function& ctor);
    // `param`: the parameter itself, where the caller has it. Its written type
    // tells `int (&)[2]`, which binds no temporary, from `const int (&)[2]`.
    IrNodePtr build_brace_list_for_param(const Node& list,
                                         TypePtr param_full, const Variable* param = nullptr);
    // #2933 — [dcl.init.list]/3.10: a reference to a NON-CLASS type `U`
    // list-initialised from ONE element of a class type (never
    // reference-related to `U`) binds a temporary `U` copy-list-
    // initialised from the element, not the glvalue a conversion
    // function returns. `elem` is the element as already lowered; on
    // true it holds that `U` prvalue, for the caller's `bind_ref` /
    // `pass_arg` to materialise. False leaves `elem` untouched.
    bool list_init_ref_via_temporary(IrNodePtr& elem, const Node& list,
                                     TypePtr ref_t, const Node* ref_type_ast);

    // Walk every dtor body and append `Call(member_dtor, &this->field)`
    // for each class-typed field, in reverse declaration order. Runs
    // after `lower_bodies` so user-written code (including any
    // already-injected scope-exit dtor calls for the dtor's own locals)
    // sits ahead of the member-destruction tail. Reverse order matches
    // the C++ rule from [class.dtor].
    void append_member_destruction_to_dtors();

    // [except.ctor]/3 (#764) — rebuild every constructor body as the
    // nested unwind-cleanup ladder that destroys the bases and
    // members already constructed when a later step throws. Reads the
    // `IrNodePayload::ctor_inits_slot` stamps the two prologue
    // builders leave. Must run AFTER `append_member_destruction_to_
    // dtors` (it reuses that pass's per-subobject dtor-call builders)
    // and after body lowering (the ladder rewrites the finished body).
    void wrap_ctors_for_subobject_unwind();
    // #2483 — [except.ctor]/4: a delegating constructor's body runs
    // under an unwind cleanup that invokes the destructor (lower_collect.cpp).
    bool wrap_delegating_ctor_for_unwind(Function& fn, Class& cls,
                                         Variable& this_var);
    // #2483 — the ladder of the Phase-1 virtual-base block itself: a
    // virtual base's constructor that throws destroys the virtual bases
    // built before it (lower_collect.cpp).
    void ladder_vbase_block(Function& fn, Class& cls, Variable& this_var,
                            IrNode& target);
    void insert_vptr_stores();

    // Build `Call(~Base, &this->base_subobject)`. The base subobject
    // lives at the slot in `derived->fields` whose origin == base;
    // FieldAccess into that slot yields the nested base Value, and
    // taking its address gives the `Base*` the dtor expects. With the
    // nested layout, the base dtor then indexes into its own subobj
    // payload using its own (subobj-mode) field indices — no offset
    // arithmetic on the pointer.
    IrNodePtr emit_base_dtor_call(Variable* this_var, Class* derived, Class* base, Function* base_dtor);

    // Build the complete destruction sequence for a member subobject
    // located at `this->field[field_idx]` of static type
    // `cls->fields[field_idx].type`. Issues the primary
    // `Call(~MemberType, &this->field)` and, since member subobjects
    // are themselves complete objects (their virtual bases are owned
    // by the member, not by the enclosing class), follows up with one
    // call per virtual base in reverse construction order.
    IrNodePtr emit_member_dtor_call(Variable* this_var, Class* cls, std::size_t field_idx, Function* member_dtor);

    // #1012 — the array-member twin: destroy every element of a
    // class-typed array member in reverse index order. Null when the
    // element type has no destructor.
    // #3171 — `progress_owner` set: each element's destruction is
    // guarded by its #696 progress mark at `progress_base + flat`.
    Variable* element_counter(Function& fn, const Node& src);
    IrNodePtr counter_value(Variable* n, const Node& src);
    IrNodePtr with_counter(BinOp op, Variable* n, std::size_t k, const Node& src);
    IrNodePtr step_counter(UnOp op, Variable* n, const Node& src);
    IrNodePtr element_at(const std::function<IrNodePtr()>& array, Variable* n, const Node& src);
    IrNodePtr destroy_elements_in_loop(const std::function<IrNodePtr()>& array, TypePtr type, Variable* n,
                                       std::size_t from, const Node& src);
    IrNodePtr build_elements_in_loop(Function& fn, const std::function<IrNodePtr()>& array, TypePtr type,
                                     const std::function<IrNodePtr(Variable*)>& one, const Node& src);
    static bool builds_elements_in_loop(const IrNode& stmt);
    IrNodePtr emit_member_array_dtor_calls(Function& fn, Variable* this_var, Class* cls,
                                           std::size_t field_idx,
                                           Variable* progress_owner = nullptr,
                                           std::size_t progress_base = 0);
    // #3171 — the statements under `stmt` (Blocks descended, never an
    // expression) that construct one element of `this`'s array member
    // at `slot`: a constructor `Call` on its address, or an `Assign` to
    // it. Appends (statement, row-major flat index).
    void collect_member_element_inits(
        IrNode& stmt, Variable* this_var, Class* cls, std::size_t slot,
        std::vector<std::pair<IrNode*, std::size_t>>& out);

    // Common helper: emit `Call(~T)` on the complete object. (#2300
    // T7d-3 review r1 F1: the complete-object destructor destroys T's
    // virtual bases itself — `append_member_destruction_to_dtors` —
    // so this site no longer emits a `Call(~V)` per virtual base.)
    // `lv_factory` builds the addressee. Returns an ExprStmt.
    template <typename Factory>
    IrNodePtr build_complete_destruction(Class* obj_cls, TypePtr obj_type,
                                          Function* primary_dtor,
                                          Factory lv_factory,
                                          const Node& src) {
        (void)obj_cls;
        auto seq = make_node(IrKind::Block, src);
        auto emit = [&](IrNodePtr lvalue, TypePtr lv_type, Function* d) {
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(lv_type);
            addr->children.push_back(std::move(lvalue));
            auto call = make_node(IrKind::Call, src);
            call->callee = d;
            call->type = module_->types.void_t();
            call->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, src);
            stmt->children.push_back(std::move(call));
            seq->children.push_back(std::move(stmt));
        };
        // The complete-object destructor: receives `&local` directly.
        emit(lv_factory(), obj_type, primary_dtor);
        if (seq->children.size() == 1) {
            return std::move(seq->children.front());
        }
        return seq;
    }

    // #2300 T7d-3 — stamp every vbase-slot `FieldAccess` of class `cls`
    // on `*this` in `n` as an access to a COMPLETE object (`bool_value`):
    // the static offset, for a block only a most-derived constructor /
    // destructor runs (`if (__most_derived)`), where the vptrs are not
    // (yet, or any more) the object's.
    static void stamp_complete_vbase_slots(IrNode& n, const Class* cls);

    // Locate the destructor for a class. Prefers the class's own dtor
    // (user-defined or implicit-synthesised); falls back to inherited
    // — but every class gets its own implicit dtor synthesised before
    // this is called, so inherited fallback should never trigger.
    static Function* find_dtor(Class* cls);

    // =========================================================================
    // Phase D — static_assert collection (after bodies are lowered so
    // the conditions can reference fully-lowered functions / classes).
    // =========================================================================

    void collect_static_asserts(const Node& n, Scope* scope);

    // =========================================================================
    // Phase C — bodies
    // =========================================================================

    void lower_bodies();

    void bind_callsites_in_body(const Node& root);

    // Build a Block holding one `Assign(FieldAccess(*this, idx), expr)`
    // ExprStmt per `MemInit(field_name, ArgList(expr))` in the
    // ctor's mem-init-list. Mem-inits that name a base class (rather
    // than a data member) are skipped — base-class ctor delegation
    // isn't wired up yet; the body still runs but inherited subobject
    // init falls back to default_value (a known gap, separate fix).
    IrNodePtr build_ctor_mem_init_prologue(const Node& mem_init_list, const Function& fn);

    void seed_param_var_map(Function& fn, const Node& fn_ast);

    // =========================================================================
    // Type lowering
    // =========================================================================

    std::int64_t sizeof_of_type(TypePtr t) const;

    TypePtr lower_type(const Node& t);
    TypePtr reflection_info_type();
    // An enumerator value's IR type (its enum's storage; lower_expr.cpp).
    TypePtr enumerator_type(const Declaration& d, std::int64_t value);
    // The enumerator `d` as a value at `src`, whichever way it is named
    // (`v`, `S::v`, `x.v`). No value (an initialiser that does not fold)
    // is a Placeholder, never a 0 (#1607).
    IrNodePtr enumerator_constant(const Declaration& d, const Node& src);
    // #2300 T3 / #2314 — the IR type of an enumeration (`ed` its
    // EnumDecl): its STORAGE kind (`semantics::enum_underlying_type`, the
    // target ABI's choice for one with no fixed type), decorated with its
    // [conv.prom]/3 promotion (`semantics::enum_promotion_type`, by the
    // value range) when the two differ (`TypeArena::unfixed_enum_t`), so
    // the ONE promotion rule (arith_conv.h) promotes an `enum { a = 1 }`
    // operand to `int` though it is stored in `unsigned int`. Null when
    // the values do not fold (the caller keeps its own fallback).
    TypePtr enum_ir_type(const Node& ed);
    bool is_std_byte_enum(const Node& ed) const;
    // T2 (#2300) — the IR types of literals and of the target's library
    // typedefs, each through the ONE semantics rule on the module's
    // target (lower_expr.cpp): `const_int_type` the first signed kind of
    // int / long / long long holding a value (an enumerator whose
    // underlying type does not fold); `literal_type` an IntegerLit /
    // FloatLit / CharLit / StringLit element ([lex.icon]/3, [lex.fcon]/1,
    // [lex.ccon]; null for a user-defined literal);
    // `character_literal_type` a character literal / string element;
    // `size_t_ir_type` `std::size_t` ([expr.sizeof]/6).
    TypePtr const_int_type(std::int64_t value);
    TypePtr literal_type(const Node& lit);
    TypePtr character_literal_type(const Node& lit);
    TypePtr size_t_ir_type() {
        return module_->types.int_t(module_->target.info.size_type);
    }
    TypePtr lower_type_impl(const Node& t);
    // The IR type of a DECLARATOR whose type node is an `ArrayType`
    // with NO bound child — `int a[] = {…}`, `char s[] = "hi"`,
    // `extern const T a[];`. `lower_type` answers null for those (it
    // needs the second child), so every route that meets the shape
    // used to invent its own recovery or drop the declaration
    // entirely: `lower_var_decl` had two inline blocks for the local
    // case, and `collect_globals` simply `return`ed on a null type,
    // which is why a namespace-scope `static const std::uint8_t
    // kBlob[]` had no `GlobalVar` at all and every `kBlob[i]` lowered
    // to `Placeholder "subscript: base has no type"`.
    //
    // ONE answer for all of them: the bound comes from the
    // initialiser ([dcl.array]/7 — the element count; [dcl.init.
    // string]/1 — the literal's code units plus its null), and with
    // NO initialiser the array is INCOMPLETE, whose ELEMENT type is
    // still known: a zero-extent `Array` so `a[i]` and `&a[i]` type,
    // exactly as `extern int x;` already gets a typed `GlobalVar`
    // with no storage. Returns null when `t` is not a bound-less
    // `ArrayType` or its element type does not lower.
    TypePtr deduced_array_type(const Node& t, const Node* init);
    TypePtr lower_referred_type(const Node& t);
    // #1283 gap 4a — the INHERITED half of `Cls<args>::member_type`.
    // `lower_type_impl`'s QualifiedName arm resolves the leaf either
    // in the instance's class scope or, when no instance exists, in
    // the matched partial specialisation's BODY. Neither sees a
    // member the spec inherits: `tuple_element<I, tuple<Head,
    // Tail...>> : tuple_element<I - 1, tuple<Tail...>>` declares
    // `type` in NO body at all — only the `<0, …>` spec does — so
    // `typename tuple_element<1, tuple<int,int,int>>::type` (the
    // pointee of std::get<1>'s return type) had no type and the
    // reference around it became the `(Reference ?)` half-type C2
    // (#1283) is removing.
    //
    // Given the matched spec's ClassDecl and the picker's bindings,
    // substitute each BaseSpec's type with them and re-enter
    // `lower_type` on the synthetic `<substituted base>::leaf` —
    // which re-runs the whole arm (instance scope first, then the
    // spec fallback, then this walk again), so an arbitrarily deep
    // recursive chain resolves. Own members HIDE inherited ones, so
    // the caller must have missed in the body first.
    // `qn_base_chase_depth_` bounds it: the synthetic nodes are
    // fresh addresses every hop, so `lower_type`'s (node, scope)
    // occurs-check cannot see the cycle.
    TypePtr member_alias_through_bases(const Node& spec_class_decl,
                                       const SubstitutionMap& mapping,
                                       const SubstitutionPackMap& packs,
                                       std::string_view leaf);
    int qn_base_chase_depth_ = 0;
    // [dcl.fct]/5 parameter type adjustment: a parameter declared as
    // `T a[N]` (or `T a[]`) has type `T*`. The caller side already
    // decays the argument (`&arr[0]`), so leaving the callee's slot
    // typed `Array` made every use of the parameter — subscript
    // above all — look for array storage in what is really a pointer
    // ("Subscript base isn't an array value", #586). Applied to
    // parameter slots only: `int (&a)[3]` is a Reference and stays
    // one, and array MEMBERS/locals keep their array type.
    //
    // The unsized spelling `T a[]` is a parameter-only shape:
    // `lower_type` declines an ArrayType with no bound child (it has
    // no extent to model), so the pointee is lowered from the
    // element node directly. Doing it here rather than in
    // `lower_type` keeps a bound-less array type null everywhere it
    // really is incomplete (`extern T a[];`).
    TypePtr lower_param_type(const Node& t) {
        if (t.kind == NodeKind::ArrayType
            && t.children.size() == 1
            && t.children[0]) {
            if (TypePtr elem = lower_type(*t.children[0])) {
                return module_->types.pointer_to(elem);
            }
            return nullptr;
        }
        TypePtr lowered = lower_type(t);
        if (lowered && lowered->kind == TypeKind::Array
            && lowered->array.elem) {
            return module_->types.pointer_to(lowered->array.elem);
        }
        // `int f(F e)` for `using F = int(int);`: a pointer to the function. The `int e(int)` of a list is one already.
        if (lowered && lowered->kind == TypeKind::Function) return module_->types.pointer_to(lowered);
        return lowered;
    }
    // Mark every node reachable from `n` as eligible for the
    // lower_type cache. Called once per persistent AST tree at
    // the start of `lower()` — the root AST and each instance
    // tree from the registry. Subsequent `lower_type` calls
    // cache results only for nodes in this set.
    void mark_lower_type_cache_eligible(const Node& n);

    // #1049 A4 -- `canonical::ir_fill()`: fill a TemplateId's missing
    // trailing args from the head template's parameter defaults
    // (`equal_to<>` -> `equal_to<void>`) so the spelling matches the
    // instance the batch instantiator stored under the
    // defaults-filled name. The old `template_decl_of_head` helper
    // that found the primary was `Contract::FillHead::LeafTypeDecl`,
    // retired by A9e onto the engine's one primary lookup.
    bool canonicalize_template_id_with_defaults(const Node& tid, std::string& out);

    bool canonicalize_template_id(const Node& tid, std::string& out);
    bool canonicalize_template_id(const Node& tid, std::string& out, bool preserve_ns);

    // Like `canonicalize_template_id` but recursively DROPS any
    // template-argument the instantiator synthesised from a parameter
    // default (`template_arg_is_default_filled`). Produces the
    // "minimal" canonical (`queue<int, deque<int>>`) regardless of
    // whether `build_mapping` already mutated the AST to its fully
    // defaulted form (`queue<int, deque<int, allocator<int>>>`). Used
    // as a fallback when the regular canonical misses the registry —
    // see CB-167. Returns false if the head shape can't be spelled.
    bool canonicalize_template_id_strip_filled(const Node& tid,
                                               std::string& out);
    bool spell_arg_strip_filled(const Node& a, std::string& out);

    bool spell_arg(const Node& a, std::string& out);

    const Declaration* resolve_class_decl(const Node& name);

    // =========================================================================
    // Statement / expression lowering
    // =========================================================================

    // Walk `cond` and replace each `NameRef` whose `resolved_decl`
    // is a `DeclKind::Variable` with `is_constexpr` set by a deep
    // copy of the initializer expression. Used to pre-fold local
    // constexpr references inside in-body `static_assert`
    // conditions — compile-time evaluation runs outside the
    // function's flow, so a `VarRef` to a runtime local would read
    // an uninitialised slot. The substitution is shallow on the
    // initializer side: if the initializer itself references
    // further constexpr locals, we recurse after the replacement.
    void substitute_constexpr_locals(Node& cond);
    // Visited-set guard prevents runaway recursion when a constexpr
    // local's initializer references another (already-being-expanded)
    // constexpr local — e.g. `constexpr auto begin = sv.begin();
    // static_assert(*begin == 'a');` where the chain through `sv`'s
    // init repeatedly re-enters through the same Declaration*.
    void substitute_constexpr_locals_impl(Node& cond, std::unordered_set<const Declaration*>& in_progress);
    // The value of `T v = init;`, written as an expression: `init` converted to `T`, where the two types differ.
    NodePtr value_of_declared_type(const Node& type, const Node& init, NodePtr value);

    IrNodePtr lower_stmt(const Node& n);

    IrNodePtr lower_block(const Node& n);

    IrNodePtr lower_if(const Node& n);

    // Wrap a class-typed condition in a call to its `operator bool()`
    // when one exists. Used by If / While / Ternary cond / `!opt`
    // contexts so `if (opt)` invokes `opt.operator bool()` instead
    // of feeding the raw struct value into `to_bool`. CB-101.
    IrNodePtr contextual_to_bool(IrNodePtr cond, const Node& src);

    // The `switch` counterpart of `contextual_to_bool`: wrap a
    // class-typed subject in a call to its unique implicit conversion
    // to an integral type ([stmt.switch]/2). #587.
    IrNodePtr contextual_to_integral(IrNodePtr subj, const Node& src);

    IrNodePtr lower_while(const Node& n);

    // `do <body> while (<cond>);` — AST child order is [body, cond],
    // the IR's is [cond, body] (shared with `While`).
    IrNodePtr lower_do(const Node& n);

    IrNodePtr lower_for(const Node& n);

    // `switch (e) { case k: … default: … }` — lowered onto the
    // existing Goto/Label primitives (there is no `Switch` IR kind).
    // Shape:
    //     Block {
    //       <init-stmt?>                       // C++17 `switch (i; e)`
    //       ExprStmt(Materialize(e))           // subject temp, evaluated once
    //       If(tmp == k1) Goto __case_K_1;     // dispatch chain, in
    //       If(tmp == k2) Goto __case_K_2;     // source order
    //       Goto __default_K / __switch_end_K; // no match
    //       Label __case_K_1; <stmts…>         // body, flat — fallthrough
    //       Label __default_K; <stmts…>        // is just "keep going"
    //       Label __switch_end_K;
    //     }
    // The interpreter's Block evaluator resumes at a matching Label
    // among its OWN children (cps_interp.cpp `unwind_one`/FScope),
    // which is why the parser's flat case-label layout is spliced in
    // as-is rather than nested per case.
    //
    // A `case` buried in an inner block or loop (Duff's device) is
    // collected too (#587): pass 1 mints its label, parks the name in
    // `nested_case_labels_`, and `lower_stmt` emits the Label when it
    // walks into the nesting statement. The jump itself relies on
    // `push_goto_entry` (cps_interp.cpp), which descends into a nested
    // block / loop body / if branch and pushes the frames the
    // enclosing statements would have pushed, so the loop advances
    // normally once the entered body finishes. NOT collected: a case
    // inside a nested `switch` (it belongs to that one) or inside a
    // `try` (jumping into a try block is ill-formed) — the latter
    // still reaches `lower_stmt`'s Placeholder arm, i.e. fails loudly
    // at run time rather than silently falling to `default:`.
    IrNodePtr lower_switch(const Node& n);

    // Break / continue / return jump nodes are emitted bare. RAII
    // cleanup for any frames they unwind through is handled at
    // runtime: each Block on the propagation path runs its own
    // `cleanup` before passing the flow status up. The lowerer no
    // longer needs to know which frames a jump traverses.
    IrNodePtr lower_break(const Node& n);

    IrNodePtr lower_continue(const Node& n);

    // `goto LABEL ;` → IrKind::Goto with `label_name` set. The AST
    // shape is `GotoStmt(NameRef LABEL)`. If the label child is
    // missing or shaped wrong we still emit a Goto with an empty
    // label name — the interpreter never matches it and propagates
    // out of every Block, terminating evaluation with a clean
    // "label not found" diagnostic at the top.
    IrNodePtr lower_goto(const Node& n);

    // `LABEL: stmt` → IrKind::Label with `label_name` set and the
    // wrapped statement as its child. AST shape is
    // `LabelStmt(NameRef LABEL, Stmt body)`. Executing the Label at
    // runtime simply runs `body`; the label itself is a marker the
    // enclosing Block targets when dispatching a Goto.
    IrNodePtr lower_label(const Node& n);

    // Append one lowered statement to a Block's child list, splitting
    // a chain of labels on the same statement (`c: d: stmt;`) into
    // SIBLING Labels: the outer names become bare markers and the
    // innermost one keeps the body. The interpreter's Goto resume
    // scan (cps_interp.cpp `unwind_one`, Ctrl::FScope) only matches a
    // Label among a Block's DIRECT children, so a label nested inside
    // another Label was invisible and `goto d` escaped the whole
    // function. #575.
    void append_stmt_flattening_labels(std::vector<IrNodePtr>& out,
                                       IrNodePtr stmt);

    // Strip top-level Reference from a catch-clause type so the
    // host-side matcher compares against the bare underlying type.
    // `catch (const T&)` matches the same set of thrown objects as
    // `catch (T)`; the cv-qualifier doesn't survive `lower_type`
    // either (we don't model cv on IR types yet).
    TypePtr unwrap_for_match(TypePtr t) const;

    // Resolve the Class* a catch-type refers to so the runtime can
    // walk the is-public-base-of relation. For `catch (Base& b)`
    // the unwrapped type is `Struct(Base)`; for `catch (Base* b)`
    // it's `Pointer(Struct(Base))` and we still want Base's Class*.
    Class* class_of_catch_type(const TypePtr& t) const;

    IrNodePtr lower_try(const Node& n);

    IrNodePtr lower_catch_clause(const Node& n);

    IrNodePtr lower_for_init(const Node& n);

    IrNodePtr lower_return(const Node& n);

    // C++26 / P2900 (C2) — wrap a freshly-built `Return` IR node
    // with post-condition checks. No-op when the current function
    // has no `post` clauses. For result-name (`post(r: cond)`)
    // forms, captures the return value into a synthetic local
    // `__post_result` and maps `r`'s Declaration to it via
    // `var_map_` before lowering the cond.
    IrNodePtr wrap_return_with_post_checks(IrNodePtr ret_node,
                                             const Node& n);

    // C++26 / P2900 P12 — render a contract predicate AST to a
    // human-readable source-like string for the violation handler's
    // `comment` slot. Best-effort: covers the common Expr shapes
    // (literals, names, member access, binary / unary / call), and
    // falls back to a placeholder for anything fancier. Stashed on
    // the ContractCheck IR node's `text` slot; the tree-interp
    // hands it to `__cpp_contracts_invoke` as the comment arg.
    std::string render_contract_predicate(const Node& n);

    // Build the complete destruction sequence for a class-typed
    // local. The local is the most-derived object of its scope, so
    // after `Call(~T)` we emit one `Call(~V)` per virtual base
    // subobject in reverse construction order. Returns null when
    // the local has no resolvable dtor — implicit-dtor synthesis
    // populates one for every class, so a null here points at a
    // synthesis miss.
    IrNodePtr emit_local_dtor_call(Variable* local, const Node& src);
    // `guarded`, with `cleanup` run when an exception leaves it: a Try
    // whose one Catch is a landing-pad cleanup (ir.h, #3207).
    IrNodePtr guard_with_unwind_cleanup(IrNodePtr guarded, IrNodePtr cleanup,
                                        const Node& src);

    // #652 — lower the controlling expression of an `if` / `while` /
    // `for` / `do` as its own full-expression: class temporaries born
    // while evaluating it die once its value is known, before the
    // branch or the loop body runs. See the definition (lower_stmt.cpp)
    // for the emitted shape.
    IrNodePtr lower_condition(const Node& cond_ast);

    // #640 — wrap a block-scope `static`/`thread_local` declaration in
    // a run-once guard and register its program-exit destruction. See
    // the definition (lower_stmt.cpp) for the emitted shape.
    // `init_temps` (#2175) is EVERY temporary slot minted while the
    // declaration was lowered, whatever frame (if any) it joined.
    IrNodePtr wrap_static_local_once(IrNodePtr decl,
                                     std::vector<Variable*> decl_locals,
                                     std::vector<Variable*> init_temps,
                                     const Node& src,
                                     bool has_static,
                                     bool has_thread_local);

    // Is the innermost element of `arr_type` a class whose
    // destruction actually runs code? Gate for the element-wise
    // unrolling below — see the definition for why `find_dtor`
    // alone can't answer it (#629).
    bool array_element_needs_dtor_call(TypePtr arr_type);
    // #787 — innermost element class has `nsdmi_ctor_owned` set.
    bool array_elem_nsdmi_ctor_owned(TypePtr arr_type);

    // Append reverse-order per-element destruction for an
    // array-typed lvalue to `seq`; recurses through nested
    // dimensions (#629).
    void emit_array_dtor_calls(IrNode& seq, const IrNode& base_lvalue, TypePtr arr_type, const Node& src, Variable* owner = nullptr, std::size_t linear_base = 0);

    // [except.ctor]/2 (#696) — construction-progress bookkeeping.
    // `mark_ctor_progress` stamps a just-emitted constructor-call
    // statement as "this completes slot (owner, index)" and remembers
    // the pair; `guard_ctor_progress` stamps the matching destruction
    // statement so the interpreter skips it unless the mark was
    // reached, and does nothing when no ctor call was ever emitted for
    // that slot (aggregate / trivially-initialised elements stay
    // unconditionally destroyed, as before).
    void mark_ctor_progress(IrNode& stmt, Variable* owner, std::size_t index);
    void guard_ctor_progress(IrNode& stmt, Variable* owner, std::size_t index);
    // #1184 — the same bookkeeping for a full-expression TEMPORARY,
    // whose construction is an EXPRESSION and so carries no statement
    // to stamp. `note_ctor_built_temp` stamps, in the just-built
    // full-expression, EVERY node that FILLS `v` — a `Construct` that
    // calls a constructor into it (`callee` non-null) or a
    // `Materialize` — with the same mark, so the
    // `emit_local_dtor_call` that follows guards its dtor and the
    // interpreter arms the slot at the fill's own continuation
    // (`KConstructFinish` / `KMaterialize`), neither of which an
    // exception out of the constructor ever reaches. A slot filled any
    // other way (an aggregate `Construct`, a bare ctor `Call`, a store
    // sequence) is left unstamped and stays unconditionally destroyed,
    // exactly as before — the guard is one-sided by construction.
    // The whole set of roots the slot's full-expression spans must be
    // scanned in ONE call: an unstampable fill in a later statement has
    // to be able to veto a stampable one seen earlier.
    void note_ctor_built_temps(IrNode* const* first, IrNode* const* last,
                               Variable* v);
    // [class.temporary]/6 — a namespace-scope or default member
    // initializer that is an aggregate `Construct` (`RA ra{S(9), 1};`
    // with `struct RA { const S& r; int k; };`): the temporaries its
    // reference members bind get `lives_with_declaration`, as a block-
    // scope declaration's do (`extend_aggregate_reference_member_temps`),
    // so the initializer's frame keeps them alive; returned so the caller
    // can give a GLOBAL's static storage (one object, so one slot). A
    // global's live as long as the object; a default member
    // initializer's until the constructor exits (g++ and clang), which
    // cpplet does not model yet: not destroyed early, but their storage
    // is still the evaluation's (no shared static slot — a nested
    // construction would overwrite it silently).
    static std::vector<Variable*> extend_aggregate_init_reference_temps(
        const IrNode& init);
    // [dcl.init.list]/6 — the same for the arrays of the `initializer_list`
    // objects `init` initialises, a declared one or an init-capture.
    static std::vector<Variable*> extend_list_init_arrays(const IrNode& init);
    // The temporaries that live as long as the reference `init` initialises
    // ([class.temporary]/6): the one it binds and, where that is an aggregate,
    // those its own elements bind. A temporary follows what ends after it.
    static std::vector<Variable*> extend_reference_init_temps(const IrNode* init);
    // Whether the element of type `type` that `value` initialises extends the
    // life of a temporary, when its object is a declared one: added to `temps`.
    static bool element_extends_temps(const IrNode& value, TypePtr type,
                                      std::vector<Variable*>* temps = nullptr);
    // The temporaries the default member initializers of omitted elements bind,
    // of every aggregate built so far. `N n = N{3};` declares the object the
    // prvalue initialises, so those of `init` live as long as `n`.
    std::unordered_set<const Variable*> omitted_element_temps_;
    void extend_omitted_element_temps(const IrNode& init);
    // The exit-time destruction of the temporaries that live as long as a
    // namespace-scope variable, to be filed behind the variable's own
    // (`lower_global_dtors`).
    std::vector<Module::StaticLocalDtor> extended_temp_dtors_;
    // The destruction of the arrays behind the `initializer_list` arguments of
    // the global initialiser being lowered, in creation order: they end with it.
    std::vector<std::pair<const GlobalVar*, IrNodePtr>> global_list_arg_dtors_;
    // Appends to `ends` the ends of the temporaries `temps` (the last made
    // first) of `init`, the initializer of an array behind a list at namespace
    // scope. The array is made in an evaluation of its own, so they become
    // static; one in an arm of a conditional ends if the arm ran.
    void end_list_array_temps(IrNode& init, const std::vector<Variable*>& temps,
                              const Node& at, std::vector<IrNodePtr>& ends);
    // `~T` for every element of the hidden array `arr` of a global's list, the
    // last first; null when the elements need none.
    IrNodePtr destroy_global_list_array(GlobalVar& arr, const Node& at);
    void note_ctor_built_temp(IrNode& root, Variable* v);
    // #1050 B7 / #1184 — THE closer: the ONE place a closed frame's
    // temporaries become destructor calls, so the stamping above and the
    // emission can never drift apart. Every frame-closing site
    // (`FullExprFrame::close_around` / `::close_scope`,
    // `SpanFrame::close`, `lower_condition`, the for-increment) calls
    // it instead of `emit_local_dtor_call` directly.
    std::vector<IrNodePtr> emit_frame_temp_dtors(
        const std::vector<Variable*>& temps,
        IrNode* const* roots_first, IrNode* const* roots_last,
        const Node& src, std::vector<Variable*>* kept = nullptr);
    bool mark_whole_array(IrNode* const* roots_first, IrNode* const* roots_last, const Variable* v);
    // The array Variable an element lvalue is rooted at, or null when
    // the chain does not bottom out in an array-typed local.
    static Variable* array_lvalue_owner(const IrNode& base_lvalue);
    // Flat innermost-element count of an (possibly multidimensional)
    // array type — the stride of one outer slot in that index space.
    static std::size_t array_flat_len(TypePtr t);

    IrNodePtr lower_expr_stmt(const Node& n);

    // A coroutine suspension inside a full-expression (lower_suspend.cpp).
    // `lower_suspended_call`: an `await_resume()` call with its suspend
    // protocol attached (lower_coroutines.cpp, `place_suspends`).
    // `split_suspended_stmt`: the statement that holds one, taken apart so
    // that the resume label is a statement of a list. `lower_temporaries_end`:
    // the end of the temporaries of the full-expression `group`, filled in by
    // `finish_suspensions` once the whole body is lowered.
    struct SuspendSplitter;
    IrNodePtr lower_suspended_call(const Node& n);
    IrNodePtr split_suspended_stmt(IrNodePtr stmt, std::string_view group, const Node& n);
    IrNodePtr lower_temporaries_end(std::string_view group, const Node& n);
    static bool names_temporaries(std::string_view member);
    void finish_suspensions(IrNode& body);
    // The end of a spilled local, with the temporaries it extends behind it;
    // of the object alone.
    IrNodePtr lower_spilled_local_end(const Node& place_n, const Node& n);
    IrNodePtr lower_spilled_object_end(const Node& place_n, const Node& n);

    // The temporaries a coroutine local extends: they live in the frame with
    // it, as the group `group`, and `ends` destroys them, last built first.
    struct ExtendedTemps {
        std::string_view group;
        std::vector<Variable*> vars;
        std::vector<IrNodePtr> ends;
    };
    ExtendedTemps extended_temps_;   // of the statement being lowered
    void choose_extended_temps(const IrNode& out, const Node& vd, bool static_decl);
    // `built` initialises an aggregate (`obj`, or the value it yields) from a
    // parenthesised list: what the members bind ends with the full-expression.
    static void keep_paren_bound_temps_short(const IrNode& built, const Variable* obj);
    void take_extended_temps(IrNode& decl, const Node& vd, std::string_view member,
                             std::size_t locals_before);
    // `__temps_<member>`; empty when the frame has no such group (the local
    // extends nothing), or outside a coroutine's resume function.
    std::string_view extended_temps_group(std::string_view member);
    Variable* coroutine_frame_param() const;

    IrNodePtr lower_throw(const Node& n);

    // Append per-element assignment IR for an array-typed lvalue prefix
    // `lhs_prefix` (e.g. `Subscript(VarRef(v), k)`). When `elem_ast` is
    // itself an `InitList` and `elem_type` is an array, recurse —
    // emits nested `Subscript(Subscript(v, k), j) = e_kj` for 2D / N-D
    // C-array brace-init like `int a[2][3] = {{1,2,3},{4,5,6}};`.
    // Otherwise builds an `Assign(lhs_prefix, lower_expr(elem_ast))`
    // ExprStmt.
    void emit_array_assigns(IrNode& block, const Node& elem_ast, IrNodePtr lhs_prefix, TypePtr elem_type, const Node& src,
                            const Node* decl = nullptr);
    // [dcl.init.aggr]/16 — brace elision. The initializer-clauses of
    // `list` from `pos` on initialise the elements of the array
    // `arr_type` designated by `lhs`, in order; an element that is itself
    // an array, given a clause that is neither a braced list nor (for a
    // character array) a string literal, takes as many clauses as it has
    // elements, recursively. Advances `pos`; returns how many elements of
    // `arr_type` it reached. The unreached tail of an ELIDED sub-array
    // is value-initialised here (a class element's default constructor,
    // `emit_array_default_ctors`); the caller owns the tail of
    // `arr_type` itself. `linear_base`: the flat index of `lhs`'s first
    // element in the declared object (the #696 progress stamps). `decl`:
    // the declaration of the array, or its type, in this and the next ones.
    std::size_t emit_array_elements(IrNode& block, const Node& list,
                                    std::size_t& pos, const IrNode& lhs,
                                    TypePtr arr_type, const Node& src,
                                    std::size_t linear_base = 0, const Node* decl = nullptr);
    // The object of the class of `elem` that `{x}` holds; null for any other list.
    IrNodePtr lower_object_in_list(const Node& list, TypePtr elem);
    // The same walk building the array's VALUE (a namespace-scope
    // array's initialiser, an aggregate `Construct` per array level).
    // Every element no clause reaches is value-initialised in the value
    // too: a class element by its default constructor
    // (`build_global_ctor_construct`), at every depth — a loud
    // Placeholder where that cannot be built, never a silent zero.
    IrNodePtr build_array_value(const Node& list, std::size_t& pos,
                                TypePtr arr_type, const Node& src, const Node* decl = nullptr);
    // Does `clause` initialise an element of type `elem` by itself, or
    // does brace elision spread it over `elem`'s elements?
    static bool clause_elides_into(const Node& clause, TypePtr elem);

    // #2383 — [dcl.init.aggr]/16 brace elision into a CLASS
    // subaggregate (`S a[2] = {1, 2, 3, 4};`, `struct H { int a[2]; int
    // n; } h{1, 2};`). The array walks above elide into array elements
    // only; every route that decomposes a class (the value builder
    // `lower_class_construct`, the block builder
    // `emit_class_aggregate_assigns`, the namespace-scope / NSDMI array
    // value) consumes ONE clause per member. So the braces are restored
    // in the tree instead, once, before any route reads it:
    // `normalize_brace_elision` regroups `list`'s clauses (the very
    // nodes, moved — never copies) into the fully braced form it means
    // against `target` (an array or an aggregate class), recursing into
    // braced sub-lists. It rewrites only when an elision crosses a
    // class boundary — into a class element, or into an array member of
    // a class other than the sole-array-member shape the routes already
    // elide — and changes nothing when any part is undecidable (a
    // designator, an untyped clause, a subaggregate with virtual bases
    // or a union, excess clauses), leaving today's lowering in charge.
    void normalize_brace_elision(const Node& list, TypePtr target);
    // The extent of `T a[] = {…}` with brace elision: the number of
    // elements the list's clauses fill (#2383). 0 when undecidable.
    std::size_t elided_array_extent(const Node& list, TypePtr elem);
    struct ElisionGroup {
        std::size_t index = 0;               // a clause of the list
        bool synth = false;                  // a group elision opened
        std::vector<ElisionGroup> kids;      // synth: its clauses;
                                             // braced leaf: its plan
    };
    enum class ElideAnswer { Yes, No, Unsupported };
    ElideAnswer clause_elides_into_class(const Node& clause, TypePtr elem);
    bool elision_class_elements(Class* c, std::vector<TypePtr>& out);
    bool plan_brace_elision(const Node& list, std::size_t& pos,
                            TypePtr target, bool whole_list,
                            std::vector<ElisionGroup>& out, bool& needed,
                            int depth);
    void apply_brace_elision(Node& list,
                             const std::vector<ElisionGroup>& plan);

    // #1205 — the two emitters of the ONE [dcl.init.string] leg.
    // `is_string_lit_array_init` is their shared gate and
    // `string_lit_array_cells` their shared decoder, so the statement
    // route and the value route cannot drift.
    //
    // Statement form: append `Subscript(<lvalue>, k) = <unit k>`
    // ExprStmts for every element of the array, cloning `lvalue`
    // (a `VarRef`, a `FieldAccess`, a `Subscript` chain) per element.
    void emit_string_lit_array_init(IrNode& block, const Node& lit,
                                    const IrNode& lvalue,
                                    TypePtr array_type, const Node& src);
    // Value form: the `Construct` value list (`class_ref == nullptr`)
    // the prvalue and namespace-scope routes store, one `IntConst`
    // child per element.
    IrNodePtr build_string_lit_array_value(const Node& lit,
                                           TypePtr array_type);
    bool array_lvalue_flat_index(const IrNode& lvalue, std::size_t& out);  // #705

    // Per-element default/value-initialisation of an array-of-class
    // slot ([dcl.init]/general: every element is default- resp.
    // value-initialised, i.e. the element class's default ctor runs
    // once per element). `base_lvalue` is the ARRAY's lvalue —
    // `VarRef(arr)` at the top level, an outer `Subscript` chain for
    // an inner dimension — and slots `[first, size)` get the call, so
    // an explicit brace list covering the leading slots is not
    // overwritten. Recurses through nested array dimensions. Returns
    // true when at least one ctor call was emitted (#629).
    bool emit_array_default_ctors(IrNode& block, const IrNode& base_lvalue, TypePtr arr_type, std::size_t first, const Node& src, std::size_t linear_base = 0, bool default_init = false);

    // An empty list the lowerer synthesises rather than reads from the
    // parse tree, at the place of `src`: the `InitList` of "value-initialise
    // this slot", the `MemInitList` of a constructor that has none. IR nodes
    // and Variables keep a back-pointer to their source `Node`, which is
    // read after the function that made them has returned (#3551), so the
    // node belongs to the module (`own_synth_node`) and never to the stack.
    const Node& synth_empty_node(NodeKind kind, const Node& src);

    // Same contract, one level lower: hand ANY lowerer-built AST node
    // to the arena and get back a reference that stays valid for the
    // rest of lowering. Every rewrite that recurses through a
    // synthesised source node has to route it through here — a
    // stack-local `unique_ptr<Node>` dies when the rewrite returns
    // while the IR it produced keeps `ast_back` pointing at it, and
    // the freed address can be handed to a later `Node` (the
    // node-pointer-keyed maps — `lower_type` cache, `class_ast_to_ir_`
    // — would then alias). #440.
    const Node& own_synth_node(NodePtr n);
    // (The storage is `Module::synth_ast_nodes` — these nodes outlive
    // the Lowerer by contract, #1398 (B).)

    IrNodePtr lower_var_decl(const Node& n);

    // Build the unrolled IR for `T name = { e0, e1, … };` or the
    // designated form `{ .a = …, .b = … }` against a class type:
    //
    //   Block {
    //     VarDecl name (Struct T)             ← default-init
    //     Assign FieldAccess(name, 0) = e0
    //     Assign FieldAccess(name, 1) = e1
    //     …
    //   }
    //
    // For designators, the field index comes from the class's own
    // data members (looked up by name). For positional elements, the
    // index walks the class's own data members in source order.
    // Returns null if anything looks unhandled — caller falls back
    // to the regular var-decl lowering (which emits a placeholder).
    // Ctor selection — thin delegates into callable_select (#471);
    // scoring, arity windows and the policy docs live there. The
    // arity overload matches exact arity only; the type-scored
    // overload applies the default-arg window + per-arg scoring.
    Function* pick_constructor(Class* cls, std::size_t arg_count);
    Function* pick_constructor(Class* cls, const std::vector<TypePtr>& arg_types);
    // The reference that `decl` declares, `ref_t`, binds what a conversion function of the class
    // of `init` returns, if one gives such an lvalue ([dcl.init.ref]/5.1.2,
    // `conversion_to_reference`): the call of it, or `init`. `written`: the type, not from `decl`.
    IrNodePtr convert_to_lvalue_of(IrNodePtr init, TypePtr ref_t, const Node& decl,
                                   ConvInit init_ctx, const Node& init_ast, const Node* written = nullptr);
    // wave-d10 — a declared reference to a CLASS `T1` (`ref_t`, the
    // variable's type) initialised from an object of a class `T2` that is
    // not reference-related to it (neither `T1` nor a base or a derived
    // class of it) binds the materialised RESULT of a user-defined
    // conversion, never the source object: [dcl.init.ref]/5.3.2 first — a
    // conversion function of `T2` yielding an rvalue of `T1` (`operator
    // S() const`; the lvalue-yielding /5.1.2 one is the caller's
    // `apply_user_conversion` to the reference type) — then /5.4.1, a
    // converting constructor of `T1` under copy-initialisation rules.
    // Only an rvalue reference or a reference to `const` (the SPELLED
    // declarator, `declared_reference_constness`) binds that result;
    // anything else is handed back unchanged. Before it `S&& g =
    // Cv{13};` and `const T& t = tc;` aliased the source object as a `T1`
    // and no conversion ran (a parameter converts in `pass_arg`). The
    // block-scope and namespace-scope declaration routes call it before
    // `bind_ref`, which materialises the prvalue it returns.
    IrNodePtr convert_for_class_reference(IrNodePtr init, TypePtr ref_t,
                                          const Node& decl,
                                          ConvInit init_ctx,
                                          const Node* init_ast);
    // The braced list that initialises an object of type `il_type` (an
    // `initializer_list<E>`) itself: `init`, or the list of `init` spelled
    // `std::initializer_list<E>{a, b}`, a prvalue that IS the object
    // ([dcl.init.general]/16.6.1), whose array lives as long as the object
    // ([dcl.init.list]/6).
    const Node& il_object_list(const Node& init, TypePtr il_type);
    // `const D& r = c ? D{1} : D{2};` at namespace scope or `static`: the
    // reference binds one of several temporaries, and its exit-time
    // destruction has to know which arm built one. For every conditional on
    // in `init`, each arm first sets the flags of the temporaries among
    // `temps` built in it alone and clears the other arm's; `flags` maps a
    // temporary to its flag, of the temporary's storage class.
    void flag_conditional_bound_temps(
        IrNode& init, const std::vector<Variable*>& temps, const Node& src,
        std::unordered_map<Variable*, Variable*>& flags);
    // Whether the braced list has ONE element that may itself be an object
    // of `target` (a class, or one derived from it; an array): its type is
    // that, or is not known. The element is lowered and dropped.
    bool lone_element_is_object_of(const Node& list, TypePtr target);
    // The declaration of an array of aggregates: the array's value in its
    // declaration, so that the elements are initialised in place and in order
    // ([dcl.init.list]/4), each default member initializer runs once, for the
    // element that leaves its member out, and a temporary it binds lives as
    // long as the array. Null for another array and for a list this value does
    // not lower.
    IrNodePtr build_aggregate_array_init(Variable* v_ptr, const Node& init_list, const Node& n);
    // The `Block` that declares the array `v_ptr` and list-initialises it
    // from `init_list`: storage, one constructing statement per element the
    // list reaches, the default constructor for the rest. The
    // scope-exit destruction of `v_ptr` follows which elements are complete
    // (`ladder_aggregate_init`). The caller registers `v_ptr`.
    IrNodePtr build_array_list_init(Variable* v_ptr, const Node& init_list, const Node& n);
    // A temporary array of type `arr_type` (its bound known) list-
    // initialised from `list`: its place, in an `ExprBlock` that declares
    // it, one slot whose elements are built in place and destroyed with it.
    IrNodePtr array_list_temporary(const Node& list, TypePtr arr_type);
    // [dcl.init.list]/3.10 — `const X& r = {1, 2};`: a reference to a class
    // or an array initialised from a braced list binds a temporary, copy-
    // list-initialised from the list (a class through an `initializer_list`
    // constructor first, another one, or as an aggregate), the way an
    // argument at such a parameter does. The temporary (a prvalue
    // `bind_ref` binds), or null when the list is not such an initializer:
    // another referent, a provably non-const lvalue reference, or a lone
    // element the reference binds directly (/3.9). `decl_type`: the reference
    // type as declared, null when it is not known.
    IrNodePtr reference_list_temporary(const Node& init, TypePtr ref_t, const Node* decl_type,
                                       const Node& decl);
    std::vector<bool> arg_constness(const std::vector<const Node*>& arg_asts);
    // #2631 r2 — what the SPELLING of a one-element braced argument's
    // clause proves for `callable_select::brace1_aggregate_initialises_
    // param` (a non-enum arithmetic type, a pointer to a non-cv object,
    // else Unknown); laid out like `arg_asts`, Unknown for every other
    // argument.
    callable_select::Brace1Elem brace1_elem_kind(const Node* arg);
    std::vector<callable_select::Brace1Elem>
    brace1_elem_kinds(const std::vector<const Node*>& arg_asts);
    // `V({…})`: the constructor that overload resolution is known to choose for the
    // list ([over.best.ics]); else a list constructor takes it by the worst conversion of
    // an element ([over.ics.list]/6), a constructor of a class parameter by a
    // user-defined one at best. `picked` is the choice of the picker by types, which
    // does not rank the elements (null: none), `args` the arguments in the parentheses or,
    // `nested`, in the braces: `V{{…}}`.
    Function* list_ctor_of_the_argument(Class* cls, Function* picked, const std::vector<const Node*>& args,
                                        bool nested = false);

    // The initializer an object of `cls` has from the arguments `holder`: the
    // list of `T w({…})` / `T({…})` where the constructor chosen copies a `T`
    // that the list initializes. That `T` is the object itself, no constructor
    // copies it: `T w{…}` ([class.copy.elision]/1; g++ and clang++). Any other
    // holder is its own answer. A `({…})` or `{{…}}` that is known to be
    // ill-formed is reported.
    const Node& initializer_of(const Class* cls, const Node& holder);

    // Reports `list`, the initializer of an object of the class `cls` that is no
    // aggregate, where it is known that no constructor takes the elements or that
    // the call of one is ambiguous ([over.match.list]).
    void report_list_initialization_error(const Class* cls, const Node& list);

    // Value-category-correct arg type for `pick_constructor`.
    // `callable_select::ctor_param_score` reads a top-level
    // `TypeKind::Reference` on
    // the arg type as "this argument is an xvalue" and crowns the
    // move ctor. That signal is only sound for `static_cast<T&&>(x)`
    // / ref-returning calls: a bare NameRef to a reference-typed
    // variable (`void f(const S& x) { S r = x; }`) is an LVALUE
    // whose IR type is `Reference(Struct)` all the same. Peel the
    // reference for structurally-lvalue argument ASTs so the copy
    // ctor wins there. CB-226. Conversely (#592), a BY-VALUE call
    // result (`M f(); M m(f());`) is a PRVALUE but lowers to that same
    // bare (non-Reference) Struct type, so it promotes the OTHER way
    // — wrapped in `Reference` — for any arg AST that isn't
    // structurally an lvalue, so the move ctor wins there too.
    // #1129 — `proof` is [expr.ref]/6's missing datum, computed by
    // `member_proof_of` from the LOWERED value and handed to the
    // shared classifier. Defaulting it to `Unknown` keeps every caller
    // that has no value in hand on the historical answer.
    TypePtr ctor_pick_arg_type(const Node& arg_ast,
                               TypePtr ir_type,
                               value_category::MemberProof proof
                                   = value_category::MemberProof::Unknown);

    // #1129 — the ownership funnel's half of [expr.ref]/6. The AST
    // cannot tell an ordinary data member from a STATIC or a
    // REFERENCE one (no `resolved_decl` on a data-member NameRef), and
    // the lowered value can: only a non-static, non-reference data
    // member of a `.` access lowers to a `FieldAccess` over the object
    // value — a static lowers to a `GlobalRef` with [expr.ref]/3's
    // discarded object expression sequenced in front, and a reference
    // member's `FieldAccess` carries a Reference type. An
    // `ExprBlock` / `Block` IS its tail ([expr.comma]/1), so the walk
    // follows it. Anything else answers `Unknown` and the classifier
    // keeps calling the access an lvalue.
    value_category::MemberProof lowered_member_proof(const IrNode* v) const;
    // That proof, and where `v` has none the category `argument_value_category` reads for
    // `e`, the expression `v` was lowered from: `ProvenXValue` for an element of an xvalue
    // array, a conditional of two xvalues, `E1.*E2` and a member of any of them.
    value_category::MemberProof member_proof_of(const IrNode* v, const Node& e) const;

    // Emit `Block(VarDecl(default a), ExprStmt(Call(ctor, &a, args)))`
    // when `cls` has a user-declared ctor with matching arity. Returns
    // nullptr when no ctor is found — caller falls through to the
    // existing aggregate / placeholder paths. `args_holder` is the
    // node carrying the call-side argument children (an `InitList` for
    // `A a{4, 5}`, an `ArgList` for `A a(4, 5)`).
    // Pick a constructor whose first non-default param has IR
    // type `Struct(initializer_list<E>)` or a reference to it. Returns the ctor and
    // sets `out_il_cls` to the initializer_list class instance
    // (so callers can find its `begin_` / `size_` fields). Multi-
    // param IL ctors are allowed if the trailing params have
    // default args — `vector(initializer_list<T>, Allocator =
    // Allocator())` fits the common case.
    // HALF of the rule: shape only. Call `select_il_ctor` instead —
    // pairing this with a hand-picked subset of the remaining checks
    // is exactly what made the four list-init sites disagree (#860).
    Function* pick_il_constructor(Class* cls, Class*& out_il_cls);
    // The initializer-list constructors of `cls` a braced list may call
    // ([dcl.init.list]/2, [over.match.list]/1.1): the first parameter is an
    // `initializer_list`, or a reference that binds a temporary one, and every
    // other parameter has a default argument.
    struct ListCtor { Function* fn = nullptr; Class* list = nullptr; };
    // Of the constructors that templates have given, only `of_template`.
    std::vector<ListCtor> list_constructors(const Class* cls, const Function* of_template = nullptr);
    // The one that a constructor template of `cls` gives for the braced list
    // `list`, its only argument ([temp.deduct.call]/1).
    ListCtor list_ctor_of_template(Class* cls, const Node& list);
    // Does the parameter of `ctor` take `list` ([over.ics.list]/6)?
    ListArgument list_taken(const ListCtor& ctor, const Node& list);
    // The best of the viable `ctors` for the list `args`: the worst conversion
    // of an element is the list's ([over.ics.list]/6). Null when two are alike.
    ListCtor best_list_ctor(const std::vector<ListCtor>& ctors, const Node& args,
                            const std::vector<TypePtr>& arg_types);
    IrNodePtr pass_list_object(IrNodePtr list, const Function& ctor, const Node& src);
    // [over.match.list]/1 for the operand of `a = {…}`: reports `built`, the
    // temporary the list `list` initialises, when an explicit constructor makes it.
    void refuse_explicit_list_ctor(const IrNode* built, const Node& list);

    // #853 — the element half of [over.match.list]/1 that
    // `pick_il_constructor` deliberately skips: can every element of
    // the brace list `args` actually BECOME the `initializer_list<E>`
    // instance `il_cls`'s element type E? `arg_types` holds the
    // already-probed IR type per element (parallel to
    // `args.children`, entries may be null for shapes `lower_expr`
    // can't type).
    //
    // ONE-SIDED, AND THE SIDE IS LOAD-BEARING: it answers false only
    // for the shapes this lowering PROVABLY stores raw — a pointer /
    // array / class element into an ARITHMETIC E, a number or another
    // object's address into a POINTER E, an element no constructor of a
    // CLASS E takes — and admits
    // everything else, including every element whose type it cannot
    // judge. False sends the caller back to ordinary constructor
    // selection, which is right for `std::string{"xyz"}` (it must
    // reach `basic_string(const CharT*)`, not an
    // `initializer_list<char>` over a pointer) and WRONG for anything
    // that really wanted the IL ctor: the fallback there is
    // aggregate-initialising the class's own private members. So a
    // class-typed E admits any element — the converting ctor may be a
    // template (`function<int()>` from a closure) or class→class,
    // and `pick_constructor` sees neither. Tighten this only with a
    // proof and a std re-run.
    // The other HALF of the rule — reached through `select_il_ctor`,
    // never called on its own.
    bool il_elems_convertible(const Node& args,
                              const std::vector<TypePtr>& arg_types,
                              Class* il_cls);
    // Does copy-initialisation of an object of type `to` from the braced
    // list's element `elem` exist (a nested list: copy-list-initialisation)?
    // `Yes` and `No` are proofs, of the shapes whose types the IR tells
    // apart; every other one is `Unknown`. The element is lowered for its
    // type only, and dropped.
    enum class ElemConv { Yes, No, Unknown };
    ElemConv element_conversion(TypePtr to, const Node& elem, int depth = 0);
    // [over.match.list]/1 for a class `cls` and the non-empty `list`: is it
    // known which phase chooses the constructor? Without an initializer-list
    // constructor it is the second; with one, each element's conversion to
    // its element type must be known. `select_il_ctor` admits an element it
    // cannot judge, so a caller with another lowering to keep asks first.
    bool list_init_phase_known(const Node& list, Class* cls);

    // May a constructor of `cls` that is no initializer-list constructor take
    // the elements of `args`? False is a proof.
    bool ordinary_ctor_may_take(const Class* cls, const Node& args,
                                const std::vector<TypePtr>& arg_types);

    // #859/#860 — THE "does the initializer_list ctor win?" predicate.
    // Every spelling of list-initialisation must answer this question
    // the same way, so all four sites route through here instead of
    // pairing `pick_il_constructor` with a locally-remembered subset of
    // the rules: the declaration form `T v{…}` (lower_stmt.cpp's
    // `lower_var_decl`), the expression form `T{…}`
    // (`build_class_init_prvalue`), the new-expression `new T{…}` /
    // `::new (p) T{…}` (`lower_new_expr`, both sites) and the bare
    // call-argument form `f({…})` (`lower_call_args`). Before #860 the
    // declaration and call-argument sites called `pick_il_constructor`
    // alone, so `std::string a{"abc"}` built an
    // `initializer_list<char>` holding one `const char*` while
    // `std::string{"abc"}` — checked — reached
    // `basic_string(const CharT*)`: the same initialisation, two
    // answers.
    //
    // Answers null (= run ordinary constructor selection) unless all
    // of: the spelling is a non-empty BRACE list ([dcl.init]/16 —
    // `T(a, b)` is not list-initialisation; [dcl.init.list]/3.4 —
    // `T{}` value-initialises through the default ctor); of the
    // initializer_list ctors of `cls` (`list_constructors`) whose E every
    // element can become (`il_elems_convertible`, the [over.match.list]/1
    // phase-1 element check) one is the best (`best_list_ctor`). Of
    // several, or for a reference to a list, every element must be known to
    // convert while an ordinary constructor may take them.
    //
    // `arg_types` is the caller's already-lowered per-element IR type
    // vector (parallel to the non-null `args.children`) when it has
    // one; pass null and the predicate probes the elements itself.
    //
    // #1251 — WHERE the list sits is NOT part of this question. The
    // predicate used to also demand an enclosing `current_fn_` unless
    // the caller passed `at_global_scope` (#932's flag for the two
    // namespace-scope builders, which park the backing array and the
    // IL object as hidden GLOBALS). That made phase 1 depend on the
    // STORAGE the builder happens to use, and the moment a third
    // function-less context appeared — a DEFAULT MEMBER INITIALIZER,
    // lowered with `current_fn_ == nullptr` — the same predicate
    // answered "no il ctor" for it: `std::vector<std::vector<int>>
    // v_{{1, 2}, {3}}` had its inner `{1, 2}` refused phase 1 by the
    // element route (`emit_il_backing_elem` -> `list_init_needs_call`
    // / `emit_member_ctor_call`) and fell to the arity-ranked
    // `pick_constructor`, i.e. `vector<int>(1, 2)` — verbatim the
    // pre-#932 bug. The rule is now the one rule: phase 1 runs
    // wherever a brace list initialises a class, and the BUILDER
    // chooses its storage (a function's locals, a module-parked slot
    // `commit_temp` files in `Module::init_temps`, or a hidden
    // global). A builder that genuinely cannot run without a function
    // says so at ITS OWN entry, never here.
    Function* select_il_ctor(Class* cls, const Node& args,
                             const std::vector<TypePtr>* arg_types,
                             Class*& out_il_cls);

    // #932 — the same question one level down, for a brace list that
    // initialises a class-typed SLOT rather than a variable: an
    // aggregate's class member, an array element, or an element of an
    // `initializer_list`'s backing array. Those three sites used to ask
    // `class_needs_ctor_call(cls, n_elements)` alone — "does some
    // ctor's arity window accept n elements?" — which is the SECOND
    // half of [over.match.list]/1 asked without the first. The first
    // half is that a ctor taking `initializer_list<E>` is considered
    // before any other, whatever the element count.
    //
    // Asking only about arity made `std::vector<std::vector<int>> g =
    // {{1,2},{3}}` build its inner elements with `vector(size_type,
    // const T&)`: `{1,2}` became a ONE-element vector holding 2 and
    // `{3}` a THREE-element vector of zeros — silently, with the outer
    // `size()` right. At an element count no ctor accepts (`{1,2,3}`)
    // the same question answered false and the list was decomposed
    // POSITIONALLY into `vector`'s private pointers instead, which
    // traps. Both are the same miss, and both classes are
    // non-aggregates (they have a user-declared ctor), so positional
    // decomposition is never the right answer for them.
    //
    // `emit_member_ctor_call` runs the IL arm this predicate promises,
    // so the gate and the builder cannot drift apart.
    bool list_init_needs_call(Class* c, const Node& init_list);
    // #2431 gap 6 — an aggregate element no initializer-clause reaches
    // ([dcl.init.aggr]/5): does its `{}` run a constructor, and the IR
    // value that does it (lower_class_init.cpp).
    bool omitted_element_needs_init(TypePtr t, int depth = 0);
    IrNodePtr build_omitted_element(TypePtr t, const Node& site);
    // Does `C{}` of a non-aggregate call a constructor: the default one or,
    // without one, the `initializer_list` one ([over.match.list]/1)?
    bool empty_list_runs_ctor(Class* c);
    // An aggregate whose default member initializers may have temporaries that
    // live as long as the object: `C{}` builds its elements where it stands
    // (`lower_omitted_elements_in_place`), not in the implicit constructor.
    static bool empty_list_extends_temps(const Class* c);
    // Such an aggregate, or one with an element whose empty list runs an
    // `initializer_list` constructor for want of a default one: the implicit
    // default constructor of the aggregate would leave that element alone.
    bool empty_list_builds_elements(const Class* c, int depth = 0);
    // A default constructor ([class.default.ctor]/1) a call can run; one made
    // from a constructor template counts (`template<class... A> V(A...)`).
    bool has_default_ctor(Class* c);

    // Find an own-field by name in `cls`'s own field list, skipping
    // inherited base slots.
    bool find_own_field(Class* cls, std::string_view name, std::uint32_t& out_idx, TypePtr& out_type);

    // #1940 r2 — [temp.dep]/3: is `name`, looked up UNQUALIFIED from
    // the member body being lowered (`current_class_` /
    // `current_scope_`), a data member lookup cannot find because
    // every base that declares it is reached only through a base that
    // was dependent in the pattern (`Class::base_is_dependent`)? False
    // when the class's own scope declares the name (a member, a
    // `using B<T>::fn;`), for a member of a non-dependent base, and for
    // a class no instantiator stamped (every non-template).
    // lower_class_init.cpp.
    bool unqualified_field_only_in_dependent_bases(std::string_view name);
    bool diagnose_dependent_base_name(const Node& name, bool call = false);

    // Synthesise `Block(
    //     VarDecl(__il_arr),
    //     for k in 0..N-1: Assign(Subscript(__il_arr, k), elem_k),
    //     VarDecl(__il_obj),
    //     Assign(FieldAccess(__il_obj, begin_), &__il_arr[0]),
    //     Assign(FieldAccess(__il_obj, size_), N),
    //     VarDecl(user),
    //     ExprStmt(Call(ctor, &user, __il_obj)),
    //  )`
    // when the matched ctor takes an `initializer_list<E>` by value
    // and the call site is a brace-init. The user's `v_ptr` Variable
    // ends up holding the ctor's effect on its `this` storage.
    // CB-47: `std::initializer_list<E> il{e0, e1, …};` — synthesise
    // backing storage and bind the user's variable as the IL view.
    //
    //   Block {
    //     E[N] __il_arr;
    //     __il_arr[k] = e_k …
    //     <user> il;                       ← default-init (begin_=0,size_=0)
    //     il.begin_ = &__il_arr[0];
    //     il.size_  = N;
    //   }
    //
    // Returns null if the IL class's expected `begin_` / `size_`
    // fields can't be located (silently falls back to the bare
    // VarDecl path so existing constexpr-only consumers keep
    // working).
    // Emit the statement(s) that populate one initializer_list
    // backing-array slot (`arr_var[k]`) from a source element AST.
    // The common case assigns a lowered rvalue; a nested brace
    // element whose destination type needs a real constructor call
    // (e.g. `std::map`'s `pair<const K, V>` element, #564)
    // constructs directly into the slot via the same helper
    // aggregate members use (`emit_member_ctor_call`) — a
    // Value-copy here would alias/leak the ctor's own temporary.
    // Appends into `block` and returns false if the element can't be
    // lowered at all (caller then drops the whole init block).
    bool emit_il_backing_elem(IrNode& block, const Node& elem_ast,
                              TypePtr elem_type, Variable* arr_var,
                              TypePtr arr_type, std::uint32_t k,
                              const Node& loc_ast);

    // The `begin_` / `size_` field pair every `initializer_list<E>`
    // instance carries, plus the element type E recovered from
    // `begin_`'s pointee. This is the whole of what the four IL
    // builders below need from the IL class, so they resolve it once
    // through `resolve_il_fields` instead of re-deriving it.
    struct IlFields {
        std::uint32_t begin_idx = 0;
        TypePtr begin_type = nullptr;  // E*
        std::uint32_t size_idx = 0;
        TypePtr size_type = nullptr;
        TypePtr elem_type = nullptr;  // E
    };

    // Locate `begin_` / `size_` in `il_cls`'s OWN fields and check
    // that `begin_` really is a pointer (the element type is its
    // pointee). False means this isn't a shape we can fill in — every
    // caller then drops its whole init block and falls back to the
    // bare VarDecl path, so constexpr-only consumers keep working.
    bool resolve_il_fields(Class* il_cls, IlFields& out);

    // Append `VarDecl(<name> : E[N])` plus one populating statement
    // per element of `init_list` to `container`, and register the
    // array as a local of the current function. Returns the array
    // Variable, or null if an element couldn't be lowered (caller
    // drops the whole block). N == 0 yields a bare zero-length
    // VarDecl and no assigns.
    Variable* emit_il_backing_array(IrNode& container, const Node& init_list,
                                    const IlFields& f, TypePtr arr_type,
                                    std::string_view name,
                                    const Node& loc_ast);

    // Append the two field-fill statements that turn a
    // default-initialised IL object into a view over `arr_var`:
    //
    //     <il>.begin_ = &<arr>[0];      ← only when arr_var != null
    //     <il>.size_  = n_elems;        ← always, so the IR is
    //                                     self-describing even at N==0
    //
    // A null `arr_var` is the empty-list case, where there is no
    // backing array to point at and default-init already zeroed
    // `begin_`.
    void emit_il_field_fill(IrNode& container, Variable* il_var,
                            TypePtr il_type, Class* il_cls,
                            const IlFields& f, Variable* arr_var,
                            TypePtr arr_type, std::uint32_t n_elems,
                            const Node& loc_ast);

    IrNodePtr build_il_var_init_block(const Node& var_decl_ast, Variable* v_ptr, const Node& init_list);
    // Namespace-scope IL global (`constexpr auto a = {1, 2};`, #495):
    // hidden global backing array (appended to pending_globals; the
    // caller flushes into module_->globals after its loop) + a
    // `Construct{&arr[0], N}` expression for the IL struct itself.
    IrNodePtr build_global_il_init(GlobalVar& gv, const Node& init_list,
                                   std::vector<std::unique_ptr<GlobalVar>>& pending_globals);

    // The `Construct il_cls{&arr[0], N}` expression alone, with the
    // backing array parked as a hidden global. Shared by
    // `build_global_il_init` (whose global IS the IL object) and by
    // `build_global_il_ctor_construct` (#929), which needs the same
    // object as an ARGUMENT.
    IrNodePtr build_global_il_object(Class* il_cls, const Node& init_list,
                                     std::vector<std::unique_ptr<GlobalVar>>& pending_globals);

    // #929 — namespace-scope `std::vector<int> g = {1, 2, 3};`. The
    // block-scope route (`select_il_ctor` -> `build_il_ctor_call_block`)
    // parks its backing array and IL object in the enclosing
    // function's locals and so refuses outright when `current_fn_` is
    // null, which at namespace scope it always is. Without a route of
    // its own the initializer fell through to the POSITIONAL
    // aggregate path and wrote the brace elements into the
    // container's own fields — `{1,2,3}` became `_data = 1`,
    // `_size = &tmp`, silently. Same shape as
    // `build_global_ctor_construct`, but the single argument is a
    // hidden IL object rather than the brace elements themselves.
    //
    // #932 — takes the TARGET TYPE rather than the GlobalVar, because
    // the same shape now also builds one ELEMENT of a backing array
    // (see `build_global_list_init_element`), which has no GlobalVar
    // of its own.
    IrNodePtr build_global_il_ctor_construct(
        TypePtr target_type, const Node& init_list, Function* il_ctor,
        Class* il_cls,
        std::vector<std::unique_ptr<GlobalVar>>& pending_globals);

    // #1251 — the same `Construct` as `build_global_il_ctor_construct`,
    // but the `initializer_list` argument is built by the BLOCK-scope
    // route (`build_il_call_arg_block`): the backing array and the IL
    // object are ordinary slots declared inside the returned
    // `ExprBlock`, not hidden module-static globals.
    //
    // That distinction is the whole issue. A DEFAULT MEMBER
    // INITIALIZER is not a namespace-scope object: its IR
    // (`Class::field_init_ir[i]`) is re-evaluated for EVERY object,
    // in a fresh `Machine` env with the object bound to
    // `Class::field_init_this` ([class.mem]/… — an NSDMI runs in each
    // constructor that does not override it). Borrowing the
    // namespace-scope builder made the elements a module-static
    // `__il_garr_N` evaluated ONCE at global-init time and
    // receiver-blind, so `std::vector<int> v_{a_, 2}` (an element
    // naming a sibling member) trapped "use of unbound variable" on
    // the `__minit_this_` receiver, and `std::vector<int> v_{f()}`
    // called `f` once for ALL objects. Declaring the array inside the
    // expression makes both fall out: the env is per evaluation, so
    // the elements are re-evaluated per object and the receiver is in
    // scope.
    //
    // [dcl.init.list]/6 — the backing array is a temporary of the
    // mem-initializer's full-expression. Nothing destroys it here
    // (`current_fn_` is null, so the slots park with
    // `Module::init_temps`); that is the same leak the namespace-scope
    // route has and is tracked by #1002, not made worse here.
    IrNodePtr build_il_ctor_construct_expr(
        TypePtr target_type, const Node& init_list, Function* il_ctor,
        Class* il_cls);

    // #932 — ONE element of a namespace-scope `initializer_list`
    // backing array whose value is itself a brace list against a
    // class E: `std::vector<std::vector<int>> g = {{1,2},{3}};`,
    // `std::map<int,int> m = {{1,10},{2,20}};`.
    //
    // `build_global_il_object` used to DECLINE this shape outright
    // (#929's note: "a nested brace element against a class E needs a
    // real ctor CALL, which this route has no statement context to
    // emit"). That was true of a statement context, but the global
    // route never needed one: its `Construct` node carries
    // `class_ref` + `callee` + `var_ref` and the interpreter runs the
    // ctor into that receiver slot, so a nested element is just
    // another such `Construct` one level down. The decline meant the
    // whole initialisation fell back to positional decomposition and
    // the container came out EMPTY.
    //
    // Answers the three [over.match.list] cases in order: the
    // element's own `initializer_list` ctor, then an ordinary ctor
    // its element count reaches, then — only if E really is an
    // aggregate — positional decomposition. Recurses through
    // `build_global_il_ctor_construct`, so `vector<vector<vector<T>>>`
    // nests as far as it is written.
    IrNodePtr build_global_list_init_element(
        TypePtr elem, const Node& elem_ast,
        std::vector<std::unique_ptr<GlobalVar>>& pending_globals);

    // Block-scope IL constant (`constexpr auto a = {1, 2};`, #495):
    // `a.begin()` / `a.end()` inside a `static_assert`. The condition
    // was folded by `substitute_constexpr_locals`, so the receiver is
    // a bare `InitList` copy with no storage behind it. Materialise
    // one hidden global backing array per constexpr local — keyed on
    // the owning Declaration via `il_subst_decl_`, so the `begin()`
    // and `end()` of the same variable index the SAME array even
    // though each use folded to its own copy — and return
    // `&arr[0]` (`at_end == false`) or `&arr[0] + N`. Null when the
    // receiver isn't a folded IL local or an element won't lower;
    // the caller then keeps the older synthetic-index answer.
    IrNodePtr build_const_il_iter(const Node& init_list, bool at_end);

    // CB-47 call-site form. The arg is a brace-init `{e0, e1, ...}`
    // and the callee param's type is `initializer_list<E>`. We
    // synthesise a hidden IL local + backing array in the current
    // function's locals, run the setup as part of an ExprBlock, and
    // yield the IL local's lvalue as the trailing expression so the
    // surrounding call-arg site (rvalue OR reference bind) sees a
    // legitimate IL identity. Mirrors `build_il_var_init_block`
    // structurally but the user-visible IL variable is replaced by
    // a synthetic one.
    IrNodePtr build_il_call_arg_block(const Node& init_list, TypePtr il_type);
    // Does a conversion function template of `from` give an lvalue for `object`, the value of `e`, that the reference `ref`
    // to a class, declared as `declared`, is bound to?
    bool lvalue_conversion_template(Class* from, TypePtr ref, const Node* declared, const IrNode& object, const Node& e);
    // The binding of a reference member to its initializer `init`.
    IrNodePtr bind_reference_member(const Node& init, TypePtr ref_t, const Node* decl_type);
    // The value of an aggregate's element of type `std::initializer_list<E>`
    // spelled `{a, b}`: a list over an array of its own. Null for any other
    // element, `{}` and `{l}` with a list `l` included.
    IrNodePtr lower_list_element(const Node& val_ast, TypePtr target);
    // The default member initializer of the element `fi` of `cls` that a list
    // leaves out, as if it stood in the list. `object`, when it has a name
    // here, is what the initializer's sibling members belong to; without it
    // null for an initializer that names one.
    IrNodePtr lower_default_element(Class* cls, std::size_t fi, const IrNode* object);
    // [class.temporary]/6: a temporary such an initializer binds to a
    // reference member, or the array of its list, lives as long as the object
    // of the list, so it is built where the list is. `values`: the elements,
    // for the fields `fields`, null when omitted. Leaves them alone when no
    // temporary is extended, or one of the initializers names a sibling.
    void lower_omitted_elements_in_place(Class* cls, const std::vector<std::size_t>& fields,
                                         std::vector<IrNodePtr>& values);
    // The elements of a list are lowered in several passes (those a clause
    // names, those left out), and evaluated in the order of `values`. Gives
    // the temporaries registered since `before` (`registered_temps`) that
    // order: their ends are its reverse.
    std::size_t registered_temps() const { return block_locals_.empty() ? 0 : block_locals_.back().size(); }
    void order_temps_by_element(std::size_t before, const std::vector<IrNodePtr>& values);

    IrNodePtr build_il_ctor_call_block(const Node& var_decl_ast, Variable* v_ptr, const Node& init_list, Function* ctor, Class* il_cls);

    // #859 — the new-expression form of the same construction.
    // `new_node` is a `New` whose type / `class_ref` (and, for the
    // placement mode, whose `children[0]` placement pointer) the
    // caller has already set; `mode` is the `int_value` tag to stamp
    // on it (3 = class-with-ctor, 4 = placement — see the mode table
    // in docs/maps/lowerer.md). Builds the backing array + IL object
    // in the enclosing function, hands the IL object to `il_ctor` as
    // the `New`'s bound argument and returns
    // `ExprBlock(<il setup>…, New)`. Emitting a real mode-3/4
    // CONSTRUCTION is what separates this from the #118 aggregate
    // route the two sites used to take: that one built a prvalue and
    // copied its VALUE into the allocated slot (mode 5), so an
    // initializer_list-ctor temp would have handed the heap object a
    // buffer its own scope-exit dtor frees at the end of the full
    // expression. Consumes `new_node` only on success — every
    // fallible step runs before the node is touched, so a caller can
    // keep using it after a null return.
    IrNodePtr build_il_new_block(const Node& n, IrNodePtr& new_node,
                                 const Node& init_list, Function* il_ctor,
                                 Class* il_cls, std::int64_t mode);


    // Member-template ctor instantiation fallback. Walks the class
    // body for `template<class U…> Cls(…params…)` ctors, deduces the
    // template args from the call's arg expressions, and triggers
    // `instantiate_on_demand`. Returns the resulting concrete ctor
    // Function on success, nullptr when no match. CB-72.
    // #1128 — how a CONSTRAINED ctor template is treated by the
    // deduce-and-instantiate rescue below. `Decide` runs
    // `evaluate_constraint` against the deduced mapping and drops the
    // member only on a PROVABLE failure — right for the last-resort
    // rescue, where the alternative is no constructor at all.
    // `RequireSatisfied` allows a clause only when the shared evaluator
    // proves it true: the caller is applying a TIEBREAK over a
    // constructor that already matched, and `evaluate_constraint` is
    // one-sided (it answers "satisfied" for every shape it cannot
    // introspect), so an undecided clause cannot replace a concrete
    // pick. (#2715 r2 retired `RequireUnconstrained`, which refused
    // every constrained template there — a satisfied `template<C U>
    // X(U)` then lost to a converting concrete `X(long)`.)
    // `RequireGuards` also refuses a template with a guard of another kind
    // (`class = enable_if_t<…>`) that is not known to hold
    // (`ctor_template_guards_hold`).
    // `RequireProven` is `RequireGuards` that also refuses a clause
    // reaching a requires-expression (`constraint_reaches_requires_
    // expr`): the requirement walker answers a DECIDED pass for any
    // requirement it cannot reject, so its "satisfied" proves nothing
    // (#2715: `requires requires { E<…>::fun(dv<T>()); }` with no viable
    // `fun` displaced `V(double)`). Used by the scalar tiebreak.
    enum class CtorTemplateConstraints { Decide, RequireSatisfied, RequireGuards, RequireProven };
    bool ctor_template_guards_hold(const Node& member, const SubstitutionMap& mapping, const SubstitutionPackMap& packs);
    // `first_arg_cat` — #2067: the value category of a SINGLE argument
    // when the caller knows better than its spelling (the return route's
    // implicit move, [class.copy.elision]/3: `return d;` names `d` but
    // initialises the result from an rvalue). `AsWritten` reads it off
    // the argument's AST shape.
    // #2118 — the constructor `T()` / default-initialisation of `T`
    // calls: a materialised zero-argument one, else a constructor
    // TEMPLATE instantiated with an empty argument list
    // (`template<class... A> T(A&&...)`). Null when neither exists.
    // #2300 T7d-2a review r1 — is the ONE initializer in `args` a PRVALUE
    // of class `cls` itself (a by-value call, a temporary the funnel reads
    // out), whose result object [dcl.init]/17.6.1 makes the object being
    // initialised? An lvalue or an xvalue (a reference-typed operand) is
    // not.
    // Asked POSITIVELY — the initializer has a producer whose result
    // object the destination is (`result_lend::has_producer`, the one
    // predicate the executor's lends ask): a dereference `*p`, a member
    // or any other glvalue is not one.
    // #1509 / #2046 / #2458 — and, just as positively, a prvalue whose
    // result object is a SLOT of this lowering: a constructor
    // `Construct` into a temporary (the functional cast `T(x)` / `T{x}`)
    // or a block that declares the slot it yields (the converting-
    // constructor and initializer_list routes). Neither is a producer
    // the executor lends to, but every consumer's funnel retargets that
    // slot at the destination (`elide_prvalue_into`,
    // `prvalue_result_slot`), so the slot IS the object being
    // initialised — `: n(V(9))` ran the copy constructor and `new
    // B(B(src))` the move constructor because only a call counted.
    // The leaf rows of lower_stmt.cpp's `ternary_arms_all_elidable`,
    // minus two: a `Materialize` may hold an IMAGE of a live object
    // (`classify_arg`'s AliasImage), and a conditional is elided into
    // one slot only by the declared object, the return object and an
    // aggregate element — not by the new-expression's or the member's
    // constructing store, which ask this too.
    static bool same_class_prvalue(const std::vector<IrNodePtr>& args,
                                   const Class* cls) {
        if (args.size() != 1 || !args[0] || !args[0]->type) return false;
        const IrNode& a = *args[0];
        if (a.type->kind != TypeKind::Struct || a.type->class_def != cls)
            return false;
        // A CONDITIONAL is such a prvalue only when EVERY arm is one the
        // consumer can build in one slot (`elide_conditional_into_slot`).
        // `has_producer` answers for a conditional when EITHER arm is a
        // producer — right for the executor, which lends to the arm that
        // runs — so `new T(c ? s : mk())` and `: m(c ? s : mk())` stored
        // `s` as a bitwise image when the lvalue arm ran: no copy
        // constructor, `this` not the object's.
        const IrNode& e = prvalue_behind_commas(*args[0]);
        if (e.kind == IrKind::Ternary)
            return ternary_arms_all_elidable(e, a.type);
        return result_lend::has_producer(&a, a.type)
            || builds_own_result_slot(e);
    }
    static bool builds_own_result_slot(const IrNode& a) {
        const IrNode* e = &a;
        while (e->kind == IrKind::LValueToRValue && e->children.size() == 1
               && e->children[0])
            e = e->children[0].get();
        auto own_temp = [&](const Variable* v) {
            return v && v->is_temp && !v->is_static && !v->is_thread_local
                && v->type == a.type;
        };
        if (e->kind == IrKind::Construct) return own_temp(e->var_ref);
        if (e->kind != IrKind::ExprBlock || e->children.empty()
            || !e->children.back()
            || e->children.back()->kind != IrKind::VarRef)
            return false;
        const Variable* tail = e->children.back()->var_ref;
        if (!own_temp(tail)) return false;
        for (std::size_t k = 0; k + 1 < e->children.size(); ++k) {
            const IrNodePtr& c = e->children[k];
            if (c && c->kind == IrKind::VarDecl && c->var_ref == tail)
                return true;
        }
        return false;
    }
    Function* default_ctor_or_template(Class* cls, const Node& loc_src) {
        if (Function* f = pick_constructor(cls, std::size_t{0})) return f;
        // #2300 T7d-2a — a constructor every parameter of which has a
        // default argument IS a default constructor ([class.default.ctor]
        // /1): `explicit S(bool u = true)`. The arity pick above sees only
        // zero-parameter ones, so `new S` / `new S()` / a `new T(a...)`
        // with an empty pack ran NO constructor (the storage stayed
        // zero / indeterminate, silently). The typed pick weighs default
        // arguments.
        if (Function* f = pick_constructor(cls, std::vector<TypePtr>{})) return f;
        if (!cls || !cls->ast_back
            || !callable_select::class_declares_ctor_template(cls)) {
            return nullptr;
        }
        Node empty;
        empty.kind = NodeKind::ArgList;
        empty.start_loc = loc_src.start_loc;
        empty.end_loc = loc_src.end_loc;
        return try_instantiate_ctor_template(cls, empty, loc_src);
    }
    Function* try_instantiate_ctor_template(
        Class* cls, const Node& args_holder, const Node& loc_src,
        CtorTemplateConstraints constraints =
            CtorTemplateConstraints::Decide,
        InitCategory first_arg_cat = InitCategory::AsWritten);
    // The same for a copy-initialization (`allow_explicit` false), where an explicit template is no
    // candidate ([over.match.copy]/1): the others are asked alone first. An explicit one comes back
    // when none of them takes the arguments, for the caller to refuse.
    Function* try_ctor_template_for_init(Class* cls, const Node& args_holder, const Node& loc_src,
                                         bool allow_explicit, InitCategory first_arg_cat = InitCategory::AsWritten,
                                         CtorTemplateConstraints constraints = CtorTemplateConstraints::Decide);
    // The converting half of it. Null for a class without an explicit constructor template.
    Function* try_converting_ctor_template(Class* cls, const Node& args_holder,
                                           const Node& loc_src, InitCategory first_arg_cat,
                                           CtorTemplateConstraints constraints);
    // The constructor templates that the next selection considers; read once.
    enum class CtorTemplates { All, Converting, List };
    CtorTemplates ctor_templates_asked_ = CtorTemplates::All;
    // #1873 — the two halves of the above: a ctor template the class
    // declares ITSELF, and one it INHERITS through `using B::B;`
    // ([namespace.udecl]/13 — B's constructor templates are candidates
    // of the derived class). The inherited half instantiates B's
    // template for the arguments, re-runs the forwarder synthesis so
    // the derived class gets its forwarding ctor, and returns that.
    // #2962 — `copy_candidate` false: no non-template copy / move
    // constructor is a candidate for this initialisation (the class's
    // own is `explicit` in a copy-initialisation), so the #2024 tie
    // gate, which declines a template that only ties the implicit copy,
    // has nothing to tie with and is skipped.
    Function* try_instantiate_own_ctor_template(
        Class* cls, const Node& args_holder, const Node& loc_src,
        CtorTemplateConstraints constraints,
        InitCategory first_arg_cat = InitCategory::AsWritten,
        bool copy_candidate = true);
    Function* try_instantiate_inherited_ctor_template(
        Class* cls, const Node& args_holder, const Node& loc_src,
        CtorTemplateConstraints constraints,
        InitCategory first_arg_cat = InitCategory::AsWritten);
    // #1116 / #2047 / #2179 — ONE argument of class `cls` itself: does a
    // constructor template beat `cls`'s copy / move constructors
    // ([over.match.best]/2.1 by [over.ics.rank]/3.2.3 and /3.2.6, the
    // non-template winning a tie by /2.4 — and an inherited template by
    // /2.7 as well)? What is known of the argument: its category
    // (`rvalue` 1 / 0, -1 unknown; a prvalue counts as an rvalue and
    // sets `prvalue`) and its cv (`cv` 1 const / 0 not, -1 unknown).
    // `volatile_arg`: a volatile argument, which no verdict rests on.
    struct SelfCtorArg {
        int rvalue = -1;
        int cv = -1;
        bool prvalue = false;
        bool volatile_arg = false;
    };
    // What the argument `arg` (may be null) of a construction of `cls`
    // is, as far as it is PROVEN: the semantic type the overload ranker
    // reads (`argument_binding_type`) must be `cls` itself, its category
    // is the ranker's (`argument_value_category`) unless the caller
    // states it (`cat`), and it is non-const only when the written type
    // names the class directly (an alias may hide a `const`).
    SelfCtorArg self_ctor_arg(Class* cls, const Node* arg, InitCategory cat);
    // The one argument `args_holder` holds when its type is `cls`
    // itself (reference peeled), else null.
    const Node* single_self_class_arg(Class* cls, const Node& args_holder);
    enum class SelfTmplVerdict { NotCandidate, NotBetter, Better, Unknown };
    // THE predicate: constructor template `member` (a TemplateDecl of
    // `owner`'s body; `owner` is `cls` or, through `using B::B;`, a base
    // of it) against the copy / move constructors of `cls` for the
    // argument `a`. `NotCandidate`: not a constructor template, or not
    // viable for one argument of this category. `Unknown`: a first
    // parameter the classifier cannot read, or facts that decide it
    // both ways. Read off the template's AST before any instantiation.
    SelfTmplVerdict self_ctor_template_verdict(const Node& member,
                                               const Class* cls,
                                               const SelfCtorArg& a);
    // The aggregate of the above over the constructor templates of
    // `owner`: true when NONE of them can beat `cls`'s copy / move
    // constructor (each `NotBetter` or `NotCandidate`) — the selector
    // then declines rather than instantiate one.
    bool ctor_templates_lose_to_self_copy(const Class* owner,
                                          const Class* cls,
                                          const SelfCtorArg& a);
    // The constructor template that beats `crowned` — a copy / move
    // constructor of `cls`, or null for the implicit one — for the ONE
    // argument `arg` of `cls` itself, instantiated; else `crowned`.
    // Taken only when every constructor template of `cls` is `Better`
    // or `NotCandidate` for the argument (at least one `Better`), the
    // argument is a proven lvalue or xvalue, and the guards of the one
    // that is picked hold (`RequireGuards`). `allow_explicit` is false in
    // copy-initialisation.
    Function* prefer_self_ctor_template(Class* cls, Function* crowned,
                                        const Node& arg, InitCategory cat,
                                        const Node& args_holder,
                                        const Node& loc_src,
                                        bool allow_explicit);
    // wave-d10 — the derived-class twin of the above for a class whose
    // only copy / move constructors are the implicit ones (no
    // `Function`, so `prefer_better_ctor_template` has nothing to weigh
    // against): ONE argument of a class `derived` from `cls` (`B b =
    // mk();` for `D mk()`). A constructor template whose deduced
    // parameter is `derived` itself (`template<class T> B(T&&)`, T = D)
    // binds it by identity and beats the implicit copy / move's
    // derived-to-base Conversion ([over.ics.rank]/4.4). Its guards hold
    // as above. Null when no such instance is provably selected.
    Function* derived_ctor_template_over_implicit(
        Class* cls, const Class* derived, const Node& args_holder,
        const Node& loc_src, InitCategory cat, bool allow_explicit);
    // #2067 round 2 — THE candidate set of the own-ctor-template
    // selector for a call of `call_arity` arguments: the TemplateDecl
    // nodes of `cls`'s OWN constructor templates whose arity window
    // admits the call (every parameter past `call_arity` defaulted, or
    // a pack). Pass 2 of `try_instantiate_own_ctor_template` deduces
    // over exactly these; the class-to-class copy-initialisation
    // diagnostic (lower_stmt.cpp) asks it which constructor templates a
    // ONE-argument copy-initialisation could have called — so a
    // two-parameter ctor (shared_ptr's aliasing ctor) is never one.
    static std::vector<const Node*> ctor_templates_callable_with(
        const Class* cls, std::size_t call_arity);
    bool failed_cross_instance_conversion_is_provable(Class* source, Class* target);
    // [namespace.udecl]/3 — the direct base a `using A::A;` member
    // declaration inherits constructors from (lower_collect.cpp).
    Class* inherited_ctor_base(Class* c, const Node& using_decl);
    // Deduction-free half of the above (shared with #783): instantiate
    // `member` under `mapping`, drain/resolve/collect, return the method.
    Function* instantiate_member_template_late(
        const Node& member, const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, Class* cls,
        const Declaration* outer_inst, const Node& loc_src);
    // #783 — `template<class T> operator T()` instantiated for `dst`.
    // `dst_bt` (#2124 r3): the DECLARED destination, peeled by
    // `declared_scalar_builtin` — T is deduced from it
    // ([temp.deduct.conv]); null at a site that has only the IR type.
    // `dst_cv`: the cv of every pointee level of a pointer destination
    // (`declared_pointer_cv`), where the site can read it. `dst_decl`: the
    // declaration of the destination, or its type: a template that cannot give it is no candidate. `bound_to`: the
    // reference that the result initializes, and what it is declared as where that is known: one that cannot be bound
    // comes last, and the caller reports it. `usable`: may the object be converted by it here? One that is better and not
    // usable is no candidate ([over.match.funcs.general]/4, [over.match.conv]/1).
    using UsableConversion = std::function<bool(const Function&)>;
    struct BoundReference {
        TypePtr type;
        const Node* declared;
    };
    Function* try_instantiate_conversion_template(Class* cls, TypePtr dst,
                                                  const Node& loc_src,
                                                  const Node* dst_bt = nullptr,
                                                  const std::vector<unsigned>* dst_cv = nullptr,
                                                  const Node* dst_decl = nullptr,
                                                  const BoundReference& bound_to = {},
                                                  const UsableConversion& usable = {});
    // The same for a CLASS destination `dst` ([over.match.copy]/1.2:
    // `T b = o;` through `template<class X> operator X()`), asked of
    // `cls` and then of its bases, nearest class first ([class.conv.fct]
    // /5 — a base's template is found too). Null when no template
    // deduces `dst` (or `dst` is a class this cannot name, see
    // `try_instantiate_conversion_template`).
    Function* instantiate_class_conversion_template(Class* cls, TypePtr dst,
                                                    const Node& loc_src,
                                                    const Node* dst_bt = nullptr,
                                                    const Node* dst_decl = nullptr,
                                                    const BoundReference& bound_to = {},
                                                    const UsableConversion& usable = {}) {
        std::vector<unsigned> cv;
        const bool cv_known = dst && dst->kind == TypeKind::Pointer && declared_pointer_cv(dst_decl, cv);
        std::vector<Class*> tier{cls};
        std::vector<Class*> visited{cls};
        for (int guard = 0; !tier.empty() && guard < 16; ++guard) {
            std::vector<Class*> next;
            for (Class* c : tier) {
                if (Function* f =
                        try_instantiate_conversion_template(c, dst, loc_src, dst_bt,
                                                            cv_known ? &cv : nullptr, dst_decl, bound_to, usable)) {
                    return f;
                }
                for (Class* b : c->bases) {
                    if (!b || std::find(visited.begin(), visited.end(), b)
                                  != visited.end()) {
                        continue;
                    }
                    visited.push_back(b);
                    next.push_back(b);
                }
            }
            tier = std::move(next);
        }
        return nullptr;
    }
    // #2124 r3 — the declared destination TYPE of a conversion, as the
    // BuiltinType node it denotes: `n` is a type node, or a VarDecl /
    // ParamDecl (its type child); cv (`QualifiedType`), a reference
    // (`ReferenceType`, [temp.deduct.conv]/2-3) and resolver-pinned
    // alias names (`using D = long long;`, `typedef`) are peeled.
    // Null unless the node found lowers to EXACTLY `dst` — the IR type
    // stays the authority; the node only adds the identity the IR type
    // cannot carry (`long` vs `long long`, `char` vs `signed char`,
    // `wchar_t` / `charN_t` vs `int` / `unsigned`). #2124 r4: a name
    // pinned to an ENUM is an answer too — the enum is T itself.
    const Node* declared_scalar_builtin(const Node* n, const TypePtr& dst);
    // Does type node `type_node` lower to exactly `dst` (kind, width,
    // sign)?
    bool lowers_exactly_to(const Node& type_node, const TypePtr& dst);
    // The fundamental type a BuiltinType node names, one code per type
    // (`long` == `long int` == `signed long`; `char`, `signed char` and
    // `unsigned char` distinct); 0 for anything else.
    static int builtin_scalar_identity(const Node& bt);
    // #2124 r4 — the EnumDecl a type name is pinned to, or null.
    static const Node* enum_named_by(const Node& n);
    // Two `declared_scalar_builtin` answers name the same type: one
    // fundamental type, or one enum.
    static bool same_declared_scalar(const Node& a, const Node& b);
    // The type of the object that the type `n`, or the declaration `n`,
    // names, without aliases, a reference and cv. `referent_cv`: the cv of
    // what a reference refers to (1 `const`, 2 `volatile`); null for none.
    // `lvalue`: is that an lvalue reference?
    static const Node* declared_object_type(const Node* n, std::optional<unsigned>& referent_cv, bool* lvalue = nullptr);
    // wave-d10 — the cv of every pointee level of the POINTER type that
    // `n` declares (a type node, or a VarDecl / ParamDecl; a reference,
    // the pointer's own top-level cv and resolver-pinned alias names are
    // peeled), outermost level first: `const int* volatile*` is
    // {volatile, const}. False when `n` spells no pointer or a level
    // cannot be read (an alias inside the chain, an unpinned name): IR
    // types carry no cv, so this AST spelling is the only witness of it.
    // `identical_only`, when given, is set when `n` declares an LVALUE
    // reference to a pointer that is not itself const: such a reference
    // binds no temporary ([dcl.init.ref]/5.2) and is reference-compatible
    // only with a pointer of the SAME pointee cv ([dcl.init.ref]/4 —
    // `int**` to `const int**` is no qualification conversion), so a
    // qualification conversion cannot reach it.
    static bool declared_pointer_cv(const Node* n, std::vector<unsigned>& out,
                                    bool* identical_only = nullptr);
    // wave-d10 r2 — [conv.qual]/3 between two pointee-cv lists of ONE
    // pointer shape (`declared_pointer_cv`, outermost level first): 0
    // when they are the same, 1 when `from` converts to `to` by a
    // qualification conversion (each level only ADDS cv, and every level
    // above a changed one is const in `to`), -1 when it does not (a level
    // drops a qualifier: `volatile int*` to `const int*`; `int**` to
    // `const int**`), -2 when the lists differ in depth (unknown).
    static int pointer_qualification_verdict(const std::vector<unsigned>& from,
                                             const std::vector<unsigned>& to);
    // #2124 r4 — the ParamDecl of parameter `arg_index` of the function
    // TYPE an indirect callee expression has (`fp(s)`, `(*fp)(s)`,
    // `(x.*pm)(s)`, a deduced `F f; f(s)`, `std::invoke`'s forwarded
    // callable): the written declarator's, or the one `infer_type`
    // synthesises. Null when the callee's type is not reachable here.
    // Shared owned FunctionType reader; also preserves the C ellipsis for
    // indirect arity checking (#1483/#2215), which IR param_types omits.
    const Node* indirect_callee_function_type(const Node& callee_expr);
    const Node* indirect_callee_param_decl(const Node& callee_expr,
                                           std::size_t arg_index);
    // Does conversion function `m` yield EXACTLY `dst` — no standard
    // conversion after it ([over.ics.rank]/3.3, [over.match.best]/2.2)?
    // IR equality (kind, width, sign); with a declared destination
    // `dst_bt` and a declared return type, the two fundamental types.
    bool conversion_yields_exactly(const Function* m, const TypePtr& dst,
                                   const Node* dst_bt);

    // #1071 — `init_ctx` is the initialisation context of the
    // declaration this block serves, and it decides ONE thing: whether
    // `explicit` constructors are candidates. `ConvInit::Direct` (the
    // default, i.e. `T t(…)` / `T t{…}` / value-init) keeps them;
    // `ConvInit::Copy` — the `T t = <expr>` reroutes in lower_stmt.cpp —
    // drops them per [over.match.copy]/1, exactly as
    // `convert_arg_via_ctor` does for an argument, so the two routes of
    // the SAME copy-initialisation cannot disagree. The ctor-template
    // rescue below then sees the filtered miss and gets its chance, and
    // a program whose only match was the explicit one is diagnosed
    // instead of silently constructed.
    IrNodePtr build_class_ctor_call_block(const Node& var_decl_ast, Variable* v_ptr, const Node& args_holder,
                                          ConvInit init_ctx = ConvInit::Direct);

    // #1092 — the ONE constructor selector for initialising a class
    // object from a positional argument list. Shared by the in-body
    // var-decl route (`build_class_ctor_call_block`) and the
    // namespace-scope / NSDMI route (`build_global_ctor_construct`),
    // which used to run its own unfiltered `pick_constructor` and so
    // crowned an `explicit` ctor for `V g = 5;` and `struct H { V m =
    // 5; };` and never reached the ctor-template rescue.
    //
    // The four steps, in order: [over.match.copy]/1-filtered pick →
    // remember the ctor the UNFILTERED pick would have crowned when
    // the filtered one found nothing (so the caller can diagnose
    // instead of dropping a raw operand into a class slot) →
    // CB-72/#776 ctor-template rescue → #544 one-UDC-hop pick.
    struct InitCtorPick {
        Function* ctor = nullptr;
        // Set only when `ctor` is null and the sole unfiltered match
        // was `explicit`: the initialisation is ill-formed and the
        // caller should call `report_blocked_explicit_init`.
        Function* blocked_explicit = nullptr;
        // The pick came from the `allow_udc` leg — the caller must run
        // `maybe_convert_arg_via_ctor` on the arguments for real.
        bool needs_conversion = false;
        // #2593 — `ctor` is null because the concrete pick TIED (two or
        // more viable constructors no rule orders) and no later leg
        // found one: the caller must not construct nothing silently.
        bool ambiguous = false;
    };
    // `arg_irs` is read only for the #801 `nullptr` exception.
    // The #544 `allow_udc` leg runs on every route since #1873 (the
    // namespace-scope one included — #1251 made its conversion
    // runnable without a `current_fn_`). `forwarding_tiebreak` is false
    // on the member-initialiser route only: #1128's tiebreak
    // MATERIALISES the class's ctor template to ask its question, and
    // that route never ran it (a decoy instance per member of a class
    // with a converting ctor template — `allocator(const allocator<U>&)`
    // — is what switching it on costs; not measured as a win).
    InitCtorPick select_init_ctor(Class* cls,
                                  const std::vector<TypePtr>& arg_types,
                                  const std::vector<IrNodePtr>& arg_irs,
                                  const Node& args_holder,
                                  const Node& loc_src,
                                  ConvInit init_ctx,
                                  bool forwarding_tiebreak = true,
                                  bool check_access = true);
    // The same of operands that are only looked at. `quiet`: nobody constructs yet, so nothing is reported.
    InitCtorPick select_init_ctor(Class* cls,
                                  const std::vector<TypePtr>& arg_types,
                                  const std::vector<const IrNode*>& operands,
                                  const Node& args_holder,
                                  const Node& loc_src,
                                  ConvInit init_ctx,
                                  bool forwarding_tiebreak,
                                  bool check_access,
                                  bool quiet);
    // That of `new T(args)` and `::new (p) T(args)`: `initializer` holds the arguments, or is the one.
    InitCtorPick constructor_of_new(Class* cls, const std::vector<TypePtr>& types,
                                    const std::vector<IrNodePtr>& operands, const Node& initializer,
                                    const Node& loc_src);
    // #1128 / #1265 — [over.ics.rank]/3.2.3: an rvalue argument binds
    // an rvalue reference BETTER than an lvalue reference, so a
    // forwarding constructor TEMPLATE outranks a concrete
    // `const X&` one. Neither half of that is in `ctor_param_score`:
    // it peels one reference off both sides (a `const T2&` and a
    // `U2&&` parameter are indistinguishable to it), and a ctor
    // template owns no `Function` on the class until something
    // instantiates it, so it is not even a candidate.
    // `crowned` is the concrete winner; the answer is `crowned` unless
    // the template beats it. Deliberately narrow, because
    // `try_instantiate_ctor_template` MATERIALISES an instance: it
    // runs only when `crowned` binds a class-typed RVALUE argument to
    // a parameter that is NOT an rvalue reference, and its result is
    // taken only if the template's parameter at every such position IS
    // one. An lvalue argument, a scalar, or a ctor that already takes
    // `X&&` there keeps the concrete pick untouched.
    // `arg_asts` may be null — then the ASTs are the non-null children
    // of `args_holder`, which is how every positional caller builds
    // `arg_types`; the placement-new route passes its own list because
    // its `args_holder` can be a single non-ArgList node.
    // #1116 — ONE argument of `cls` itself against a crowned copy / move
    // constructor is `prefer_self_ctor_template`'s question first (an
    // lvalue too: `B(U&&)` [U = B&] beats `B(const B&)` by /3.2.6).
    // #3124 — an inherited constructor template takes part as well
    // ([namespace.udecl]/13): `D : B { using B::B; }` with B's
    // `template<class U> B(U&&)` against an inherited `B(const X&)`.
    Function* prefer_forwarding_ctor_template(
        Class* cls, Function* crowned,
        const std::vector<TypePtr>& arg_types,
        const std::vector<const Node*>* arg_asts,
        const Node& args_holder, const Node& loc_src,
        bool allow_explicit);
    // #3124 — does `cls` have a constructor TEMPLATE among its
    // candidates: one it declares, or one a `using B::B;` inherits from
    // a base, transitively ([namespace.udecl]/13, what
    // `try_instantiate_inherited_ctor_template` deduces). The cheap gate
    // of a ctor-template leg that must see inherited templates too;
    // `class_declares_ctor_template` alone answers for `cls`'s own body.
    bool class_has_ctor_template_candidates(Class* cls);
    // #3124 r2 — does the constructor-template INSTANCE `ctor` (or an
    // inherited forwarder of one) need a user-defined conversion at a
    // class-typed parameter: an argument of non-class type, or of a
    // class that is neither the parameter's nor derived from it.
    // Deduction accepts such a NON-DEDUCED parameter ([temp.arg.explicit]/7,
    // [temp.deduct.call]/4), so the template legs crown the instance
    // without the `allow_udc` retry that sets `needs_conversion` — the
    // arg loops ask this instead, and run `convert_arg_for_udc_ctor`.
    // Concrete constructors answer false: their pick already says.
    // An argument of unknown type answers false (one-sided).
    bool template_ctor_needs_arg_conversion(
        const Function* ctor, const std::vector<TypePtr>& arg_types);
    // #3124 r3 — the same position test for ANY constructor: what the
    // template RESCUE returned may be a non-template — the inherited
    // forwarder of a concrete `C(double, Z)` that a deduced `C<double>`
    // instance's identical signature resolves to — and it converts too.
    // #3149 — `arg_asts`, when given and laid out like `arg_types`,
    // exempts a braced-init-list argument at an `initializer_list`
    // parameter: [over.ics.list]/5 converts it element by element (no
    // constructor of the parameter class runs on the lowered element),
    // and `build_deferred_brace_args` builds the list once the
    // constructor is picked.
    bool ctor_args_need_udc(const Function* ctor,
                            const std::vector<TypePtr>& arg_types,
                            const std::vector<const Node*>* arg_asts = nullptr);
    // #3124 r3 — [over.match.best]/2 between `tf`, a constructor-template
    // instance `template_ctor_needs_arg_conversion` says converts some
    // argument through a user-defined conversion, and `concrete`, the
    // non-template the `allow_udc` pick crowned for the same arguments.
    // Every route crowned the template leg BEFORE that pick ran, so the
    // template won unranked (`template<class U> C(U, Z)` over `C(double,
    // Z)` for `(1.5, 8)`, a tie the non-template wins by /2.4; over
    // `C(double, Z, int)` for `(1.5, 8, 9)`, which is better at the
    // third argument). Position by position: a standard conversion
    // sequence beats a user-defined one ([over.ics.rank]/2.1); two
    // user-defined ones are compared only into the SAME class (else
    // indistinguishable here: the non-template is kept); two standard
    // ones by their arithmetic rank or a whole scorer band. `tf` wins
    // only when it is better somewhere and worse nowhere; a tie or a
    // mixed answer keeps `concrete`, the pre-#3124 pick.
    Function* rank_udc_template_against_concrete(
        Function* tf, Function* concrete,
        const std::vector<TypePtr>& arg_types,
        const std::vector<bool>* arg_is_null);
    // #1944 — [over.match.best]/2: a constructor TEMPLATE whose
    // conversion sequences are BETTER than the crowned concrete ctor's
    // wins; the non-template preference (/2.4) only breaks a TIE. The
    // concrete pickers never see a template (it owns no `Function` until
    // instantiated), so `V(const bool&)` beat `template V(const T&)` for
    // an `int` argument through the boolean conversion. Hands back
    // `crowned` unchanged unless the instantiated template scores
    // STRICTLY higher on the same scorer; runs only when `crowned` is
    // not already an exact match at every position.
    //
    // refbind S5 — `veto` is the pick's own [dcl.init.ref]/5 veto, so
    // both sides of the comparison are scored by the same rules. A
    // CLASS argument is weighed too, but only where `crowned` binds it
    // to a BASE of its class (a derived-to-base Conversion the
    // template's identity binding beats, [over.ics.rank]/4.4): every
    // other class position is the copy / move constructor's or the
    // forwarding tiebreak's business, as before.
    Function* prefer_better_ctor_template(
        Class* cls, Function* crowned,
        const std::vector<TypePtr>& arg_types,
        const std::vector<bool>* arg_is_null,
        const Node& args_holder, const Node& loc_src,
        bool allow_explicit,
        const callable_select::BindingVeto* veto = nullptr);
    Function* prefer_better_ctor_template_by_score(
        Class* cls, Function* crowned,
        const std::vector<TypePtr>& arg_types,
        const std::vector<bool>* arg_is_null,
        const Node& args_holder, const Node& loc_src,
        bool allow_explicit,
        const callable_select::BindingVeto* veto);
    // The same question asked of the semantic picker over all constructors
    // of the class (`best_constructor_if_template`), for what the scorer
    // above cannot tell apart: `const T&` against `U&&` for a prvalue,
    // `const int*` against `T*` for an `int*`. `crowned` stays when an
    // argument's class is `cls` or derived from it.
    Function* prefer_ranked_ctor_template(
        Class* cls, Function* crowned, const std::vector<TypePtr>& arg_types,
        const Node& args_holder, const Node& loc_src, bool allow_explicit);
    // IR-aware adapter to prefer_self_ctor_template. Requires one
    // argument whose lowered type is cls; category, cv, implicit special
    // members and guarded templates use that shared semantic proof.
    // #2938 — for an XVALUE of `const C` it first asks
    // `prefer_const_rvalue_ctor` (a declared `C(const C&&)` beats the
    // copy constructor, [over.ics.rank]/3.2.3).
    Function* prefer_same_class_ctor_template(
        Class* cls, Function* crowned, const Node& args_holder,
        const IrNode* arg_ir, const Node& loc_src, bool allow_explicit,
        InitCategory first_arg_cat = InitCategory::AsWritten);
    // The one constructor whose parameter is exactly what an object of `cls` itself is, `C&&` for an rvalue and
    // `const C&` for a constant lvalue: another one or a template can only tie with it, and loses then
    // ([over.match.best]/2.4). Null where that is not so simple: two of them, a deleted one, one with a
    // `requires` or, with `copy_init`, an `explicit` one.
    static Function* ctor_of_exact_object(const Class& cls, bool rvalue, bool is_const, bool copy_init);
    // #2938 — [over.ics.rank]/3.2.3 for an xvalue of `const C`: a
    // declared `C(const C&&)` binds it directly with the same cv as the
    // copy constructor's `const C&` and binds an rvalue to an rvalue
    // reference, so it is the better candidate. The callers' cv-less
    // probe spells such an argument as an LVALUE (#648 — `C(C&&)` must
    // not bind it), which crowns the copy constructor; this replaces a
    // `crowned` that is the `const C&` binding (or null) by the class's
    // own `C(const C&&)`, deleted or not — a deleted best match is the
    // caller's diagnosis. `allow_explicit` false skips an explicit one.
    Function* prefer_const_rvalue_ctor(Class* cls, Function* crowned,
                                       bool allow_explicit);
    // #2962 — in a COPY-initialisation of `cls` from one argument of
    // `cls` whose only non-template candidate was `explicit` (and so is
    // none, [over.match.copy]/1), the constructor TEMPLATE the argument
    // deduces is the only candidate left: instantiate it and return it
    // when it is not explicit and its first parameter is a reference to
    // `cls` or to a base of it that [dcl.init.ref]/5 lets bind the
    // argument. Null otherwise — and, by the refbind S5 rule, whenever a
    // ctor template of the class is guarded or constrained, because
    // nothing here evaluates the guard.
    Function* copy_init_ctor_template_only(Class* cls, const Node& args_holder,
                                           const IrNode* arg_ir,
                                           const Node& loc_src,
                                           InitCategory first_arg_cat);
    // #2179 — is argument expression `e` known to be CONST? The emitter's
    // receiver reading (`ast_receiver_is_const`) or the #648 / #793 const
    // veto's (`is_const_qualified_expr_shape`, alias-reducing so
    // `std::move(cm)` reads const); an unknown shape reads non-const.
    bool argument_is_const(const Node& e,
                           value_category::MemberProof proof
                               = value_category::MemberProof::Unknown);
    // refbind S5 (#2275) — the veto for one argument list. `irs[k]` is
    // the lowered argument (null when there is none — no veto there),
    // read for the #1506 proof and for its type's shape, which the
    // semantic type of `args[k]` must agree with; `cat0` is a caller's statement about the FIRST
    // argument's category (the return route's implicit move, #1381's
    // `Rvalue`; #1391's `Lvalue`), which wins over the classifier.
    // refbind S6 — `types[k]`, when given, is the argument's lowered
    // TYPE for a slot with no IR node (`irs[k]` null): a caller that
    // typed the operand without lowering it (bind_callsites.cpp's
    // `operator=` tie-breaks read `infer_type`). Such a slot has no
    // #1506 proof; the semantic classifier alone names its category.
    SemanticBindingVeto binding_veto(const std::vector<const Node*>& args,
                                       const std::vector<const IrNode*>& irs,
                                       InitCategory cat0
                                           = InitCategory::AsWritten,
                                       const std::vector<TypePtr>* types
                                           = nullptr) const;
    // The [over.match.copy]/1 diagnosis both routes emit, deduplicated
    // per site through `deleted_call_reported_`.
    void report_blocked_explicit_init(const Node& site, Class* cls);
    // C8 / P2573 — "call to deleted constructor 'X'" at `site`, once
    // (`deleted_call_reported_`). One body for the ctor-call route and
    // the funnel (#1050 B5).
    void report_deleted_ctor_pick(const Node& site, const Function& ctor);
    // #2800 — [except.handle]/15: a handler `catch (T t)` of class type
    // copy-initialises `t` from an LVALUE (the exception object or its
    // `T` base subobject), so the copy constructor that lvalue selects
    // must be usable. Reports a deleted one at `site` (the handler's
    // declaration); one-sided — of a class with a constructor template
    // only a deleted template is judged (lower_byval.cpp).
    void report_deleted_handler_copy(Class* cls, const Node& site);
    // The constructor of `cls` that lvalue selects for the handler `site`
    // (null: the implicit copy constructor, which has no Function).
    Function* handler_copy_pick(Class* cls, const Node& site);
    // #3319 — that constructor as a function of two parameters, what a
    // backend calls for a handler: a `K(const K&, int = 2)` through
    // `__handler_copy(this, src) { K(this, src, 2); }`. Null: the class's own
    // copy constructor takes no more (`handler_copy_constructor`).
    Function* handler_copy_function(Class* cls, const Node& site);
    std::unordered_map<const Class*, Function*> handler_copies_;
    // #2940 — the selected constructor `ctor` of `cls` is provably
    // inaccessible from `current_scope_` (`selected_conversion_provably_
    // inaccessible`, one-sided): its Declaration, else null.
    // `report_inaccessible_ctor_pick` says so
    // at `site`, once (`deleted_call_reported_`), with `what` as the
    // message when given. Every route that selects a constructor for a
    // complete object calls it; a base-subobject mem-initializer does not.
    const Declaration* ctor_pick_provably_inaccessible(const Function& ctor,
                                                       const Class* cls);
    void report_inaccessible_ctor_pick(const Node& site, const Function& ctor,
                                       const Class* cls,
                                       const char* what = nullptr);
    // #3334 — `ctor`, selected at `site` for `args` arguments, is one of two
    // inherited constructors no rule orders (`Function::ambiguous_with`):
    // reports it, once. `D d;` through `A(int = 0)` and `B(int = 0)` stays
    // accepted: g++ rejects it, clang does not.
    void report_ambiguous_inherited_ctor_pick(const Node& site,
                                              const Function& ctor,
                                              std::size_t args);
    // Its verdict from an explicit context `from`: the Declaration of the
    // constructor `ctor` names (an inherited one's base constructor) when
    // it is provably inaccessible there, else null (#2956).
    const Declaration* inaccessible_ctor_declaration(const Function& ctor,
                                                     const Scope* from);
    // The Declaration whose `ast_node` is `n`, a `CtorDecl` / `CtorDef`
    // or a `VarDecl` (null for anything else, or a synthesised node),
    // through `access_decl_by_ast_`, indexed lazily over
    // `st_.all_decls()` (append-only).
    const Declaration* access_declaration_of(const Node& n);
    std::unordered_map<const Node*, const Declaration*> access_decl_by_ast_;
    std::size_t access_decls_indexed_ = 0;
    // `current_scope_` as `lower_global_initializers` left it for the
    // global being initialised (`cmp_current_global_`): the scope of the
    // last body lowered, i.e. NOT the initializer's own. While it is
    // still in force, the access check reads the variable's own
    // Declaration's scope instead (#2940).
    Scope* global_init_scope_ = nullptr;
    // #2283 / #2081 — every constructor route that found NO constructor
    // for a non-aggregate used to fall back to something silent (a
    // member-wise write, a forced wrong call, a bare `New`, a dropped
    // mem-initializer). Where it is PROVABLE that no constructor of
    // `cls` is viable for the lowered arguments (`no_ctor_provably_
    // viable`), report "no matching constructor" once per `site` —
    // deferred to the driver, so a body [temp.inst]/3 never
    // instantiates is not blamed. Returns whether it reported.
    bool report_no_viable_ctor(Class* cls,
                               const std::vector<const IrNode*>& arg_irs,
                               const std::vector<const Node*>& arg_asts,
                               const Node& site);
    bool report_no_viable_copy_init(Class* cls, const IrNode& arg,
                                    const Node& arg_ast, InitCategory cat,
                                    const Node& site);
    // Does provably no conversion function make a `to` of `object`, of the class `from` and
    // written `e` ([over.match.copy]/1.2)? Not one that is explicit in a copy-initialization, or not
    // for a const object, or not for an lvalue.
    bool no_conversion_to_class(Class* to, Class* from, const IrNode& object, const Node& e,
                                InitCategory cat, bool allow_explicit);
    bool lowering_template_instance_body() const;
    bool no_ctor_provably_viable(Class* cls,
                                 const std::vector<const IrNode*>& arg_irs,
                                 const std::vector<const Node*>& arg_asts);
    // #1337 — the assignment twin of `report_deleted_ctor_pick`: report
    // the use of a deleted `operator=` (user `= delete` or the
    // [class.copy.assign]/7 deletion the synthesis recorded) and answer
    // with the Placeholder that replaces the bitwise image.
    IrNodePtr refuse_deleted_assign(const Node& site, const Function& op,
                                    bool always_placeholder = true);
    // #1050 — the class-level deletion (no Function, #1392) and the
    // shared report/deferral core both spellings end in.
    // #2906 — `rhs_selects_move`: the right operand is a non-const
    // rvalue (`AssignRhsCategory::Rvalue`), so the report says why THIS
    // assignment has no operator.
    IrNodePtr refuse_deleted_assign(const Node& site, const Class& cls,
                                    bool rhs_selects_move,
                                    bool always_placeholder);
    IrNodePtr refuse_deleted_assign(const Node& site, const std::string& msg,
                                    bool always_placeholder);
    // #1147 — the same report for a deleted non-constructor member.
    void report_deleted_call_pick(const Node& site, const Function& fn);
    // `x @ y` calls a member `operator@` that is private where the expression stands.
    void report_inaccessible_operator(const Node& op, const Function& target);
    void report_inaccessible_conversion(const Function& fn, const Class* cls, const Node& at);
    const Scope* initializer_access_scope();
    // An object of `from` initializes or binds as one of its base class `to`, which is private there or no single one.
    // `object`: an object of `to` is made, which another constructor than the copying one may do.
    void report_invalid_base_conversion(const Node& site, const Class& from, const Class& to, bool object = false);
    // The same for an expression of the type `from`, a class or a pointer to one, that initializes a `to`, and for a
    // `static_cast` (`down`: also to a derived class).
    void report_invalid_base_conversion(const Node& site, TypePtr from, TypePtr to, bool object = false, bool down = false);
    // ... of one of two compared pointers to their composite pointer type ([expr.type]/4).
    void report_invalid_composite_pointer(const Node& site, TypePtr one, TypePtr other);

    IrNodePtr build_class_brace_init_block(const Node& var_decl_ast, Variable* v_ptr, const Node& args_holder);
    // #1369 / #1174 — [except.ctor]/3 for the member-wise brace
    // initialisation `build_class_brace_init_block` emitted into
    // `block` (statements `[first, end)` initialise `v` member by
    // member): rewrite them into a cleanup ladder — after the last
    // statement of each direct element whose destruction runs code, a
    // `Try` whose landing-pad cleanup destroys that element,
    // recursively for a nested aggregate / array element — and append a
    // statement marking `v` constructed (#696), so its scope-exit
    // destructor runs only once every element was built. Returns false
    // (and leaves `block` untouched) for a shape it does not recognise.
    // #1145: `v` may also be an ARRAY built element by element (a static
    // `initializer_list`'s promoted backing array); no mark then.
    // `element_marks` (C03 r2, an AUTOMATIC array `P arr[2] = {…}`): the
    // array's elements get no handler of their own — each completed class
    // element is marked constructed instead (#696 / #705, flat index), so
    // the scope-exit destruction, guarded per element, destroys exactly
    // the built ones; only the inside of an element is laddered.
    // `root` (C03 r2, a mem-initializer `H(int x) : p{T(1), T(x)} {}`):
    // the object is the lvalue `root` (`this->p`) rather than a variable;
    // `v` is null then, and nothing is marked — the constructor's own
    // ladder owns the member once it is complete. An ARRAY `root` with
    // `element_marks` (`: ps{{T(1), T(2)}, …}`) ladders only the inside
    // of each element and ends an element built member by member with
    // `&this->ps[i];`, the one statement per element the constructor's
    // element ladder (#3171) marks.
    bool ladder_aggregate_init(IrNode& block, std::size_t first, Variable* v,
                               const Node& src, bool element_marks = false,
                               const IrNode* root = nullptr);
    void end_built_elements(IrNode& seq, Variable* v, const Node& src);
    // #2431 — the AGGREGATE initialisation of a DECLARED object
    // (`A a{1};`, `A a = {1};`, `A a(1);`): the prvalue's own
    // `Construct` (`lower_class_construct`) the variable is lent to,
    // exactly as `A a = A{1};`, so every element — a default member
    // initializer included — is initialised once, in place. Only where
    // that builder declines does the default-initialise-then-assign
    // block (`build_class_brace_init_block`) remain, as for the prvalue.
    IrNodePtr build_declared_aggregate_init(const Node& var_decl_ast, Variable* v_ptr,
                                            const Node& args_holder);

    // Append the per-member `Assign` statements of an aggregate
    // brace-init into `block`. `base_lvalue` is the lvalue IR of the
    // object being initialised (a `VarRef` at the top level, a
    // `FieldAccess` for a nested struct member) and is CLONED once per
    // member — the caller keeps ownership. Nested `InitList`s for
    // array- and struct-typed members recurse (#272). Returns false
    // when the shape is unhandled, in which case the caller must drop
    // the whole block and fall back to its other init paths.
    // #704 — `sibling_covered` (optional) reports whether every
    // sibling-reading NSDMI slot was supplied or re-emitted, which is
    // what licenses `ctor_init_storage` on the caller's VarDecl.
    // #3173 — `storage`: the mode the storage build of the object being
    // decomposed ran in. `CtorOwned` skipped the default member initialisers
    // of an `nsdmi_ctor_owned` class, `None` those of every class: no
    // constructor of `cls` running here, the list must apply the ones it
    // leaves out itself — see `emit_unsupplied_sibling_nsdmi`. Nested members
    // have the mode of `member_storage_mode`, the interpreter's own rule.
    bool emit_class_aggregate_assigns(IrNode& block, Class* cls, const IrNode& base_lvalue, const Node& init_list, bool* sibling_covered = nullptr,
                                      bool nsdmi_applied = false,
                                      NsdmiMode storage = NsdmiMode::Eager);
    // The mode of member `fi` of an object of class `cls` whose storage was
    // built in `mode`: a member whose own default member initializer was left
    // out (`own_initializer_left_out`) is not built at all, so neither is
    // anything inside it (`object_init::member_default`).
    static bool own_initializer_left_out(const Class* cls, NsdmiMode mode) {
        return mode == NsdmiMode::None || (mode == NsdmiMode::CtorOwned && cls->nsdmi_ctor_owned);
    }
    static NsdmiMode member_storage_mode(const Class* cls, std::size_t fi, NsdmiMode mode);
    // Does an eager storage build of an object of type `t` apply a default
    // member initializer?
    static bool storage_applies_any_initializer(TypePtr t);
    // #3173 — the lowering face of `ir::member_ctor_owns_nsdmi`, the
    // interpreter's `member_nsdmi_mode` rule: a storage build that skips
    // the default member initialisers of a constructor-owned object
    // (`NsdmiMode::CtorOwned`) keeps skipping them in a member of class
    // `k` exactly when that predicate holds.
    static bool member_storage_ctor_owned(const Class* k);
    // #3173 — member `fi` of `owner`, at `member_lv`, is default- or
    // value-initialised in a constructor of `owner` and NO constructor of
    // its class runs (it has no default constructor with a body): when
    // the storage build skipped its default member initialisers by the
    // class-level `member_ctor_owns_nsdmi` rule, apply them here, so the
    // member ends exactly as an eager storage build leaves it.
    // `std::optional`'s `storage_()` over `struct Conn { int fd = -1;
    // Conn(int f) {…} }` left `fd` zero.
    void apply_member_nsdmi_without_ctor(IrNode& block, Class* owner,
                                         std::size_t fi,
                                         const IrNode& member_lv,
                                         const Node& at);
    // #3173 — while `build_class_brace_init_block` runs: the statements
    // `emit_unsupplied_sibling_nsdmi` added for a class-typed or array
    // default member initializer, withdrawn if the declaration's storage
    // build turns out to evaluate the initialisers itself.
    std::vector<const IrNode*>* aggr_nsdmi_emitted_ = nullptr;
    // #3173 — `emit_array_assigns` decomposing a class element: the mode
    // the storage of the array's elements was built in.
    NsdmiMode array_storage_ = NsdmiMode::Eager;
    // The elements stored are those of a base subobject (`: B{…}`): no default
    // constructor has built the bases that the clauses do not reach.
    bool base_elements_unbuilt_ = false;
    IrNodePtr build_returned_aggregate(const Node& init_list, TypePtr ret_t);

    // #702 — after the supplied elements have been assigned, every OWN
    // slot the list left out keeps the value the enclosing `VarDecl`
    // default-construction gave it. That is wrong for a default member
    // initializer that reads a SIBLING (`struct S { int a = 3; int b =
    // a * 2; };` with `S s{7}` — `b` must be 14, not 6), because the
    // class-wide `field_init_ir` copy only ever sees the class's own
    // defaults. Re-evaluate those initializers here, in declaration
    // order, against the object being initialised. `supplied[i]` is
    // true for every slot the element loop already wrote.
    //
    // #3173 — a class-typed or array member the list leaves out is
    // applied too, through `NsdmiInit`, when the mode `storage` of the
    // storage build skipped it: nothing else would build it.
    bool emit_unsupplied_sibling_nsdmi(IrNode& block, Class* cls, const IrNode& base_lvalue, const std::vector<bool>& supplied, bool nsdmi_applied = false,
                                       NsdmiMode storage = NsdmiMode::Eager);

    // Retarget a member initializer that was lowered against the
    // synthetic receiver `self` so it reads through `base_lvalue`
    // instead: every `Deref(VarRef(self))` becomes a clone of that
    // lvalue. Returns false when a reference to `self` survives in a
    // shape this rewrite doesn't model, in which case the caller must
    // drop the lowered expression rather than emit a dangling read.
    bool rebind_minit_receiver(IrNodePtr& n, const Variable* self, const IrNode& base_lvalue, const Node& src);

    // Lower ONE element of an aggregate initialiser against the
    // destination member's type `target` — a nested `InitList` needs
    // that type to build its own `Construct` (#272). Falls back to
    // `to_rvalue(lower_expr(...))` for ordinary element expressions.
    // `decl_type`: the destination's type as spelled in user source
    // (`spelled_field_type` / `spelled_param_type`) — required, as for
    // `bind_ref`, which a reference destination reaches; `nullptr` where
    // the destination cannot be a reference (an array element, an
    // initializer_list backing element). `destination`: the declared type
    // for a conversion, where `decl_type` says nothing (an array, an instance).
    IrNodePtr lower_aggregate_element(const Node& val_ast, TypePtr target,
                                      const Node* decl_type, const Node* destination = nullptr);

    // Emit `ExprStmt(Call(ctor, &<member lvalue>, args…))` into
    // `block` for a nested brace list whose destination subobject has
    // a user-declared ctor — `[dcl.init.aggr]/4.2` copy-initialises
    // that member, it does not decompose it (#272). `member_lvalue` is
    // CLONED (the caller keeps ownership). Returns false when no
    // callable ctor matches, in which case the caller drops the block
    // and falls back to its other init paths.
    // #2940 — `check_access`: the member is a complete object of the
    // class (a member's `m{…}` mem-initializer), so the selected
    // constructor's access is checked; false for a base subobject.
    // #2956 — so is an aggregate's member or element and a
    // default-initialised array element.
    // `storage`: the mode the member's storage was built in. The implicit
    // default constructor that `{}` runs on an aggregate leaves the default
    // member initializers inside its members to the storage build, so where
    // that left them out (`None`) the aggregate is initialised element by element.
    bool emit_member_ctor_call(IrNode& block, Class* member_cls, const IrNode& member_lvalue, const Node& init_list,
                               bool check_access = false, bool default_init = false,
                               NsdmiMode storage = NsdmiMode::Eager);

    // Structural deep-clone of an already-lowered lvalue chain
    // (VarRef / FieldAccess / Subscript / Deref). Tree-IR nodes own
    // their children, so an initialiser that needs the same base
    // lvalue once per member has to rebuild it each time.
    IrNodePtr clone_lvalue_ir(const IrNode& n, const Node& src);
    // #2300 T7c — `lvalue = Construct(cls)`: the object VALUE-initialised
    // (zero, then its default member initialisers — what the cell model's
    // zero cells used to answer) before an aggregate's element stores.
    void emit_value_init_store(IrNode& block, Class* cls,
                               const IrNode& lvalue, const Node& src);
    // #2300 T7c — `ZeroFill(lvalue)`: value-initialisation's zero step
    // ahead of the default-initialisation (ir.h `IrKind::ZeroFill`).
    // #2300 T7d-3 — `mode` (the node's `int_value`): 0 a complete object,
    // 1 a BASE subobject, 2 a delegating constructor's `*this` (a base
    // subobject unless the activation is the most-derived one).
    void emit_zero_fill(IrNode& block, IrNodePtr lvalue, const Node& src, int mode = 0);

    // Lower `auto [a, b, …] = init;` per [dcl.struct.bind]. The
    // produced IR is a Block:
    //   1. A hidden `__sb_N` local of the initializer's type — copies
    //      the source value (or binds it as a reference when the
    //      binding-decl uses `auto&` / `const auto&`).
    //   2. One reference-typed local per binding name. Each is
    //      initialised with `AddrOf(FieldAccess(__sb, i))` for class
    //      sources or `AddrOf(Subscript(__sb, i))` for array sources,
    //      so reading / writing the binding flows through to the
    //      element. Bindings stay references uniformly; the source-
    //      level `auto` vs `auto&` distinction is captured by what
    //      `__sb` holds (copy vs reference).
    IrNodePtr lower_structured_binding_decl(const Node& n);
    std::string decomposition_fault(const Node& bracket, TypePtr type, const Class* cls, const Class* holder,
                                    const std::vector<std::size_t>& slots);

    // True iff `type_spec` has a `ReferenceType` wrapper anywhere
    // along the chain (`auto&`, `auto&&`, `const auto&`).
    static bool type_spec_has_reference(const Node& t);

    IrNodePtr lower_expr(const Node& n);

    // `42_kg` / `3.14_pi` / `'c'_ch` — a literal carrying a
    // `ud_suffix` IS a call to `operator""_kg(42ULL)`
    // ([lex.ext]/2), not the bare literal. Returns that Call, or
    // null when the literal is not a UDL (or its operator was never
    // pinned / collected), in which case `lower_expr` lowers the
    // plain constant as before.
    IrNodePtr try_lower_udl(const Node& n);

    // Recursive AST constexpr evaluator for integral expressions.
    // Used by `fold_constexpr_init` to evaluate trait-style class
    // member initializers like `ratio<N, D>::num` whose substituted
    // bodies mix BinaryOps, TernaryExprs, and calls into other
    // constexpr functions (`std::__ratio_gcd(...)`). Returns the
    // computed value, or `std::nullopt` if the expression doesn't
    // reduce — caller falls back to other folds / placeholders.
    //
    // `vars` carries parameter bindings during function-call
    // recursion (param name → bound int value).
    // `active_calls` guards against runaway constexpr recursion;
    // depth-capped at 64 to bound any pathological case.
    std::optional<std::int64_t> eval_int_constexpr(const Node& expr, std::unordered_map<std::string_view, std::int64_t>& vars, std::unordered_set<const Node*>& active_calls, int depth = 0);

    // Fold a constexpr-variable's initializer expression into an IR
    // constant node, when the shape is one of a small recognised set
    // of literal-or-cast-of-literal forms. Returns null if the init
    // doesn't reduce to a constant via these shapes — callers fall
    // back to the surrounding placeholder. Bounded by `depth` so a
    // pathological self-referential init (shouldn't be legal, but
    // defend) doesn't recurse forever.
    //
    // Shapes recognised (post-ParenExpr / post-substitute):
    //   IntegerLit / BoolLit / FloatLit               — direct
    //   ParenExpr(inner)                              — peel
    //   UnaryOp(`-` / `+` / `~`, IntegerLit)          — negate / etc.
    //   CastExpr(BuiltinType, inner)                  — converted (`constant_as`)
    //   CallExpr(BuiltinType, ArgList(inner))         — functional cast
    //   CallExpr(NameRef alias-to-builtin,
    //            ArgList(inner))                      — `size_type(-1)`
    IrNodePtr fold_constexpr_init(const Node& init, const Node& loc_src, int depth = 0);

    // The constant `c` converted to `to` ([conv.integral], [conv.bool], [conv.fpint]): a
    // constant again, or a `Convert` of one. Between types that are not arithmetic the
    // payload is the same.
    IrNodePtr constant_as(IrNodePtr c, const TypePtr& to, const Node& src);

    // #2201: retain the object identity of runtime constexpr member uses.
    IrNodePtr constexpr_member_object(const Declaration& d, const Node& src);
    void check_constexpr_mutation(const IrNode* target, const Node& src);
    static bool selects_bit_field(const IrNode& lv, bool selected);
    IrNodePtr hold_selected_place(IrNodePtr lv, IrNode& decls, std::function<IrNodePtr()>& again, const Node& src);

    IrNodePtr lower_name_ref(const Node& n);

    // [over.over] — pick ONE function out of an overload set using the
    // type the expression is being converted to. `mark_dependent_names`
    // deliberately leaves an overloaded name unpinned (resolver.cpp:309)
    // so the call-site picker can narrow it; when the name appears in a
    // NON-call position (`int (*p)(double) = f;`, `g(f)`, `return f;`)
    // there is no picker, and lowering used to fall through to the
    // "ambiguous or unresolved name" Placeholder. The destination type
    // travels down through `overload_target_` (set by the initializer /
    // argument / return sites via `TargetTypeScope`); a candidate wins
    // only when its signature matches the target function type EXACTLY,
    // and a tie yields null so the Placeholder stays. Returns the
    // `FuncAddr`, or null when the target can't disambiguate.
    IrNodePtr select_overload_by_target(
        const Node& n, const std::vector<const Declaration*>& cands);

    // `node`, the value of the name `n` of the functions `cands`, marked for
    // `select_from_overload_set` when it names several (`IrNode::overload_set`).
    IrNodePtr mark_overload_set(IrNodePtr node, const std::vector<const Declaration*>& cands);

    // The value `e` of an overloaded name converted to `want`: the function
    // of that type takes its place, when there is exactly one.
    void select_from_overload_set(IrNodePtr& e, TypePtr want);

    // #1447 — the ONE route from "a name in expression position denotes
    // a set of function declarations" to a `FuncAddr`. Three steps, in
    // this order: a lone candidate decays straight ([conv.func]);
    // otherwise [over.over] narrows the set with `overload_target_`;
    // otherwise the CB-167 "declaration and definition are two
    // `ir::Function`s" collapse of #1411 proves the set is ONE entity.
    // Every step ends in `prefer_definition_over_declaration`, so the
    // pointer names the body rather than the body-less twin. Returns
    // null when nothing in `cands` answers — the caller keeps its own
    // Placeholder. `lower_name_ref` (unqualified `&g`) and
    // `lower_qualified_name` (qualified `&ns::g`) are the two callers;
    // before #1447 only the first had any of this (#1052 — one
    // predicate, not two drifting copies).
    IrNodePtr lower_function_name_ref(
        const Node& n, const std::vector<const Declaration*>& cands);

    // #1447 — the function declarations a QualifiedName in expression
    // position names: qualified lookup of the whole component path,
    // filtered to `DeclKind::Function`. `pinned` is the resolver's own
    // answer when it has one; it is used as the fallback (and is kept
    // in the set) so a name the lookup cannot re-derive still lowers.
    std::vector<const Declaration*> qualified_function_candidates(
        const Node& n, const Declaration* pinned);

    // #1983 r2 — a FuncAddr whose member cv / ref qualifiers differ
    // from the [over.over] target type only in `fn_quals` is
    // ill-formed ([conv.mem]); returns a Placeholder then, else `fa`.
    IrNodePtr refuse_member_fn_qual_mismatch(const Node& n, IrNodePtr fa);

    // RAII setter for `overload_target_`. Nesting is fine: the previous
    // target is restored on scope exit, so `g(f)` inside an initializer
    // narrows its argument against `g`'s parameter, not the variable.
    struct TargetTypeScope {
        Lowerer& lo;
        TypePtr saved;
        TargetTypeScope(Lowerer& l, TypePtr t)
            : lo(l), saved(l.overload_target_) {
            lo.overload_target_ = t;
        }
        ~TargetTypeScope() { lo.overload_target_ = saved; }
        TargetTypeScope(const TargetTypeScope&) = delete;
        TargetTypeScope& operator=(const TargetTypeScope&) = delete;
    };

    // QualifiedName in expression position (`ns::value`, `Cls::s_count`,
    // `E::Red`, `[: ^^ns :]::value` post-splicer-fold). cpplet relies on
    // `mark_dependent_names` to have pinned `resolved_decl` on the
    // QualifiedName (or its leaf NameRef); we route through the leaf's
    // Declaration to dispatch to the right IR shape. Today only the
    // common scalar-yielding kinds are wired — enumerator, builtin-typed
    // constexpr variable; broader globals defer alongside cpplet's
    // GlobalVar IR work.
    IrNodePtr lower_qualified_name(const Node& n);

    // Search `cls`'s transitive base classes for a member named
    // `name`, returning the first hit (a constexpr Variable wins over
    // any other declaration on the same base). Used by
    // `lower_qualified_name`'s chain-walk fallback so `Derived::value`
    // reaches a `static constexpr` inherited from a class-TEMPLATE
    // base: `scope_builder` records only the PRIMARY template as the
    // base Declaration for a TemplateId base spec, so the semantic
    // qualified lookup can't see the instance's substituted member.
    // The IR-side `Class::bases` graph is already upgraded to the
    // instantiated classes, so walking it here grounds the read out.
    // CB-222.
    Declaration* find_member_in_bases(const Class* cls, std::string_view name);

    // Build a FieldAccess chain `Deref(this)`.f[path[0]].f[path[1]]…
    // navigating nested base subobjects to reach the targeted field.
    IrNodePtr synthesize_this_field_access(const Node& src, const std::vector<std::size_t>& path);

    // Walk `path` from `obj` (a struct lvalue of class `cls`), wrapping
    // each step in a FieldAccess. `subobj_after_first` flips the layout
    // we index into after the first step — the entry-level uses
    // complete layout (vbases + nv); subsequent steps use the nested
    // subobject's nv_fields, matching the storage shape that the
    // subobject Values were built with.
    IrNodePtr build_field_chain(IrNodePtr obj, Class* cls, const std::vector<std::size_t>& path, bool subobj_after_first, const Node& src);

    // Derived → base by-value binding ([class.copy] slicing). Rewrites
    // a `Derived` lvalue into a FieldAccess chain naming its `Base`
    // subobject, so the copy that follows copies a real `Base`.
    // Returns false (leaving `expr` untouched) when the adjustment
    // doesn't apply — same class, unrelated classes, an ambiguous base,
    // or a non-lvalue operand. `materialize_prvalue` (the caller's
    // `derived_prvalue_slices_to_base` answer): a class prvalue of the
    // DERIVED class — a by-value class-returning call, a `Construct` —
    // is first materialised as itself, a temporary of the
    // full-expression destroyed by its own destructor
    // ([class.temporary]/4), and its base subobject sliced from that
    // (the caller copies it).
    bool slice_to_base_subobject(IrNodePtr& expr, TypePtr target_t, const Node& src,
                                 bool materialize_prvalue = false);
    // wave-d11 — may `slice_to_base_subobject` materialise and slice the
    // class PRVALUE `raw` for a `target` slot? Only for a prvalue of a
    // class derived from `target`'s, a `target` class copied bitwise
    // (`!class_passed_by_address`: one passed by address binds the
    // derived prvalue through its copy / move constructor's reference
    // parameter, which materialises it, #2175), and only when the
    // constructor the initialisation selects is `target`'s own copy /
    // move or none (a `template<class T> B(T&&)` takes the derived
    // prvalue as what it is). `copy_init` as for `pick_copy_or_move_ctor`.
    bool derived_prvalue_slices_to_base(const IrNode& raw, TypePtr target,
                                        const Node& src, bool copy_init);

    // Build a `Call` to `target` for the operator-overload form of a
    // BinaryOp. Member operators consume LHS as `this` and RHS as the
    // single parameter; free operators take both sides as call args.
    // Each arg is bound according to the param's static type — by
    // value via `to_rvalue` for non-reference params, or via
    // `bind_ref` for `T&` / `const T&` params.
    IrNodePtr lower_overloaded_bin_op(const Node& n, Function* target);

    Function* resolve_binary_op_target(const Node& n);

    // `x` for the operand `{x}` of an assignment to a `cls`, where `x` is an object of `cls` or
    // of a class derived from it: the parameter of `operator=` is initialized from `x` itself
    // ([dcl.init.list]/3.9, [over.ics.list]/2), and an lvalue `x` is not moved from. `e` otherwise.
    const Node& object_in_list(const Node& e, const Class* cls);
    // refbind S6 — the `const T&` / `T&&` tie of an unpinned
    // `operator@=` answered by the ONE predicate instead of the
    // binding pass's own category rule. `cands` are the receiver's
    // same-class candidates whose parameter matches `rhs_t` exactly
    // after the IR's reference peel; `rhs` is the right operand.
    // Each candidate's parameter is asked through `binding_veto`
    // (`reference_param_binding`, overload.h): the refused ones drop
    // out, and of two that both bind — which, for an exact match of
    // one type, only a non-const RVALUE does — the `T&&` one wins by
    // [over.ics.rank]/3.2.3. Returns 1 with `*out` set when that
    // settles it; 0 when the predicate is silent for some candidate (a
    // by-value or synthesized parameter, an operand the semantic side
    // cannot type), 2 when it refuses every one, 3 when several bind
    // and /3.2.3 does not order them — in all three the caller keeps
    // its historical tie-break, unchanged.
    int semantic_assign_pick(const std::vector<Function*>& cands,
                             const Node& rhs, TypePtr rhs_t,
                             Function** out);

    // #647 — a derived class's own (usually implicitly synthesized)
    // `operator=` hides every base-class one. The AST resolver can
    // only pin user-written declarations, so it pins the base's;
    // this redirects such a site to the derived class's memberwise
    // assignment. No-op for every other operator / receiver shape.
    Function* redirect_to_own_assign(const Node& n, Function* target);

    Function* resolve_call_target_free(const Node& n, const Node& callee);

    // Redirect a body-less declaration Function to its same-signature
    // definition sibling (forward-decl / friend-decl shadow). CB-167.
    Function* prefer_definition_over_declaration(Function* target);

    IrNodePtr lower_binary_op(const Node& n);
    IrNodePtr lower_binary_operands(const Node& n);
    // The right operand of the assignment `e`, lowered from `n`, is evaluated
    // first: marks the call of an overloaded operator.
    void sequence_right_operand_first(IrNode& e, const Node& n);
    // `a().operator=(b())` of a class that is stored as its bytes, `e`: the object
    // is evaluated before the argument ([expr.call]/8), an `Assign` does the
    // reverse. The place of the object is held in a variable.
    IrNodePtr store_into_held_object(IrNodePtr e, const Node& n);
    // #2095 / #2505 — a `BinaryOp =` a desugaring synthesized from an
    // INITIALIZATION (ast.h `is_init_assign`: lower_coroutines.cpp's
    // frame stores) is lowered as the initialization it is, never through
    // the assignment lowering: a reference member is BOUND, a class
    // member is CONSTRUCTED in place (the store is lent to the
    // initializer's producer), and a spilled local — whose right operand
    // is its own `VarDecl` — is built by the declaration's own route
    // (`lower_var_decl`, every initializer form) in a slot the frame
    // member's store relocates in place. Null: not such a store, or a
    // scalar one the ordinary lowering already gets right.
    IrNodePtr lower_init_store(const Node& n);
    // #2300 T7d-4 review r2 — `this` is a prvalue ([expr.prim.this]/2):
    // an operator that needs an lvalue operand (an assignment, `++` /
    // `--`, built-in `&`) on it is ill-formed; reported at lowering.
    IrNodePtr refuse_this_as_lvalue(const Node& op, const Node& operand);

    // Pointer-to-member support (#611), shared with `lower_call_expr`
    // for the `(obj.*pf)(args)` shape. See lower_operators.cpp.
    NodePtr member_pointer_type_of(const Node& expr, const Node*& out_mpt);
    bool reject_invalid_member_pointer_receiver(const Node& application,
                                               const IrNode& receiver,
                                               const Class& owner);
    IrNodePtr lower_member_ptr_access(const Node& n);

    Class* class_of_object_type(const Node* t);
    Function* resolve_unary_op_target(const Node& n);

    IrNodePtr lower_unary_op(const Node& n);

    // Looks up a field in `cls`'s flattened list.
    //
    // The flat field list has one entry per physical subobject's
    // field, so:
    //   - A derived class that *shadows* a base field has two indices
    //     for the same name — one in a base subobject (origin != cls),
    //     one in cls itself. Own wins; bases shadowed.
    //   - A diamond non-virtual inheritance gives two indices for the
    //     same inherited name, both with origin == the shared
    //     ancestor. Two physical subobjects → access ambiguous.
    //   - Linear inheritance has exactly one slot per inherited name.
    //
    // Strategy: if `cls` itself declares the name, take it. Otherwise
    // count inherited slots with that name; >1 → ambiguous.
    // Path through nested base subobjects to reach a named field.
    // The first index keys into `cls->fields` (the complete layout —
    // vbase slots + non-virtual base slots + own fields). Subsequent
    // indices key into the base/vbase slot's own nv_fields layout
    // (subobj mode — vbases of the recursive class are skipped, so
    // diamonds resolve to the single most-derived vbase copy).
    bool find_field(Class* cls, std::string_view name, std::vector<std::size_t>& out_path, bool& out_ambiguous, const Declaration* want = nullptr);
    void keep_member_of_lookup(Class* cls, std::string_view name, const Declaration* want,
                               std::vector<std::vector<std::size_t>>& hits, const std::vector<Class*>& hit_classes);

    enum class Mode { Complete, Subobj };

    // Compute the path from `start` to its `target` base subobject
    // (direct, transitive, or virtual). Returns false if `target`
    // isn't reachable; sets `ambig` if multiple distinct paths reach
    // it (legal-but-rejected per C++ ambiguity rules). `start == target`
    // yields an empty path.
    bool path_to_subobject(Class* start, Class* target, std::vector<std::size_t>& out_path, bool& out_ambiguous);
    // Is `target` a base of `start` more than once (an ambiguous one)?
    bool base_is_repeated(Class* start, Class* target) {
        std::vector<std::size_t> path;
        bool ambiguous = false;
        return !path_to_subobject(start, target, path, ambiguous) && ambiguous;
    }

    void path_to_subobject_collect(Class* cls, Class* target, Mode mode, std::vector<std::size_t> path_so_far, std::vector<std::vector<std::size_t>>& hits);

    void find_field_collect(Class* cls, std::string_view name, Mode mode, std::vector<std::size_t> path_so_far, std::vector<std::vector<std::size_t>>& hits, std::vector<Class*>* hit_classes = nullptr);

    // #627 — `Qual::member` against a receiver of class `recv_cls`
    // (`d.B1::x`, or the implicit-`this` spelling `B1::x` inside a
    // member body). The qualifier names the base subobject the member
    // is looked up in, so navigate there first and search only from
    // that base — which is what makes a name TWO bases declare
    // reachable at all. Returns a single field path in the same
    // layout `build_field_chain` walks.
    // `member_qualified` (#3164): `qualifier` is the WHOLE one-component
    // qualifier of a class member access (`obj.S::x`), so it is looked
    // up in the receiver's class first (`member_qualifier_class`).
    bool qualified_member_path(Class* recv_cls, const Node& qualifier, std::string_view name, std::vector<std::size_t>& out_path, bool& out_ambiguous, bool member_qualified = false);

    // #815 — a STATIC data member reached through an instance
    // (`d.n`, `this->n`). Statics own no field slot, so `find_field`
    // cannot see them; these two resolve the name in class SCOPES
    // instead and return the member's value (a GlobalRef for a static
    // with storage, a folded literal for a constexpr one), or null.
    //
    // `..._in_class` searches one class's own scope only;
    // `..._through_bases` layers the inherited half of
    // [class.member.lookup] on top: the class first, then its
    // transitive bases breadth-first, so an own member HIDES an
    // inherited one. Diamond-guarded. One-sided — a miss just leaves
    // the caller on its existing Placeholder path.
    IrNodePtr static_member_value_in_class(Class* cls, std::string_view name, const Node& src);
    IrNodePtr static_member_value_through_bases(Class* cls, std::string_view name, const Node& src);

    static bool is_vbase_slot(Class* cls, std::size_t slot_idx);

    // Does the source-level type carried by `decl_ast` (a ParamDecl /
    // VarDecl / FieldDecl) start with a top-level `const`? Peels one
    // ReferenceType layer because `const T&` stores const on the
    // pointee, but the receiver bound through such a reference is
    // const-qualified for overload-resolution purposes.
    bool decl_ast_type_is_const(const Node& decl_ast);
    // Is `t` a const type (or a reference to one), also as `pick<true, const S&,
    // S&>`, an alias template no pin leads through?
    bool is_const_type(const Node* t);
    // #2586 — a variable declared `decltype(e)` (or `decltype(e)&`)
    // whose DENOTED type is const; needs `infer_decltype_type`.
    bool decltype_declared_type_is_const(const Declaration& d);
    // `type`, written `decltype(e)` or a reference to it: is what it denotes, or refers to, const?
    bool decltype_is_const(const Node& type, const Scope* scope);
    // #1239 — the member's LOWERED type is a reference or a pointer
    // (alias-free by construction; needs `lower_type`, so not static).
    bool member_decl_is_ref_or_pointer(const Declaration& d);

    // Is `d` a Variable whose value `eval_int_constexpr` may chase
    // through to its initializer — i.e. one that C++ lets appear in a
    // constant expression? `constexpr`, or a `const` one: an
    // in-class `static const int N = 4;` and a free `const int N = 4;`
    // are as usable as an array bound / bit-field width / enumerator
    // as `constexpr` is ([expr.const]), and cpplet only ever set
    // `is_constexpr` from the KEYWORD, so both silently folded to a
    // zero extent before #857. The initializer is what actually
    // proves the constancy — the recursion returns nullopt whenever
    // the init doesn't reduce to an integer (`const int n = *p;`, or a
    // call whose argument is itself a run-time value) — so this only
    // has to keep off the path what must NEVER be chased: a plainly
    // mutable variable, a non-VarDecl, and a `volatile`-qualified one
    // (a volatile read is disqualified from a constant expression by
    // [expr.const] no matter how constant its initializer looks).
    bool decl_usable_in_constant_expr(const Declaration& d);

    // Pointee-const probe for an AST pointer expression: returns
    // true when the static type of the pointed-to object carries a
    // top-level `const`. Used by the `p->method()` shape to decide
    // whether `*p` resolves to the `T m()` or `T m() const` overload.
    bool ast_pointer_deref_is_const(const Node& ptr_expr);
    int ast_pointer_deref_const(const Node& ptr_expr);
    const Node* ast_expr_type_node(const Node& e);
    // w21 r5 — [conv] at the AST level, ONE predicate for both legs of
    // [expr.cond]/4.3 (the converting-constructor parameter and the
    // conversion function's return type): the IR types an enum as Int,
    // so "is there a standard conversion sequence from A to B" is asked
    // of the AST spelling, with the lowered type used only where the IR
    // kind itself proves the category (Bool / Float are never an enum,
    // Pointer is a pointer). `enum_decl` is the EnumDecl node of an
    // Enum category — its identity is the enum's.
    struct AstScalarCat {
        enum Kind { Unknown, Arith, Enum, Pointer, NullPtr } kind = Unknown;
        const Node* enum_decl = nullptr;
        bool scoped = false;
    };
    enum class StdConv { No, Yes, Unknown };
    static AstScalarCat enum_category(const Node* enum_decl);
    AstScalarCat ast_type_scalar_category(const Node* ty, TypePtr ir);
    AstScalarCat ast_operand_scalar_category(const Node& e, const IrNode& ir);
    IrNodePtr class_operand_for_builtin(IrNodePtr operand, const Node& source, const Node& at,
                                        const std::function<bool(TypePtr)>& fits, AstScalarCat& converted_category,
                                        bool& conversion_unknown, bool lvalue = false);
    bool class_operands_convert_for_builtin(const Node& n, std::array<TypePtr, 2>* to = nullptr);
    static StdConv standard_conversion_between(const AstScalarCat& from,
                                               TypePtr from_ir,
                                               const AstScalarCat& to,
                                               TypePtr to_ir);
    TypePtr ast_named_expr_type(const Node& e);
    const Field* ast_member_field(const Node& e);
    // The same by the type of the object expression, whatever its form, and through the bases of its class.
    const Field* member_field_of_object(const Node& e);
    // #3008 — the cast arm's "provably an lvalue" (lower_expr.cpp).
    bool cast_operand_proven_lvalue(const Node& e);

    // Receiver-const probe for the AST-side. The IR strips cv-
    // qualifiers, so we walk the source-level shape to ask "is this
    // expression's static type top-level const?" before picking
    // between the `T foo()` / `T foo() const` overload pair.
    // Conservative: anything we don't recognise yields non-const,
    // which keeps existing call sites picking the same non-const
    // overload they did before this helper landed.
    bool ast_receiver_is_const(const Node& expr);
    // Same probe for a member-operator node whose receiver is its
    // first child (`a[i]`, `a + b`, `*a`, `a++`). Null-safe. #443.
    bool operand_receiver_is_const(const Node& n);

    // #1239 — [over.match.funcs]/4: the implicit object argument of a
    // MEMBER operator carries the receiver's cv-qualification, so a
    // const receiver selects the `const` half of a
    // `T f() / T f() const` pair. The semantic picker
    // (`try_member_operator`, overload_operators.cpp) reads that bit off
    // `infer_type`'s TOP-LEVEL cv only, which is blind to a receiver
    // whose const comes from the expression SHAPE — a member of a
    // const object, an implicit/explicit `this->m` inside a const
    // member function, a `const T*` pointee. Member CALLS never had
    // the bug because `lower_call_expr` re-picks through
    // `find_method`; this applies the SAME re-pick to a pinned
    // operator target, and only ever when the receiver is const and
    // the pinned target is a non-const member — a settled correct
    // pick never moves.
    Function* narrow_op_target_to_const_receiver(Function* target,
                                                 const Node& n,
                                                 int call_arg_count);
    // Value category of a method-call receiver: true for an rvalue
    // (prvalue / xvalue), false for an lvalue. Drives ref-qualified
    // (`&` / `&&`) overload selection. CB-162.
    bool ast_receiver_is_rvalue(const Node& expr);

    // Same shadowing / ambiguity rules but for methods. Two flat
    // method slots with the same name → ambiguous (covers both the
    // distinct-definitions case and the diamond case where the SAME
    // Function* appears twice via two inheritance paths).
    // `receiver_is_const` lets us disambiguate the `T foo()` /
    // `T foo() const` overload pair by the receiver's const-ness:
    // a const receiver picks the const overload; a non-const
    // receiver prefers the non-const overload but accepts a const
    // fallback. Without this hook, std-container shapes that
    // declare both overloads (`vector::begin`, `unordered_set::end`,
    // …) trip the bare same-name ambiguity check.
    Function* find_method(Class* cls, std::string_view name, bool& out_ambiguous, bool receiver_is_const = false, int call_arg_count = -1, bool receiver_is_rvalue = false);

    // Callable-object dispatch (`obj(args)`) asks `find_method` for
    // `operator()` with nothing but an ARITY, so a class carrying an
    // overload SET of call operators — the `overloaded` idiom's
    // `using Ts::operator()...;`, but equally a hand-written
    // `struct X : A, B { using A::operator(); using B::operator(); };`
    // — comes back ambiguous and the call lands at "call target
    // unresolved". Recover with the same type-scored re-pick the
    // member-call path uses (#541 policies [P5]/[P7]). `n` is the
    // CallExpr; returns nullptr when the set stays genuinely
    // ambiguous. #609.
    Function* repick_call_operator(Class* cls, const Node& n);
    // #2017 — the ONE read-only pre-lowering the ambiguity re-pick
    // (`callable_select::repick_method_by_score`) is fed: each
    // argument's IR type, and for a braced-list argument each
    // ELEMENT's, so [over.ics.list]/5's per-element viability of an
    // `initializer_list<E>` parameter can be asked of the elements.
    // refbind S6 — `veto_out`, when given, receives the semantic
    // [dcl.init.ref]/5 veto for the same argument list (`binding_veto`
    // over the arguments and the IR this pre-lowering produced), which
    // the re-pick asks instead of a category rule of its own.
    void prelower_repick_args(
        const Node& args_ast, std::vector<TypePtr>& arg_types,
        std::vector<std::vector<TypePtr>>& list_elem_types,
        SemanticBindingVeto* veto_out = nullptr);

    // The variable a QualifiedName callee names (local or global),
    // walked by name; #1888. lower_call.cpp.
    void find_qualified_receiver(const Node& callee, Variable*& recv_var,
                                 GlobalVar*& recv_global);
    // The variable a bare-name callee names, by unqualified lookup
    // (#1888 r2, hoisted for #1940). lower_call.cpp.
    void find_unqualified_receiver(const Node& callee, Variable*& recv_var,
                                   GlobalVar*& recv_global);

    // `class_of` was replaced by the three-valued
    // `ir::detail::class_of_operand` (require_typed.h, C1 of #1051): a
    // `Class*` return could not say "this operand has no usable type",
    // so every caller silently read that as "not a class". Ask
    // `class_of_operand` and decide at the call site.

    IrNodePtr lower_member_access(const Node& n);

    // [expr.ref]/3 — `obj.static_member` yields the static, but the
    // object expression is still evaluated and discarded. Sequences
    // `discarded` ahead of `value` in an ExprBlock (which keeps
    // `value`'s value category, so an assignable static stays an
    // lvalue); returns `value` untouched when `discarded` provably
    // has no side effects. #522.
    IrNodePtr sequence_discarded(IrNodePtr discarded, IrNodePtr value,
                                 const Node& n);

    // A STATIC member reached through an object expression takes no
    // receiver, but the object expression still runs for its side
    // effects. Hand over the finished receiver-less `Call` plus the
    // lowered receiver; returns the call itself when the receiver is a
    // plain lvalue read. Shared by `s.f(a)`, C++23's `static
    // operator()` and its `static operator[]` (#692).
    IrNodePtr sequence_static_receiver(const Node& n, IrNodePtr call,
                                       IrNodePtr recv);

    // Optional receiver maps a primary member pin to its instance clone.
    Function* resolve_member_call_target_pinned(const Node& method_ast,
                                                 Class* receiver = nullptr);

    Function* resolve_subscript_target(const Node& n);

    IrNodePtr lower_subscript_expr(const Node& n);

    IrNodePtr lower_new_expr(const Node& n);

    // The class-scope allocation function named `want` ("operator new"
    // / "operator delete"), or null when neither the class nor any of
    // its bases defines one. #689.
    Function* find_class_alloc_fn(Class* cls, std::string_view want) const;

    // Re-route a heap-allocating `New` node through the pointee class's
    // own `operator new` ([expr.new]/9), leaving `out` untouched when
    // the class declares none. #689.
    // `forced` / `extra_args` (#2471): the allocation function a
    // new-placement of a class argument selected, and that argument;
    // `forced_dealloc` / `dealloc_extra`: its matching placement
    // deallocation function ([expr.new]/28-29), if any, and the same
    // argument lowered again for it.
    // One argument of a new-placement: its value and the expression.
    struct PlacementArg {
        IrNodePtr value;
        const Node* ast = nullptr;
        InitCategory cat = InitCategory::AsWritten;
    };
    // An allocation or deallocation function, and the template it is a
    // specialisation of.
    struct AllocCandidate {
        const Function* fn = nullptr;
        const Node* tmpl = nullptr;
    };
    void class_alloc_candidates(Class* cls, std::string_view want,
                                const std::vector<const Node*>& args, const Node& n,
                                std::vector<AllocCandidate>& out);
    PlacementArg lower_alloc_default_arg(const Function& f, std::size_t k);
    PlacementArg keep_placement_arg(IrNodePtr& value, const Variable& param, const Node& arg);
    IrNodePtr apply_class_operator_new(IrNodePtr out, const Node& n,
                                       const Function* forced = nullptr,
                                       std::vector<PlacementArg> extra_args = {},
                                       const Function* forced_dealloc = nullptr,
                                       std::vector<PlacementArg> dealloc_extra = {});
    IrNodePtr lower_new_with_placement_args(const Node& n);
    // `::new` / `::delete`: the allocation or deallocation function is
    // looked up in the global scope only ([expr.new]/12, [expr.delete]/9).
    static bool is_global_form(const Node& n) {
        return n.punct_id == PunctuatorId::ScopeResolution;
    }
    // The argument of the storage form, lowered before the form was known.
    IrNodePtr placed_arg_;
    // #2471 — `new (std::nothrow) T(args)` and every new-placement whose
    // one argument is a named CLASS object: null when the argument is no
    // such object (an address: the placement form proper).
    IrNodePtr lower_new_with_class_placement_arg(const Node& n);
    // #2471 — the new-expression whose plain form that function lowers:
    // its own selection is the placement one, so the plain lowering must
    // not route it through the class's (or the replaced global) function.
    const Node* placement_new_pending_ = nullptr;

    // #2618 — the deallocation function matching a class `operator new`
    // of `cls` ([expr.new]/28): the class's usual `operator delete`
    // (`sized`: it takes the size), else the global `operator delete(void*)`,
    // else null (none declared: the storage is not freed).
    const Function* new_init_dealloc_fn(const Class* cls, bool* sized,
                                        bool extended_align = false,
                                        bool* aligned = nullptr) const;

    // `typeid(Type-or-Expr)` → IrKind::TypeId (#626). Static types
    // spell their identity at lowering; a polymorphic-class glvalue
    // operand becomes the runtime form reading the pointee's dynamic
    // class. See the IrKind::TypeId comment for the contract.
    IrNodePtr lower_typeid_expr(const Node& n);
    // wave-d10 r2/r3 — `typeid`'s pointee-cv readers (lower_expr.cpp).
    bool operand_pointer_cv(const Node& t, std::vector<unsigned>& out);
    bool typeid_operand_pointer_cv(const Node& op, std::vector<unsigned>& out,
                                   int depth);

    // Value-init constant for a scalar / pointer type (`T()` / `T{}`),
    // or null when `t` has no zero constant of its own. Shared by the
    // placement and non-placement `new` value-init paths.
    IrNodePtr zero_init_const(const TypePtr& t, const Node& site);

    IrNodePtr lower_delete_expr(const Node& n);

    // `call_arg_count >= 0` lets the diagnostic tell an ARITY-DEAD call
    // apart from a genuine tie: when no same-name method accepts that
    // many arguments the ambiguity is an artefact of [P2]'s soft arity
    // filter, not of inheritance (#530).
    void emit_ambiguous_member(const Node& src, const Class& cls,
                               std::string_view name,
                               int call_arg_count = -1);

    IrNodePtr lower_call_expr(const Node& n);

    void lower_call_args(const Node& call_ast, IrNode& call_out, IrNodePtr this_arg);
    // `std::va_list` is declared, so a function may read its `...`.
    bool includes_cstdarg();
    signed char includes_cstdarg_ = -1;
    // The call `call_ast` of the function that the value `fn` is, points to or refers to; null, and
    // `fn` is left alone, when it is none.
    IrNodePtr call_through_function_value(IrNodePtr& fn, const Node& call_ast);


    // ---- by-value class parameters (lower_byval.cpp) ---------------
    // docs/design/by-value-param-ownership.md. D2: a by-value parameter
    // of a class that is "non-trivial for the purposes of calls" is
    // constructed by the CALLER as a temporary of the full-expression,
    // passed BY ADDRESS, and destroyed by the caller at the end of that
    // full-expression. D3: `pass_arg` is the one funnel every argument
    // child of a `Call` / `VirtualCall` / ctor `Construct` / `New`
    // ctor leg goes through — reference parameters bind, by-value
    // class parameters go through `init_by_value_param`, everything
    // else decays to an rvalue.
    bool class_needs_destruction(const Class* c);
    bool class_has_nontrivial_copy_or_move(const Class* c, int depth = 0);
    // The D2 predicate, memoised on `Class::passed_by_address` (the
    // one writer; the interpreter reads the stamp).
    bool class_passed_by_address(Class* cls);
    // #1050 B2 — THE ownership funnel. Takes the RAW `lower_expr`
    // result and the type of the slot it is to initialise, and returns
    // the token described above: classify (`ArgShape`) → elide /
    // copy / move → register with the lifetime `policy` names. Every
    // consumer-specific behaviour is a parameter, and the three entry
    // points below are the adapters that supply them. Callers ask the
    // token for the form their slot takes (`as_address` / `as_value` /
    // `release`); nothing else in the lowerer may build one.
    OwnedValue own_into(IrNodePtr raw, TypePtr target, const Node& src,
                        ConsumerKind kind, SlotPolicy policy,
                        InitCategory cat = InitCategory::AsWritten,
                        Variable* into = nullptr, bool direct_init = false);
    // Final binding of one lowered argument to the parameter type it
    // initialises. `src` is the argument's AST — its value category
    // ([expr.call]/7: lvalue → copy, xvalue → move) is read there.
    // #1403 — `cat` overrides that reading for a SYNTHESIZED argument,
    // which has no argument AST of its own: the memberwise assignment
    // body (lower_collect.cpp `build_assign_body`) passes the source
    // SUBOBJECT to a by-value `operator=(X)` and knows its category
    // from the operator it is filling in — `Lvalue` for the copy
    // assignment operator, `Rvalue` for the move one — where `src` is
    // only the class's own declaration node and would be classified as
    // neither. `AsWritten` keeps every real callsite on the AST.
    // `callee` / `param_index` supply declared cv for a new unrelated-class
    // conversion at a reference parameter (#2286); IR types erase it.
    // Without that evidence the conversion extension stays disabled.
    IrNodePtr convert_argument_via_user_function(
        IrNodePtr arg, TypePtr param_t, const Node& src,
        const Function* callee, std::size_t param_index,
        Function** selected_conversion = nullptr,
        const Node* declared_type = nullptr);
    IrNodePtr pass_arg(IrNodePtr arg, TypePtr param_t, const Node& src,
                       InitCategory cat = InitCategory::AsWritten,
                       const Function* callee = nullptr,
                       std::size_t param_index = 0);
    // #1873/#2278 — a captureless closure converts to its function
    // pointer (param_t == nullptr deduces that type), optionally followed
    // by conversion to bool. On success consumes arg, preserving its
    // evaluation; on refusal leaves it intact. Reference destinations
    // bind separately after the referent's conversion.
    // #2300 T7d-2a review r5 — the intrinsic a declined GENERIC closure
    // conversion calls: `__cpplet_unsupported_generic_closure_conversion`,
    // one bodyless stub per destination pointer type (the call's value is
    // typed as that pointer, never a null standing in for it). The
    // interpreter traps when the call executes (#1419).
    Function* generic_closure_conversion_trap(TypePtr target);
    std::unordered_map<const Type*, Function*> generic_closure_trap_stubs_;
    IrNodePtr closure_to_fn_ptr_arg(IrNodePtr& arg,
                                    const TypePtr& param_t,
                                    const Node& src);
    // The D2 table for a class-typed by-value parameter: elision for a
    // prvalue, copy/move construction into a fresh full-expression
    // temp for a glvalue, a copy for an aliasing value image; yields
    // the parameter object's ADDRESS for a by-address class and the
    // plain rvalue otherwise. #1050 B2 — an adapter: `own_into(..,
    // ConsumerKind::ByValueParam, SlotPolicy::FullExpr)` asked for
    // `as_address`.
    IrNodePtr init_by_value_param(IrNodePtr arg, TypePtr param_t,
                                  const Node& src,
                                  InitCategory cat = InitCategory::AsWritten);
    // #1004 — the same D2 table for an AGGREGATE element (`S{a, 1}`,
    // `return {2, std::move(rep)}`): a class-typed element whose class
    // is passed by address must be copy/move-CONSTRUCTED, never stored
    // as a bitwise image of a live object (the image and the object
    // then both own the same heap; an xvalue's source is never
    // emptied, and its destructor frees what the aggregate holds).
    // Yields a plain VALUE: a prvalue element unchanged (elision), a
    // glvalue / alias image constructed into an UNREGISTERED slot — the
    // aggregate's field becomes the sole owner of that image — or a
    // Placeholder when the copy/move cannot run. Non-class targets and
    // classes copied bitwise (`!class_passed_by_address`) pass through.
    // Takes the RAW `lower_expr` result and decays it itself. #1050
    // B2 — an adapter: `own_into(.., ConsumerKind::AggregateElement,
    // SlotPolicy::ConsumerOwns)` asked for `as_value`.
    // An element is copy-initialized ([dcl.init.aggr]/4.2); a capture `[a]` or `[v(a)]` of a closure is not,
    // `direct_init` ([expr.prim.lambda.capture]/15, /6).
    IrNodePtr own_aggregate_element(IrNodePtr val, TypePtr target,
                                    const Node& src, bool direct_init = false);
    // #1042 — the CONVERTING entry to the element funnel, and the one
    // an aggregate ELEMENT site should call. A non-class element at a
    // class-typed slot (`Pair p{1, 2}` with `struct Pair { T a[2]; }`
    // and a converting `T(int)`) first becomes a `T` prvalue through
    // `maybe_convert_arg_via_ctor`, and only then goes through the
    // funnel — the order `init_by_value_param` already documents ("the
    // conversions run BEFORE this funnel"). Four element sites ran that
    // tail AFTER `own_aggregate_element` instead, so the funnel never
    // saw the converted prvalue and never revoked the registration the
    // converting route puts on its result slot (#1012): the field took
    // the object over AND the full-expression frame destroyed the slot
    // behind it — 2 ctors / 4 dtors and a use-after-free read under
    // `CPPLET_HEAP_POISON=1`. A fifth site (the brace-elided PRVALUE
    // loop in `build_class_init_prvalue`) had no tail at all and stored
    // the raw `int` into a `T` slot. Non-class targets, and elements
    // for which no converting constructor is viable, are exactly
    // `own_aggregate_element`.
    // [over.match.copy]/1.2: `val`, of an unrelated class, through its own
    // conversion function to the class `target`.
    IrNodePtr convert_class_to_class(IrNodePtr val, TypePtr target, const Node& src);
    // `decl`: the declaration of the element, or of the array of it, or its type.
    IrNodePtr own_converted_aggregate_element(IrNodePtr val, TypePtr target,
                                              const Node& src, const Node* decl = nullptr);
    // The declared type of the elements of the array `decl`, a declaration or a type; of `decl` itself where it is none.
    static const Node* declared_element_type(const Node* decl) {
        std::optional<unsigned> cv;
        const Node* t = declared_object_type(decl, cv);
        if (!t || t->kind != NodeKind::ArrayType) return decl;
        while (t && t->kind == NodeKind::ArrayType) {
            decl = ast_helpers::child_at(*t, 0);
            t = declared_object_type(decl, cv);
        }
        return decl;
    }
    // #1050 B3 — the WHOLE-OBJECT entry, for [dcl.init.list]/3.2: a
    // braced list whose single element is already of the class's own
    // type copy-initialises the object itself (`T{a}`, `return {a};`),
    // it does not initialise field 0. `lower_class_construct` answered
    // that with `to_rvalue(ir)` — a bitwise image of `a` standing in
    // for a copy of it — which the argument and element consumers then
    // rescued by copying the image, and the RETURN leg did not
    // (`return {a};` bound the image to the copy constructor's `const
    // T&` and trapped "use of uninitialised reference").
    //
    // Same table as an aggregate element (`ConsumerKind::
    // AggregateElement` — the value IS the sole element of a braced
    // list), but a different lifetime: the object is the result object
    // of a PRVALUE and its owner is the enclosing full-expression
    // (`SlotPolicy::FullExpr`), not a field that adopts it. The
    // consumer takes it as built (`release`), so it stays the prvalue
    // shape `elide_prvalue_into` can retarget at the consumer's slot.
    // `cat` (#1223 r2): the source's category when `src` is NOT the
    // expression `val` was lowered from — a reference-returning
    // conversion function's result, whose category is the function's.
    IrNodePtr own_class_prvalue(IrNodePtr val, TypePtr target,
                                const Node& src,
                                InitCategory cat = InitCategory::AsWritten);
    // #1173 — the DISCARDED-value entry, for [expr.context]/2 +
    // [class.temporary]/4: an expression whose value is discarded and
    // which is a class PRVALUE materialises a temporary, and that
    // temporary is destroyed at the end of the full-expression. The
    // three syntactic positions that discard are the expression
    // statement, every operand of a comma expression but the last, and
    // a for-statement's iteration-expression; each hands its lowered
    // value here. A discarded GLVALUE is declined as it arrives —
    // unloaded from the statement and the comma operator (#3121), the
    // `LValueToRValue` image from the for-statement's step —
    // [expr.context]/2 applies no lvalue-to-rvalue conversion to it,
    // and no temporary is materialised for one.
    //
    // The row is `own_into(.., ConsumerKind::Discarded,
    // SlotPolicy::FullExpr)` asked for `release`, plus ONE tail the
    // other consumers do not need: a prvalue that names no result slot
    // of its own — a by-value `Call`, the shape B5 handles by storing
    // it straight into the declared object — has nowhere to be
    // destroyed FROM, because here there is no consumer slot at all.
    // It goes through `make_materialize`, the one minter, which
    // registers the slot with the enclosing `FullExprFrame`. No copy is
    // ever constructed: a discarded prvalue's result object IS the
    // temporary ([class.temporary]/4), so only the `Prvalue` row of the
    // funnel may fire and every other shape declines untouched.
    IrNodePtr own_discarded_value(IrNodePtr val, const Node& src);
    // The right operand of an assignment that is a plain store. A class
    // PRVALUE there is a temporary the full-expression destroys
    // ([expr.ass]/2, [class.temporary]/4): one that names no slot (a call's
    // result, `T{…}` of an aggregate, a conditional of prvalues) gets one.
    IrNodePtr own_assigned_value(IrNodePtr val, const Node& src);
    // A class prvalue that names no slot, in a temporary the full-expression
    // destroys.
    IrNodePtr give_prvalue_a_slot(IrNodePtr val, const Node& src);
    // `ExprBlock{ VarDecl slot; ExprStmt(cond); slot }`: the conditional every
    // arm of which `elide_conditional_into_slot` pointed at `slot`.
    IrNodePtr yield_conditional_slot(IrNodePtr cond, Variable* slot, const Node& src);
    // #2984 — `fd` is a member of a lambda closure written inside an
    // uninstantiated template primary (lower_byval.cpp).
    bool member_of_primary(const Node& fd) const;
    // The operand of a cast to `void` — `(void)e`, `static_cast<void>(e)`
    // and the functional cast `void(e)`, which [expr.type.conv]/2 makes
    // the same cast expression — is a discarded-value expression
    // ([expr.static.cast]/6, [expr.cast]/4, [expr.context]/2), so it goes
    // through `own_discarded_value` above:
    //   * a class prvalue materialises a temporary destroyed at the end
    //     of the full-expression (#1328: `static_cast<void>(L{})`, #3122:
    //     `void(L{})`); it is kept, class-typed, under a `void` `Convert`;
    //   * a glvalue (`to_rvalue_wraps`) is not loaded (#3121): it stays
    //     unloaded under the `void` `Convert`, the expression statement's
    //     shape, and the executor reads nothing (ir.h
    //     `discarded_id_expression` / `discarded_place_expression`).
    // Returns that `Convert` (or a Placeholder when the funnel loses the
    // operand). Otherwise — a scalar prvalue, a class that needs no
    // temporary — it returns null and hands `inner` back unchanged, and
    // the caller's ordinary conversion path relabels it as `void`.
    IrNodePtr discard_void_cast_operand(IrNodePtr& inner, const Node& operand,
                                        const Node& cast, TypePtr void_t);
    // #1000 — the same D2 table for one ARM of a prvalue conditional
    // (`c ? a : C(9)`). [expr.cond]/4: when the arms disagree on value
    // category the conditional is a PRVALUE and a glvalue arm is
    // COPY-INITIALISED into the result object — so the arm must become
    // an object of its own instead of a bitwise image of the caller's
    // live one (which every consumer then destroys: the return object,
    // the initialised variable, the by-value parameter). Yields the
    // arm's `Construct` (or `Materialize`) in a REGISTERED
    // full-expression slot, so that the conditional as a whole is the
    // prvalue shape `elide_prvalue_into` / `classify_arg` already
    // recognise. A prvalue arm, a non-class arm and a bitwise-copied
    // class pass through untouched. #1050 B2 — an adapter:
    // `own_into(.., ConsumerKind::CondArm, SlotPolicy::FullExpr)`
    // asked for `release` (the arm keeps the object as built; the
    // conditional's consumer decides its form).
    IrNodePtr own_conditional_arm(IrNodePtr val, TypePtr target,
                                  const Node& src);
    // #2645 — [expr.cond]/4.3.3 for two operands of DIFFERENT,
    // unrelated class types (`c ? O(5) : N{}` with `O(N)`, `p ?
    // optional<K>(…) : nullopt`): an implicit conversion sequence is
    // attempted from each operand to the other's type, asked of the AST
    // through `user_conversion_exists` — the predicate `infer_type`'s
    // TernaryExpr arm types the same conditional with — and the one
    // formable direction converts that arm (a non-explicit converting
    // constructor, else the source's conversion function); both
    // formable is diagnosed as ambiguous. Base/derived pairs are
    // `with_converted_arm`'s, and "neither" (/6) is left alone.
    void convert_class_conditional_arms(const Node& n, IrNodePtr& then_arm,
                                        IrNodePtr& else_arm, TypePtr then_t,
                                        TypePtr else_t);
    // The conditional `n` of a class and a base of it, with a cast around the arm that
    // [expr.cond]/4 converts: `c ? static_cast<B&>(d) : b`. Null for any other one; an
    // error where neither arm can be converted.
    NodePtr with_converted_arm(const Node& n);
    // #1050 B6 — `New` modes 2 / 5 copy `children[0]`'s value into the
    // freshly allocated cell (#1047), so the heap object is that
    // value's one owner: `own_into(.., NewInit, ConsumerOwns)` asked for
    // `as_value`. The other B6 slot, the mem-init FALLBACK of
    // lower_bodies.cpp (`ConsumerKind::AssignRhs`), calls `own_into`
    // directly because it needs the `decision()` — a `Refused` keeps
    // today's image there until #1128 fixes the pick that refuses it.
    // Both DECLINE — byte-identical IR — for a class whose copy is
    // bitwise; the funnel is the contract that keeps them from
    // regressing when it is not. The memberwise `operator=` bodies of
    // lower_collect.cpp are NOT on the funnel (B7/B8: copy-ASSIGNMENT
    // semantics it does not have).
    IrNodePtr own_new_init(IrNodePtr val, TypePtr target, const Node& src);
    // #1050 — the ASSIGNMENT leg of the funnel (ownership.md migration
    // step 9). `own_into` CONSTRUCTS; an assignment to an existing
    // class object must ASSIGN, and [class.copy.assign] names exactly
    // three outcomes for the class's own operator selected by the RHS's
    // value category (an lvalue selects the copy operator, an rvalue the
    // move one, falling back to copy — [over.match.oper] over the two
    // implicit candidates):
    //   Call    — a callable user-declared or synthesized (memberwise)
    //             `operator=`: the assignment is a CALL to it;
    //   Trivial — no such operator exists: the implicit one is trivial
    //             ([class.copy.assign]/9 — cpplet synthesizes a body only
    //             when some subobject's assignment is a real call) and a
    //             bitwise store IS the assignment ([class.copy.assign]/12);
    //   Deleted — the selected operator is deleted (a user `= delete`,
    //             the #1337 implicit deletion, or the #1392 copy
    //             assignment a user move member deletes).
    // ONE predicate, asked by every assignment emitter — the plain `=`
    // arm (lower_operators.cpp), the memberwise body's per-subobject
    // fallback (lower_collect.cpp `build_assign_body`) — and by the
    // census, which exempts an `Assign` only when this answers
    // `Trivial` for the category the emitter stamped.
    enum class AssignVerdict : std::uint8_t { Call, Trivial, Deleted };
    // #1050 r2 — what the RHS can BIND, which is the one datum the
    // selection reads: a value category alone is not enough, because a
    // CONST rvalue (`std::move(c)` on a `const X c`, a `const X f()`
    // prvalue, `static_cast<const X&&>(x)`) cannot bind the move
    // operator's `X&&` ([dcl.init.ref]/5 — binding would drop the
    // const), so [over.match.oper] leaves the COPY operator (`const X&`
    // binds any rvalue) as the only viable candidate and C++ copies.
    // Selecting the move operator for it moved out of a live const
    // object (the r1 review's F1). `Rvalue` is a NON-const rvalue, the
    // only category the move operator is selected for; `Lvalue` and
    // `ConstRvalue` both select the copy operator.
    enum class AssignRhsCategory : std::uint8_t { Lvalue, Rvalue, ConstRvalue };
    // The RHS AST's category for the selection above — the shared
    // value-category classifier (`is_lvalue_expr_shape`) and its cv
    // half (`is_const_qualified_expr_shape`, with the same alias
    // reducer the constructor leg's #648 / #793 const veto hands it, so
    // `std::move`'s `remove_reference_t<const X&>&&` return is seen).
    AssignRhsCategory assign_rhs_category(const Node& rhs_ast);
    // The cv half alone, for a site that already knows the category
    // from its own reading (bind_callsites.cpp's `rhs_value_category`
    // plus the #1380 recovery): an rvalue that is const-qualified is a
    // `ConstRvalue`. Every `const T&` / `T&&` tie-break of an
    // assignment operator asks this before it seeks the `T&&` form.
    AssignRhsCategory rhs_category_with_cv(bool is_rvalue,
                                           const Node& rhs_ast);
    AssignVerdict class_assign_op(Class* cls, AssignRhsCategory rhs,
                                  Function** op_out = nullptr);
    // Has `cls` a move assignment, for which an object of another class is converted to a temporary one? Yes where that is not known.
    bool may_be_move_assigned(const Class& cls);
    // Wave d08 (#1452) — an explicit call of `cls`'s copy / move
    // assignment by a QUALIFIED name the resolver left unpinned
    // (`B::operator=(o)` in a member of a class derived from `B`,
    // `this->B::operator=(o)`, `d.B::operator=(e)`): `B` declares no
    // `operator=` overload resolution could select, so the implicitly-
    // declared one is the call, decided by `class_assign_op` exactly as
    // for `b = o`. `obj` is the object expression's lvalue (its class
    // `cls` or derived from it; it is narrowed to the `cls` subobject).
    // Only a single argument of class `cls` or a class derived from it
    // is taken — the copy / move parameter binds it directly. Anything
    // else answers null with `obj` untouched, and the caller keeps its
    // own (loud) route.
    IrNodePtr lower_implicit_assign_by_name(const Node& n, IrNodePtr& obj,
                                            Class* cls);
    // #639 — the class a qualifier names inside a member body (`B` of
    // `B::f()`): the enclosing class or one of its bases, or null.
    // A bare name walks the enclosing class's base lattice by leaf
    // (ordinary lookup of the class name finds the destructor's
    // Declaration, scope_builder); a template-id goes through
    // `class_for_qualifier`.
    Class* qualifier_class_of_this(const Node& qual);
    // The `Trivial` arm's emitter half: stamp `assign` (an `Assign`
    // whose LHS is a `cls` object) as the class's trivial assignment
    // for that category, after asking `class_assign_op` — a non-trivial
    // verdict leaves the node unstamped, so the census counts it.
    void own_assign_trivial(IrNode& assign, Class* cls,
                            AssignRhsCategory rhs);
    // #1050 B8 / #1149 — the exception-object entry: `own_into(..,
    // ConsumerKind::ThrowObject, SlotPolicy::ConsumerOwns)` asked for
    // `as_value`. `target` is the exception object's type
    // ([except.throw]/3: the operand's static type with the top-level
    // reference and cv-qualification stripped), which the caller
    // computes because only it can see the operand's declared type.
    // The RUNTIME is the consumer that owns the object, so nothing in
    // this function's frames may destroy it — that is what
    // `ConsumerOwns` says here, and the interpreter's
    // `run_complete_destruction` at the last handler's exit is what
    // makes it true.
    IrNodePtr own_throw_object(IrNodePtr val, TypePtr target,
                               const Node& src, InitCategory cat);
    // #1050 B4 — see lower_internal.h §funnel. The return-object entry:
    // `own_into(.., ConsumerKind::ReturnValue, SlotPolicy::ElidedInto,
    // cat)`. Returns the TOKEN rather than a node, because the `return`
    // statement needs two things off it — the node, and the slot to
    // adopt as its return object (`Return::var_ref`). `operand` is the
    // operand's AST (locations, and the syntactic category for
    // `AsWritten`); `cat` is [class.copy.elision]/3, decided by
    // `return_operand_category` in lower_stmt.cpp.
    OwnedValue own_return_object(IrNodePtr val, TypePtr ret_t,
                                 const Node& operand, InitCategory cat);
    // #1050 B5 — the declared-object entry: `own_into(.., ConsumerKind::
    // VarDeclInit, SlotPolicy::ElidedInto, AsWritten, into = v)`. The
    // token's node is the VarDecl's initializer as the funnel built it:
    // a prvalue retargeted at `v` (#662), a `Construct` of the copy/move
    // ctor with `var_ref == v`, a Placeholder, or the raw value when the
    // funnel declined (a class not passed by address — the bitwise store
    // IS its copy). `operand` is the initializer's AST.
    OwnedValue own_declared_object(IrNodePtr val, Variable* v,
                                   const Node& operand);
    // #662 — retarget a class prvalue's result slot at `dst` so the
    // prvalue initialises `dst`'s object directly (no temp, no copy):
    // a `Construct` / `Materialize` carrying a temp `var_ref` of
    // `dst`'s type, an `ExprBlock` that DECLARES the temp it yields, or
    // each arm of a `Ternary` of those. Every temp so retargeted is
    // appended to `elided`; the caller revokes their registrations.
    // Defined in lower_stmt.cpp; since B5 also the funnel's own
    // `ElidedInto`-with-`into` arm (lower_byval.cpp).
    void elide_prvalue_into(IrNode& init, Variable* dst,
                            std::vector<Variable*>& elided);
    // #1050 B4 — [class.copy.elision]/3 for a `return` operand that is
    // a bare NAME: `Rvalue` when it names a by-value parameter or a
    // registered block-local of the class itself (#621), or an
    // rvalue-reference parameter / automatic local (#653, P1825);
    // `ConstRvalue` for such a name whose declared type is const
    // (#2767 — an xvalue of `const T`, which still copies, #648) and
    // `AsWritten` for a volatile one or anything else, which
    // is also every non-name operand — an xvalue (`std::move(s)`) is
    // read off the operand AST by the funnel's own classifier.
    InitCategory return_operand_category(const IrNode& expr) const;
    // #1149 — the same predicate for a `throw` operand, with
    // [class.copy.elision]/3's extra try-block clause. Both are
    // one-line wrappers on `implicit_move_category`.
    InitCategory throw_operand_category(const IrNode& expr) const {
        return implicit_move_category(expr, /*throw_scope=*/true);
    }
    // The cast `lower_expr` is inside of (it re-enters itself once to mark
    // the result, ir.h `from_cast`).
    const Node* cast_being_lowered_ = nullptr;
    void report_invalid_default_init(const Node& var, TypePtr type,
                                     Function* fn, bool const_rule);
    // The same for an object of the type `written`.
    void report_invalid_default_init(const Node& at, const Node& written, TypePtr type,
                                     Function* fn, bool const_rule);
    void report_instance_binding(const Node& var);
    void report_body_error(const Node& at, std::string message,
                           bool needs_use_proof = true);
    void report_move_eligible_lvalue_ref_return(const Node& operand,
                                                const IrNode& expr);
    InitCategory implicit_move_category(const IrNode& expr,
                                        bool throw_scope) const;
    // #1149 — [class.copy.elision]/3: does `v`'s scope end with the
    // innermost enclosing try-block? True when there is no enclosing
    // try at all (the clause is vacuous then), and when `v` is
    // registered in the try body's `block_locals_` frame or a deeper
    // one. Defined in lower_stmt.cpp next to `try_body_frames_`'s
    // only writer.
    bool operand_scope_ends_in_innermost_try(const Variable* v) const;
    // #1050 B4 — is `v` in some frame of `block_locals_` (a local whose
    // scope-exit destructor this lowering registered)? The NRVO
    // question (#460) and the implicit-move one (#621) both ask it.
    bool is_registered_block_local(const Variable* v) const;
    // #1000 — [class.copy.elision]/1 for a class-PRVALUE conditional.
    // Each arm computes its result object in a registered temp of its
    // own, and `Return::var_ref` / the `Construct` slot-reuse carve-out
    // can each name only ONE slot to adopt — a conditional's answer is
    // arm-dependent. So retarget EVERY arm at `slot` and revoke the
    // per-arm registrations: whichever arm runs, it constructs `slot`
    // directly and `slot` is the object's one owner. Fires only when
    // every leaf is an elidable prvalue of `slot`'s type (an arm that
    // merely yields somebody else's object would leave `slot`
    // unwritten on its path). Returns the slot, or null when the
    // conditional is not an all-prvalue one — nothing is minted then.
    Variable* elide_conditional_into_slot(IrNode& tern, TypePtr t,
                                          const Node& src, bool reg);
    // #1000 (round 2) — the second half of the above: an arm that is a
    // by-value class-returning CALL is a prvalue whose object the
    // CALLEE built, so it cannot be retargeted at `slot`; wrap it in
    // `Materialize(call)` aimed at `slot` instead. Called only from
    // `elide_conditional_into_slot`, after the retargeting pass.
    void materialize_call_arms_into(IrNode& tern, Variable* slot,
                                    const TypePtr& t, const Node& src);
    // What a type spelling proves of an object's const.
    enum class RefConst { Const, NonConst, Unknown };
    // #1400 — a class with both `C(C&)` and `C(const C&)` (either may be
    // deleted): the scorer sees one IR parameter type, so it ties them or
    // takes the first. [over.ics.rank]/3.2.6: a non-const lvalue binds
    // `C&`; anything else only `const C&` (`source`: `Const` for an rvalue
    // too). Null, the scorer's answer kept, when the source or a parameter
    // is `Unknown`, the class has not both, or `picked` is another
    // constructor.
    Function* copy_ctor_by_source_constness(
        Class* cls, const Function* picked,
        const std::function<RefConst()>& source);
    // Is the class glvalue `e` const? Either answer is a proof; what
    // `argument_is_const` calls non-const for want of one is `Unknown`.
    RefConst source_constness(const Node& e);
    static RefConst object_type_constness(const Node* t);
    // Is the type of `e` computed from a call whose callee's return type was
    // a placeholder (`auto&`, `decltype(auto)`), directly, through a member /
    // element / dereference, or through a declaration initialised by it?
    // Its deduced type can lack a const (`SymbolTable::deduced_returns`).
    bool through_deduced_return(const Node& e, int depth = 0);
    // The data member `x.m` / `p->m` names, found through the operand's
    // computed type where `ast_member_field` has no answer. Null with
    // `is_static` set for a name a class without bases has no field for.
    const Field* member_field_by_type(const Node& e, bool& is_static);
    // Is `e` a class rvalue: a call by value, a call or cast to `T&&`, or a
    // non-reference data member of one? False is no proof of an lvalue.
    bool source_provably_rvalue(const Node& e);
    // The copy/move stage of `own_into` (lower_byval.cpp); `shape_i`
    // is a lower_byval-private `ArgShape` as an int. Since #1050 B2 it
    // has exactly one caller — the funnel — and `reg` is the
    // `SlotPolicy` in its pre-B7 bool form.
    // `peeled_ref_t`, when set, is the reference type `own_into`'s
    // `peel_forwarded_addrof` took OFF this node: the source's value
    // category, which the peeled node's own type no longer spells
    // (#1050 B3 r2). Null means "the node still is the expression".
    // `arg` is taken by reference since B5 and stays so: the loud arm
    // (no callable copy/move constructor for a class that needs one)
    // answers a Placeholder built from `src` and leaves `arg` alone,
    // so the caller still owns it. The stage never answers NULL since
    // the B8 remainder retired the declaration's bitwise fallback.
    // `report_deleted_pick` asks for the C8 / P2573 report on a
    // DELETED pick; only the declared-object row sets it (see
    // `OwnTraits` in lower_byval.cpp).
    // #1370 — the constructor `copy_or_move_into_slot` would pick for
    // this source, asked WITHOUT building anything. The funnel needs
    // the answer one step earlier than the construction: a class it
    // does not pass by address takes the bitwise shortcut, and that
    // shortcut is only the implicit copy when the selected copy/move
    // constructor is not DELETED ([class.prop]/1).
    // #2962 — `copy_init`: the consumer COPY-initialises (see
    // `consumer_copy_initialises`, lower_byval.cpp), so an `explicit`
    // constructor is no candidate. #2938 — `const_xvalue_cat`: the
    // consumer stated `InitCategory::ConstRvalue`, which `own_into`
    // folds to `Lvalue` before this stage.
    Function* pick_copy_or_move_ctor(const IrNode& arg, TypePtr param_t,
                                     const Node& src, int shape_i,
                                     TypePtr peeled_ref_t,
                                     InitCategory cat, bool copy_init = false,
                                     bool const_xvalue_cat = false,
                                     bool* converts = nullptr);
    // The constructor that `C c(e);` selects, or `C c = e;` with `copy_init`, for the object `argument`, lowered
    // to `arg`, of the class or of one derived from it. Only for a class with a constructor for one argument that
    // is not its ordinary copy or move constructor: these two are told apart without the whole resolution. A null
    // one leaves the choice to the caller. `as_xvalue`: `m` of `return m;`.
    InitCtorPick constructor_for_object(Class* cls, TypePtr probe, const IrNode& arg, const Node& argument,
                                        bool copy_init, bool as_xvalue);
    // wave-d10 — `raw` is a GLVALUE of a class derived from `target`'s
    // and the constructor its initialisation selects takes it as what it
    // is (`B(const D&)`, `template<class T> B(T&&)` with T = D&) rather
    // than `target`'s own copy / move: `slice_to_base_subobject` must
    // not narrow it first, or only the copy constructor can bind the
    // `B` it leaves (`B a = d;`, `take(d)`). Asked by `own_into` and by
    // the declaration route's own slice before it.
    // wave-d10 r2 — the static CLASS of the source expression `src` as
    // an explicit cast at its top decides it, which the lowered operand's
    // IR type does not carry: an upcast to a base reference lowers to the
    // derived object itself (`static_cast<B&>(d)` is `(VarRef d)` typed
    // `D`). Looks through parentheses, a one-element brace list, a comma's
    // last operand, a `return` / `co_return` / `throw` operand and `*` of
    // a cast pointer; a named cast, a C-style cast or a functional cast
    // names the type (one reference peeled). True when a cast decided it:
    // `out` is then the class type, or null when the cast names no class
    // or a conditional's arms do not agree (unknown). False when no cast
    // is there — the IR type is the static type then.
    bool source_cast_class(const Node& src, TypePtr& out, int depth);
    bool derived_glvalue_selects_other_ctor(const IrNode& raw,
                                            TypePtr target, const Node& src,
                                            TypePtr peeled_ref_t,
                                            InitCategory cat, bool copy_init,
                                            bool const_xvalue_cat);
    IrNodePtr copy_or_move_into_slot(IrNodePtr& arg, TypePtr param_t,
                                     const Node& src, int shape_i, bool reg,
                                     const char* what,
                                     TypePtr peeled_ref_t = nullptr,
                                     InitCategory cat = InitCategory::AsWritten,
                                     Variable* into = nullptr,
                                     bool report_deleted_pick = false,
                                     bool copy_init = false,
                                     bool const_xvalue_cat = false);
    // `static_cast<T&&>(x)` from a forwarding pack lowers to
    // `AddrOf(VarRef x)` typed Reference; at a non-reference parameter
    // the lvalue inside is what is wanted (CB-183 / CB-175). The peel
    // is LOSSY — the reference form it removes is the expression's
    // value category and the node underneath carries the referred-to
    // variable's declared type instead — so a caller that still has to
    // classify passes `peeled_ref_t` and gets it back (#1050 B3 r2).
    void peel_forwarded_addrof(IrNodePtr& arg,
                               TypePtr* peeled_ref_t = nullptr);
    // A fresh `is_temp` slot of type `t`, owned by the current
    // function (or `Module::init_temps` at namespace scope) and, when
    // `reg` is set, registered with the innermost full-expression
    // frame so its destructor runs at the end of that full-expression.
    // #1050 B7 — registration follows the `SlotPolicy`: `FullExpr`
    // registers with the innermost frame, `ConsumerOwns` / `ElidedInto`
    // leave the slot to its consumer, `ModuleStatic` parks it in
    // `Module::init_temps` (and so does any namespace-scope mint).
    // #1050 B8 step 2 — THE DOOR. `to_rvalue` on a class this lowering
    // owns BY ADDRESS produces a bitwise IMAGE of a live object: the
    // exact bypass family B exists to remove (#1004, #1013, #1042 each
    // landed as one). A position that can never legitimately own such a
    // value — a subscript index, a pointer base, the `this` receiver,
    // an `->` object, a `delete` operand, an array-new count, a switch
    // subject after `contextual_to_integral`, a condition after
    // `contextual_to_bool` — says `decay` instead, and a by-address
    // class arriving there is a loud Placeholder naming the position
    // rather than a silent image.
    //
    // Armed on the `ClassAnswer::Yes` half only (C5's rule): an
    // operand with no usable type is PRODUCER debt (#1051), never this
    // consumer's, and passes through untouched. The empirical triage
    // that says these positions are safe to arm — every `to_rvalue`
    // call site in src/ir, with how many by-address class operands
    // each actually sees over a 299-file corpus — is in the B8
    // appendix; the twenty sites that DO see one keep `to_rvalue` and
    // are named there with the consumer kind they still need.
    //
    // **A position is not "the operand of X", it is one LEG of X.** The
    // built-in subscript's index is integral and can never own; the
    // same syntax on a CLASS receiver calls `operator[](const Key&)`,
    // whose argument may legitimately be a by-address class and goes
    // through `pass_arg`. `decay` therefore sits on the built-in leg
    // only (lower_operators.cpp), never where the operand is lowered —
    // the round-2 review rejection.
    //
    // `decay` is only half the rule, and `contextual_convert` (declared
    // just above, #1150) is the other: a class CANNOT be the value at
    // these positions, but it can PRODUCE one through a conversion
    // function. Every position that says `decay` runs that conversion
    // first, so what `decay` refuses is a by-address class with no such
    // function — ill-formed C++, not a cpplet gap.
    // See `kArmDecayRefusesByAddressClass` in lower_byval.cpp.
    // #1150 — THE contextual conversion for built-in operand positions,
    // and `decay`'s other half: `decay` says "a class can never be the
    // value here", this says "...but it can PRODUCE the value here".
    //
    // At a built-in operand position ([expr.sub], [stmt.select]/2,
    // [expr.delete]/1, [expr.new]/8) a class operand reaches the
    // built-in construct only through a conversion function
    // ([over.match.conv]). cpplet applied none, so the class was read
    // BITWISE and the resulting garbage used as the index / bool /
    // pointer: `a[i]` indexed with the object's first word, `if (I i =
    // mk(1))` silently took the else branch, `new T[n]` allocated a
    // garbage count. This is the ONE routine every such position calls,
    // immediately before `decay`.
    //
    // Three outcomes, and the ordering matters:
    //   * exactly one usable conversion function -> the call to it,
    //     which is what the built-in operand then consumes;
    //   * two with DISTINCT destinations -> a loud Placeholder. The
    //     standard rejects the program ([over.match.conv]); picking one
    //     would be a fresh silent wrong value, which is the bug family
    //     this closes;
    //   * none -> `expr` untouched, so the position's own refusal
    //     (`decay`, `kArmDecayRefusesByAddressClass`) owns it — and is
    //     now provably RIGHT, because "no conversion function" is
    //     exactly what makes the program ill-formed.
    // Non-class operands pass straight through, so a caller applies it
    // unconditionally.
    //
    // The candidate set is the class's conversion functions AND its
    // bases' ([over.match.conv]), minus those a nearer class hides by
    // declaring the same name ([class.member.lookup]). Round 2 of #1150:
    // the search was own-tier at first, so at the three positions whose
    // #1050 B8 park it lifts an INHERITED `operator int*()` found nothing
    // and `decay` refused a program the compiler used to run. A function
    // that belongs to a BASE is emitted here rather than through
    // `apply_user_conversion` (whose pick was own-tier then; H5 r1
    // made it the class-and-bases one), with the DERIVED object's
    // address as `this` — the shape
    // `contextual_to_bool` has always built for an inherited `operator
    // bool()`, and it is right because cpplet's interpreter reaches a
    // base subobject by class identity, not by byte offset.
    IrNodePtr contextual_convert(IrNodePtr expr, BuiltinOperand target,
                                 std::string_view what, const Node& src);

    IrNodePtr decay(IrNodePtr expr, std::string_view what, const Node& src);

    Variable* mint_temp(TypePtr t, const Node& src, SlotPolicy policy,
                        TempSpec spec = {});
    // #1050 B8 step 1 — the two halves of `mint_temp` for the ONE
    // builder that must hold an un-numbered, uncommitted slot across a
    // build that may decline (lower_call.cpp's
    // `build_class_init_prvalue`: the `temp_counter_` value must be
    // consumed by exactly one SURVIVING `Variable`, or a nested build
    // hands two temps the same name and corrupts `--dump-tree-ir`).
    // `make_temp_slot` builds the (address-stable, still nameless)
    // slot; `commit_temp` names it, files it and applies the policy.
    // Nothing else may call these — every other site says `mint_temp`.
    std::unique_ptr<Variable> make_temp_slot(TypePtr t, const Node& src,
                                             TempSpec spec = {});
    Variable* commit_temp(std::unique_ptr<Variable> var, SlotPolicy policy,
                          TempSpec spec = {});
    // #1050 B7 — THE registration: `v`'s destructor runs when the
    // innermost open frame closes. Every former
    // `block_locals_.back().push_back(v)` goes through here.
    void register_with_frame(Variable* v);
    // #1012 — undo a `block_locals_` registration. A slot registered
    // when it was minted (the class-prvalue builders in lower_call.cpp
    // register eagerly, before they know who consumes the value) must
    // lose its scope-exit destructor when the consumer takes the
    // object over instead of copying it. Searches innermost frame
    // first and removes at most one entry.
    void unregister_temp(Variable* v);
    // #1012 — the slot a prvalue expression computes its result object
    // in, or null when it has none. Peels the block/`Materialize`
    // wrappers the builders produce.
    Variable* prvalue_result_slot(const IrNode& n);

    // #1050 B7 — THE lifetime authority. Every full-expression, every
    // scope and every speculative lowering is one `FullExprFrame`:
    // it opens a `block_locals_` frame on construction, and closes it
    // ONE way per kind —
    //   * `FullExpr` (an expression statement, a declaration's
    //     initializer, a condition, a `for` part, a `return` operand,
    //     a mem-initializer — [intro.execution]/5): `close()` hands
    //     back the frame's TEMPORARIES in registration order and
    //     re-registers its DECLARED objects with the enclosing frame
    //     ([basic.stc.auto]: a declaration outlives its own
    //     initializer); `close_around(stmt)` builds the D4 form,
    //     `Block{ stmt; cleanup(temps, reversed) }`, or hands `stmt`
    //     back untouched when there is nothing to destroy. `extend`
    //     (reference extension, [class.temporary]/6) keeps the temps
    //     with the enclosing frame instead; `give_back` re-registers
    //     temps a caller decided not to shorten after all (#652's alias
    //     safety) — both predicates are the CONSUMER's, which is why
    //     they are arguments, not detection inside the frame;
    //   * `Scope` (a block, an `if`/`while`/`for`/`switch` head that
    //     declares): `close_scope(block)` emits a cleanup for EVERY
    //     registered object, temps and declared alike, in reverse;
    //   * `Speculative` (a probe that lowers before it knows whether it
    //     keeps the IR, #1012): dropped on destruction unless
    //     `commit()`ed, in which case the frame splices into the
    //     enclosing one — the IR survives, so its temporaries must
    //     still die at the end of the full-expression.
    // A frame destroyed while still open is spliced into the enclosing
    // frame (never dropped, except a Speculative one): an early `return`
    // through a lowering can lose a wrapper, never a destructor.
    // Before B7 this was five mechanisms — the `reg` bool at
    // `mint_temp`, `unregister_temp`, `SpeculativeTemps`,
    // `Return::var_ref` and the `elide_*` retargets — and the
    // FullExpr idiom was written out by hand ten times in
    // lower_stmt.cpp. `Return::var_ref` survives for NRVO alone (a
    // declared local skipped on one return path only).
    enum class FrameKind { FullExpr, Scope, Speculative };
    class FullExprFrame {
    public:
        FullExprFrame(Lowerer& lw, FrameKind kind) : lw_(lw), kind_(kind) {
            lw_.block_locals_.emplace_back();
        }
        FullExprFrame(const FullExprFrame&) = delete;
        FullExprFrame& operator=(const FullExprFrame&) = delete;
        ~FullExprFrame() { if (open_) abandon(); }
        void commit() { committed_ = true; }
        // FullExpr: the temporaries, in registration order; declared
        // objects (and, with `extend`, the temps too) go to the
        // enclosing frame.
        std::vector<Variable*> close(bool extend = false);
        IrNodePtr close_around(IrNodePtr stmt, const Node& src,
                               bool extend = false);
        // Scope: every registered object's cleanup onto `block`.
        void close_scope(IrNode& block, const Node& src);
        // After `close()`: hand temps back to the enclosing frame.
        void give_back(const std::vector<Variable*>& temps);
        // Close WITHOUT re-registering anything — the lowering that
        // opened the frame is being replaced by a Placeholder, and a
        // destructor on a slot no surviving statement constructs
        // would run on indeterminate storage (#1012).
        void drop();
        // Close and hand EVERYTHING back to the caller, registered
        // nowhere: the `static` / `thread_local` promotion consumes
        // the frame's objects itself.
        std::vector<Variable*> take();
        bool open() const { return open_; }

    private:
        void abandon();
        Lowerer& lw_;
        FrameKind kind_;
        bool open_ = true;
        bool committed_ = false;
    };
    // #1050 B7 — a full-expression whose statements are APPENDED to a
    // block by a builder (a constructor's mem-initializers, #1001): the
    // frame remembers where the span starts and, on `close()` or
    // destruction, wraps `block.children[before..]` into `Block{ …;
    // cleanup }` when the span minted temporaries. RAII on purpose —
    // the prologue's loops `continue` from a dozen places, and a frame
    // that closed on every path is what D4 asks for ("each
    // mem-initializer is its own full-expression"). The `ctor_inits_
    // slot` stamp the #764 unwind ladder reads off the block's DIRECT
    // children is carried onto the wrapper.
    class SpanFrame {
    public:
        SpanFrame(Lowerer& lw, IrNode& block, const Node& src)
            : frame_(lw, FrameKind::FullExpr), lw_(lw), block_(block),
              before_(block.children.size()), src_(src) {}
        SpanFrame(const SpanFrame&) = delete;
        SpanFrame& operator=(const SpanFrame&) = delete;
        ~SpanFrame() { close(); }
        void close();

    private:
        FullExprFrame frame_;
        Lowerer& lw_;
        IrNode& block_;
        std::size_t before_;
        const Node& src_;
    };
    // CPPLET_DBG_OWNERSHIP=1 — walk every lowered body and report each
    // argument at a by-address class parameter that is NOT an address
    // (an unmigrated site): the structural completeness check for D3.
    void verify_by_value_args();
    void verify_dynamic_constructions();
    void verify_class_into_scalar_stores();

    // CPPLET_DBG_UNTYPED=1 (#1051 C0) — walk every lowered body and
    // count the operands that reach a type-deciding consumer with no
    // type at all or a half type (`(Pointer ?)` / `(Reference ?)`),
    // bucketed by consumer position and split exempt / non-exempt.
    // Measurement only; it changes nothing.
    void verify_typed_operands();

    // #267 — converting constructor at a class-typed parameter:
    // `f(S s)` / `f(const S& s)` called with a non-class argument the
    // class knows how to build from (`S(int)`, `basic_string(const
    // char*)`). Materialise a temp, run that ctor into it and pass the
    // temp. `ref_type` is the parameter's Reference type when it has
    // one (the block then yields the temp's address), null for a
    // by-value parameter. Returns true when it rewrote `arg`; false
    // leaves it untouched.
    // #1086 — `arg_ast` is the AST of the ARGUMENT EXPRESSION when it
    // is not `src` itself. `src` is the site node: it supplies every
    // location AND the value category `pass_arg` classifies the operand
    // by, so a route whose site node is a STATEMENT must keep handing
    // it. But the #776 ctor-template rescue deduces the template's
    // parameter against a deep copy of the argument AST, and a
    // statement node deduces nothing — which is how the RETURN route
    // reached the #1062 explicit-ctor diagnosis with the rescue never
    // having had a candidate to find. Null means "the argument AST is
    // `src`", which is true at every argument site.
    // #1381 — `cat` is [class.copy.elision]/3's datum, the one thing
    // neither `arg->type` nor `ctor_pick_arg_type`'s syntactic read can
    // supply: whether the operand NAMES an object whose lifetime ends
    // with this statement (a `return` / `throw` operand that is a local
    // or a by-value parameter). The paragraph makes the FIRST overload
    // resolution over the DESTINATION's constructors treat such an
    // operand as an rvalue, and the destination need not be the
    // operand's own class — which is exactly the converting-ctor pick
    // this function performs. `Rvalue` turns the pick's probe into a
    // `Struct&&`, so `C(A&&)` outranks `C(const A&)` ([over.ics.rank]);
    // it changes NOTHING else (the structural gates below keep reading
    // the un-promoted `probe_t`). Default `AsWritten` = "read the
    // category off the argument as every argument site always has".
    //
    // w21 — `probe` non-null = a SILENT probe ([expr.cond]/4.3 asks
    // whether an implicit conversion sequence to `class_t` CAN be
    // formed before it forms one): the same candidate set and gates,
    // but no diagnostic, no ctor-template instantiation and no rewrite
    // of `arg`. `*probe` (initialised by the caller to NotFormable) is
    // set to Formable when a non-explicit converting constructor is
    // selected (a deleted one included — the sequence is formed, its
    // use is what is ill-formed), and to Unknown when only a ctor
    // TEMPLATE could answer, which needs deduction the probe must not
    // run. The return value is always false.
    enum class CtorProbe { NotFormable, Formable, Unknown };
    bool convert_arg_via_ctor(IrNodePtr& arg, TypePtr class_t,
                              TypePtr ref_type, const Node& src,
                              ConvInit init_ctx = ConvInit::Copy,
                              const Node* arg_ast = nullptr,
                              InitCategory cat = InitCategory::AsWritten,
                              CtorProbe* probe = nullptr,
                              const Function* callee = nullptr,
                              std::size_t param_index = 0);
    // w21 r4 — [expr.cond]/4.3's ctor leg answers Formable only on a
    // PROVABLE whitelist read from the AST (the IR types an enum as
    // Int and drops cv): (a) a non-enum arithmetic parameter by value,
    // `const T&` or `T&&` (the last from a literal prvalue only) fed a
    // provably non-enum arithmetic argument; (b) a pointer parameter by
    // value fed a null pointer constant or a provably unqualified
    // pointee of the same lowered pointer type. Everything else — an
    // enum, a non-const lvalue reference, a class, an alias the AST
    // does not spell as a builtin — is Unknown (false).
    bool ctor_probe_provably_formable(const Function& cand,
                                      const IrNode& arg, const Node& src);

    // `T x = e;`, `e` of another class `source`: the constructor of `cls` that takes `e`
    // against the conversion functions of `source` (`constructor_against_function`). `T x(e);`
    // has the functions that return a `T`, the explicit ones too. Empty: not known.
    std::optional<CopyRoute> constructor_against_conversion(const Class* cls, TypePtr source, const Node& e, ConvInit init);
    // The best of these conversion functions. Empty: there is none, or `source` is `cls` or a relative of it.
    // `one_is_best`, where given: then those that give a class derived from `cls` count too, and it tells that one is better
    // than each other.
    std::optional<ObjectBinding> conversion_function_yielding(const Class* cls, TypePtr source, const Node& e, ConvInit init,
                                                              bool* one_is_best = nullptr);
    // The error for `T x = e;` with a constructor and a conversion function that tie.
    void report_tied_conversion(const Class* cls, TypePtr source, const Node& e);
    // Is the type that `t` declares, a type or a variable, known to be no reference?
    static bool declares_a_value(const Node* t);
    // The conversion function of `from` that gives the reference `to`, written `declared`,
    // what it binds directly from the operand `e` ([over.match.ref]/1.1): it returns such a
    // reference, and no `T&` binds what an `operator const T&` returns. Null: none, two
    // that are as good (an error when that is proven), or not known.
    Function* conversion_to_reference(const Class* from, TypePtr to, const Node* declared,
                                      const Node& e, ConvInit init, const IrNode* object);
    IrNodePtr call_conversion_to_reference(IrNodePtr object, Function* fn, Class* cls, const Node& src);
    // Conversion functions that give one type, cv aside, `scalar` when it is given: none of them is
    // better by what it returns, a constraint or a ref-qualifier. False when it is not known.
    bool yield_one_type(const std::vector<Function*>& fns, const Node* scalar = nullptr);
    // `M m = d;` where `a` and `b` of the class `from` are equally good and no constructor of `to` may be better: an error.
    bool report_tied_class_conversion(const Class& from, const Class& to, Function& a, Function& b, bool src_const,
                                      int src_category, const Node& src);

    // `static_cast<const T&>(e)`, `static_cast<T&&>(e)`, `n`, with a class `T` that is not
    // the class of `e` nor a base or a derived class of it, and no function that gives a
    // reference: the temporary `T(e)` that the reference binds ([dcl.init.ref]/5.4.1).
    // Null for every other cast.
    IrNodePtr temporary_of_reference_cast(const Node& n, const IrNode& operand, TypePtr ref_type);
    // What the cast `n` to `ref_type` names where `ref`, the bound operand, is an
    // object of another type: `*reinterpret_cast<T*>(&x)`. Null for a conversion
    // to a base or a derived class, and where the types are the same. With `derived` only
    // for one to a derived class: `*static_cast<D*>(&b)`.
    IrNodePtr object_of_another_type(IrNodePtr& ref, TypePtr ref_type, const Node& n, bool derived);

    // #1488 — the SOURCE side of a class-to-class initialisation: a
    // conversion function of `arg`'s class whose return type IS
    // `class_t`'s class ([over.match.copy]/1.2, and [over.match.ctor]
    // through the copy/move constructor's reference parameter in
    // direct-initialisation). The one authority for "the operand's own
    // `operator T()` makes the object", shared by the #1500 leg of
    // `convert_arg_via_ctor` and the two direct-init constructor routes
    // (`build_class_init_prvalue`'s `T(e)` / `T{e}`,
    // `build_class_ctor_call_block`'s `T t(e)` / `T t{e}`), each asking
    // only once its own constructor selection found NOTHING — so a
    // viable constructor keeps the call. Declines for a non-class
    // source, the target's own class and a target that is a BASE of the
    // source ([class.conv.fct]/1: a conversion function is never used
    // to convert to a base; to a DERIVED class it is). `operand` is the
    // source expression's AST, read for the implicit object's
    // constness (#1488 r2). Emission and the [over.match.conv]/1
    // explicit filter are `apply_user_conversion`'s; `init_ctx` is the
    // site's. On a decline `arg` is handed back unchanged.
    bool is_nullptr_argument(const IrNode& arg, const Node* ast);
    bool expr_type_is_nullptr_t(const Node& ast);

    bool convert_via_source_conversion_fn(IrNodePtr& arg, TypePtr class_t,
                                          const Node& src,
                                          ConvInit init_ctx,
                                          const Node* operand = nullptr);

    // Append the ctor's trailing default arguments to a hand-built
    // ctor `Call` / `New` that supplied only `supplied` of them
    // (`supplied` counts USER params, so the IL-ctor builders pass 1
    // after pushing the `initializer_list` argument, and the
    // new-expression sites pass their `arg_irs.size()`). The AST
    // ParamList sits at a different child index per declarator shape
    // — CtorDef/CtorDecl at 1, FuncDef/FuncDecl at 2 (an out-of-line
    // `Cls::Cls(…)` definition lands on the latter) — which is the
    // only difference the ten call sites ever had; #860 folded the
    // IL-ctor builders' private copy of this walk back in here.
    void append_ctor_default_args(IrNode& call, const Function& ctor,
                                  std::size_t supplied);
    // `stmt` is `ExprStmt(Call(ctor, …))` with the default arguments still
    // to come: they are added, and their temporaries destroyed at the end of
    // the statement — a default constructor called for a subobject or an
    // array element, whose default arguments' temporaries die before the
    // next one is constructed ([class.temporary]/5).
    IrNodePtr with_ctor_default_args(IrNodePtr stmt, const Node& src);
    // #3354 — the constructor call an array new-expression makes for each
    // element (`new_array_element_ctor`), when it needs arguments. `braced`:
    // the elements are initialised from `{}`.
    void add_new_array_element_ctor(IrNode& array_new, const Node& src, bool braced = false);

    // The index parameter of a class `operator[]` — `params[0]` is
    // `this`. Null when the method is a no-argument shape.
    static TypePtr subscript_index_param_type(const Function& method) {
        if (method.params.size() < 2 || !method.params[1]) return nullptr;
        return method.params[1]->type;
    }

    // Guarded entry point for `convert_arg_via_ctor`, taking the
    // parameter's declared type (possibly a Reference). Fires only for a
    // class-typed parameter reached by a non-class argument, so it is
    // safe to call unconditionally at any argument site.
    // `bind_reference` = false makes a Reference parameter opt out
    // entirely. `allow_class_arg` opens the #516 class → class
    // direction. Every ARGUMENT site that then runs `pass_arg` — the
    // ordinary call, the member / free operator and (#1932) every
    // `operator[]` leg — passes both as true: before #1932 the
    // subscript legs kept the narrower pre-D3 pair, so `m[s]` with
    // `operator[](P)` / `(const P&)` / `(P&&)` and a converting
    // `P(const Str&)` handed the raw `&s` to the callee ("FieldAccess
    // parent is not a struct value").
    bool maybe_convert_arg_via_ctor(IrNodePtr& arg, TypePtr param_t,
                                    const Node& src, bool bind_reference,
                                    bool allow_class_arg = false,
                                    ConvInit init_ctx = ConvInit::Copy,
                                    const Node* arg_ast = nullptr,
                                    InitCategory cat
                                        = InitCategory::AsWritten,
                                    const Function* callee = nullptr,
                                    std::size_t param_index = 0) {
        if (!param_t || !arg || !arg->type) return false;
        if (arg->type->kind == TypeKind::Struct && !allow_class_arg) {
            return false;
        }
        TypePtr ref_type = nullptr;
        TypePtr class_t = param_t;
        if (param_t->kind == TypeKind::Reference) {
            if (!bind_reference || !param_t->pointee) return false;
            ref_type = param_t;
            class_t = param_t->pointee;
        }
        if (class_t->kind != TypeKind::Struct) return false;
        return convert_arg_via_ctor(arg, class_t, ref_type, src, init_ctx,
                                    arg_ast, cat, nullptr, callee, param_index);
    }

    // #1920 — the argument step of a constructor the picker crowned in
    // its `allow_udc` retry (`needs_conversion`): run the parameter
    // class's converting constructor, class sources included
    // (`maybe_convert_arg_via_ctor` with `allow_class_arg`, deduced from
    // the argument's own AST). When the source is an UNRELATED class
    // that is still unconverted afterwards and has no conversion
    // function to the parameter's class either (#2421's leg, which
    // `pass_arg` runs), the only arm that can have crowned the ctor is
    // the parameter class's converting ctor template, read from its
    // pattern — and deduction / its constraints just refused it. The
    // program is ill-formed ([over.match.ctor]: no viable constructor),
    // so say so instead of passing the raw object.
    // #3124 r3 — `callee` / `param_index` (the crowned constructor and
    // the parameter's index, `this` = 0) let the conversion-FUNCTION leg
    // run here at a REFERENCE parameter: `pass_arg`, which the routes
    // call without them, cannot prove the declared reference binds the
    // function's result and so bound the SOURCE object (#2269 item 1 —
    // `const Z&` from `A{}` with `A::operator Z()` read `A`'s bytes).
    void convert_arg_for_udc_ctor(IrNodePtr& arg, TypePtr param_t,
                                  const Node& site, const Node* arg_ast,
                                  const Function* callee = nullptr,
                                  std::size_t param_index = 0);

    // =========================================================================
    // Helpers
    // =========================================================================

    IrNodePtr make_node(IrKind k, const Node& src) {
        auto n = std::make_unique<IrNode>();
        n->kind = k;
        n->start_loc = src.start_loc;
        // #951 — the file `start_loc` counts lines in travels with it.
        // Zero for a single-TU run and for AST synthesised after the
        // `--program` merge, which is exactly "no file to name".
        n->tu_index = src.tu_index;
        n->ast_back = &src;
        return n;
    }

    IrNodePtr placeholder(const Node& src, std::string_view reason) {
        auto n = make_node(IrKind::Placeholder, src);
        n->placeholder_reason = st_.intern(std::string(reason));
        return n;
    }

    // #1106 — a HARD Placeholder: the site proved the program ill-formed
    // (a declared-only ctor is the one producer today) rather than
    // "cpplet cannot lower this here". Two initializer routes drop an
    // ordinary Placeholder and zero-fill instead — an NSDMI
    // (`field_init_ir`, #466: a closure's init-capture is unlowerable
    // outside its function and its value arrives through Construct) and
    // a namespace-scope global's generic init (`int _t = (metafn(), 0);`)
    // — and a hard one must survive both, or the NSDMI / global routes of
    // #1106 run zero-filled in silence. `int_value == 1` is the mark;
    // nothing else reads a Placeholder's `int_value` (ir.h).
    IrNodePtr hard_placeholder(const Node& src, std::string_view reason) {
        auto n = placeholder(src, reason);
        n->int_value = 1;
        return n;
    }

    // Wrap `expr` in a `Convert` node for an implicit conversion BETWEEN
    // arithmetic categories (bool / integer / floating-point) when the
    // expression's payload representation differs from the target slot's.
    // The interp stores the payload verbatim, so without the Convert an
    // implicit `int x = 7.9;` keeps a `double` payload in an int slot
    // (which `to_int` flattens to 0), `double d = 3;` keeps an int, and
    // `bool b = 5;` keeps an int (CB-37). Applied at the var-init,
    // assignment and return conversion points, and (#1834 #1862) at
    // every other store of a scalar initialiser into a typed slot: the
    // value
    // funnel's `OwnedValue::as_value` (aggregate element, new-init,
    // array element), a default member initialiser and a namespace-
    // scope variable's generic initialiser.
    //
    // Same-category INTEGER conversions (width/sign) are left to the
    // explicit-cast and store paths — the int64 payload already round-
    // trips there. A floating conversion of another width is not.
    //
    // The store routes apply the FULL rule (#1862): the category
    // crossing reads the SLOT's IR type, and the one known mis-typed
    // slot — the #1496 alias-shadowing field of `qualified_alias_member_
    // shadowed_namespace`, lowered `(Bool)` in `Val<int>` — is typed
    // right since #1861 (lower_type.cpp's namespace-stamped first
    // component).
    IrNodePtr promote_integral_if_needed(TypePtr target_t, IrNodePtr expr, const Node& src) {
        if (!expr || !target_t || !expr->type) return expr;
        const bool target_is_bool  = target_t->kind == TypeKind::Bool;
        const bool target_is_int   = target_t->kind == TypeKind::Int;
        const bool target_is_float = target_t->kind == TypeKind::Float;
        const bool expr_is_bool  = expr->type->kind == TypeKind::Bool;
        const bool expr_is_int   = expr->type->kind == TypeKind::Int;
        const bool expr_is_float = expr->type->kind == TypeKind::Float;
        // #1834 — a floating conversion to ANOTHER kind ([conv.double]:
        // `float f = d;`, `float m = 0.1;`, `new float(0.1)`) changes the
        // value too: every floating payload is a host double, and the
        // backend's Convert to a 32-bit Float is where it is rounded to
        // single precision. An implicit conversion has no node of its
        // own, so this is its one producer, as for int <-> fp.
        const bool fp_width =
            target_is_float && expr_is_float
            && target_t->float_.kind != expr->type->float_.kind;
        // A nullptr bound to a data-member pointer needs the null index
        // carrier, at every scalar binding site (including aggregate and
        // default member initializers). Use the shared AST proof because
        // nullptr_t and ordinary void* have the same IR pointer type.
        const bool null_member = target_is_int && target_t->member_of
            && is_nullptr_argument(*expr, expr->ast_back ? expr->ast_back : &src);
        // #3039 — [conv.bool]: a pointer, a pointer to member function or
        // a `std::nullptr_t` (all `TypeKind::Pointer`) converted to `bool`
        // is the VALUE `p != nullptr`, not the address bits. A slot store
        // normalises on its own, but a value that is never stored — a
        // `return p;` from a `bool` function compared straight off the
        // call (`f(a) != f(b)`, `(int)f(a)`) — kept the address.
        const bool expr_is_pointer = expr->type->kind == TypeKind::Pointer;
        const auto pointed_to_class = [](const TypePtr& t) -> const Class* {
            return t->kind == TypeKind::Pointer && t->pointee && t->pointee->kind == TypeKind::Struct
                ? t->pointee->class_def : nullptr;
        };
        const Class* const from = pointed_to_class(expr->type);
        const Class* const to = from ? pointed_to_class(target_t) : nullptr;
        if (to && from != to) report_invalid_base_conversion(src, *from, *to);
        const bool cross =
            (target_is_int   && (expr_is_bool || expr_is_float))
            || (target_is_bool  && (expr_is_int  || expr_is_float
                                    || expr_is_pointer))
            || (target_is_float && (expr_is_int  || expr_is_bool))
            || fp_width || null_member;
        if (cross) {
            auto cv = make_node(IrKind::Convert, src);
            cv->type = target_t;
            cv->children.push_back(std::move(expr));
            return cv;
        }
        return expr;
    }

    // The type of the VALUE `to_rvalue` yields. `to_rvalue` keeps the
    // operand's declared type on its LValueToRValue wrapper, so a
    // reference-returning call or a forwarding-reference operand still
    // reads `Reference(T)` though the value is the referent ([expr.type]/1:
    // an expression's type is never a reference). A temp that HOLDS that
    // value must be typed `T`: a Reference-typed local is an unbound
    // reference slot, which the byte heap refuses (#2300 T7e; CB-96).
    static TypePtr rvalue_type(TypePtr t) {
        return (t && t->kind == TypeKind::Reference && t->pointee)
            ? t->pointee : t;
    }

    IrNodePtr to_rvalue(IrNodePtr expr) {
        if (!expr) return expr;
        // Reference-returning calls behave as lvalues — the returned
        // payload is a `Value*` pointing at the bound storage, and the
        // tree-interp's `place_of(Call)` path auto-derefs to the
        // referent. Without wrapping in LValueToRValue here, an `int v
        // = a1[0]` where `operator[]` returns `T&` would store the
        // raw `Value*` into `v`'s int-typed slot.
        if (!to_rvalue_wraps(*expr)) {
            // #2523 / #2615 — the one glvalue form `to_rvalue_wraps` does
            // not name: a REFERENCE CAST (`static_cast<int&&>(t)`,
            // `static_cast<S*&>(sp)`, `(int&)t` — lower_expr's NamedCast
            // arm, `bind_ref`'s `AddrOf` typed as the reference). Its
            // payload is the bound ADDRESS, yet it is a glvalue of the
            // referent's type ([expr.static.cast]/1, [expr.type]/1), so
            // [conv.lval] reads the object. Returned as is, every value
            // position that asks no further question read the address:
            // `!static_cast<int&&>(t)` was false for `t == 0`, `-` / `~`
            // negated it, an `if` / `?:` / loop condition, a switch
            // subject, a subscript index and an array-new count used it,
            // and `static_cast<S*&>(sp)->*pm` applied the member offset
            // to `&sp`. Only a SCALAR referent (arithmetic, pointer,
            // pointer to member) is read here: a class glvalue keeps its
            // address, which is what its consumers (member access, the
            // ownership funnels, `convert_arg_via_ctor`'s #516 arm) take,
            // and a reference BINDING never calls `to_rvalue` — it goes
            // through `bind_ref`, which passes the carrier on.
            // (`reinterpret_cast<unsigned&&>(f())` is a `Convert` of the address.)
            if (((expr->kind == IrKind::UnaryOp && expr->un_op == UnOp::AddrOf)
                 || expr->kind == IrKind::Convert)
                && expr->type && expr->type->kind == TypeKind::Reference
                && is_scalar_kind(expr->type->pointee)) {
                return referent_value(std::move(expr));
            }
            // #3114 — the same cast to a reference to ARRAY
            // (`static_cast<const char (&)[3]>(r)`, the
            // `static_cast<A&&>(a)` of a forwarded string literal) is an
            // lvalue of the array type, so a value position takes its
            // [conv.array] decay: the address of the referent's first
            // element, exactly what `to_rvalue` gives the uncast `r`
            // below. Returned as is, the carrier — the address of the
            // array OBJECT — was stored as the pointer, and
            // `const char* s(static_cast<const char (&)[3]>(r));` read
            // null.
            if (expr->kind == IrKind::UnaryOp && expr->un_op == UnOp::AddrOf
                && expr->type && expr->type->kind == TypeKind::Reference
                && expr->type->pointee
                && expr->type->pointee->kind == TypeKind::Array
                && expr->children.size() == 1 && expr->children[0]) {
                TypePtr ot = expr->children[0]->type;
                if (ot && ot->kind == TypeKind::Reference) ot = ot->pointee;
                if (ot && ot->kind == TypeKind::Array) {
                    return decay_array_to_pointer(std::move(expr->children[0]));
                }
            }
            // #1477 — a built-in comma whose right operand is an ARRAY
            // lvalue (`(x, a)`) is that lvalue ([expr.comma]/1), so a
            // value position takes its [conv.array] decay exactly like
            // the bare `a`: the block's tail is converted, and the block
            // yields the pointer. Returned as is, the block's value was
            // the array image, read as a null pointer. A nested comma
            // (`(x, (y, a))`) is converted the same way, through its own
            // tail, and so is a tail naming a reference to an array
            // (`(x, ra)` with `int (&ra)[3]`, #1612's decay).
            const auto array_or_ref_to_array = [](TypePtr t) {
                if (t && t->kind == TypeKind::Reference) t = t->pointee;
                return t && t->kind == TypeKind::Array;
            };
            if (expr->kind == IrKind::ExprBlock
                && array_or_ref_to_array(expr->type)
                && !expr->children.empty() && expr->children.back()
                && array_or_ref_to_array(expr->children.back()->type)
                && (to_rvalue_wraps(*expr->children.back())
                    || expr->children.back()->kind == IrKind::ExprBlock)) {
                expr->children.back() = to_rvalue(std::move(expr->children.back()));
                expr->type = expr->children.back()->type;
                return expr;
            }
            // The same block over a SCALAR tail that names its object by
            // address — a call returning a reference (`(n, ref())`), the
            // lvalue a conditional's arm was bound as (`c ? (x += g) : 5`)
            // — yields the object's value: [conv.lval] applies to the tail.
            if (expr->kind == IrKind::ExprBlock && !expr->children.empty()
                && expr->children.back() && expr->children.back()->type
                && expr->children.back()->type->kind == TypeKind::Reference
                && is_scalar_kind(expr->children.back()->type->pointee)) {
                expr->children.back() = to_rvalue(std::move(expr->children.back()));
                expr->type = rvalue_type(expr->children.back()->type);
                return expr;
            }
            return expr;
        }
        // Array-to-pointer decay: an array lvalue used in an
        // rvalue context becomes a pointer to its first element
        // (`T[N]` → `T*` per [conv.array]). We emit `&arr[0]`
        // explicitly so the existing Subscript / AddrOf paths cover
        // every downstream interpretation. `sizeof(arr)` would
        // need a separate non-decaying read path, which we don't
        // model yet.
        if (expr->type && expr->type->kind == TypeKind::Array) {
            return decay_array_to_pointer(std::move(expr));
        }
        // #1612 — the same [conv.array] decay for an lvalue of type
        // REFERENCE-to-array (`T (&arr)[N]` parameter, a call
        // returning `T(&)[N]`): an expression's type is never a
        // reference ([expr.type]/1), so `arr` IS an lvalue of type
        // `T[N]` and decays exactly like a plain array. The Subscript
        // arms already read through a reference-typed operand
        // (`arr[i]` works), so `&arr[0]` over the reference is the
        // address of the referent's first element; wrapping the
        // reference in LValueToRValue instead loaded the array
        // object itself as a "pointer" — a NULL.
        if (expr->type && expr->type->kind == TypeKind::Reference
            && expr->type->pointee
            && expr->type->pointee->kind == TypeKind::Array) {
            return decay_array_to_pointer(std::move(expr));
        }
        auto wrap = std::make_unique<IrNode>();
        wrap->kind = IrKind::LValueToRValue;
        wrap->start_loc = expr->start_loc;
        wrap->tu_index = expr->tu_index;          // #951, with the loc
        wrap->ast_back = expr->ast_back;
        wrap->type = expr->type;
        wrap->children.push_back(std::move(expr));
        return wrap;
    }

    // Exact inverse of the wrap `to_rvalue` puts on an lvalue (#900).
    //
    // Several conversion sites are handed an expression a caller has
    // ALREADY run through `to_rvalue`, and then need the object's
    // ADDRESS rather than its value — a member conversion operator
    // takes `this`. `AddrOf(LValueToRValue(x))` is not a place: the
    // interpreter's `eval_place` (cps_interp.cpp) has no
    // `LValueToRValue` arm and traps outright when `x` is a
    // REFERENCE-typed `VarRef`, and when `x` is a by-value class
    // lvalue the `materialize_if_class_prvalue` fallback instead
    // builds a raw payload COPY of the object and later destroys it,
    // so one object gets two destructor runs.
    //
    // Neither is what the language says: no lvalue-to-rvalue
    // conversion happens on the way to `x.operator bool()` — the
    // conversion applies to the expression itself. So peel the load
    // back off.
    //
    // Two guards keep this strictly lossless: the operand must be
    // something `to_rvalue` itself would have wrapped, and the
    // wrapper's type must be IDENTICAL to the operand's (types are
    // interned, so this is pointer equality). The second guard is what
    // protects the cast paths that use an `LValueToRValue` node as a
    // pure type RE-STAMP with no `Convert` under it — `(char*)p`,
    // docs/maps/driver-interp.md — whose type deliberately differs
    // from the operand's and must not be dropped.
    IrNodePtr peel_lvalue_to_rvalue(IrNodePtr expr) {
        while (expr && expr->kind == IrKind::LValueToRValue
               && expr->children.size() == 1 && expr->children[0]
               && expr->type == expr->children[0]->type
               && to_rvalue_wraps(*expr->children[0])) {
            hoist_child(expr, 0);
        }
        return expr;
    }

    IrNodePtr decay_array_to_pointer(IrNodePtr arr_lvalue) {
        TypePtr arr_t = arr_lvalue->type;
        if (arr_t && arr_t->kind == TypeKind::Reference) arr_t = arr_t->pointee;   // #1612
        if (!arr_t || arr_t->kind != TypeKind::Array) return arr_lvalue;
        TypePtr elem = arr_t->array.elem;
        if (!elem) return arr_lvalue;
        const Node* src = arr_lvalue->ast_back;
        auto fake_src_holder = (const Node*)nullptr;
        if (!src) src = fake_src_holder;
        // make_node demands a Node&; reuse the array lvalue's
        // source location when present, else fall back to a
        // best-effort default by reusing the existing node's loc.
        SourceLocation loc = arr_lvalue->start_loc;
        const std::uint32_t tu = arr_lvalue->tu_index;   // #951, with the loc

        auto zero = std::make_unique<IrNode>();
        zero->kind = IrKind::IntConst;
        zero->int_value = 0;
        zero->type = module_->types.int_t(target::IntKind::Int);
        zero->start_loc = loc;
        zero->tu_index = tu;
        zero->ast_back = src;

        auto sub = std::make_unique<IrNode>();
        sub->kind = IrKind::Subscript;
        sub->type = elem;
        sub->start_loc = loc;
        sub->tu_index = tu;
        sub->ast_back = src;
        sub->children.push_back(std::move(arr_lvalue));
        sub->children.push_back(std::move(zero));

        auto addr = std::make_unique<IrNode>();
        addr->kind = IrKind::UnaryOp;
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(elem);
        addr->start_loc = loc;
        addr->tu_index = tu;
        addr->ast_back = src;
        addr->children.push_back(std::move(sub));
        return addr;
    }

    // Reference binding: produce the `Value*` the reference cell will
    // store. If the source is an lvalue, take its address. If the
    // source is a prvalue, materialise it into a hidden temp (so
    // `T&& r = expr;` / `const T& r = expr;` give the reference real
    // storage to bind to). If the source is already a reference-
    // typed rvalue (e.g. a call returning `T&`), keep it — the
    // payload is already `Value*`.
    // #1696 — is `expr` a string literal (still in its decayed
    // `StringConst : Pointer(charT)` form) bound to a reference to ARRAY?
    // `string_literal_binds_as_array` is the binding; this is only the
    // shape, so `bind_ref` can refuse the ones that do not bind.
    static bool string_literal_to_array_ref(const target::TargetInfo& ti,
                                            const IrNode* expr,
                                            const TypePtr& ref_type) {
        if (!expr || expr->kind != IrKind::StringConst) return false;
        if (!ref_type || ref_type->kind != TypeKind::Reference
            || !ref_type->pointee
            || ref_type->pointee->kind != TypeKind::Array) return false;
        if (!expr->type || expr->type->kind != TypeKind::Pointer
            || !expr->type->pointee
            || expr->type->pointee->kind != TypeKind::Int) return false;
        // The literal's payload holds one code unit per element of the
        // character kind's storage size on the target (D12: the lexer
        // encodes with that same size, lexer/literal_encoding.h).
        const std::size_t eb = ti.int_rep(expr->type->pointee->int_.kind).size;
        return eb > 0 && expr->text.size() % eb == 0;
    }
    // ... and does the reference bind it as the lvalue array it is
    // ([lex.string]/10)? #1819 — only when the referenced array is the
    // literal's own type `charT[N]` up to cv ([dcl.init.ref]/4-5): the
    // same character type and the same bound, or an unknown bound
    // ([dcl.init.ref]/4: `cv T[]` is reference-compatible with `T[N]`
    // since P0388). `const char (&)[4] = "hi"` and `const signed char
    // (&)[3] = "hi"` are not reference-related, and no conversion makes
    // an array lvalue of another type: ill-formed (`bind_ref` reports
    // them).
    static bool string_literal_binds_as_array(const target::TargetInfo& ti,
                                              const IrNode* expr,
                                              const TypePtr& ref_type) {
        if (!string_literal_to_array_ref(ti, expr, ref_type)) return false;
        const TypePtr& want = ref_type->pointee;
        const TypePtr& ch = expr->type->pointee;
        if (!want->array.elem || want->array.elem->enum_of
            || !same_int_kind_identity(want->array.elem, ch)) return false;
        const std::size_t eb = ti.int_rep(ch->int_.kind).size;
        return want->array.size == 0
            || want->array.size == expr->text.size() / eb + 1;
    }

    // The literal's own array type `charT[N]` ([lex.string]/10) for a
    // string literal still in its decayed `StringConst : Pointer(charT)`
    // form; null for anything else. Retyping the node to it makes the
    // interpreter evaluate it as a place, the static array object
    // holding the literal's cells (#1696's reference binding; #2501's
    // `__builtin_bit_cast` operand).
    TypePtr string_literal_array_type(const IrNode* expr) {
        if (!expr || expr->kind != IrKind::StringConst || !expr->type
            || expr->type->kind != TypeKind::Pointer
            || !expr->type->pointee
            || expr->type->pointee->kind != TypeKind::Int)
            return nullptr;
        const TypePtr char_t = expr->type->pointee;
        const std::size_t unit =
            module_->target.info.int_rep(char_t->int_.kind).size;
        if (unit == 0 || expr->text.size() % unit != 0) return nullptr;
        return module_->types.array_of(
            char_t, static_cast<std::uint32_t>(expr->text.size() / unit + 1));
    }

    // #2175 — [dcl.init.ref]/5.4.2: an ARITHMETIC lvalue whose type is
    // not reference-related to the referenced arithmetic type (`const
    // long& r = int_lvalue;`, `const double& d = i;`) does not bind
    // directly — the reference binds a TEMPORARY holding the converted
    // value, so a later write to the source is not seen through it.
    // Reference-related means the same type up to cv ([dcl.init.ref]/4),
    // whatever the representation: `int` / `long` (one width on i386),
    // `int` / `unsigned` and the three `char`s each bind a converted
    // temporary. This asks the IR types only; a bit-field glvalue (which
    // may have its type's full width) is `bind_ref`'s own question.
    // #2548 — an ENUMERATION is not reference-related to its underlying
    // type (or to any other integer type): its IR type carries its
    // identity (`Type::enum_of`), so `const unsigned& r = e` with `enum E
    // : unsigned` binds a converted temporary. Only that direction
    // decides: an enum glvalue (a positive fact of its declaration's type)
    // bound to a reference to a NON-enumeration integer. The other
    // directions — an integer glvalue to `const E&`, one enumeration to
    // another's reference — have no implicit conversion and are
    // ill-formed, so they keep the direct binding rather than read an
    // integer type that lost its tag as a different type.
    static bool arithmetic_lvalue_needs_temporary(const target::TargetInfo& ti,
                                                  TypePtr lv,
                                                  const TypePtr& ref_type) {
        if (!lv || !ref_type || ref_type->kind != TypeKind::Reference
            || !ref_type->pointee) return false;
        // A name of a REFERENCE (`int& ri; const long& cl = ri;`) is an
        // lvalue of the referenced type.
        if (lv->kind == TypeKind::Reference) lv = lv->pointee;
        if (!lv) return false;
        const TypePtr& to = ref_type->pointee;
        auto arith = [](const TypePtr& t) {
            return t->kind == TypeKind::Bool || t->kind == TypeKind::Int
                || t->kind == TypeKind::Float;
        };
        if (!arith(lv) || !arith(to)) return false;
        if (lv->kind != to->kind) return true;
        // #2300 T7e stage 4 — the integer KIND decides, on every target:
        // asking the target's width made `long&& r = int_lvalue` bind
        // directly on i386 (an ILP32 / LP64 leak), and the old signedness
        // exemption bound `const unsigned& r = int_lvalue` directly
        // everywhere. Differing value bits (a narrower bit-field's type)
        // differ too.
        if (lv->kind == TypeKind::Int)
            return lv->int_.kind != to->int_.kind
                || int_value_bits(ti, lv) != int_value_bits(ti, to)
                || (lv->enum_of && !to->enum_of);
        if (lv->kind == TypeKind::Bool)   // `enum Bo : bool` -> `const bool&`
            return lv->enum_of && !to->enum_of;
        if (lv->kind == TypeKind::Float)
            return lv->float_.kind != to->float_.kind
                || ti.float_format(lv->float_.kind)
                   != ti.float_format(to->float_.kind);
        return false;
    }

    // #2543 — does a `bind_ref` result bind a TEMPORARY it materialised
    // (`AddrOf(Materialize …)`), directly or in an arm of a conditional?
    // The one shape `bind_ref` gives a temporary it creates for the
    // binding ([dcl.init.ref]/5.3-5.4); every direct binding is an
    // address of the glvalue or the reference value itself.
    static bool binds_materialised_temporary(const IrNode& n) {
        if (n.kind == IrKind::UnaryOp && n.un_op == UnOp::AddrOf
            && n.children.size() == 1 && n.children[0]
            && n.children[0]->kind == IrKind::Materialize)
            return true;
        if (n.kind == IrKind::Ternary && n.children.size() == 3)
            return (n.children[1] && binds_materialised_temporary(*n.children[1]))
                || (n.children[2] && binds_materialised_temporary(*n.children[2]));
        return false;
    }

    // #2300 T7e stage 4 — a bit-field glvalue never binds a reference
    // directly: it has no address ([dcl.init.ref]/5.4.2 makes the
    // reference bind a temporary holding its value). A bit-field as wide
    // as its type has no narrower IR type to give it away, so the
    // member itself is asked.
    static bool designates_bit_field(const IrNode& e) {
        // #2500 — `++s.bf` / `s.bf = v` is the bit-field itself
        // ([expr.pre.incr]/1, [expr.ass]/1).
        if (yields_operand_lvalue(e)) return designates_bit_field(*e.children[0]);
        if (e.kind != IrKind::FieldAccess || !e.class_ref) return false;
        return e.field_index < e.class_ref->fields.size()
               && e.class_ref->fields[e.field_index].bit_width >= 0;
    }

    // #2300 T7e stage 4 — the reference's DECLARED type as SPELLED IN
    // USER SOURCE, for the one rule that reads it (a non-const lvalue
    // reference to a bit-field is refused): a data member's type of a
    // class that is not a template instance, a parameter's of a function
    // that is not one, a declaration's in a function that is not one.
    // Instance code answers null: its types are substituted or deduced
    // (`tref<unsigned>` for a const object's member — deduction can drop
    // the const), never the user's spelling.
    const Node* spelled_field_type(const Class* c, std::size_t i) const {
        // A closure (`__lambda_N`, lower_lambdas.cpp) is synthesised: its
        // capture members' types are deduced, never spelled.
        if (!c || from_instance(c) || c->name.substr(0, 2) == "__") return nullptr;
        return i < c->fields.size() ? c->fields[i].type_ast : nullptr;
    }
    // For a conversion to it: in an instance too, where a `const` that is missing makes no error.
    static const Node* destination_field_type(const Class* c, std::size_t i) {
        return c && i < c->fields.size() ? c->fields[i].type_ast : nullptr;
    }
    const Node* spelled_param_type(const Function* f, std::size_t i) const {
        return f && !function_on_use(f) && i < f->params.size() && f->params[i]
                   ? declared_type_node(f->params[i]->ast_back) : nullptr;
    }
    const Node* spelled_decl_type(const Node* decl) const {
        if (current_fn_ && function_on_use(current_fn_)) return nullptr;
        if (decl && from_instance(decl)) return nullptr;
        return declared_type_node(decl);
    }
    const Node* spelled_type_here(const Node* type_ast) const {
        return current_fn_ && function_on_use(current_fn_) ? nullptr : type_ast;
    }

    // #2300 T7e stage 4 — is the SPELLED reference type an lvalue
    // reference to a non-const type? A positive answer only: the written
    // type node through aliases (`using CR = const unsigned&;`) and cv
    // wrappers, ending in a builtin type or a resolved class / enum name.
    // Anything else — `auto`, a template parameter, an alias the AST
    // cannot peel, no spelled type at all — is no answer.
    static RefConst declared_reference_constness(const Node* t) {
        auto peel = [](const Node* n) -> const Node* {
            for (int hop = 0; n && hop < 8; ++hop) {
                if (n->kind != NodeKind::NameRef || !n->resolved_decl
                    || !n->resolved_decl->ast_node)
                    return n;
                const Node& a = *n->resolved_decl->ast_node;
                if (a.kind == NodeKind::UsingAliasDecl && a.children.size() >= 2)
                    n = a.children[1].get();
                else if (a.kind == NodeKind::TypedefDecl && !a.children.empty())
                    n = a.children[0].get();
                else
                    return n;
            }
            return n;
        };
        t = peel(t);
        while (t && t->kind == NodeKind::QualifiedType && !t->children.empty())
            t = peel(t->children[0].get());   // cv on the reference itself
        if (!t || t->kind != NodeKind::ReferenceType || t->children.empty())
            return RefConst::Unknown;
        for (const Node* r = peel(t->children[0].get()); r; ) {
            if (r->kind == NodeKind::QualifiedType) {
                if (r->keyword_id == KeywordId::Const) return RefConst::Const;
                r = r->children.empty() ? nullptr : peel(r->children[0].get());
                continue;
            }
            if (r->kind == NodeKind::BuiltinType) {
                return r->keyword_id == KeywordId::Auto ? RefConst::Unknown
                                                        : RefConst::NonConst;
            }
            // A class / enum name the AST resolved: no hidden const.
            if (r->kind == NodeKind::NameRef || r->kind == NodeKind::QualifiedName) {
                const Node* leaf = r->kind == NodeKind::QualifiedName && !r->children.empty()
                                       ? r->children.back().get() : r;
                const Declaration* d = leaf ? leaf->resolved_decl : nullptr;
                const Node* an = d ? d->ast_node.get() : nullptr;
                if (an && (an->kind == NodeKind::EnumDecl || an->kind == NodeKind::ClassDecl))
                    return RefConst::NonConst;
            }
            return RefConst::Unknown;
        }
        return RefConst::Unknown;
    }

    // What a type's name means: `S`, `n::S`, `S<int>`, `n::S<int>`. A
    // qualified name is pinned on its last component or, where the whole
    // path was looked up at once, on the QualifiedName itself.
    static const Declaration* named_declaration(const Node& name) {
        const Node* r = &name;
        while (!r->children.empty()
               && (r->kind == NodeKind::QualifiedName || r->kind == NodeKind::TemplateId)) {
            if (r->resolved_decl) return r->resolved_decl;
            const Node* inner = r->kind == NodeKind::TemplateId ? r->children.front().get()
                                                                : r->children.back().get();
            if (!inner) return nullptr;
            r = inner;
        }
        return r->resolved_decl;
    }

    // wave-d10 — the declared type `convert_for_class_reference` reads
    // the reference's constness from. Outside instance code that is the
    // user's spelling (`spelled_decl_type`). An instance body has none,
    // but its declaration is the INSTANCE's own (substituted) node, and
    // a `const` written on the referred-to type there is the
    // declaration's: `const T& r = c;` is `const S&` for every `T` that
    // names a class. Only that shape answers — the const directly over a
    // name that resolves to a class (an alias or template parameter could
    // be a reference type, `const T&` with `T = S&` collapsing to `S&`);
    // anything else is null, the old answer.
    const Node* class_reference_decl_type(const Node& decl) const {
        if (const Node* t = spelled_decl_type(&decl)) return t;
        const Node* t = declared_type_node(&decl);
        if (!t || t->kind != NodeKind::ReferenceType || t->children.empty())
            return nullptr;
        const Node* q = t->children[0].get();
        if (!q || q->kind != NodeKind::QualifiedType
            || q->keyword_id != KeywordId::Const || q->children.empty())
            return nullptr;
        // Through aliases and further cv (`const CS&`, `using CS = const
        // S;`) to the class name; an alias naming a reference type ends
        // the walk on a ReferenceType and answers null.
        const Node* r = q->children[0].get();
        for (int hop = 0; r && hop < 8; ++hop) {
            if (r->kind == NodeKind::QualifiedType) {
                r = r->children.empty() ? nullptr : r->children[0].get();
                continue;
            }
            const Declaration* d = named_declaration(*r);
            const Node* an = d ? d->ast_node.get() : nullptr;
            if (!an) return nullptr;
            if (an->kind == NodeKind::ClassDecl)
                return d->kind == DeclKind::Type ? t : nullptr;
            if (an->kind == NodeKind::UsingAliasDecl && an->children.size() >= 2)
                r = an->children[1].get();
            else if (an->kind == NodeKind::TypedefDecl && !an->children.empty())
                r = an->children[0].get();
            else
                return nullptr;
        }
        return nullptr;
    }
    // The declared type node of a VarDecl / ParamDecl (its first child).
    // The type of a parameter where an instance has the one that was substituted or deduced.
    static const Node* param_type_node(const Function* f, std::size_t i) {
        return f && i < f->params.size() && f->params[i] ? declared_type_node(f->params[i]->ast_back) : nullptr;
    }
    static const Node* declared_type_node(const Node* decl) {
        if (!decl || decl->children.empty()) return nullptr;
        if (decl->kind != NodeKind::VarDecl && decl->kind != NodeKind::ParamDecl)
            return nullptr;
        return decl->children[0].get();
    }

    // #2175 — WHICH binding `bind_ref` performs on a glvalue.
    // `Initialise` is [dcl.init.ref]/5 (a declaration, a parameter, a
    // return, a member initialiser, `static_cast<const T&>(e)` —
    // [expr.static.cast]/4 is direct-initialisation of a `T&` from `e`):
    // an arithmetic lvalue of another category / width binds a converted
    // TEMPORARY (5.4.2). `SameObject` is a reference cast that is NOT an
    // initialisation — `reinterpret_cast<T&>(e)` designates the SAME
    // object ([expr.reinterpret.cast]/11; a char / unsigned char glvalue
    // may access any object, [basic.lval]/11), as do `const_cast` and a
    // C-style cast that falls to either — so a glvalue binds DIRECTLY,
    // whatever its type.
    enum class RefBind { Initialise, SameObject };

    // `dest_type_ast` — the reference's declared type, in an instance the
    // substituted or deduced one, or null: read only by the bit-field
    // refusal below. REQUIRED at every call, so a new caller decides it:
    // a site with no spelled type passes `nullptr` with a comment saying
    // why, and the refusal then never fires there.
    //
    // `init_ctx` — which initialisation binds the reference, read only by
    // the #2889 conversion-function leg below: [over.match.ref]/1.1 makes
    // an `explicit` conversion function a candidate in DIRECT-
    // initialisation (`T& r(e);`, a parenthesised mem-initializer
    // `r(e)`, `static_cast<T&>(e)` — [expr.static.cast]/4's `T t(e);`)
    // and not in copy-initialisation (`T& r = e;`, a return, an argument,
    // an aggregate element). A brace form is NOT direct here: an
    // initializer list whose element is not reference-related to the
    // referent makes a prvalue by COPY-list-initialisation
    // ([dcl.init.list]/3.11), so `int& r{e}` keeps `Copy`.
    //
    // `operand` — the initializer's own AST when `src` is the enclosing
    // construct (a declaration, a return statement, a cast), or null when
    // `src` already IS the initializer. Read only by the same leg: the
    // implied object argument's constness and value category decide which
    // conversion function is viable ([over.match.funcs]/4-5) —
    // `static_cast<const int&>(cc)` on a `const C&` cannot call a
    // non-const `operator int&()`.
    IrNodePtr bind_ref(IrNodePtr expr, TypePtr ref_type, const Node& src,
                       RefBind how, const Node* dest_type_ast,
                       ConvInit init_ctx = ConvInit::Copy,
                       const Node* operand = nullptr) {
        if (!expr) return expr;
        // #2100 — a pointer reference binds a temporary pointer after
        // array-to-pointer conversion, never the array object's storage.
        // Do this before the direct lvalue/reference-return binding arms;
        // reference-to-array destinations and same-object casts keep them.
        TypePtr source_type = expr->type;
        if (source_type && source_type->kind == TypeKind::Reference) {
            source_type = source_type->pointee;
        }
        // #2889 — [dcl.init.ref]/5.1.2, 5.3.2, 5.4.1: a CLASS initializer
        // whose class is not reference-related to the referenced type
        // reaches it only through a conversion function ([over.match.ref],
        // [over.match.copy]/[over.match.conv]): `int& r = w;` with
        // `operator int&()` binds what that function returns, and a
        // `const int&` the temporary it yields. Every arm below binds the
        // CLASS object's own storage instead — `int& r = w` aliased `w`'s
        // bytes, and `std::make_tuple(std::ref(n))`'s `int&` element kept
        // a copy of nothing. The call arguments convert through
        // `convert_argument_via_user_function` (#2286) before reaching
        // here; a declaration, a member initializer and a return did not.
        // The one copy-initialisation emitter decides which function
        // runs; a class with no conversion function keeps the old path.
        if (how == RefBind::Initialise && ref_type
            && ref_type->kind == TypeKind::Reference && ref_type->pointee
            && source_type && source_type->kind == TypeKind::Struct
            && source_type->class_def
            && (!callable_select::conversion_functions_in_hierarchy(source_type->class_def).empty()
                || callable_select::class_declares_conversion_template(
                       source_type->class_def, 0, /*class_yielding_only=*/false, init_ctx == ConvInit::Direct))) {
            const TypePtr referent = ref_type->pointee;
            Class* const from = source_type->class_def;
            const bool scalar = is_scalar_kind(referent);
            const bool unrelated_class = referent->kind == TypeKind::Struct
                && referent->class_def && referent->class_def != from
                && !callable_select::class_is_base_of(referent->class_def, from)
                && !callable_select::class_is_base_of(from, referent->class_def);
            if (scalar || unrelated_class) {
                if (Function* fn = conversion_to_reference(from, ref_type, dest_type_ast,
                                                           operand ? *operand : src, init_ctx, expr.get()))
                    return call_conversion_to_reference(std::move(expr), fn, from, src);
                // wave-d10 — the spelled destination decides between
                // conversion functions to pointers that differ only in
                // pointee cv (`pick_class_scalar_conversion`).
                IrNodePtr converted = apply_user_conversion(
                    std::move(expr), scalar ? referent : ref_type, src,
                    init_ctx, operand ? operand : &src,
                    !scalar || referent->kind == TypeKind::Pointer ? dest_type_ast : nullptr,
                    /*selected_conversion=*/nullptr, InitCategory::AsWritten, /*bound_to=*/{ref_type, dest_type_ast});
                if (!converted || !converted->type
                    || converted->kind == IrKind::Placeholder) {
                    return converted;
                }
                TypePtr after = converted->type;
                if (after->kind == TypeKind::Reference && after->pointee) {
                    after = after->pointee;
                }
                if (after->kind != TypeKind::Struct || after->class_def != from) {
                    return bind_ref(std::move(converted), ref_type, src, how,
                                    dest_type_ast, init_ctx, operand);
                }
                expr = std::move(converted);
            }
        }
        // A nullptr_t glvalue binds a converted member-pointer temporary,
        // not its own pointer-shaped storage. Convert before either direct
        // glvalue binding or the reference-returning-call shortcut.
        if (how == RefBind::Initialise && ref_type
            && ref_type->kind == TypeKind::Reference && ref_type->pointee
            && ref_type->pointee->kind == TypeKind::Int
            && ref_type->pointee->member_of
            && is_nullptr_argument(*expr, expr->ast_back ? expr->ast_back : &src)) {
            expr = promote_integral_if_needed(
                ref_type->pointee, to_rvalue(std::move(expr)), src);
        }
        // #3053 — and at a `bool` referent the decayed pointer is a
        // prvalue the temporary below converts ([conv.bool]): `const
        // bool& b = arr;` bound the array's first bytes as the `bool`.
        if (how == RefBind::Initialise && ref_type
            && ref_type->kind == TypeKind::Reference && ref_type->pointee
            && (ref_type->pointee->kind == TypeKind::Pointer
                || ref_type->pointee->kind == TypeKind::Bool)
            && source_type && source_type->kind == TypeKind::Array) {
            return bind_ref(decay_array_to_pointer(std::move(expr)),
                            ref_type, src, how, dest_type_ast);
        }
        // #2300 T7d-4 — a reference to a POINTER to function from a
        // function lvalue (`const P& a = fn` with `F& fn`): the function-
        // to-pointer conversion ([conv.func]) yields a prvalue, so the
        // reference binds a materialised temporary holding the code
        // address ([dcl.init.ref]/5.4.2) — never the function itself,
        // which is no pointer object.
        if (how == RefBind::Initialise && ref_type
            && ref_type->kind == TypeKind::Reference && ref_type->pointee
            && ref_type->pointee->kind == TypeKind::Pointer
            && ref_type->pointee->pointee
            && ref_type->pointee->pointee->kind == TypeKind::Function
            && source_type && source_type->kind == TypeKind::Function) {
            IrNodePtr rv = to_rvalue(std::move(expr));
            if (rv) rv->type = ref_type->pointee;
            auto mat = make_materialize(std::move(rv), ref_type->pointee, src);
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(mat));
            return addr;
        }
        // #2300 T7d-4 — a reference to FUNCTION binds the function itself
        // ([dcl.init.ref]/5.1: a function lvalue): its value is the
        // function's code address, as a pointer to it is. The prvalue
        // fallback below materialised the designator into a temporary
        // of FUNCTION type — an object no function type can have, built
        // as a host cell — and bound the reference to that.
        if (ref_type && ref_type->kind == TypeKind::Reference && ref_type->pointee
            && ref_type->pointee->kind == TypeKind::Function
            && expr->kind == IrKind::FuncAddr) {
            expr->type = ref_type;
            return expr;
        }
        // (`this` is a prvalue: it lowers to a READ of the hidden
        // parameter, `lower_expr`'s ThisExpr arm — #2300 T7d-4 review r1 B3.)
        // #2500 — and so is a built-in prefix `++`/`--` or assignment:
        // its result IS its operand ([expr.pre.incr]/1, [expr.ass]/1),
        // so `int& r = ++x;` binds `x`, never a materialised copy of its
        // new value. Asked before the reference-typed arms below: `r = 5`
        // through an `int& r` carries `r`'s REFERENCE type, yet its value
        // is the stored int, not an address.
        const bool is_lv = is_lvalue_kind(expr->kind)
                           || (expr->kind == IrKind::UnaryOp
                               && expr->un_op == UnOp::Deref)
                           || yields_operand_lvalue(*expr);
        // #2300 T7c — a REFERENCE-returning call is an lvalue too
        // ([expr.call]/14): `const long& = conv()` with `conv` returning
        // `const int&` binds a converted temporary ([dcl.init.ref]/5.4),
        // never the `int` read as a `long` (an 8-byte read of a 4-byte
        // object once the int is bytes).
        // #2300 T7e stage 4 — and so is every other REFERENCE-typed
        // expression: an xvalue (`static_cast<int&&>(i)`, a call
        // returning `T&&`) is a glvalue whose binding obeys the same
        // [dcl.init.ref]/5 rule; before, only a call reached it and
        // `const long& r = static_cast<int&&>(i)` bound the int directly.
        const bool ref_glv = !is_lv && expr->type
                             && expr->type->kind == TypeKind::Reference;
        // #2300 T7e stage 4 — a NON-CONST lvalue reference cannot bind a
        // bit-field ([dcl.init.ref]/5: only a reference to a const
        // non-volatile type, or an rvalue reference, gets the temporary
        // 5.4.2 makes; a bit-field has no address, [class.bit]/3). Refused
        // here as the ill-formed program it is, where the type of the
        // reference (`dest_type_ast`) positively reads non-const
        // (`declared_reference_constness`); any other binding takes the
        // temporary below.
        if (how == RefBind::Initialise && (is_lv || ref_glv)
            && designates_bit_field(*expr) && ref_type
            && ref_type->kind == TypeKind::Reference
            && !ref_type->ref_is_rvalue
            && declared_reference_constness(dest_type_ast)
                   == RefConst::NonConst) {
            report_lowering_error(diag_loc(src),
                "a non-const lvalue reference cannot bind a bit-field "
                "([dcl.init.ref]/5, [class.bit]/3)");
            return hard_placeholder(src,
                "non-const lvalue reference to a bit-field (ill-formed)");
        }
        // #3053 — and a POINTER glvalue bound to `const bool&` / `bool&&`:
        // not reference-related to `bool`, so 5.4.2 binds a temporary
        // `bool` copy-initialised from it — [conv.bool]'s `p != nullptr`,
        // which `promote_integral_if_needed` below emits. Bound directly,
        // the callee read the address's low byte as a `bool`.
        auto pointer_glvalue_to_bool = [&] {
            TypePtr from = expr->type;
            if (from && from->kind == TypeKind::Reference) from = from->pointee;
            return from && from->kind == TypeKind::Pointer
                && ref_type->pointee->kind == TypeKind::Bool;
        };
        if ((is_lv || ref_glv) && how == RefBind::Initialise
            && ref_type && ref_type->kind == TypeKind::Reference
            && ref_type->pointee
            && (arithmetic_lvalue_needs_temporary(module_->target.info,
                                                  expr->type, ref_type)
                || designates_bit_field(*expr)
                || pointer_glvalue_to_bool())) {
            IrNodePtr rv = promote_integral_if_needed(
                ref_type->pointee,
                is_lv ? to_rvalue(std::move(expr))
                      : referent_value(std::move(expr)),
                src);
            // An integer of another WIDTH is converted here too: the
            // temporary is a fresh object of the referenced type, and a
            // `Materialize` stores its payload verbatim (`const char& c
            // = int_300;` must read 44, not 300).
            if (rv && rv->type && rv->type->kind == TypeKind::Int
                && ref_type->pointee->kind == TypeKind::Int
                && int_value_bits(module_->target.info, rv->type)
                       != int_value_bits(module_->target.info,
                                         ref_type->pointee)) {
                auto cv = make_node(IrKind::Convert, src);
                cv->type = ref_type->pointee;
                cv->children.push_back(std::move(rv));
                rv = std::move(cv);
            }
            auto mat = make_materialize(std::move(rv), ref_type->pointee, src);
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(mat));
            return addr;
        }
        if (is_lv) {
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(expr));
            return addr;
        }
        // #1696 — a string literal is an LVALUE of type `const charT[N]`
        // ([lex.string]/10, [basic.lval]/1.1). Its lowered form is the
        // DECAYED pointer (`StringConst` : `Pointer(charT)`), which is
        // right for every other use; but a reference to ARRAY binds to
        // the array object itself, so materialising that pointer into
        // an `Array`-typed temp (the prvalue fallback below) left a
        // pointer where `s[i]` / range-for / a decay expect an array.
        // Retype the node to the literal's own array type — the
        // interpreter then evaluates it as a place: the static array
        // object holding the literal's cells — and bind its address
        // like any other lvalue. A reference to a non-array (`const
        // char* const&`) still binds a materialised pointer.
        if (string_literal_to_array_ref(module_->target.info, expr.get(),
                                        ref_type)
            && !string_literal_binds_as_array(module_->target.info,
                                              expr.get(), ref_type)) {
            const TypePtr lit_t = string_literal_array_type(expr.get());
            const TypePtr want = ref_type->pointee;
            const char* we = scalar_kind_spelling(want->array.elem);
            const char* le = lit_t ? scalar_kind_spelling(lit_t->array.elem)
                                   : nullptr;
            report_lowering_error(diag_loc(src),
                std::string("a reference to an array of ")
                + (want->array.size ? std::to_string(want->array.size) + " "
                                    : std::string("unknown bound of "))
                + "`" + (we ? we : "?") + "` cannot bind a string literal "
                "of type `const " + (le ? le : "?") + "["
                + (lit_t ? std::to_string(lit_t->array.size) : "?")
                + "]` ([dcl.init.ref]/5: not reference-related)");
            return hard_placeholder(src,
                "string literal bound to a reference to another array type "
                "(ill-formed)");
        }
        if (string_literal_binds_as_array(module_->target.info, expr.get(),
                                          ref_type)) {
            expr->type = string_literal_array_type(expr.get());
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(expr));
            return addr;
        }
        // Glvalue ternary `cond ? lv_a : lv_b` ([expr.cond]/4-9):
        // when both arms are lvalues (or themselves nested glvalue
        // ternaries), the ternary as a whole is an lvalue. Distribute
        // `bind_ref` into each arm so the result is
        // `Ternary(cond, bind_ref(a), bind_ref(b))` — each arm yields
        // a `Value*` and the ternary picks one. Required for
        // `return a < b ? a : b;` shapes in `std::min` / `std::max`
        // and `clamp`'s nested form `a < lo ? lo : (hi < a ? hi : a)`.
        auto arm_is_glvalue = [](const IrNode* arm) {
            if (!arm) return false;
            if (is_glvalue_ternary_arm_leaf(*arm)) return true;
            if (arm->kind == IrKind::Ternary) return true;
            return false;
        };
        // #652 — the same distribution is what a ternary with CLASS
        // PRVALUE arms needs, for a different reason. `c ? T(1) : T(2)`
        // bound to a `const T&` used to materialise the whole ternary
        // into a fresh temp, on top of the per-arm temp each
        // `Construct` already owns: one constructor call, two live
        // destructor entries, so an RAII counter went negative. Bind
        // each arm instead — the taken arm's own temp becomes the
        // result object (guaranteed elision), and the untaken arm's
        // temp is never bound, which the interpreter's `cleanup_live`
        // check already skips. Arms may be mixed (one glvalue, one
        // prvalue): both forms yield a `Value*`, which is all the
        // Ternary needs.
        auto arm_binds_directly = [&](const IrNode* arm) {
            if (arm_is_glvalue(arm)) return true;
            // #1853 — a throw arm binds nothing and never completes
            // ([expr.cond]/2.1); it is kept as it is below.
            if (arm && arm->kind == IrKind::Throw) return true;
            // #1696 — `c ? "ab" : "cd"`: two literals of ONE array
            // type make an lvalue ternary ([expr.cond]/4); each arm
            // binds its own array object.
            if (string_literal_binds_as_array(module_->target.info, arm,
                                              ref_type))
                return true;
            // A comma arm whose right operand is such a prvalue
            // (`c ? S(7) : (S(8), S(10))`) binds that operand's temp
            // (the #965 comma arm below).
            if (arm && arm->kind == IrKind::ExprBlock && !arm->children.empty()
                && arm->children.back()
                && ((arm->children.back()->kind == IrKind::Construct
                     && arm->children.back()->var_ref)
                    || string_literal_binds_as_array(module_->target.info,
                                                     arm->children.back().get(), ref_type)))
                return true;
            return arm && arm->kind == IrKind::Construct && arm->var_ref;
        };
        if (expr->kind == IrKind::Ternary
            && expr->children.size() == 3
            && arm_binds_directly(expr->children[1].get())
            && arm_binds_directly(expr->children[2].get())
            && !ternary_arms_differ_in_glvalue_category(
                   expr->children[1].get(), expr->children[2].get())) {
            const auto bind_arm = [&](IrNodePtr arm) {
                if (arm && arm->kind == IrKind::Throw) return arm;
                return bind_ref(std::move(arm), ref_type, src, how,
                                dest_type_ast);
            };
            auto then_addr = bind_arm(std::move(expr->children[1]));
            auto else_addr = bind_arm(std::move(expr->children[2]));
            auto wrapped = make_node(IrKind::Ternary, src);
            wrapped->type = ref_type;
            wrapped->children.push_back(std::move(expr->children[0]));
            wrapped->children.push_back(std::move(then_addr));
            wrapped->children.push_back(std::move(else_addr));
            return wrapped;
        }
        // Reference-valued rvalue (e.g. Call returning `T&`) carries
        // a `Value*` payload already — bind it directly.
        if (expr->type
            && expr->type->kind == TypeKind::Reference) {
            return expr;
        }
        // #451 — a `Construct` carrying `var_ref` already
        // materialises into a REGISTERED temp at runtime
        // (KConstructFinish constructs into that slot, then yields a
        // copy). Binding it through make_materialize would mint a
        // SECOND temp whose Value bitwise-aliases the first's
        // heap-backed members; a callee that moves-from the copy
        // then leaves the ORIGINAL temp's dtor freeing the stolen
        // buffer. Reference the existing temp instead:
        // `ExprBlock{ Construct; &tmp }`.
        if (expr->kind == IrKind::Construct && expr->var_ref) {
            Variable* tmp = expr->var_ref;
            auto blk = make_node(IrKind::ExprBlock, src);
            blk->type = ref_type;
            auto stmt = make_node(IrKind::ExprStmt, src);
            stmt->children.push_back(std::move(expr));
            blk->children.push_back(std::move(stmt));
            auto vr = make_node(IrKind::VarRef, src);
            vr->var_ref = tmp;
            vr->type = tmp->type;
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(vr));
            blk->children.push_back(std::move(addr));
            return blk;
        }
        // #853 — the identical hazard one shape over. An `ExprBlock`
        // that DECLARES a temp and yields it as its trailing `VarRef`
        // is a materialised object already: the initializer_list-ctor
        // builders (`build_il_ctor_call_block` wrapped for expression
        // position, `build_il_call_arg_block`) and the converting-ctor
        // route all produce it, and it is the same shape
        // `elide_prvalue_into` (lower_stmt.cpp) recognises as a
        // prvalue this lowering owns. `make_materialize` would mint a
        // SECOND slot holding a bitwise copy of the first, so a callee
        // that moves out of the copy — `vector::push_back(T&&)` — left
        // the block's own temp still nominally owning the stolen
        // buffer, and its scope-exit dtor then freed the memory the
        // callee had just taken (visible as a
        // `CPPLET_HEAP_POISON=1` trap on the first read of the stored
        // element). Bind the existing slot: rewrite the trailing
        // `VarRef tmp` to `&tmp`.
        if (expr->kind == IrKind::ExprBlock && !expr->children.empty()) {
            IrNodePtr& tail = expr->children.back();
            if (tail && tail->kind == IrKind::VarRef && tail->var_ref) {
                Variable* tmp = tail->var_ref;
                // Only when THIS block owns the slot — otherwise the
                // block is merely yielding somebody else's object and
                // the materialised copy is the honest answer.
                bool owned = false;
                for (std::size_t k = 0; k + 1 < expr->children.size(); ++k) {
                    const IrNodePtr& c = expr->children[k];
                    if (c && c->kind == IrKind::VarDecl
                        && c->var_ref == tmp) {
                        owned = true;
                        break;
                    }
                }
                if (owned) {
                    auto addr = make_node(IrKind::UnaryOp, src);
                    addr->un_op = UnOp::AddrOf;
                    addr->type = ref_type;
                    addr->children.push_back(std::move(tail));
                    tail = std::move(addr);
                    expr->type = ref_type;
                    return expr;
                }
            }
            // #965 — the COMMA operator. `lower_expr` lowers `(b, a)`
            // to `ExprBlock(ExprStmt b, <a>)`, and [expr.comma]/1 says
            // the result IS the right operand, value category
            // included: `(b, a)` is an LVALUE designating `a`. The
            // block declares nothing, so the `owned` test above says
            // no and the Materialize fallback below minted a temp
            // holding a bitwise copy of `a` — which the caller then
            // destroyed while `a` was still live, freeing `a`'s
            // buffers. Bind the tail instead, exactly as the
            // glvalue-ternary case distributes into its arms.
            // A class PRVALUE tail that already owns its temporary
            // (`(S(2), S(3))`: the #451 `Construct` with `var_ref`) is
            // the result object itself — the comma's prvalue IS the
            // right operand's — so it binds as the #451 arm binds it;
            // the Materialize below copied it into a second temporary
            // and both were destroyed (wave d13: `~S` ran twice for
            // `const S& r = (S(2), S(3));`).
            if (tail && (is_lvalue_kind(tail->kind)
                         || (tail->kind == IrKind::UnaryOp
                             && tail->un_op == UnOp::Deref)
                         || yields_operand_lvalue(*tail)   // #2500: `x += 1`
                         || tail->kind == IrKind::Ternary
                         || tail->kind == IrKind::ExprBlock
                         || string_literal_binds_as_array(module_->target.info, tail.get(), ref_type)
                         || (tail->kind == IrKind::Construct
                             && tail->var_ref))) {
                IrNodePtr bound = bind_ref(std::move(tail), ref_type, src, how,
                                           dest_type_ast);
                const bool is_addr = bound && bound->type
                    && bound->type->kind == TypeKind::Reference;
                tail = std::move(bound);
                if (is_addr) {
                    expr->type = ref_type;
                    return expr;
                }
            }
        }
        // Prvalue of an addressable type — materialise it.
        TypePtr underlying = ref_type ? ref_type->pointee : expr->type;
        if (!underlying) return expr;  // nothing to bind to, fall through
        // #2175 — [dcl.init.ref]/5.3: a class prvalue of a class
        // DERIVED from the referenced one is materialised as ITSELF and
        // the reference binds its base subobject. Materialising it as
        // the BASE stamped the temporary with the base's type, so
        // `const B& b = D();` dispatched `b.f()` to `B::f` and the
        // cleanup ran `~B` on a `D` (the namespace-scope form surfaced
        // when the global reference started binding like a local one).
        if (underlying->kind == TypeKind::Struct && underlying->class_def
            && expr->type && expr->type->kind == TypeKind::Struct
            && expr->type->class_def
            && expr->type->class_def != underlying->class_def
            && callable_select::class_is_base_of(underlying->class_def,
                                expr->type->class_def)) {
            underlying = expr->type;
        }
        auto mat = make_materialize(std::move(expr), underlying, src);
        auto addr = make_node(IrKind::UnaryOp, src);
        addr->un_op = UnOp::AddrOf;
        addr->type = ref_type;
        addr->children.push_back(std::move(mat));
        return addr;
    }

    // If `expr` is a class-typed prvalue (not already an lvalue and
    // not already a Materialize / Deref-via-pointer), wrap it in a
    // Materialize so it has an addressable identity. Non-class
    // prvalues fall through unchanged — int prvalues are fine to
    // store in a Value with primitive payload, and they aren't used
    // as the receiver of member access in C++.
    IrNodePtr materialize_if_class_prvalue(IrNodePtr expr, const Node& src) {
        if (!expr || !expr->type) return expr;
        if (expr->type->kind != TypeKind::Struct) return expr;
        if (is_lvalue_kind(expr->kind)) return expr;
        if (expr->kind == IrKind::UnaryOp
            && expr->un_op == UnOp::Deref) return expr;
        if (yields_operand_lvalue(*expr)) return expr;   // #2500: `(a = b).m`
        if (is_glvalue_ternary(*expr)) return expr;
        // #2093: a sequencing block has its tail's value category.
        // Materialize a prvalue tail in place; an lvalue tail keeps
        // naming the original object, with prefix effects run once.
        if (expr->kind == IrKind::ExprBlock && !expr->children.empty()
            && expr->children.back()) {
            expr->children.back() = materialize_if_class_prvalue(
                std::move(expr->children.back()), src);
            return expr;
        }
        TypePtr underlying = expr->type;
        return make_materialize(std::move(expr), underlying, src);
    }

    // The scalar destinations a conversion operator can produce.
    static bool is_scalar_kind(const TypePtr& t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                     || t->kind == TypeKind::Float
                     || t->kind == TypeKind::Pointer);
    }

    // The scalar kinds that are ARITHMETIC — `is_scalar_kind` minus
    // Pointer. #656 keys the explicit-conversion filter on this: an
    // arithmetic opposite operand pins the built-in candidate set down
    // to the usual-arithmetic-conversions family.
    static bool is_arithmetic_kind(const TypePtr& t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                     || t->kind == TypeKind::Float);
    }

    // Is `m` a conversion function (`operator T`)? Conversion-op decls
    // are synthesised with a name of the form `operator <target>`, so
    // the space after `operator` is the marker — but `operator new` /
    // `operator delete` share that spelling and are allocation
    // functions, not conversions.
    static bool is_conversion_op(const Function* m) {
        if (!m || !m->return_type) return false;
        if (m->name.size() < 9) return false;
        if (m->name.substr(0, 9) != "operator ") return false;
        if (m->name == "operator()" || m->name == "operator=") return false;
        if (m->name.rfind("operator new", 0) == 0) return false;
        if (m->name.rfind("operator delete", 0) == 0) return false;
        return true;
    }

    // Do two scalar types name the same conversion destination? An
    // IDENTITY question (#2300 T3): two integer types by their kind
    // (`operator long` and `operator long long` are two destinations on
    // every target), two floating types by theirs.
    static bool same_scalar_type(const TypePtr& a, const TypePtr& b) {
        if (!a || !b || a->kind != b->kind) return false;
        if (a->kind == TypeKind::Int && !same_int_kind_identity(a, b)) {
            return false;
        }
        if (a->kind == TypeKind::Float && a->float_.kind != b->float_.kind) {
            return false;
        }
        if (a->kind == TypeKind::Pointer) {
            if (!a->pointee || !b->pointee) return false;
            if (a->pointee->kind != b->pointee->kind) return false;
            if (a->pointee->kind == TypeKind::Int
                && !same_int_kind_identity(a->pointee, b->pointee)) {
                return false;
            }
        }
        return true;
    }

    // #1223 r3 / #1488 r2 — is conversion function `m` VIABLE on a
    // source object of this constness? Its implicit object parameter
    // is `cv S&` with the member's own cv ([over.match.funcs]/4), and
    // a `const S` glvalue cannot bind `S&` ([over.match.funcs]/5 has
    // no exception for a conversion function), so a NON-const
    // `operator T()` is no candidate for a const source at all
    // ([over.match.conv]/1, [over.match.copy]/1, [over.match.ref]/1).
    // `src_const` is `ast_receiver_is_const` of the operand, read ONCE
    // by `apply_user_conversion` — the one producer of every candidate
    // set below — and it is conservative (unknown → non-const), so a
    // miss keeps the pre-r3 accepting behaviour, never rejects.
    static bool viable_on_object(const Function* m, bool src_const) {
        return !src_const || m->is_const_method;
    }
    // And its `&` or `&&` allows the category, 1 for an lvalue and 2 for an rvalue (0: not known).
    static bool object_can_call(const Function& m, bool src_const, int src_category) {
        using RQ = Function::RefQualifier;
        return viable_on_object(&m, src_const)
            && !(m.ref_qualifier == RQ::Lvalue && !m.is_const_method && src_category == 2)
            && !(m.ref_qualifier == RQ::Rvalue && src_category == 1);
    }

    // #1706 — the ONE tail of a functional cast `T(x)` to a builtin
    // scalar / pointer `T` (both lower_call.cpp legs: the direct
    // BuiltinType / DecltypeExpr / PointerType callee and the
    // alias-routed NameRef twin). `inner` is the to_rvalue'd operand.
    // Reads a Reference-typed operand's REFERENT first, then converts
    // to `target` for real — defined in lower_call.cpp.
    IrNodePtr finish_scalar_functional_cast(IrNodePtr inner,
                                            TypePtr target,
                                            const Node& n);
    IrNodePtr convert_in_functional_cast(IrNodePtr inner, TypePtr target, const Node& n);
    // #698 / #2160 — the destination a CLASS operand of a functional
    // cast `T(x)` to scalar `T` converts to through its conversion
    // function ([over.match.conv]/1: an exact one even if explicit, one
    // followed by a standard conversion only if not), or null when the
    // operand is not a class or no unique destination exists. Asked by
    // BOTH functional-cast legs (the BuiltinType callee and the
    // alias-routed NameRef twin); the caller then runs
    // `apply_user_conversion(…, dst, …, ConvInit::Direct, …)`.
    TypePtr functional_cast_conversion_dst(TypePtr operand_t,
                                           TypePtr target_type,
                                           const Node& n,
                                           const Node* fc_tid,
                                           const Node* operand_ast = nullptr);
    // Step (1) of it, shared with lower_expr.cpp's `(T)x` /
    // `static_cast<T>(x)` arm: a Reference-typed to_rvalue'd operand
    // with a bool / int / floating / pointer referent becomes that
    // referent's VALUE (typed as the referent); anything else is
    // returned unchanged.
    IrNodePtr read_scalar_referent(IrNodePtr inner, const Node& n);

    // H5 r1 — `find_scalar_conversion_op` (the own-tier, width-only,
    // declaration-order matcher) and `scalar_conversion_owner` (#2160's
    // one-base walk) are gone: every scalar destination asks
    // `pick_class_scalar_conversion` (#1052, one predicate per
    // question).

    // #3017 — the scalar a conversion function yields as a built-in
    // operator's operand: its return type, or the REFERENT of a
    // reference return (`operator const int&()`): the operand is then
    // an lvalue of that scalar, which the built-in candidate reads
    // ([over.match.oper]/7, [conv.lval]). Null when neither is a scalar.
    // The type side (deduce_operators.cpp's `builtin_operand_class_conversion`
    // target) peels the reference the same way.
    static TypePtr builtin_operand_target(TypePtr rt) {
        if (rt && rt->kind == TypeKind::Reference && rt->pointee)
            rt = rt->pointee;
        return is_scalar_kind(rt) ? rt : nullptr;
    }

    // #619 — [over.match.oper]/2: when a BUILT-IN operator gets a
    // class operand, the built-in candidates are reached through the
    // class's conversion functions. Pick the scalar type the operand
    // should convert to, given `other` (the opposite operand's type,
    // possibly null or itself class-typed).
    //
    // Two rules, deliberately narrow:
    //   1. if the class converts to exactly the other operand's scalar
    //      type, that is the destination (`f + 0` → `operator int`);
    //   2. otherwise the class's UNIQUE scalar conversion operator.
    // Anything ambiguous (two distinct scalar conversion targets and no
    // exact match) returns null and the caller leaves the operand
    // alone — a wrong pick would be a silent wrong value, which is the
    // very class of bug this closes.
    //
    // #656 — `allow_explicit == false` drops explicit conversion
    // functions from the candidate set ([over.match.conv]/1), so a
    // class whose only conversion is `explicit operator bool` finds no
    // destination. When suppressing one is the ONLY reason none was
    // found, `*blocked` names it, so the caller can reject the program
    // instead of silently feeding a struct to a scalar `BinaryOp`. The
    // policy for WHEN to suppress lives with the caller —
    // `convert_class_operands_for_builtin` documents it.
    static TypePtr pick_builtin_operand_conversion(
            Class* cls, TypePtr other, bool allow_explicit = true,
            Function** blocked = nullptr, bool src_const = false,
            bool src_volatile = false, Function** cv_blocked = nullptr) {
        if (!cls) return nullptr;
        // #1685 — the rule is `builtin_operand_conversion::pick`, the
        // ONE implementation the type side (`infer_type`'s built-in
        // `<=>`) shares; this supplies the IR representation only.
        // H5 r1 — the candidates are the conversion functions of the
        // class AND its bases that lookup finds ([over.match.oper]/7 →
        // [over.match.conv]/1): `d == 41` with `B::operator int` on a
        // `D : B` read the raw object (#1966, the ledger's "base
        // class's conversion function never used for a built-in ==").
        const std::vector<Function*> visible =
            callable_select::conversion_functions_in_hierarchy(cls);
        auto target_of = [&](Function* m) -> TypePtr {
            if (!m) return nullptr;
            if (!is_conversion_op(m)) return nullptr;
            if (!viable_on_object(m, src_const)) return nullptr;
            // #2934 — a volatile source binds no implicit object
            // parameter of a function that is not volatile-qualified
            // ([over.match.funcs]/4-5); the first one skipped for it
            // is what the caller reports.
            if (src_volatile
                && !(m->ast_back && m->ast_back->is_volatile_method)) {
                if (cv_blocked && !*cv_blocked
                    && builtin_operand_target(m->return_type)) {
                    *cv_blocked = m;
                }
                return nullptr;
            }
            return builtin_operand_target(m->return_type);
        };
        const auto pick = [&](const auto& target) {
            return builtin_operand_conversion::pick<TypePtr, Function*>(
                visible, is_scalar_kind(other) ? other : TypePtr{},
                allow_explicit, target,
                [](Function* m) { return m->is_explicit; },
                [](const TypePtr& a, const TypePtr& b) {
                    return same_scalar_type(a, b);
                });
        };
        auto p = pick(target_of);
        // For an object that is not const, a function that is not const is better than one that is.
        if (!p.target && !p.blocked && !src_const)
            p = pick([&](Function* m) { return m && m->is_const_method ? TypePtr{} : target_of(m); });
        if (blocked) *blocked = p.blocked ? *p.blocked : nullptr;
        return p.target;
    }

    // User-defined conversion: run `expr`'s class conversion
    // operator when `expr` is class-typed and `dst` is a different
    // type the class knows how to produce. Two arms — class →
    // primitive via `operator int` / `operator bool` / `operator
    // double` / `operator T*` (CB-54, pointer form for CB-196) and
    // class → other class type via `operator U` (CB-159). The
    // conversion operators are synthesised by `conversion-op-decl`
    // with a name of the form `operator <target>`, so matching is
    // by name prefix plus a return-type identity check.
    //
    // Returns `expr` untouched when the source isn't class-typed or
    // no operator matches, so call sites can apply it
    // unconditionally. Shared by `lower_var_decl` (copy-init) and
    // `lower_call_args` (by-value argument binding) — the same
    // conversion has to fire in both positions.
    //
    // #1069 — [over.match.conv]/1 the other way round from #1062: an
    // `explicit` conversion FUNCTION is a candidate only for
    // direct-initialisation and contextual conversions, so at a
    // COPY-init site (`ConvInit::Copy`, the default and what all but
    // the cast callers are) it must not be selected. Before this the
    // arm ignored `is_explicit` entirely and `int f(int); S s; f(s);`
    // with `explicit operator int` ran and returned s.v.
    //
    // The contextual-conversion contexts do NOT come through here —
    // `if (s)` / `while (s)` / `!s` / `s && t` / `s ? a : b` go through
    // `contextual_to_bool`, and `switch (s)` through
    // `contextual_to_integral`, neither of which calls this helper —
    // so `explicit operator bool` keeps working at every one of them.
    // Does a conversion function's return type YIELD class `dst_cls`
    // ([over.match.copy]/1.2 / [over.match.ref]/1.1): `dst_cls` itself
    // or a reference (`&` or `&&`, any cv — cv is not part of the IR
    // type) to it.
    static bool returns_class_or_ref_to(const TypePtr& rt,
                                        const Class* dst_cls) {
        if (!rt) return false;
        TypePtr t = rt;
        if (t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
        return t->kind == TypeKind::Struct && t->class_def == dst_cls;
    }

    // `operand` (#1223 r2): the SOURCE expression's AST when `src` is
    // not it (a VarDecl passes its declarator), read for the implicit
    // object's constness when several conversion functions yield a
    // class destination.
    // #1223 r2 — among conversion functions that all yield the
    // destination, [over.match.best] decides on the IMPLICIT OBJECT
    // parameter: a non-const source binds `S&` better than `const S&`
    // ([over.ics.rank]/3.2.6), so it prefers the non-const member.
    // Declaration order breaks what is left (the pre-#1223 pick).
    // #1223 r3 / #1488 r2 — `cands` holds only the VIABLE members
    // (`viable_on_object` filtered them at the producer), so for a
    // const source every one is `const` and no pick here can hand a
    // const object to a non-const member.
    // An rvalue (`src_category` 2) binds `&&` better than `const &` (/3.2.3).
    static Function* pick_by_implicit_object(
            const std::vector<Function*>& cands, bool src_const, int src_category) {
        Function* best = nullptr;
        for (Function* m : cands) {
            const int order = !best ? 1 : compare_object_bindings(object_binding(*m, src_const, src_category),
                                                                  object_binding(*best, src_const, src_category), src_category == 2);
            if (order > 0 || (order == 0 && volatile_member(*best) && !volatile_member(*m))) best = m;
        }
        return best;
    }
    static bool volatile_member(const Function& m) { return m.ast_back && m.ast_back->is_volatile_method; }
    static ObjectBinding object_binding(const Function& m, bool src_const, int src_category) {
        using Ref = Function::RefQualifier;
        return {m.is_const_method && !src_const,
                src_category == 0 || m.ref_qualifier == Ref::None ? ObjectBinding::Ref::None
                    : m.ref_qualifier == Ref::Rvalue ? ObjectBinding::Ref::Rvalue : ObjectBinding::Ref::Lvalue,
                false};
    }
    static bool same_implicit_object(const Function& a, const Function& b, bool src_const, int src_category) {
        return compare_object_bindings(object_binding(a, src_const, src_category),
                                       object_binding(b, src_const, src_category), src_category == 2) == 0
            && volatile_member(a) == volatile_member(b);
    }

    // #1223 r3 / #1488 r2 — the LOUD half of `viable_on_object`: a
    // conversion to `what` found no candidate, and the only reason is
    // that the source is const while `blocked` is not a const member.
    // That program is ill-formed ([over.match.funcs]/5); returning the
    // operand unchanged would leave a bitwise image of the source in a
    // `what` slot (or bind the reference to the source itself).
    // `qual` names the qualifier the source carries and `blocked`
    // lacks: "const", or "volatile" (#2934).
    void report_cv_blocked_conversion(const Node& src, const Class* cls,
                                      const Function* blocked,
                                      const char* qual = "const") {
        if (!blocked || deleted_call_reported_.count(NodeKey{&src})) return;
        deleted_call_reported_.insert(NodeKey{&src});
        std::string msg = "no viable conversion from a ";
        msg += qual;
        msg += " '";
        msg.append(cls->name.data(), cls->name.size());
        msg += "': conversion function '";
        msg.append(blocked->name.data(), blocked->name.size());
        msg += "' is not ";
        msg += qual;
        msg += "-qualified";
        report_lowering_error(diag_loc(src), std::move(msg));
    }

    // `dst_decl` (#2124 r3): the DECLARED destination type node when
    // the site has one — a VarDecl, the callee's ParamDecl, the
    // function's written return type, a cast's type-id. Only a
    // conversion-function TEMPLATE reads it (`declared_scalar_builtin`
    // above): the IR type `dst` cannot name `long long`, `signed char`,
    // `wchar_t` or `charN_t`, and T is deduced from the destination.
    // H5 r1 — the SOURCE's value category for the implicit object of a
    // conversion function (`ScalarConversionQuery::src_category`): 1 a
    // provable lvalue (the shared [basic.lval] shape), 2 a provable
    // rvalue (an xvalue — the IR type is an rvalue reference — or a
    // prvalue call / construction), 0 can't tell.
    static int conversion_source_category(const IrNode* expr,
                                          const Node& ast) {
        const Node* x = &ast;
        while (x && x->kind == NodeKind::ParenExpr && !x->children.empty()
               && x->children[0]) {
            x = x->children[0].get();
        }
        // An element of an array has the category of the array ([expr.sub]/2), which the lowered operand shows.
        if (x && x->kind == NodeKind::SubscriptExpr && ir_value_category(expr, 0) == 2) return 2;
        // H5 r2 — an lvalue only when PROVEN: the shared predicate asked
        // with `ObjectLValue` (its `Unknown` member-access arm answers
        // the historical `true`, which is no proof — `W{}.s` is an
        // xvalue, value_category.h `MemberProof`).
        if (x && value_category::is_lvalue_expr_shape(
                     *x, value_category::MemberProof::ObjectLValue)) {
            return 1;
        }
        // A cast that is not to an lvalue reference is an xvalue (`&&`)
        // or a prvalue ([expr.static.cast]/1, [expr.cast]/1) — the
        // shared predicate already answered the `T&` target above.
        if (x && (x->kind == NodeKind::NamedCast
                  || x->kind == NodeKind::CastExpr)
            && !x->children.empty() && x->children[0]) {
            return 2;
        }
        if (x && value_category::functional_cast_target(*x) && value_category::is_rvalue_expr_shape_proven(*x)) return 2;
        return ir_value_category(expr, 0);
    }
    // The category the LOWERED expression proves (0: it proves none):
    // a member of an rvalue is an xvalue ([expr.ref]/6.2), of an lvalue
    // an lvalue; a call / construction / materialised temporary is a
    // prvalue unless it returns a reference; a conditional is what both
    // arms are.
    static int ir_value_category(const IrNode* e, int depth) {
        while (e && e->kind == IrKind::LValueToRValue
               && !e->children.empty() && e->children[0]) {
            e = e->children[0].get();
        }
        if (!e || depth > 32) return 0;
        switch (e->kind) {
            case IrKind::Subscript: {
                const IrNode* const array = e->children.empty() ? nullptr : e->children[0].get();
                const Type* type = array ? array->type : nullptr;
                if (type && type->kind == TypeKind::Reference) type = type->pointee;
                return type && type->kind == TypeKind::Array && ir_value_category(array, depth + 1) == 2 ? 2 : 1;
            }
            case IrKind::VarRef: case IrKind::GlobalRef:
            // H5 r3 — an assignment (built-in, or a class's trivial one
            // stored as `Assign`) is an lvalue of its left operand
            // ([expr.ass]/1): `int v = (a = b);`.
            case IrKind::Assign:
                return 1;
            case IrKind::UnaryOp:
                if (e->un_op == UnOp::Deref) return 1;
                break;
            case IrKind::FieldAccess:
                // A member that is a reference is an lvalue, of whatever object ([expr.ref]/7.1).
                if (e->class_ref && e->field_index < e->class_ref->fields.size()) {
                    const Type* const member = e->class_ref->fields[e->field_index].type;
                    if (member && member->kind == TypeKind::Reference) return 1;
                }
                [[fallthrough]];
            // H5 r4 — [expr.mptr.oper]/6: `.*` to a data member has its
            // OBJECT operand's category (an xvalue for an rvalue object:
            // `H{}.*pm`); `p->*pm`'s object is `*p`, an lvalue.
            case IrKind::MemberPtrAccess:
                return e->children.empty()
                    ? 0 : ir_value_category(e->children[0].get(), depth + 1);
            case IrKind::Materialize:
                return 2;
            case IrKind::Call: case IrKind::VirtualCall:
            case IrKind::Construct:
                if (e->type && e->type->kind == TypeKind::Reference) {
                    return e->type->ref_is_rvalue ? 2 : 1;
                }
                return 2;
            case IrKind::Ternary: {
                if (e->children.size() < 3) return 0;
                const int t = ir_value_category(e->children[1].get(),
                                                depth + 1);
                const int f = ir_value_category(e->children[2].get(),
                                                depth + 1);
                if (t == f) return t;
                // H5 r3 — [expr.cond]/7: class arms of DIFFERENT known
                // categories (`c ? a : S{1}`) yield a materialised
                // temporary, a prvalue.
                if (t != 0 && f != 0 && e->type
                    && e->type->kind == TypeKind::Struct) {
                    return 2;
                }
                return 0;
            }
            case IrKind::ExprBlock:
                // H5 r3 — the built-in comma (`(0, S{0})`) lowers to an
                // ExprBlock whose last child is the value: its category
                // is the RIGHT operand's ([expr.comma]/1).
                return e->children.empty()
                    ? 0 : ir_value_category(e->children.back().get(),
                                            depth + 1);
            default:
                break;
        }
        if (e->type && e->type->kind == TypeKind::Reference) {
            return e->type->ref_is_rvalue ? 2 : 1;
        }
        return 0;
    }

    // H5 r2 — the declared type of an operand expression (`infer_type`,
    // kept alive with the module), for a conversion whose destination
    // is that operand's type (`x = s`, `x += s`); null when unknown.
    const Node* declared_operand_type(const Node& operand_ast) {
        NodePtr t = infer_type(operand_ast, st_, current_scope_, &reg_);
        if (!t) return nullptr;
        const Node* out = t.get();
        module_->synth_ast_nodes.push_back(std::move(t));
        while (out->kind == NodeKind::ReferenceType && !out->children.empty() && out->children[0])
            out = out->children[0].get();   // `r = s`: the object
        return out;
    }

    // #2534 — the declared destination of a contextual conversion to
    // bool ([conv.general]/4: `bool t(e);`) is the fundamental `bool`
    // itself, an identity the IR `Bool` type cannot tell from an
    // `enum E : bool` that lowers onto it. One synthetic node per
    // module, kept alive with it.
    const Node* bool_type_decl() {
        if (!bool_type_decl_) {
            Node loc;
            NodePtr t = semantics::int_kind_type_node(
                ::target::IntKind::Bool, loc);
            bool_type_decl_ = t.get();
            module_->synth_ast_nodes.push_back(std::move(t));
        }
        return bool_type_decl_;
    }
    const Node* bool_type_decl_ = nullptr;

    // `const X&`, for a question that reads the `const` of a parameter which nobody wrote, that of an implicit `operator=`.
    const Node* const_reference_decl() {
        if (!const_reference_decl_) {
            NodePtr ref = std::make_unique<Node>(), object = std::make_unique<Node>(), name = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = PunctuatorId::Amp;
            object->kind = NodeKind::QualifiedType;
            object->keyword_id = KeywordId::Const;
            name->kind = NodeKind::NameRef;
            object->children.push_back(std::move(name));
            ref->children.push_back(std::move(object));
            const_reference_decl_ = ref.get();
            module_->synth_ast_nodes.push_back(std::move(ref));
        }
        return const_reference_decl_;
    }
    const Node* const_reference_decl_ = nullptr;

    // H5 r1 — THE answer to "which conversion function converts this
    // `cls` object to scalar `dst`" at every lowering site (#1052): the
    // one pick (`callable_select::pick_scalar_conversion`) asked with
    // the full question — the source's constness AND value category
    // (ref-qualifiers), the declared destination's identity (`dst_decl`
    // peeled by `declared_scalar_builtin`: `long` vs `long long`, an
    // enum vs `int`), and the specialisation of a conversion-function
    // TEMPLATE of the class or a base deduced for `dst` ([temp.deduct.
    // conv]), instantiated only when no non-template function yields
    // `dst` exactly (the one shape where a template can still win).
    // #2934 — is the source expression `e` a VOLATILE glvalue (its
    // inferred type is `volatile`-qualified)? Unknown reads false, so a
    // miss keeps the accepting behaviour, never rejects.
    bool source_is_volatile(const Node& e) {
        NodePtr t = infer_type(e, st_, current_scope_, &reg_);
        return t && value_category::is_cv_qualified_type(
            t.get(), KeywordId::Volatile, {});
    }
    callable_select::ScalarConversionPick pick_class_scalar_conversion(
            Class* cls, const TypePtr& dst, bool allow_explicit,
            bool src_const, int src_category, const Node* dst_decl,
            const Node& src, const Node* operand = nullptr,
            bool ignore_volatile = false, const BoundReference& bound_to = {}) {
        callable_select::ScalarConversionQuery q(module_->target.info);
        q.cls = cls;
        q.dst = dst;
        q.allow_explicit = allow_explicit;
        q.src_const = src_const;
        // #2934 — the volatility is the SOURCE expression's: `operand`
        // when `src` is not it (a VarDecl's declarator, `int i = vc;`).
        q.src_volatile = !ignore_volatile
            && source_is_volatile(operand ? *operand : src);
        q.src_category = src_category;
        const Node* const declared = declared_type_node(dst_decl);
        q.to_null = callable_select::names_nullptr_t(declared ? declared : dst_decl);
        const Node* dst_bt = declared_scalar_builtin(dst_decl, dst);
        // wave-d10 — a POINTER destination: `operator const int*&()` and
        // `operator int*&()` lower to ONE IR type, so a function whose
        // declared pointee cv differs from the destination's was ranked
        // exact too and the tie went to the first declared — `int*& hp
        // = h;` bound the `const int*` one. From the declared spellings
        // (`pointer_qualification_verdict`), such a function is
        //   - a QUALIFICATION conversion when its pointee cv converts to
        //     the destination's ([conv.qual]: `int*` to `const int*`):
        //     an Exact Match category the identity still beats
        //     ([over.ics.rank]/3.2.1), and one an `explicit` function may
        //     take in direct-initialisation ([over.match.conv]/1.1);
        //   - NOT VIABLE when it does not (`volatile int*` to `const
        //     int*` drops `volatile`), and for an lvalue reference to a
        //     non-const pointer whenever the cv differs at all
        //     ([dcl.init.ref]/4-5: reference-compatible only with the
        //     same pointee cv, and no temporary).
        // An unreadable spelling on either side keeps the IR's answer.
        std::vector<unsigned> dst_cv;
        bool dst_identical_only = false;
        const bool dst_cv_known = dst && dst->kind == TypeKind::Pointer
            && declared_pointer_cv(dst_decl, dst_cv, &dst_identical_only);
        if (dst_cv_known) {
            for (Function* m :
                 callable_select::conversion_functions_in_hierarchy(cls)) {
                TypePtr yt = m->return_type;
                if (yt && yt->kind == TypeKind::Reference) yt = yt->pointee;
                if (!yt
                    || callable_select::second_standard_conversion_rank(
                           module_->target.info, yt, dst)
                           != callable_select::kScalarConvExact) {
                    continue;
                }
                std::vector<unsigned> m_cv;
                if (!declared_pointer_cv(m->ret_type_ast, m_cv)) continue;
                const int verdict = pointer_qualification_verdict(m_cv, dst_cv);
                if (verdict == 0 || verdict == -2) continue;
                if (verdict == 1 && !dst_identical_only) {
                    q.qualification.push_back(m);
                } else {
                    q.not_viable.push_back(m);
                }
            }
        }
        if (dst_bt) {
            for (Function* m :
                 callable_select::conversion_functions_in_hierarchy(cls)) {
                if (m->return_type->kind == TypeKind::Reference) continue;
                if (callable_select::second_standard_conversion_rank(
                        module_->target.info, m->return_type, dst)
                        == callable_select::kScalarConvExact
                    && !conversion_yields_exactly(m, dst, dst_bt)) {
                    q.not_exact.push_back(m);
                    // #2534 — an unscoped enumeration lowered onto
                    // `dst` promotes to it ([conv.prom]/3-4: a fixed
                    // underlying type, or an unfixed one whose range
                    // promotes to its storage kind — the IR stamps
                    // `has_enum_promotion` when it does not).
                    const Node* rbt =
                        declared_scalar_builtin(m->ret_type_ast,
                                                m->return_type);
                    const Node* en = rbt ? enum_named_by(*rbt) : nullptr;
                    if (en && en->keyword_id != KeywordId::Class
                        && !(m->return_type->kind == TypeKind::Int
                             && m->return_type->int_.has_enum_promotion)) {
                        q.not_exact_promotion.push_back(m);
                    }
                }
            }
        }
        callable_select::ScalarConversionPick p =
            callable_select::pick_scalar_conversion(q);
        // An object of the type `dst` itself, `int i = e;`: each function is a candidate, whatever
        // reference it returns ([over.match.conv]/1).
        // Nor does it matter for an operand, `d + 1`, where all return one type.
        if (p.unproven && (dst_decl ? dst_bt && declares_a_value(dst_decl) && yield_one_type(p.tied, dst_bt)
                                    : yield_one_type(p.tied)))
            p.unproven = false;
        if (p.fn && p.rank == callable_select::kScalarConvExact) return p;
        // A template specialisation yields `dst` exactly: ask for it,
        // nearest class first ([over.match.conv]/1 — a base's template
        // too), and re-pick with it in the set.
        std::vector<Class*> tier{cls};
        std::vector<Class*> visited{cls};
        Function* spec = nullptr;
        for (int guard = 0; !spec && !tier.empty() && guard < 16; ++guard) {
            std::vector<Class*> next;
            for (Class* c : tier) {
                if (!spec) {
                    spec = try_instantiate_conversion_template(c, dst, src, dst_bt,
                                                               dst_cv_known ? &dst_cv : nullptr,
                                                               dst_decl, bound_to, [&](const Function& f) {
                        return (allow_explicit || !f.is_explicit) && object_can_call(f, src_const, src_category);
                    });
                }
                for (Class* b : c->bases) {
                    if (!b || std::find(visited.begin(), visited.end(), b)
                                  != visited.end()) {
                        continue;
                    }
                    visited.push_back(b);
                    next.push_back(b);
                }
            }
            tier = std::move(next);
        }
        if (!spec) return p;
        q.template_specs.push_back(spec);
        return callable_select::pick_scalar_conversion(q);
    }

    // H5 r1 — the call of conversion function `fn` on the object whose
    // address is `this_addr`: a VIRTUAL one dispatches on the dynamic
    // class ([class.virtual]/2 — `int x = b;` through a `const B&` to a
    // `D` runs `D::operator int`), in the vtable slot of the static
    // class `cls`, the shape `lower_method_call` builds.
    IrNodePtr make_conversion_call(Function* fn, Class* cls,
                                   IrNodePtr this_addr, const Node& src) {
        report_inaccessible_conversion(*fn, cls, src);
        const IrKind k = fn->is_virtual ? IrKind::VirtualCall : IrKind::Call;
        auto call = make_node(k, src);
        call->callee = fn;
        call->type = fn->return_type;
        if (k == IrKind::VirtualCall) {
            int slot = -1;
            for (std::size_t i = 0; cls && i < cls->vtable.size(); ++i) {
                if (matches_override(cls->vtable[i], fn)) {
                    slot = static_cast<int>(i);
                    break;
                }
            }
            if (slot < 0) slot = fn->vtable_slot;
            if (slot >= 0) {
                call->field_index = static_cast<std::uint32_t>(slot);
            }
        }
        call->children.push_back(std::move(this_addr));
        return call;
    }

    // [dcl.init.general]/16.6.3 — the object of class `dst` initialised
    // from the result of `src_cls`'s conversion function `fn`, which
    // yields a class DERIVED from `dst` (or a reference to one): the call
    // on `expr`, then a direct-initialisation of `dst` from that result
    // through `select_init_ctor`, which ranks `dst`'s copy / move
    // constructors against its constructor templates (`template<class
    // R> explicit T(const R&)` deduces R = the derived class and wins).
    // The argument's AST, read only for deduction and category, is the
    // synthesised `static_cast<RET>(operand)`, RET the function's
    // declared return type. A trivial copy / move is the slice of the
    // derived result (`own_class_prvalue`'s derived arm); anything else
    // unbuildable is a loud Placeholder, never the source object.
    IrNodePtr init_class_from_derived_conversion(IrNodePtr expr,
                                                 Class* src_cls,
                                                 Function* fn, TypePtr dst,
                                                 const Node& src,
                                                 const Node& operand);
    // What a reference to `to` binds when an object of `from` converts to it
    // ([dcl.init.ref]/5.3.2): the result of a conversion function yielding
    // `to`, or, when none does, one yielding a class derived from it, whose
    // `to` subobject the reference names — the whole object stays.
    TypePtr class_reference_conversion_target(Class* from, Class* to,
                                              bool allow_explicit) {
        TypePtr derived = nullptr;
        for (Function* m : callable_select::conversion_functions_in_hierarchy(from)) {
            if (!m || !is_conversion_op(m) || !m->return_type
                || (!allow_explicit && m->is_explicit)) {
                continue;
            }
            if (returns_class_or_ref_to(m->return_type, to)) return module_->types.struct_of(to);
            TypePtr rt = m->return_type;
            if (rt->kind == TypeKind::Reference && rt->pointee) rt = rt->pointee;
            std::vector<std::size_t> path;
            bool ambiguous = false;
            if (!derived && rt->kind == TypeKind::Struct && rt->class_def
                && path_to_subobject(rt->class_def, to, path, ambiguous) && !ambiguous) {
                derived = rt;
            }
        }
        return derived ? derived : module_->types.struct_of(to);
    }
    IrNodePtr apply_user_conversion(IrNodePtr expr, TypePtr dst,
                                    const Node& src,
                                    ConvInit init_ctx = ConvInit::Copy,
                                    const Node* operand = nullptr,
                                    const Node* dst_decl = nullptr,
                                    Function** selected_conversion = nullptr,
                                    InitCategory cat = InitCategory::AsWritten,
                                    const BoundReference& bound_to = {}) {
        if (!expr || !expr->type || !dst) return expr;
        // A `const F&` parameter reaches here typed `Reference(Struct)`;
        // the referent's class owns the conversion operator and `AddrOf`
        // over a reference-typed lvalue already yields a pointer to the
        // referent (same shape `lower_unary_op` builds for a member
        // operator on a reference receiver).
        TypePtr self = expr->type;
        if (self->kind == TypeKind::Reference && self->pointee) {
            self = self->pointee;
        }
        if (self->kind != TypeKind::Struct || !self->class_def) return expr;
        Class* cls = self->class_def;
        TypePtr closure_target = dst->kind == TypeKind::Reference ? dst->pointee : dst;
        if (closure_target && closure_target->kind == TypeKind::Bool) {
            if (IrNodePtr converted = closure_to_fn_ptr_arg(expr, closure_target, src)) {
                return converted;
            }
        }
        // #2300 T7d-2a review r3 — a captureless closure's conversion to
        // its FUNCTION POINTER ([expr.prim.lambda.closure]/8) is a
        // conversion function too, at every consumer of this one entry:
        // an assignment `fp = [](int){…}`, an aggregate member, a member
        // assignment, a mem-initializer. They stored the closure object
        // itself into the pointer slot ("indirect call through null
        // fn-ptr"); copy-initialisation and call arguments already
        // converted through `closure_to_fn_ptr_arg`. A reference
        // destination is refused there (it binds after the referent).
        if (closure_target && closure_target->kind == TypeKind::Pointer
            && dst->kind != TypeKind::Reference) {
            if (IrNodePtr converted = closure_to_fn_ptr_arg(expr, closure_target, src)) {
                return converted;
            }
        }
        // #2183 — every conversion consumer shares the same negative proof.
        // Keep reporting here, where eager instance-body errors are deferred.
        if (cls->ast_back
            && (cls->ast_back->lambda_pointer_conversion
                    == LambdaPointerConversion::Unavailable
                || cls->ast_back->lambda_pointer_conversion
                    == LambdaPointerConversion::ExplicitObjectNoCapture)) {
            if (IrNodePtr rejected = closure_to_fn_ptr_arg(expr, dst, src)) {
                return rejected;
            }
        }

        const bool allow_explicit = init_ctx == ConvInit::Direct;
        // #1223 r3 / #1488 r2 — the implicit object's constness, read
        // ONCE here for every candidate set below (`viable_on_object`).
        const bool src_const =
            ast_receiver_is_const(operand ? *operand : src);
        // H5 r2 — the source's value category, read ONCE for every
        // candidate set below: a ref-qualified conversion function is
        // viable only on its category ([over.match.funcs]/4-5), at a
        // CLASS / reference destination too (`Agg c(s);` with `operator
        // Agg() &&` on an lvalue `s` is P0960 aggregate init, not that
        // function — the r1 parser fold made it reachable here).
        const int src_category = init_category_is_xvalue(cat)
            ? 2 : conversion_source_category(expr.get(), operand ? *operand : src);
        auto ref_viable = [&](const Function* m) {
            return object_can_call(*m, /*src_const=*/false, src_category);
        };
        const UsableConversion usable = [&](const Function& m) {
            return (allow_explicit || !m.is_explicit) && object_can_call(m, src_const, src_category);
        };
        // The first conversion function skipped ONLY for constness —
        // what `report_cv_blocked_conversion` names.
        Class* cv_cls = cls;
        auto cv_blocked_where = [&](auto&& yields) -> Function* {
            if (!src_const) return nullptr;
            for (Function* m : cv_cls->methods) {
                if (!m || m->owning_class != cv_cls) continue;
                if (!is_conversion_op(m) || m->is_const_method) continue;
                if (!allow_explicit && m->is_explicit) continue;
                if (yields(m)) return m;
            }
            return nullptr;
        };
        Function* op_fn = nullptr;
        if (is_scalar_kind(dst)) {
            // H5 r1 — ONE pick (#1052): `pick_class_scalar_conversion`
            // answers which conversion function of the class or a base
            // ([over.match.conv]/1) converts the source — its constness
            // and value category against each candidate's implicit
            // object (cv and ref-qualifier, [over.match.funcs]/4-5,
            // [over.ics.rank]/3.2.3 + 3.2.6), then the second standard
            // conversion ([over.match.best]/2.2, the declared
            // destination's identity included), then non-template over
            // template (/2.4). It replaces the stacked steps that were
            // here (#2124 r3's exact-yield search by width, #2160's
            // owner-of-one-base walk, #1069's "via" destinations and
            // first-arithmetic fallback), each a partial answer to the
            // same question. The emitted call keeps the DERIVED object
            // as `this` (#1150 r2) and dispatches a virtual function.
            // Anti-cascade: a class-typed built-in `BinaryOp` /
            // `UnaryOp` may say its own lowering already failed and
            // `convert_class_operands_for_builtin` reported it (`int a =
            // o + 1;` with `explicit operator int` is ONE ill-formed
            // line, and clang reports it once): such an operand is
            // still converted when the pick finds a function (`*p`, a
            // comma), but never refused a second time.
            const bool from_failed_builtin_op =
                expr->kind == IrKind::BinaryOp
                || expr->kind == IrKind::UnaryOp;
            // H5 r2 — but a class-typed built-in `-d` / `~d` / `a + b`
            // is NOT an object to run a conversion function on (its
            // value is a failed arithmetic on the raw struct: the call
            // trapped "FieldAccess parent is not a struct value"); only
            // `*p` and the reference-typed `AddrOf` a `static_cast<S&&>`
            // lowers to (#847) name one.
            if (from_failed_builtin_op
                && !(expr->kind == IrKind::UnaryOp
                     && (expr->un_op == UnOp::Deref
                         || (expr->un_op == UnOp::AddrOf
                             && expr->type->kind
                                    == TypeKind::Reference)))) {
                return expr;
            }
            const callable_select::ScalarConversionPick p =
                pick_class_scalar_conversion(cls, dst, allow_explicit,
                                             src_const, src_category,
                                             dst_decl, src, operand, /*ignore_volatile=*/false, bound_to);
            if (p.fn) {
                op_fn = p.fn;
            } else if (p.unproven) {
                // A tie the IR type may have made (one IR return type):
                // the pre-H5 answer, accepting side.
                op_fn = p.first;
            } else if (from_failed_builtin_op) {
                return expr;
            } else if (p.ambiguous) {
                std::string msg = "ambiguous conversion from '";
                msg.append(cls->name.data(), cls->name.size());
                msg += p.category_undecided
                    ? "' to a scalar type: a '&'- and a '&&'-qualified "
                      "conversion function apply and cpplet cannot prove "
                      "the source's value category"
                    : "' to a scalar type: more than one conversion "
                      "function is equally good ([over.match.best])";
                if (!deleted_call_reported_.count(NodeKey{&src})
                    && !(operand && deleted_call_reported_.count(NodeKey{operand}))) {
                    deleted_call_reported_.insert(NodeKey{&src});
                    report_lowering_error(diag_loc(src), msg);
                }
                // The refused operand does not travel on as the class
                // object: an enclosing conversion site (`int d =
                // static_cast<int>(am);`) would refuse it a second time.
                return placeholder(src, std::move(msg));
            } else {
                // No candidate. Two provable reasons are reported (no
                // constructor can rescue a scalar destination): the
                // source is const and only non-const functions apply
                // ([over.match.funcs]/5), or — copy-initialisation —
                // only an `explicit` one does ([over.match.conv]/1).
                if (src_const) {
                    const callable_select::ScalarConversionPick pc =
                        pick_class_scalar_conversion(cls, dst,
                                                     allow_explicit,
                                                     /*src_const=*/false,
                                                     src_category,
                                                     dst_decl, src, operand);
                    if (Function* cvb = pc.fn ? pc.fn : pc.first) {
                        report_cv_blocked_conversion(src, cls, cvb);
                        return expr;
                    }
                }
                // #2934 — likewise a VOLATILE source whose only fitting
                // conversion functions are not volatile-qualified: the
                // implicit object parameter `const C&` cannot bind a
                // `volatile C` lvalue ([over.match.funcs]/4-5,
                // [dcl.init.ref]/5).
                {
                    const callable_select::ScalarConversionPick pv =
                        pick_class_scalar_conversion(cls, dst,
                                                     allow_explicit,
                                                     src_const,
                                                     src_category,
                                                     dst_decl, src, operand,
                                                     /*ignore_volatile=*/true);
                    Function* vb = pv.fn ? pv.fn : pv.first;
                    if (vb && !(vb->ast_back && vb->ast_back->is_volatile_method)
                        && source_is_volatile(operand ? *operand : src)) {
                        report_cv_blocked_conversion(src, cls, vb,
                                                     "volatile");
                        return expr;
                    }
                }
                // A PROVEN category the only candidates' ref-qualifier
                // refuses ([over.match.funcs]/5: `operator int() &` on
                // an rvalue, `operator int() &&` on an lvalue).
                if (src_category != 0) {
                    const callable_select::ScalarConversionPick pr =
                        pick_class_scalar_conversion(cls, dst,
                                                     allow_explicit,
                                                     src_const,
                                                     3 - src_category,
                                                     dst_decl, src, operand);
                    Function* rb = pr.fn ? pr.fn : pr.first;
                    if (rb && rb->ref_qualifier != Function::RefQualifier::None
                        && !deleted_call_reported_.count(NodeKey{&src})) {
                        deleted_call_reported_.insert(NodeKey{&src});
                        std::string msg = "no viable conversion from ";
                        msg += src_category == 2 ? "an rvalue" : "an lvalue";
                        msg += " of type '";
                        msg.append(cls->name.data(), cls->name.size());
                        msg += "': conversion function '";
                        msg.append(rb->name.data(), rb->name.size());
                        msg += src_category == 2 ? "' is '&'-qualified"
                                                 : "' is '&&'-qualified";
                        report_lowering_error(diag_loc(src), std::move(msg));
                        return expr;
                    }
                }
                if (!allow_explicit) {
                    Function* blocked = nullptr;
                    // (Without the declaration, too: of `int& r = s;` no template that gives a value is a candidate.)
                    for (const Node* const decl : {dst_decl, static_cast<const Node*>(nullptr)}) {
                        if (blocked) break;
                        const callable_select::ScalarConversionPick pe =
                            pick_class_scalar_conversion(cls, dst,
                                                         /*allow_explicit=*/true,
                                                         src_const, src_category,
                                                         decl, src, operand);
                        blocked = pe.fn ? pe.fn : pe.first;
                    }
                    if (blocked && blocked->is_explicit
                        && !deleted_call_reported_.count(NodeKey{&src})) {
                        deleted_call_reported_.insert(NodeKey{&src});
                        std::string msg =
                            "no viable conversion in copy-initialisation: "
                            "the only conversion function of '";
                        msg.append(cls->name.data(), cls->name.size());
                        msg += "' that matches is explicit: '";
                        msg.append(blocked->name.data(),
                                   blocked->name.size());
                        msg += "'";
                        report_lowering_error(diag_loc(src), std::move(msg));
                    }
                }
                return expr;
            }
        } else if (dst->kind == TypeKind::Struct && dst->class_def
                   && dst->class_def != cls) {
            // Same class is a plain copy; base/derived slicing and
            // up-casts are handled elsewhere.
            Class* dst_cls = dst->class_def;
            // #1555 — [class.conv.fct]/1: a conversion function is never
            // used to convert an object to a BASE class of its own (nor to
            // its own class, excluded above). `B b = d;` / `b = d;` over
            // `struct D : B { operator B() const; }` copy the `B`
            // subobject through B's copy constructor / assignment (the
            // caller's derived-to-base route), never `D::operator B`. An
            // ambiguous base is no candidate either: that copy is
            // ill-formed, and it is the caller's to refuse.
            {
                std::vector<std::size_t> base_path;
                bool base_ambiguous = false;
                if (path_to_subobject(cls, dst_cls, base_path, base_ambiguous)
                    || base_ambiguous) {
                    report_invalid_base_conversion(operand ? *operand : src, *cls, *dst_cls, /*object=*/true);
                    return expr;
                }
            }
            if (!allow_explicit) {
                const Node& e = operand ? *operand : src;
                const auto route = constructor_against_conversion(dst_cls, self, e, ConvInit::Copy);
                if (route == CopyRoute::Constructor) return expr;
                if (route == CopyRoute::Tie) report_tied_conversion(dst_cls, self, e);
            }
            // Identity is the RETURN TYPE, not the spelling. #494: the
            // operator is written with whatever name is in scope at the
            // declaration — `operator sys_days()` for a class whose own
            // name is `time_point<system_clock, duration<long long,
            // ratio<86400, 1>>>` — so matching `"operator " +
            // dst_cls->name` silently missed every alias-spelled
            // conversion (all of chrono's calendar → sys_days ones).
            std::vector<Function*> yielding;
            // #2730 — the candidates are the conversion functions of
            // the source class AND of its bases that name lookup finds
            // ([class.conv.fct]/5, [over.match.copy]/1.2 — "those of S
            // and its base classes"), the same hierarchy walk the
            // scalar arm's one pick reads. Own-class only, `M b(d);`
            // with `SB::operator M()` inherited by `D` found nothing:
            // the declaration took the P0960 route and stored `d`
            // positionally (silent), and `M m = d;` stored the `D`
            // object itself into the `M` slot (trap). The emitted call
            // keeps the DERIVED object as `this`; the base-subobject
            // adjustment is the call's, as for an inherited
            // `operator int()`.
            for (Function* m :
                 callable_select::conversion_functions_in_hierarchy(cls)) {
                if (!m) continue;
                if (!is_conversion_op(m)) continue;
                // #1069 — [over.match.conv]/1 again. Blocking is
                // SILENT here, unlike the scalar arm: `dst` is a class,
                // so every caller of this helper runs the mirror
                // converting-CTOR direction (`maybe_convert_arg_via_
                // ctor`, #516/#649) right afterwards, and `U(S)` is the
                // candidate copy-init actually selects once the
                // explicit `S::operator U` is excluded. That path owns
                // the diagnosis (#1062's `blocked_explicit`), so
                // reporting here would reject valid programs.
                if (!allow_explicit && m->is_explicit) continue;
                // #1223 r2 — a conversion function returning a
                // REFERENCE to the destination class (`operator const
                // W&() const`, `operator W&()`, `operator W&&()`) is a
                // candidate too ([over.match.copy]/1.2: "those that
                // yield type T or a reference to T"). The call is then
                // a GLVALUE of `dst` — typed `Reference(Struct dst)` —
                // and every consumer copies / moves FROM it the way it
                // does from any other reference-typed class
                // expression (`pass_arg`, `own_into`), or binds a
                // reference straight to it ([dcl.init.ref]/5.1.2).
                // Skipping it left the SOURCE's bitwise image in a
                // `dst` slot, silently.
                if (!returns_class_or_ref_to(m->return_type, dst_cls))
                    continue;
                // #1488 r2 — a non-const member is no candidate for a
                // const source. Blocking is SILENT here for the same
                // reason as the explicit filter above: every caller
                // runs the constructor / aggregate direction next
                // (`const Str s; Agg c(s);` is P0960 aggregate init
                // once `Str::operator Agg()` is out), and that path
                // owns the diagnosis.
                if (!viable_on_object(m, src_const)) continue;
                if (!ref_viable(m)) continue;
                yielding.push_back(m);
            }
            // A conversion function TEMPLATE yielding `dst` is a
            // candidate too ([over.match.copy]/1.2, [temp.deduct.conv]:
            // `template<class X> operator X()` deduces X = `dst`), asked
            // only when no non-template function yields it.
            if (yielding.empty()
                && callable_select::class_declares_conversion_template(
                       cls, 0, /*class_yielding_only=*/true, allow_explicit)) {
                Function* spec =
                    instantiate_class_conversion_template(cls, dst, src, /*dst_bt=*/nullptr, /*dst_decl=*/nullptr,
                                                          /*bound_to=*/{}, usable);
                if (spec && is_conversion_op(spec)
                    && (allow_explicit || !spec->is_explicit)
                    && returns_class_or_ref_to(spec->return_type, dst_cls)
                    && viable_on_object(spec, src_const) && ref_viable(spec)) {
                    yielding.push_back(spec);
                }
            }
            // A conversion function yielding a class DERIVED from
            // `dst` (or a reference to one) is a candidate too
            // ([over.match.copy]/1.2: "yield type T or a derived class
            // thereof"), ranked below one yielding `dst` itself (its
            // second standard conversion is the derived-to-base
            // Conversion, [over.best.ics]/6), so asked only when none
            // does. Its result then DIRECT-initialises the object
            // ([dcl.init.general]/16.6.3), a second overload resolution
            // over `dst`'s constructors — `init_class_from_derived_
            // conversion`.
            if (yielding.empty() && current_fn_) {
                std::vector<Function*> derived;
                for (Function* m :
                     callable_select::conversion_functions_in_hierarchy(cls)) {
                    if (!m || !is_conversion_op(m) || !m->ret_type_ast) continue;
                    if (!allow_explicit && m->is_explicit) continue;
                    TypePtr rt = m->return_type;
                    if (rt && rt->kind == TypeKind::Reference) rt = rt->pointee;
                    if (!rt || rt->kind != TypeKind::Struct || !rt->class_def
                        || rt->class_def == dst_cls) {
                        continue;
                    }
                    std::vector<std::size_t> bp;
                    bool amb = false;
                    if (!path_to_subobject(rt->class_def, dst_cls, bp, amb)
                        || amb) {
                        continue;
                    }
                    if (!viable_on_object(m, src_const) || !ref_viable(m)) {
                        continue;
                    }
                    derived.push_back(m);
                }
                if (Function* dfn = pick_by_implicit_object(derived, src_const, src_category)) {
                    if (selected_conversion) *selected_conversion = dfn;
                    return init_class_from_derived_conversion(
                        std::move(expr), cls, dfn, dst, src, operand ? *operand : src);
                }
            }
            op_fn = pick_by_implicit_object(yielding, src_const, src_category);
            for (Function* m : yielding)
                if (m != op_fn && report_tied_class_conversion(*cls, *dst_cls, *op_fn, *m, src_const, src_category, src))
                    return placeholder(src, "ambiguous conversion to a class");
        } else if (dst->kind == TypeKind::Reference && dst->pointee
                   && dst->pointee->kind == TypeKind::Struct
                   && dst->pointee->class_def
                   && dst->pointee->class_def != cls) {
            // #1223 r2 — [dcl.init.ref]/5.1.2 / 5.3.2: a reference to a
            // class the source is not reference-compatible with binds
            // DIRECTLY to the glvalue a conversion function returns
            // ([over.match.ref]/1.1: `operator W&` for an lvalue
            // reference; `operator W&&` for an rvalue reference or a
            // const lvalue one). Before this the reference bound to
            // the SOURCE object itself (`W& r = s;` aliased `s` as a
            // `W`). A derived-to-base binding is not a conversion
            // (the source IS reference-compatible) and stays with the
            // caller. A by-value `operator W()` would need a
            // materialised, lifetime-extended temporary — not this
            // arm; it keeps the pre-#1223 behaviour.
            Class* dst_cls = dst->pointee->class_def;
            std::vector<std::size_t> base_path;
            bool base_ambiguous = false;
            if (path_to_subobject(cls, dst_cls, base_path, base_ambiguous) || base_ambiguous) {
                report_invalid_base_conversion(operand ? *operand : src, *cls, *dst_cls);
                return expr;
            }
            std::vector<Function*> same_kind, other_kind;
            // One yielding an object competes with one yielding an rvalue ([over.match.ref]/1).
            std::vector<Function*> by_value;
            // One yielding a reference to a class derived from the target
            // is a candidate too, below those yielding the target itself.
            std::vector<Function*> derived_same, derived_other;
            const auto refers_to_derived = [&](const TypePtr& rt) {
                if (!rt->pointee || rt->pointee->kind != TypeKind::Struct
                    || !rt->pointee->class_def || rt->pointee->class_def == dst_cls) {
                    return false;
                }
                std::vector<std::size_t> path;
                bool ambiguous = false;
                return path_to_subobject(rt->pointee->class_def, dst_cls, path, ambiguous)
                    && !ambiguous;
            };
            // #2730 — the candidates are those of the source class
            // AND of its bases ([over.match.ref]/1.1: "the conversion
            // functions of S and its base classes"), the class arm's
            // and the scalar arm's same hierarchy walk. Own-class only,
            // `A& r = c;` with `Base::operator A&()` inherited by `C`
            // found nothing and the caller bound the reference to `c`
            // ITSELF, read as an `A` (right only when `a` sat at offset
            // 0); once the class arm saw the inherited function, a
            // `g(A&)` argument fell to the constructor route, which
            // copied the referent into a temporary that no reference
            // can bind ("bound to a value that is no address"). The
            // emitted call keeps the DERIVED object as `this`, as there.
            for (Function* m :
                 callable_select::conversion_functions_in_hierarchy(cls)) {
                if (!m) continue;
                if (!is_conversion_op(m)) continue;
                if (!allow_explicit && m->is_explicit) continue;
                const TypePtr& rt = m->return_type;
                if (rt && rt->kind == TypeKind::Struct && rt->class_def == dst_cls
                    && viable_on_object(m, src_const) && ref_viable(m)) by_value.push_back(m);
                if (!rt || rt->kind != TypeKind::Reference) continue;
                const bool derived = refers_to_derived(rt);
                if (!derived && !returns_class_or_ref_to(rt, dst_cls)) continue;
                if (!viable_on_object(m, src_const)) continue;
                if (!ref_viable(m)) continue;
                if (dst->ref_is_rvalue == rt->ref_is_rvalue) {
                    (derived ? derived_same : same_kind).push_back(m);
                } else if (!dst->ref_is_rvalue) {
                    (derived ? derived_other : other_kind).push_back(m);
                }
            }
            // The IR type has no cv. No `W&` binds what an `operator const W&` returns, no
            // `const W&` what an `operator const volatile W&` does: the one that returns a
            // `W&` first, a volatile one last. The declared destination decides where it is
            // known (`conversion_to_reference`).
            std::stable_sort(same_kind.begin(), same_kind.end(), [](const Function* a, const Function* b) {
                return callable_select::declared_cv_levels(a->ret_type_ast).front()
                    < callable_select::declared_cv_levels(b->ret_type_ast).front();
            });
            op_fn = pick_by_implicit_object(same_kind, src_const, src_category);
            if (!op_fn) op_fn = pick_by_implicit_object(other_kind, src_const, src_category);
            // The caller makes the object that such a function yields.
            const bool of_rvalues = op_fn && op_fn->return_type->ref_is_rvalue;
            if (!by_value.empty() && (!op_fn || of_rvalues)) {
                Function* const object = pick_by_implicit_object(by_value, src_const, src_category);
                if (!op_fn || compare_object_bindings(object_binding(*object, src_const, src_category),
                                                      object_binding(*op_fn, src_const, src_category),
                                                      src_category == 2) > 0) return expr;
            }
            if (!op_fn && same_kind.empty() && other_kind.empty()) {
                op_fn = pick_by_implicit_object(derived_same, src_const, src_category);
                if (!op_fn) op_fn = pick_by_implicit_object(derived_other, src_const, src_category);
            }
            // `template <class T> operator T&()`, as in the class arm.
            if (!op_fn && same_kind.empty() && other_kind.empty()
                && callable_select::class_declares_conversion_template(cls, 0, /*class_yielding_only=*/true,
                                                                       allow_explicit)) {
                const BoundReference reference{dst, dst_decl ? dst_decl : bound_to.declared};
                Function* spec = instantiate_class_conversion_template(cls, dst->pointee, src, /*dst_bt=*/nullptr,
                                                                       dst_decl, reference, usable);
                // None binds the reference that is declared: the error names the best of them.
                if (!spec && dst_decl)
                    spec = instantiate_class_conversion_template(cls, dst->pointee, src, /*dst_bt=*/nullptr,
                                                                 /*dst_decl=*/nullptr, reference, usable);
                const TypePtr rt = spec ? spec->return_type : nullptr;
                if (rt && rt->kind != TypeKind::Reference) return expr;   // the caller makes that object
                if (rt && rt->kind == TypeKind::Reference && (allow_explicit || !spec->is_explicit)
                    && is_conversion_op(spec) && returns_class_or_ref_to(rt, dst_cls)
                    && (rt->ref_is_rvalue == dst->ref_is_rvalue || !dst->ref_is_rvalue)
                    && viable_on_object(spec, src_const) && ref_viable(spec)) op_fn = spec;
            }
            if (!op_fn) {
                // #1223 r3 — `const S s; W& r = s;` with only a
                // non-const `operator W&()`: nothing else can bind the
                // reference (the source is not reference-compatible
                // with `W`), so the refusal is the program's, and LOUD
                // — before r3 the reference silently bound to `s`.
                if (Function* cvb = cv_blocked_where([&](Function* m) {
                        const TypePtr& rt = m->return_type;
                        return rt && rt->kind == TypeKind::Reference
                            && returns_class_or_ref_to(rt, dst_cls)
                            && (dst->ref_is_rvalue == rt->ref_is_rvalue
                                || !dst->ref_is_rvalue); })) {
                    report_cv_blocked_conversion(src, cls, cvb);
                }
                return expr;
            }
        }
        if (!op_fn) return expr;
        if (selected_conversion) *selected_conversion = op_fn;
        expr = materialize_if_class_prvalue(std::move(expr), src);
        auto this_addr = make_node(IrKind::UnaryOp, src);
        this_addr->un_op = UnOp::AddrOf;
        this_addr->type = module_->types.pointer_to(
            module_->types.struct_of(cls));
        this_addr->children.push_back(std::move(expr));
        IrNodePtr call =
            make_conversion_call(op_fn, cls, std::move(this_addr), src);
        // #1223 r2 — a class VALUE destination reached through a
        // reference-returning conversion function: the conversion's
        // result is a GLVALUE of `dst`, and the destination object is
        // copy- or move-initialised FROM it ([over.match.copy]/1.2,
        // then [dcl.init]/16.6.2). Build that object here, through the
        // funnel, so every consumer receives the same class PRVALUE a
        // by-value `operator W()` hands it — and never a `to_rvalue`
        // image of the reference. The category is the conversion
        // function's, not the source expression's (`src` names the
        // SOURCE object, whose own category is irrelevant once the
        // conversion ran): a non-const `W&&` return is an xvalue and
        // moves, `W&` / `const W&` / `const W&&` are copied from.
        if (dst->kind == TypeKind::Struct
            && op_fn->return_type->kind == TypeKind::Reference) {
            const bool moves =
                op_fn->return_type->ref_is_rvalue
                && !value_category::is_const_qualified_type(
                       op_fn->ret_type_ast);
            return own_class_prvalue(std::move(call), dst, src,
                                     moves ? InitCategory::Rvalue
                                           : InitCategory::Lvalue);
        }
        // `operator nullptr_t()` for a pointer to member: a null one has a representation of its own ([conv.mem]/1).
        const TypePtr given = op_fn->return_type->kind == TypeKind::Reference ? op_fn->return_type->pointee : op_fn->return_type;
        if (dst->member_of && given && !given->member_of) {
            auto null = make_node(IrKind::Convert, src);
            null->type = dst;
            null->children.push_back(to_rvalue(std::move(call)));
            return null;
        }
        return call;
    }

    // #619 — route the class operands of a BUILT-IN binary operator
    // through their conversion functions. Called from
    // `lower_binary_op`'s fall-through tail, i.e. only once overload
    // resolution has failed to find a user-declared `operator@`; what
    // is left is [over.match.oper]'s built-in candidate set, which a
    // class operand reaches only via a conversion. Without this the
    // struct operand fed a scalar `BinaryOp` and the interpreter
    // silently produced 0.
    //
    // #656 — an EXPLICIT conversion function is NOT in the candidate
    // set of an implicit conversion ([over.match.conv]/1), so
    // `explicit operator bool` must not let a class operand reach the
    // built-in `+`. The one exception is `&&` / `||`, which
    // contextually convert their operands to bool ([conv.general]/4),
    // where an explicit conversion function IS a candidate. Every
    // `if (p && q)` over a smart pointer / optional depends on it.
    //
    // #3032 — #656 suppressed it only when the OTHER operand was
    // arithmetic, because `std::function`'s `operator==(const
    // function&, nullptr_t)` was unreachable then (#661, closed). The
    // class / pointer / nullptr shapes kept converting both sides to
    // `bool`: with no relational operator declared for `shared_ptr`,
    // `s1 < s3` compared two `true`s and a `std::set<shared_ptr<int>>`
    // collapsed distinct keys, silently. They are ill-formed as well
    // ([over.match.oper]/7, [over.built], [class.conv.fct]/2), and are
    // rejected the same way now — except, until #3038 closes, a
    // `std::nullptr_t` other operand (see `null_operand` below).
    // L6 — [over.match.oper]/1-3 + [over.built]: `a == b` (and `!=`,
    // `<`, `<=`, `>`, `>=`, `<=>`) on two CLASS operands with no user
    // candidate is ill-formed unless a class converts to a type with a
    // built-in comparison; the built-in fallback below compared the two
    // struct Values payload-wise and answered `true` (silent). True ONLY
    // when no candidate can exist, proven independently of the
    // resolver (whose misses #1120 lists): neither class nor any base
    // declares a comparison operator / conversion function / friend
    // (the C++20 rewritten and reversed candidates included), and every
    // non-member comparison operator in the TU is excluded by a
    // parameter the operand can never reach. Anything else — unknown.
    bool class_comparison_provably_has_no_candidate(const Class* lhs,
                                                    const Class* rhs);
    // The operands of a built-in binary operator that no operator function
    // took, one of a class at least: reports the error and returns true when
    // it is proven that there is none ([over.match.oper]) and the site is not
    // a deferred (eagerly materialised instance) body.
    bool diagnose_operands_without_operator(const IrNodePtr& lhs,
                                            const IrNodePtr& rhs,
                                            const Node& n);
    // The same for `*b`, `++b`, `b[i]` and `b += x`: `operand` is the type of the class operand.
    bool diagnose_class_operand(const Node& n, const TypePtr& operand);
    // Reports `msg` for the operator `n`, once. False where the code is only checked when it is used: the report is
    // filed for that.
    bool report_refused_operator(const Node& n, std::string msg);
    std::vector<const Node*> cmp_nonmember_candidates_;
    std::vector<std::string_view> cmp_candidate_friend_of_;
    std::vector<std::string_view> cmp_nested_class_names_;
    bool cmp_candidates_built_ = false;
    bool cmp_candidates_unknown_ = false;
    int constexpr_if_depth_ = 0;   // > 0 while lowering an `if constexpr`
    // #1988 — > 0 while a closure's field is copied from an entity its
    // `[=]` capture-default captured implicitly: cpplet over-captures
    // (a name used only in an unevaluated operand is captured too), so
    // the funnel's deleted-copy report stays off for every such field
    // (`own_into`).
    int implicit_copy_capture_depth_ = 0;
    // #2906 — > 0 while lowering an `if constexpr` arm of instance code
    // that is PROVEN discarded: the lowered condition folds, with the
    // usual arithmetic conversions, to a constant (`CxIfFolder`,
    // lower_stmt.cpp) that selects the other arm. An unfoldable
    // condition, or one outside a templated entity, leaves it untouched.
    int discarded_arm_depth_ = 0;
    // #2906 B2 — > 0 while lowering either arm of an `if constexpr` of
    // instance code whose lowered condition does NOT fold: the arm may
    // be discarded or taken.
    int undecided_cx_arm_depth_ = 0;
    // Is the code being lowered now proven to be instantiated, as far
    // as `if constexpr` goes? False inside a proven-discarded arm and
    // inside an arm of an unfoldable condition; true in a taken arm and
    // outside every `if constexpr` arm of instance code ([stmt.if]/2).
    bool cx_arm_proven_live() const {
        return discarded_arm_depth_ == 0 && undecided_cx_arm_depth_ == 0;
    }
    // The global whose initialiser `lower_global_initializers` is
    // lowering (an initializer-list backing array inherits its
    // `definition_on_use`).
    GlobalVar* cmp_current_global_ = nullptr;
    // Two conversion functions of `cls` give a built-in `op` with the arithmetic operand `other` two best candidates:
    // `a < 7L` for `operator int` and `operator long` ([over.built]). Reported at `at`.
    bool report_tied_builtin_operand(const Class& cls, const TypePtr& other, BinOp op, const Node& operand,
                                     const Node& at);
    void convert_class_operands_for_builtin(IrNodePtr& lhs, IrNodePtr& rhs,
                                            const Node& src, BinOp op) {
        auto peel = [](const IrNodePtr& e) -> TypePtr {
            if (!e || !e->type) return nullptr;
            TypePtr t = e->type;
            if (t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
            return t;
        };
        // Both destinations are picked from the ORIGINAL operand types,
        // so a class-on-both-sides `a + b` sees the same pair either
        // way round.
        const TypePtr lt = peel(lhs);
        const TypePtr rt = peel(rhs);
        const bool contextual =
            op == BinOp::LogicalAnd || op == BinOp::LogicalOr;
        // One "is explicit" error per operator: `p < q` over two such
        // classes is one ill-formed expression, not two.
        bool explicit_reported = false;
        // What the best built-in candidate takes, where it is known; else the rule of `pick_builtin_operand_conversion`.
        std::array<TypePtr, 2> chosen{};
        if (!contextual && ((lt && lt->kind == TypeKind::Struct) || (rt && rt->kind == TypeKind::Struct)))
            class_operands_convert_for_builtin(src, &chosen);
        auto conv = [&](IrNodePtr& side, const TypePtr& self,
                        const TypePtr& other, std::size_t idx) {
            if (!self || self->kind != TypeKind::Struct
                || !self->class_def) return;
            if (contextual) {
                // #2159 — each operand of `&&` / `||` is contextually
                // converted to bool ([expr.log.and]/1), which is the
                // ONE contextual routine `if` / `while` / `!` / `?:`
                // call too: the same candidate set (a conversion
                // template deduced against `bool`, the const source's
                // viability) and the same ambiguity refusal. Read
                // against the OPERAND's own AST for its constness.
                const Node& opnd =
                    (idx < src.children.size() && src.children[idx])
                        ? *src.children[idx] : src;
                side = contextual_convert(std::move(side),
                                          BuiltinOperand::Bool,
                                          op == BinOp::LogicalAnd
                                              ? "operand of `&&`"
                                              : "operand of `||`",
                                          opnd);
                const TypePtr after = peel(side);
                if (!after || after->kind != TypeKind::Struct) return;
            } else if (!chosen[idx] && idx < src.children.size() && src.children[idx]
                       && report_tied_builtin_operand(*self->class_def, other, op, *src.children[idx], src)) {
                return;
            }
            const bool allow_explicit =
                builtin_operand_conversion::allows_explicit(contextual);
            Function* blocked = nullptr;
            // #2934 — the operand's volatility, read against its own AST.
            const bool src_volatile =
                idx < src.children.size() && src.children[idx]
                && source_is_volatile(*src.children[idx]);
            Function* volatile_blocked = nullptr;
            // The operand's CONSTNESS too, read the same way: a const
            // object (`cq + 0`, `r + 0` through a `const Q&`) is no
            // implicit object argument for a non-const conversion
            // function ([over.match.funcs]/5), so `operator int()`
            // beside `operator long() const` is not a candidate and the
            // `long` one converts — the copy-initialisation `long a =
            // r;` already read it (`apply_user_conversion`'s
            // `src_const`), this site passed false.
            const Node* opnd_ast =
                idx < src.children.size() && src.children[idx]
                    ? src.children[idx].get() : nullptr;
            const bool src_const =
                opnd_ast && ast_receiver_is_const(*opnd_ast);
            const auto pick = [&](const TypePtr& meets) {
                return pick_builtin_operand_conversion(self->class_def, meets, allow_explicit, &blocked,
                                                       src_const, src_volatile, &volatile_blocked);
            };
            // `p + a`, `p - a`: what moves a pointer is a `ptrdiff_t` ([over.built]).
            const bool moves_pointer = other && (other->kind == TypeKind::Pointer || other->kind == TypeKind::Array)
                && (op == BinOp::Add || (op == BinOp::Sub && idx == 1));
            const TypePtr ptrdiff = module_->types.int_t(module_->target.info.ptrdiff_type);
            TypePtr dst = chosen[idx] ? chosen[idx] : pick(moves_pointer && op == BinOp::Add ? ptrdiff : other);
            if (!dst && !blocked && moves_pointer && op == BinOp::Sub) dst = pick(ptrdiff);
            if (!dst) {
                if (volatile_blocked && !blocked) {
                    report_cv_blocked_conversion(*src.children[idx],
                                                 self->class_def,
                                                 volatile_blocked,
                                                 "volatile");
                } else if (blocked && !explicit_reported) {
                    explicit_reported = true;
                    std::string msg = "no implicit conversion from '";
                    msg.append(self->class_def->name.data(),
                               self->class_def->name.size());
                    msg += "' to a built-in operand type: '";
                    msg.append(blocked->name.data(), blocked->name.size());
                    msg += "' is explicit";
                    report_lowering_error(diag_loc(src), std::move(msg));
                }
                return;
            }
            // #1069 — `dst` came out of `pick_builtin_operand_
            // conversion` with this site's own [over.match.conv]/1
            // policy already applied (`allow_explicit` above, which
            // the `&&` / `||` contextual carve-out sets), so the
            // helper must not re-filter and undo it.
            side = apply_user_conversion(std::move(side), dst, src,
                                         ConvInit::Direct, opnd_ast);
        };
        conv(lhs, lt, rt, 0);
        conv(rhs, rt, lt, 1);
    }

    // Build a `Materialize(rvalue)` node backed by a freshly-
    // allocated temp Variable in the current function's locals.
    // Class-typed temps are registered with `block_locals_` so the
    // scope-exit cleanup tail emits their dtor in the usual reverse
    // order. The temp's lifetime extends until the end of the
    // enclosing block — slightly longer than the standard
    // full-expression rule, but the difference only matters when a
    // reference is bound to the temp (in which case the standard
    // already extends the lifetime to match the reference), so this
    // covers the cases that actually matter for V1.
    // #1092 — it also works with NO current function. The slot then
    // lives in `Module::init_temps`, exactly where `mint_temp` parks a
    // namespace-scope temp. Returning the bare rvalue there was a
    // silent bypass: `bind_ref` wraps whatever comes back in `AddrOf`,
    // so a prvalue argument at a `const T&` parameter of a ctor called
    // from an NSDMI (`struct H { V m = 5; };` with
    // `template<class T> V(const T&)`) reached the interpreter as
    // `AddrOf(IntConst)` and trapped with "lvalue kind not yet
    // supported: IntConst". The global route only escaped it because
    // `lower_global_initializers` inherits a STALE `current_fn_` from
    // the last body job; the NSDMI loop nulls it deliberately.
    IrNodePtr make_materialize(IrNodePtr rvalue, TypePtr underlying,
                               const Node& src) {
        if (!rvalue || !underlying) return rvalue;
        // #652 — a `Construct` carrying `var_ref` ALREADY owns a
        // registered temp slot: KConstructFinish builds the object in
        // that slot and yields a copy of it. Minting a second temp here
        // gives the one constructed object two destructor entries in
        // the scope's cleanup tail (only one of which was ever matched
        // by a constructor call), so `if (T(5).v == 5)` ran `~T` twice
        // — an RAII counter went NEGATIVE. Reuse the existing slot;
        // guaranteed copy elision ([class.temporary]/1) says the
        // prvalue initialises the result object directly anyway. Same
        // reasoning as `bind_ref`'s #451 carve-out one function up.
        if (rvalue->kind == IrKind::Construct && rvalue->var_ref
            && rvalue->var_ref->type == underlying) {
            auto mat = make_node(IrKind::Materialize, src);
            mat->var_ref = rvalue->var_ref;
            mat->type = underlying;
            mat->children.push_back(std::move(rvalue));
            return mat;
        }
        // #1000 — the same fact for a class-PRVALUE CONDITIONAL, which
        // owns one registered slot PER ARM and so cannot be adopted by
        // the single-slot carve-out above. Minting a second temp here
        // and letting it take a bitwise copy of the arm's object gave
        // the one constructed object two destructor entries —
        // `(c ? a : T(9)).get()` freed the same buffer twice once the
        // lvalue arm became a real copy ([expr.cond]/4). Elide every
        // arm into THIS slot instead: whichever arm runs constructs it
        // directly and the per-arm registrations are revoked, so the
        // scope's cleanup tail holds exactly one entry again.
        if (Variable* slot = elide_conditional_into_slot(
                *rvalue, underlying, src, /*reg=*/true)) {
            auto mat = make_node(IrKind::Materialize, src);
            mat->var_ref = slot;
            mat->type = underlying;
            mat->children.push_back(std::move(rvalue));
            return mat;
        }
        // #1050 B8 — through THE one minter. `ConsumerOwns` because
        // the registration decision is made below, not here: at
        // namespace scope `mint_temp` parks the slot with the module,
        // where nothing destroys it today (D5 table, §4) — a leak, not
        // a use-after-free.
        Variable* var_ptr = mint_temp(underlying, src,
                                      SlotPolicy::ConsumerOwns);

        // #965 — a Materialize whose operand is an `LValueToRValue` of
        // a glvalue is an ALIAS, not an object: the slot receives a
        // bitwise copy of a LIVE object's Value, heap pointers
        // included. Registering it for scope-exit destruction makes
        // the caller destroy somebody else's data (the use-after-free
        // the #965 review hit on `sink(c ? a : T(9))`, where the
        // mixed-arm conditional bound through here). The slot still
        // exists (an addressable identity is what the caller asked
        // for); only its cleanup entry is refused. A real prvalue — a
        // `Construct`, a by-value call result, an arithmetic temporary
        // — keeps its dtor. `init_by_value_param` (lower_byval.cpp)
        // asks the same predicate to decide that such an image must be
        // copy-constructed from, never passed as the parameter object.
        const bool aliases_a_glvalue =
            rvalue && value_aliases_glvalue(*rvalue);
        if (underlying->kind == TypeKind::Struct
            && underlying->class_def
            && !aliases_a_glvalue
            && !block_locals_.empty()) {
            register_with_frame(var_ptr);
        }

        auto mat = make_node(IrKind::Materialize, src);
        mat->var_ref = var_ptr;
        mat->type = underlying;
        mat->children.push_back(std::move(rvalue));
        return mat;
    }

    static bool map_bin_op(PunctuatorId p, BinOp& out) {
        switch (p) {
            case PunctuatorId::Plus:           out = BinOp::Add; return true;
            case PunctuatorId::Minus:          out = BinOp::Sub; return true;
            case PunctuatorId::Star:           out = BinOp::Mul; return true;
            case PunctuatorId::Slash:          out = BinOp::Div; return true;
            case PunctuatorId::Percent:        out = BinOp::Mod; return true;
            case PunctuatorId::Less:           out = BinOp::Lt; return true;
            case PunctuatorId::LessEqual:      out = BinOp::Le; return true;
            case PunctuatorId::Greater:        out = BinOp::Gt; return true;
            case PunctuatorId::GreaterEqual:   out = BinOp::Ge; return true;
            case PunctuatorId::Equal:          out = BinOp::Eq; return true;
            case PunctuatorId::NotEqual:       out = BinOp::Ne; return true;
            case PunctuatorId::LogicalAnd:     out = BinOp::LogicalAnd; return true;
            case PunctuatorId::LogicalOr:      out = BinOp::LogicalOr; return true;
            case PunctuatorId::Amp:            out = BinOp::BitAnd; return true;
            case PunctuatorId::Pipe:           out = BinOp::BitOr; return true;
            case PunctuatorId::Caret:          out = BinOp::BitXor; return true;
            case PunctuatorId::LeftShift:      out = BinOp::BitShl; return true;
            case PunctuatorId::RightShift:     out = BinOp::BitShr; return true;
            default: return false;
        }
    }

    static bool map_un_op(PunctuatorId p, bool postfix, UnOp& out) {
        switch (p) {
            case PunctuatorId::Minus:      out = UnOp::Neg; return true;
            case PunctuatorId::LogicalNot: out = UnOp::LogicalNot; return true;
            case PunctuatorId::Tilde:      out = UnOp::BitNot; return true;
            case PunctuatorId::Amp:        out = UnOp::AddrOf; return true;
            case PunctuatorId::Star:       out = UnOp::Deref; return true;
            case PunctuatorId::PlusPlus:
                out = postfix ? UnOp::PostInc : UnOp::PreInc; return true;
            case PunctuatorId::MinusMinus:
                out = postfix ? UnOp::PostDec : UnOp::PreDec; return true;
            default: return false;
        }
    }

    // =========================================================================
    // C8 / P2573 — deleted-use diagnostics
    // =========================================================================

    static DiagnosticLocation diag_loc(const Node& n) {
        DiagnosticLocation loc;
        loc.line = n.start_loc.line;
        loc.column = n.start_loc.column;
        loc.tu_index = n.tu_index;
        return loc;
    }

    // Implicit instantiation of a class template instantiates member
    // DECLARATIONS only; a member function's DEFINITION is instantiated
    // when it is odr-used ([temp.inst]/2,3). cpplet materialises every
    // member body eagerly, so a body a conforming compiler never
    // instantiates still reaches the lowerer — e.g.
    // `vector<T>::push_back(const T&)`'s `T tmp = x;` for a move-only T.
    // Raising the deleted-use error there rejects programs that only
    // ever call `emplace_back` (#493).
    //
    // So: a deleted-use diagnostic raised while lowering a template-
    // instance member body is deferred and re-checked in
    // `flush_deferred_deleted_diags` once the whole module exists. Non-
    // instance contexts (ordinary functions, `main`, plain classes) are
    // reported immediately, as before.
    //
    // The deferral is not specific to deleted uses — any lowering-time
    // "this program is ill-formed" verdict raised inside an eagerly
    // materialised instance body needs it, so #656's explicit-
    // conversion rejection routes through the same entry point (which
    // is why it is spelled `report_lowering_error`, not
    // `report_deleted_use`).
    // #1109 — a class the TU only ever FORWARD-declared (`class F;`):
    // no `ClassBody` behind this Class and none behind any other Class
    // of the same head name (a forward declaration and its definition
    // are two Classes; an instance can carry the bare head as its
    // name). Template instances (`<` in the name) are never judged
    // here — the resolver can hand back a mis-resolved primary.
    bool class_is_incomplete(const Class* cls) const;
    // c4 — `X<args>::m` where the class template `X` has no definition
    // anywhere in the TU (lower_stmt.cpp, above `lower_var_decl`).
    const std::string* undefined_template_member_head(const Node& type_node);
    // Does a lowering-time verdict raised NOW defer? Exactly when the
    // current unit is instance code (docs/design/on-use-units.md): the
    // report waits for a proof of use, and the IR keeps today's lowering —
    // no Placeholder (#1337): a conforming compiler may never instantiate
    // that code, and if it IS used the deferred error rejects the program
    // before anything runs. A lambda or a local class inside instance
    // code is that code's unit too (`unit_of_body`), so it defers with it
    // and is reported exactly when the code that instantiates it is used,
    // whether or not the lambda itself is called (c8 r2, #1735).
    bool lowering_error_defers() const {
        const UnitKey u = current_unit();
        return !u.is_none() && unit_on_use(u);
    }
    // docs/design/on-use-units.md — the EXPLICIT origin of a body or a
    // class: its declaration node lies in an InstanceRegistry tree, i.e.
    // it is instance code, instantiated only on use ([temp.inst]/3). Not
    // a name tell. The node set is refreshed lazily as the registry grows
    // (instances can be materialised while lowering).
    bool from_instance(const Node* decl_ast) const;
    bool from_instance(const Function* f) const {
        return f && from_instance(f->ast_back);
    }
    bool from_instance(const Class* c) const {
        return c && from_instance(c->ast_back);
    }
    // ---- on-use units (docs/design/on-use-units.md, #2241) ----------
    //
    // The unit the code being lowered NOW belongs to: an explicit context
    // (an NSDMI, a default argument at a call site, a static member's
    // initialiser — `UnitScope`), else the body of `current_fn_`.
    UnitKey current_unit() const {
        if (!unit_override_.is_none()) return unit_override_;
        return unit_of_body(current_fn_);
    }
    // A body's unit: a closure's `operator()` is the LAMBDA's body
    // (`Closure`); a member of a local class is part of the function it
    // is written in; anything else is its own `Function` unit.
    UnitKey unit_of_body(const Function* f) const;
    // The unit of the function a LOCAL class `c` is written in (none for a
    // class that is not local, or a closure); `self` is never the answer.
    UnitKey local_class_unit(const Class* c, const Function* self) const;
    // `u` itself, or — for an NSDMI / default argument of a local class —
    // the unit of the function the class is written in.
    UnitKey canonical_unit(const UnitKey& u) const;
    // Is `u` instance code, instantiated only on use? Every other unit is
    // always instantiated and its reports are emitted unconditionally.
    bool unit_on_use(const UnitKey& u) const;
    // Record "`from` uses `to`": `to` is instantiated because `from` is.
    void note_use(const UnitKey& from, const UnitKey& to) {
        if (from.is_none() || to.is_none() || from == to) return;
        auto& v = unit_uses_[from];
        for (const UnitKey& x : v) if (x == to) return;
        v.push_back(to);
        unit_used_by_[to].push_back(from);
    }
    // Enter an explicit unit context. `edge` records that the enclosing
    // unit uses it (a call site using a default argument, a ctor
    // re-lowering an NSDMI); off for a top-level pass whose `current_fn_`
    // is stale (member initializers, global initialisers).
    struct UnitScope {
        Lowerer& lw;
        UnitKey saved;
        UnitScope(Lowerer& l, const UnitKey& u, bool edge)
            : lw(l), saved(l.unit_override_) {
            const UnitKey c = lw.canonical_unit(u);
            if (u.kind == UnitKey::Kind::DefaultArg) lw.defargs_lowered_.insert(u);
            if (edge) lw.note_use(lw.current_unit(), c);
            lw.unit_override_ = c;
        }
        ~UnitScope() { lw.unit_override_ = saved; }
        UnitScope(const UnitScope&) = delete;
        UnitScope& operator=(const UnitScope&) = delete;
    };
    // Stamp `Function::on_use` / `Class::on_use` from the explicit
    // origin (`from_instance`), and a synthesised member from its class.
    void stamp_on_use_origin();
    // [temp.explicit]/10,12 — the functions an explicit instantiation
    // definition (`template int f<N>();`, `template struct W<N>;`) names,
    // a class's non-template members included: instantiated without a use.
    void collect_explicit_instantiations(const Node& region);
    std::unordered_set<const Node*> explicitly_instantiated_;
    // Is `f`'s body instance code? Its declaration lies in a registry tree
    // (`from_instance`), it is defined only when odr-used
    // (`is_defined_on_use`), or it is synthesised for an instance class.
    bool function_on_use(const Function* f) const;
    // Is it NOT proven that `f` / `c` is always instantiated? True for
    // instance code and for a body desugared or hoisted out of the function
    // it was written in, whose own origin is lost: a closure, a coroutine's
    // frame and resume function, a local class of either.
    bool origin_unproven(const Function* f) const;
    bool origin_unproven(const Class* c) const;
    bool scope_origin_unproven(const Scope* s) const;
    UnitKey report_unit() const { return current_unit(); }
    // #2243 — a default argument is lowered only at a call site that
    // OMITS it, so one no call omits was never checked (`int g(int a =
    // h<int>())` with only `g(42)`). Lower each such default argument
    // that is instantiated with its function — of an always-instantiated
    // function, or of a local class's / lambda's member, instantiated
    // with the code around it (CWG1484) — once, into a scratch frame,
    // under its canonical unit: an ill-formed one is reported when that
    // unit is used, and what it names is reached with it (the flush
    // roots or attaches the frame). A member of a class-template
    // instance keeps [temp.inst]/3: its default argument is instantiated
    // only by a call that uses it.
    void check_unlowered_default_args();
    // THE filing point of every deferred lowering diagnostic: kept under
    // `u` until `flush_deferred_deleted_diags` proves `u` used; a unit
    // that is not on-use (always instantiated) is reported at once.
    void file_deferred(const UnitKey& u, const DiagnosticLocation& loc,
                       std::string msg) {
        if (u.is_none() || !unit_on_use(u)) {
            diag_.error(loc, std::move(msg));
            return;
        }
        auto [it, fresh] = unit_diags_.try_emplace(u);
        if (fresh) unit_diag_order_.push_back(u);
        it->second.push_back(DeferredDiag{loc, std::move(msg)});
    }
    void report_lowering_error(const DiagnosticLocation& loc,
                               std::string msg) {
        file_deferred(report_unit(), loc, std::move(msg));
    }

    // The roots of every reach question: what is instantiated whatever
    // runs (docs/design/on-use-units.md), with the bodies instantiated
    // along with it attached. `flush_deferred_deleted_diags` adds the
    // entry; `complete_pending_default_ctors` (#2994) asks the same walk
    // which implicit default constructors are odr-used.
    void seed_always_instantiated(ReachWalker& walk) {
        // docs/design/on-use-units.md — everything ALWAYS instantiated is
        // a root ([temp.inst]: an odr-use in any instantiated definition
        // instantiates what it names, called or not): every body that is
        // not on-use, and every NSDMI of a class that is not.
        for (const auto& f : module_->functions) {
            if (f && f->body && !unit_on_use(unit_of_body(f.get()))) {
                walk.root(f.get());
            }
        }
        for (const auto& c : module_->classes) {
            if (c && !unit_on_use(UnitKey::nsdmi(c.get(), 0))) {
                walk.root_own_nsdmis(c.get());
            }
        }
        // …and what is instantiated with a body is reached with it: a
        // local class's members, and a lambda's body — instantiated with
        // its lambda-expression, invoked or not — with the bodies of the
        // unit that lowered that expression (a function or a closure).
        std::unordered_map<UnitKey, std::vector<Function*>, UnitKeyHash> bodies;
        for (const auto& f : module_->functions) {
            if (!f || !f->body) continue;
            const UnitKey u = unit_of_body(f.get());
            if (u.kind == UnitKey::Kind::Function && u.as_function() != f.get()) {
                walk.attach(u.as_function(), f.get());
            }
            bodies[u].push_back(f.get());
        }
        for (const auto& [from, tos] : unit_uses_) {
            auto host = bodies.find(from);
            if (host == bodies.end()) continue;
            for (const UnitKey& to : tos) {
                if (to.kind != UnitKey::Kind::Closure) continue;
                auto closure = bodies.find(to);
                if (closure == bodies.end()) continue;
                for (const Function* h : host->second) {
                    for (Function* b : closure->second) walk.attach(h, b);
                }
            }
        }
        for (const auto& c : module_->classes) {
            if (!c) continue;
            const UnitKey u = canonical_unit(UnitKey::nsdmi(c.get(), 0));
            if (u.kind == UnitKey::Kind::Function) {
                walk.attach_nsdmis(u.as_function(), c.get());
            }
        }
        // #2243 — a checked default argument is reached with its unit: at
        // once when that is always instantiated, else with the body (or
        // the lambda's bodies) it is instantiated with.
        for (const auto& dc : defarg_checks_) {
            if (!unit_on_use(dc.unit)) {
                walk.root(dc.frame.get());
            } else if (dc.unit.kind == UnitKey::Kind::Function) {
                walk.attach(dc.unit.as_function(), dc.frame.get());
            } else if (dc.unit.kind == UnitKey::Kind::Closure) {
                for (const Function* m : dc.unit.as_class()->methods) {
                    if (m && unit_of_body(m) == dc.unit) {
                        walk.attach(m, dc.frame.get());
                    }
                }
            }
        }
        walk.root_globals(*module_);
        for (const auto& sd : module_->static_local_dtors) {
            // #2385 — a namespace-scope object's exit-time destruction is
            // reached WITH the object (`ReachWalker::run`: a reached
            // global makes its type's destructors live): rooting its
            // `GlobalRef` would make an unused static member of a class
            // template used ([temp.inst]/3).
            if (sd.global) continue;
            walk.root_tree(sd.stmt.get());
        }
    }

    // Emit the deferred diagnostics whose member is reached from what
    // the program RUNS: `main` plus unconditional static-storage initialisers
    // and static-local destructor, through the ONE `ReachWalker`
    // (above; `drop_unreferenced_instance_bodies` shares it). c8 r4:
    // the walk OVER-approximates — cleanup destructor calls, a live
    // class's destructors / vtable (every override that can run; r5:
    // by liveness, never by name) / NSDMIs — because what stays pending is EXEMPT from the untyped
    // census (`deferred-error`), so an under-reach would let a body
    // that runs escape both.
    void flush_deferred_deleted_diags() {
        if (unit_diags_.empty() && static_assert_units_.empty()) return;
        ReachWalker walk(*module_);
        walk.root(module_->entry);
        seed_always_instantiated(walk);
        walk.run();
        // #1700 — a function whose return type was deduced may have been
        // instantiated for that alone (`decltype(g(N{}))`,
        // [dcl.spec.auto.general]/12): nothing in the module says so, and
        // its `static_assert`s stay — unless a body that nothing uses calls it, which explains the
        // instance: `list(InputIt, InputIt)`, made for a call that takes another constructor.
        // The type may have been deduced in the template, whose copy then has
        // it written: the place in the source tells.
        if (!static_assert_units_.empty()) {
            const auto place_of = [](const Node& n) {
                return std::to_string(n.tu_index) + ":" + std::to_string(n.start_loc.line) + ":"
                    + std::to_string(n.start_loc.column);
            };
            std::unordered_set<std::string> deduced;
            for (const Node* n : st_.deduced_returns) if (n) deduced.insert(place_of(*n));
            std::vector<Function*> unexplained;
            for (const auto& [_, u] : static_assert_units_) {
                Function* f = u.kind == UnitKey::Kind::Function
                    ? const_cast<Function*>(u.as_function()) : nullptr;
                if (f && f->ast_back && !walk.reached(f) && deduced.count(place_of(*f->ast_back)))
                    unexplained.push_back(f);
            }
            if (!unexplained.empty()) {
                ReachWalker unused(*module_);
                for (const auto& f : module_->functions)
                    if (f && f->body && !walk.reached(f.get())
                        && std::find(unexplained.begin(), unexplained.end(), f.get()) == unexplained.end())
                        unused.root_tree(f->body.get());
                unused.run();
                for (Function* f : unexplained) if (!unused.reached(f)) walk.root(f);
                walk.run();
            }
        }
        // The condition of a `static_assert` is a use of what it calls: of
        // an always-instantiated one, then of each in a body the walk
        // reached.
        {
            std::vector<const UnitKey*> units(module_->static_asserts.size(), nullptr);
            for (const auto& [at, u] : static_assert_units_) units[at] = &u;
            std::vector<bool> walked(units.size(), false);
            for (bool more = true; more;) {
                more = false;
                for (std::size_t i = 0; i < units.size(); ++i) {
                    if (walked[i]) continue;
                    if (units[i] && !(units[i]->kind == UnitKey::Kind::Function
                                      && walk.reached(units[i]->as_function()))) continue;
                    walked[i] = more = true;
                    walk.root_tree(module_->static_asserts[i].cond.get());
                }
                if (more) walk.run();
            }
        }
        // A unit is USED when it is always instantiated, when the walk
        // reached it (a body, a static member, an NSDMI a reached ctor or a
        // live class's storage build evaluates), or when a used unit uses
        // it (a call site's default argument, a lambda-expression's body, a
        // ctor's re-lowered NSDMI) — a least fixpoint over `unit_uses_`.
        auto base_used = [&](const UnitKey& u) {
            if (u.is_none() || !unit_on_use(u)) return true;
            switch (u.kind) {
                case UnitKey::Kind::Function:
                    return walk.reached(u.as_function());
                case UnitKey::Kind::Global:
                    return walk.reached(u.as_global());
                case UnitKey::Kind::Nsdmi:
                    return walk.nsdmi_reached(u.as_class(), u.index);
                default:
                    return false;
            }
        };
        std::unordered_set<UnitKey, UnitKeyHash> used_set;
        std::vector<UnitKey> work;
        auto mark = [&](const UnitKey& u) {
            if (used_set.insert(u).second) work.push_back(u);
        };
        for (const auto& [u, _] : unit_uses_) if (base_used(u)) mark(u);
        for (const auto& [u, _] : unit_diags_) if (base_used(u)) mark(u);
        for (const auto& [_, u] : static_assert_units_) if (base_used(u)) mark(u);
        while (!work.empty()) {
            const UnitKey u = work.back();
            work.pop_back();
            auto it = unit_uses_.find(u);
            if (it == unit_uses_.end()) continue;
            for (const UnitKey& v : it->second) mark(v);
        }
        auto used = [&](const UnitKey& u) { return used_set.count(u) != 0; };
        // #1700 — a `static_assert` in the body of a member or function
        // template instance nothing uses was never instantiated
        // ([temp.inst]/3). Back to front: the indices stay right.
        for (std::size_t i = static_assert_units_.size(); i-- > 0;) {
            const auto& [at, unit] = static_assert_units_[i];
            if (!used(unit))
                module_->static_asserts.erase(module_->static_asserts.begin()
                                              + static_cast<std::ptrdiff_t>(at));
        }
        static_assert_units_.clear();
        // Module order keeps the output deterministic (functions, then
        // globals, then anything else in filing order). An identical
        // report (same line:col, TU and text) is emitted once: the copies
        // of one synthesised body (a defaulted comparison and its
        // rewrites) each file the same site (L6 r2).
        // A unit's reports are followed by those of the units it uses
        // (depth-first along `unit_uses_`), so a lambda's report keeps the
        // place of the member it is written in.
        std::vector<UnitKey> order;
        order.reserve(unit_diags_.size());
        std::unordered_set<UnitKey, UnitKeyHash> placed;
        std::function<void(const UnitKey&)> place = [&](const UnitKey& u) {
            if (!placed.insert(u).second) return;
            if (unit_diags_.count(u)) order.push_back(u);
            auto it = unit_uses_.find(u);
            if (it == unit_uses_.end()) return;
            for (const UnitKey& v : it->second) place(v);
        };
        for (const auto& f : module_->functions) {
            place(unit_of_body(f.get()));
        }
        for (const auto& g : module_->globals) place(UnitKey::global(g.get()));
        for (const UnitKey& u : unit_diag_order_) place(u);
        std::unordered_set<std::string> emitted;
        for (const UnitKey& u : order) {
            if (!used(u)) continue;
            auto it = unit_diags_.find(u);
            if (it == unit_diags_.end()) continue;
            for (auto& d : it->second) {
                std::string key = std::to_string(d.loc.line) + ":"
                    + std::to_string(d.loc.column) + ":"
                    + std::to_string(d.loc.tu_index) + ":" + d.loc.file
                    + ":" + d.msg;
                if (!emitted.insert(std::move(key)).second) continue;
                diag_.error(d.loc, std::move(d.msg));
            }
            // Emitted: what is left in the map afterwards is exactly the
            // PENDING set `has_pending_deferred_diag` reads (c8 r3).
            unit_diags_.erase(it);
        }
    }

    // c8 r3 (#1735) — after the flush: does `f`'s body carry a deferred
    // diagnostic that never reached the sink (its owner is unreached,
    // so [temp.inst]/3 says the body was never instantiated)? Read by
    // the untyped census's `deferred-error` bucket (lower_byval.cpp).
    //
    // docs/design/on-use-units.md — `f`'s body belongs to unit U; the body
    // carries a pending report when one sits in U or in a unit connected
    // to U by use edges (a lambda written in an unused member, the member
    // a pending closure was written in). Only an UNUSED unit can be
    // pending, so a used body is never exempted through an edge.
    bool has_pending_deferred_diag(const Function* f) const {
        if (unit_diags_.empty() || !f) return false;
        const UnitKey start = unit_of_body(f);
        std::unordered_set<UnitKey, UnitKeyHash> seen{start};
        std::vector<UnitKey> work{start};
        while (!work.empty()) {
            const UnitKey u = work.back();
            work.pop_back();
            if (unit_diags_.count(u)) return true;
            for (const auto* edges : {&unit_uses_, &unit_used_by_}) {
                auto it = edges->find(u);
                if (it == edges->end()) continue;
                for (const UnitKey& v : it->second) {
                    if (seen.insert(v).second) work.push_back(v);
                }
            }
        }
        return false;
    }

    // =========================================================================
    // State
    // =========================================================================

    SymbolTable& st_;
    Diagnostics& diag_;
    InstanceRegistry& reg_;
    // The registry Declaration of an instance tree (FuncDef / FuncDecl),
    // extended by `instance_decl_of`: how a function template's
    // specialisation reaches its `static` / `constexpr` / `consteval`
    // (the instance tree has no DeclModifierList of its own).
    std::unordered_map<const Node*, const Declaration*> inst_decl_by_tree_;
    std::size_t inst_decl_entries_indexed_ = 0;
    const Declaration* instance_decl_of(const Node& tree) {
        // Late constructor/conversion instantiation appends functions
        // while bodies are lowered. Index that tail before every lookup
        // so those functions retain the same modifiers as eager ones.
        const auto& entries = reg_.entries();
        for (; inst_decl_entries_indexed_ < entries.size();
             ++inst_decl_entries_indexed_) {
            const auto& inst = entries[inst_decl_entries_indexed_];
            if (inst && inst->tree && inst->decl) {
                inst_decl_by_tree_[inst->tree.get()] = inst->decl;
            }
        }
        auto it = inst_decl_by_tree_.find(&tree);
        return it == inst_decl_by_tree_.end() ? nullptr : it->second;
    }
    bool static_definition_on_use(const Scope* scope);
    std::unordered_set<const Node*> explicitly_instantiated_classes_;
    // #2578 — array bounds already reported as not a constant (lower_type
    // runs on one declarator many times; one error each).
    std::unordered_set<const Node*> unfoldable_bounds_reported_;
    struct Unread { const Node* written; NodePtr expr; Scope* scope; bool is_enumerator; };
    std::vector<Unread> unread_;   // for `lower_unread_constants`, when every function is there
    std::size_t unread_lowered_ = 0;
    std::size_t unread_met_ = 0;   // how often one was met: a class with one in a member has no layout yet
    // #2124 — the TU path the pipeline's `fold_intrinsics` passes fold
    // `__builtin_FILE()` against; the late-instantiation funnel folds
    // the instances it births against the same one.
    // #2300 — the module's target; nothing in lowering reads it yet (T3).
    const target::Target& target_;
    std::string_view input_path_;
    std::unique_ptr<Module> module_;

    // c4 — message spellings of `undefined_template_member_head`.
    std::unordered_map<const Node*, std::string> undefined_template_spellings_;
    Function* current_fn_ = nullptr;
    // #2420 — [class.copy.elision]/1.1 elides a returned local only as
    // an ALLOWANCE; this lowering elides (NRVO) only when every return
    // statement of the body being lowered names the SAME local, so the
    // local can be built in the caller's result object from the start.
    // Any other body copy/move-constructs each returned local into a
    // fresh return slot ([class.copy.elision]/3: implicitly moved), as
    // C++ does when it does not elide. Set per body job
    // (`nrvo_scan`); false outside one.
    bool nrvo_permitted_ = false;
    static bool nrvo_scan(const Node& body);
    Class*    current_class_ = nullptr;
    Variable* this_var_ = nullptr;
    Scope*    current_scope_ = nullptr;
    // Type inspection must not odr-use a constexpr member.
    bool in_sizeof_operand_ = false;
    // True while `lower_stmt`'s DeclModifierList arm lowers the
    // declaration of a function-scope `static` / `thread_local`
    // object: `wrap_static_local_once` decides when each temporary of
    // its initialiser dies, so the VarDecl arm keeps them all (the
    // `discarded_operand_temp` early destruction is not its call).
    bool lowering_static_local_decl_ = false;
    // #1411 — the namespace scope the `collect_functions` walk is
    // currently INSIDE, which is where the free functions it collects
    // have their names. Unlike `current_scope_` (which the walk leaves
    // wherever the last lookup put it, and which a body-LESS FuncDecl
    // never updates at all) this one is maintained by the Root /
    // NamespaceBody arms alone, so a namespace-scope declaration and
    // its definition both get the namespace's identity. Null outside
    // that walk — every other collect entry point (template instances,
    // synthesised members) leaves `Function::home_scope` unknown.
    Scope*    collect_ns_scope_ = nullptr;
    // #1089 — true while `bind_callsites_in_body` runs; a resolver
    // that would have to GUESS for lack of a body-block local's type
    // declines instead of memoising the guess (see the tie-break in
    // `resolve_binary_op_target`).
    bool      binding_pass_ = false;

    // [over.over] destination type for the operand currently being
    // lowered — see `select_overload_by_target` / `TargetTypeScope`.
    // Null everywhere except inside an initializer / argument /
    // return operand, and consulted ONLY on the path that would
    // otherwise emit the unresolved-name Placeholder.
    TypePtr   overload_target_ = nullptr;
    std::vector<std::vector<const Declaration*>> overload_sets_;   // `IrNode::overload_set`

    // CB-215: composite NodeKey (ptr + serial) — defense against
    // Apple's libmalloc address reuse causing stale lookups across
    // any AST mutation that may happen during lowering (e.g. lazy
    // instantiation triggered by `resolve_overloads` chains).
    NodeKeyMap<Variable*>  param_decl_map_;
    // #2800 — the variables a handler's exception-declaration introduces
    // (`catch (M m)`). [class.copy.elision]/3 makes such an object an
    // implicitly movable entity of the enclosing function's body, so
    // `return m;` treats it as an xvalue; it is neither a parameter nor a
    // registered block local (its storage is the exception's), so the
    // predicate asks this set. NRVO never applies to it (/1.1).
    std::unordered_set<const Variable*> handler_params_;
    NodeKeyMap<Function*>  fn_ast_to_ir_;
    NodeKeyMap<Class*>     class_ast_to_ir_;
    std::unordered_map<const Declaration*, Variable*> var_map_;
    // #3152 — the ONE Variable of every block-scope `static` /
    // `thread_local` variable named so far, MODULE-wide (`var_map_` is
    // cleared per body), keyed by the VarDecl node its declaring body
    // lowers (for a static of a lambda's body, the copy in the closure's
    // `operator()`: `SymbolTable::lambda_static_copy`): such a variable is
    // never captured ([expr.prim.lambda.capture]/7), so a lambda's
    // `operator()` names the enclosing function's own cell (a static of
    // a lambda's body is still captured by a capturing nested lambda —
    // `bind_capture_types.cpp` — and named here only by one that is not). Whichever
    // body is lowered first makes it — the owner's `lower_var_decl`, or
    // a closure's `lower_named_static_local`, which parks it in
    // `unlowered_static_locals_` until the declaration is lowered and
    // ADOPTS it (same storage, same once-init guard), so the order the
    // two bodies are lowered in is never read.
    std::unordered_map<const Node*, Variable*> static_local_vars_;
    std::unordered_map<const Node*, std::unique_ptr<Variable>>
        unlowered_static_locals_;
    // ... and the closure bodies that named each parked one, for
    // `finish_unlowered_static_locals`.
    std::unordered_map<const Node*, std::vector<Function*>>
        unlowered_static_users_;
    bool static_locals_finished_ = false;
    IrNodePtr lower_named_static_local(const Declaration& d, const Node& n);
    void finish_unlowered_static_locals();
    IrNodePtr static_cell_over_placeholder(const Node& n,
                                           const Declaration& d,
                                           const Node& type,
                                           std::string why);
    // #2300 T7c — a structured binding to a BIT-FIELD ([dcl.struct.bind]/
    // 5: the name is an lvalue that refers to the member, not a reference,
    // and a bit-field has no address): every use of the name lowers to the
    // member access on the hidden `__sb` object itself.
    struct BitFieldBinding {
        Variable* sb = nullptr;
        TypePtr sb_type = nullptr;      // `__sb`'s static (reference-peeled) type
        Class* cls = nullptr;
        std::uint32_t index = 0;
        TypePtr type = nullptr;         // the member's (bit-field) type
        // #2589 — a member of a BASE ([dcl.struct.bind]/5): `cls` is the
        // base, reached from `__sb` (of class `base_cls`) through
        // `base_path` (`build_field_chain`); empty for E's own member.
        Class* base_cls = nullptr;
        std::vector<std::size_t> base_path;
    };
    std::unordered_map<const Declaration*, BitFieldBinding> bitfield_binding_map_;
    // Memoised `lower_type` results, keyed by (AST node,
    // current_scope_). The same alias body Node is reached from
    // many call sites when walking deep qualified-name chains
    // (`vector<int>::iterator → allocator_traits<allocator<int>>::
    // pointer → __detail::alloc_pointer<…>::type → …`) and
    // re-doing the chain walk every time makes wall-clock time
    // grow with chain-depth × number-of-fields-mentioning-it on
    // `<memory>` / `<iterator>` heavy translation units (the
    // `move_iterator<vector<int>::iterator>` cppref shape).
    //
    // The lowering pass doesn't mutate the AST and the module's
    // class set is populated in `collect_classes` (the very first
    // phase) — by the time `lower_type` runs, the (node, scope)
    // → Type mapping is determined.
    //
    // CRITICAL: we cache ONLY non-null results. A null return
    // from `lower_type_impl` can mean "depth-bound reached on
    // this branch, but a sibling path would have succeeded";
    // caching that null sticks for the rest of the lowering
    // session and corrupts IR for the affected types — broke
    // `output_iterator_template_body` (substituted methods
    // depending on alias chains that yielded different results
    // depending on call order).
    struct LowerTypeCacheKey {
        const Node* node;
        const Scope* scope;
        bool operator==(const LowerTypeCacheKey& o) const {
            return node == o.node && scope == o.scope;
        }
    };
    struct LowerTypeCacheKeyHash {
        std::size_t operator()(const LowerTypeCacheKey& k) const {
            auto a = reinterpret_cast<std::uintptr_t>(k.node);
            auto b = reinterpret_cast<std::uintptr_t>(k.scope);
            return std::hash<std::uintptr_t>{}(
                a * 0x9E3779B97F4A7C15ULL ^ b);
        }
    };
    std::unordered_map<LowerTypeCacheKey, TypePtr,
                       LowerTypeCacheKeyHash> lower_type_cache_;
    // Set of AST nodes the cache is allowed to key on — i.e.
    // nodes the cache is sure will outlive the Lowerer. We
    // populate this with the entire root AST plus every
    // instance tree in the registry at the start of `lower()`.
    // Nodes NOT in this set may be transient (substitute()
    // products that get freed when the alias-expansion branch
    // unwinds, then reallocated by the AST allocator for
    // unrelated trees) — caching them returns stale entries
    // for the reallocated nodes. Silent type corruption (e.g.
    // an `int*` arg lowering as if it were a class type with
    // overloaded operators) is the symptom.
    NodeKeySet lower_type_cache_eligible_;
    // Occurs-check guard for `lower_type`: every entry-on-the-stack
    // (node, scope) pair is inserted before `lower_type_impl` runs
    // and erased on unwind. Re-entry returns null early and breaks
    // the cyclic NameRef↔QualifiedName chase that the
    // `using value_type = typename iterator_traits<T>::value_type;`
    // / `using reference = value_type&&;` shape (move_iterator,
    // sub_match) produces when T is dependent.
    std::unordered_set<LowerTypeCacheKey, LowerTypeCacheKeyHash>
        lower_type_in_progress_;
    // How deep `lower_type` is, how often it met its depth bound, and the
    // nodes whose lowering was cut by it, with the depth they were asked at
    // (kept for one outermost call).
    int lower_type_depth_ = 0;
    long lower_type_bound_hits_ = 0;
    std::unordered_map<LowerTypeCacheKey, int, LowerTypeCacheKeyHash> lower_type_cuts_;
    // Two-pass refactor: pre-computed per-call-site
    // overload-resolution result, keyed by AST Node*. Populated by
    // `bind_callsites_in_body` at the start of each `lower_bodies`
    // iteration (before `lower_stmt` walks the body). The
    // `lower_*` handler for each supported AST kind consults this
    // side-table first; a miss falls back to the inline
    // `resolve_*_target` helper so the binding pass can be
    // extended one shape at a time without breaking working
    // sites.
    //
    // Currently populated for:
    //   BinaryOp   — user-defined member operator (slice 1).
    //   CallExpr   — free-function / static-resolved call via
    //                NameRef / QualifiedName / TemplateId callee
    //                (slice 2).
    NodeKeyMap<Function*> callsite_target_;
    // C8 / P2573 — dedupe "call to deleted function" diagnostic
    // across the (potentially multiple) lowering passes for the
    // same call-site CallExpr node.
    NodeKeySet deleted_call_reported_;
    // The argument list that `build_global_ctor_construct` made of an initializer `{…}`.
    const Node* list_args_holder_ = nullptr;
    // #2383 — the type `clause_elides_into_class`'s speculative probe
    // found for a clause, so each clause is lowered for it once: the
    // planner runs at every route entry, and a class prvalue's probe
    // leaves a dead slot in the frame each time it runs.
    NodeKeyMap<TypePtr> elision_clause_type_;
    // c3 — the IR type of `std::meta::info`, the type of every `^^X`
    // prvalue ([expr.reflect]); resolved once by
    // `reflection_info_type` (lower_expr.cpp). `info_type_ref_` is
    // the lowerer-owned NameRef pinned to the class's Declaration
    // that `lower_type` is asked about, so no AST node is borrowed.
    bool info_type_resolved_ = false;
    TypePtr info_type_ = nullptr;
    NodePtr info_type_ref_;
    // #1050 — how many plain `=` sites the assignment leg turned into a
    // `Call` of the class's own operator (its `Call` verdict); published
    // by the `CPPLET_DBG_OWNERSHIP` census, which cannot tell such a
    // `Call` from any other one after the fact.
    std::size_t assign_leg_calls_ = 0;
    // #493 — deleted-use diagnostics raised while lowering the body of
    // a template-instance member, keyed by that member. Emitted at the
    // end of `lower()` only for members reachable from the entry point.
    // See `report_lowering_error`.
    struct DeferredDiag {
        DiagnosticLocation loc;
        std::string msg;
    };
    // docs/design/on-use-units.md — every deferred report, keyed by the
    // unit it belongs to (`file_deferred`); the filing order of the keys
    // keeps a non-function / non-global unit's emission deterministic.
    std::unordered_map<UnitKey, std::vector<DeferredDiag>, UnitKeyHash>
        unit_diags_;
    std::vector<UnitKey> unit_diag_order_;
    // #1700 — the `static_assert`s written in on-use bodies: the index in
    // `Module::static_asserts` (ascending) and the unit it belongs to.
    std::vector<std::pair<std::size_t, UnitKey>> static_assert_units_;
    // The explicit context `UnitScope` sets (None: the body of
    // `current_fn_`) and the use edges both ways.
    UnitKey unit_override_;
    // #2243 — the default arguments some call site lowered, and the IR of
    // those `check_unlowered_default_args` lowered on its own (kept as
    // reach roots, never added to the module), with their scratch frames.
    std::unordered_set<UnitKey, UnitKeyHash> defargs_lowered_;
    struct DefaultArgCheck {
        std::unique_ptr<Function> frame;   // body: the lowered argument
        UnitKey unit;                      // its canonical unit
    };
    std::vector<DefaultArgCheck> defarg_checks_;
    std::unordered_map<UnitKey, std::vector<UnitKey>, UnitKeyHash> unit_uses_;
    std::unordered_map<UnitKey, std::vector<UnitKey>, UnitKeyHash> unit_used_by_;
    // `from_instance`'s index: every declaration node of every registry
    // tree, and how many registry entries it has seen.
    mutable std::unordered_set<const Node*> instance_decl_nodes_;
    // The ROOT declaration of each registry tree (a member template's
    // instance is its own unit, never part of the class body around it).
    mutable std::unordered_set<const Node*> instance_root_nodes_;
    bool is_instance_root(const Node* decl_ast) const {
        from_instance(decl_ast);   // refreshes the index
        return decl_ast && instance_root_nodes_.count(decl_ast) != 0;
    }
    mutable std::size_t instance_nodes_upto_ = 0;
    // C11 / P2748 — dedupe "return reference to temporary /
    // local" diagnostic per ReturnStmt across lowering passes.
    NodeKeySet returns_to_temp_reported_;
    // Namespace-scope variables (`std::cout` etc.). Keyed by the
    // Declaration so qualified-name / name-ref lookups can find the
    // associated `GlobalVar` and emit `IrKind::GlobalRef`. The
    // GlobalVar itself lives in `module_->globals`.
    std::unordered_map<const Declaration*, GlobalVar*> global_var_map_;
    // #3191 — [basic.start.dynamic]/1,3: an in-class definition of a
    // static data member (`static inline L t{};`) is DEFINED where the
    // class body declares it, so it is initialised in that order with the
    // namespace-scope definitions around it. Keyed by the member's
    // in-class VarDecl: the `module_->globals` index the namespace walk
    // had reached at the class (insert before it), then a walk sequence
    // number (source order among members at the same index). Filled by
    // `collect_globals`, consumed by `collect_static_data_members`.
    std::unordered_map<const Node*, std::pair<std::size_t, std::size_t>>
        in_class_static_pos_;
    // Declaring scope for lazily discovered constexpr member initializers.
    std::unordered_map<const GlobalVar*, Scope*> constexpr_member_scopes_;
    // #2940 — a static data member's initializer is in the scope of its
    // class ([class.static.data]/3), so the class's private constructors
    // are accessible there (`S S::inst(3);` beside a private `S(int)`).
    // The ACCESS context of each such global's initializer; name lookup
    // still runs in `current_scope_`.
    std::unordered_map<const GlobalVar*, const Scope*> static_member_access_scopes_;
    // #2940 — the ACCESS context of code lowered away from where it is
    // written: a default argument at a call site is judged from the
    // function that declares it ([dcl.fct.default]/5), a static data
    // member's initializer from its class. It applies only while
    // `current_fn_` and `current_scope_` are still the ones it was set
    // under — a body lowered meanwhile is its own context. A null
    // `access` means the context is unknown: nothing is judged.
    struct AccessContext {
        bool active = false;
        const Function* fn = nullptr;
        const Scope* scope = nullptr;
        const Scope* access = nullptr;
    };
    AccessContext access_context_;
    // Is the code lowered now written at another place than `current_scope_`?
    bool written_elsewhere() const {
        return access_context_.active && access_context_.fn == current_fn_ && access_context_.scope == current_scope_;
    }
    // The scope whose access the code lowered now has; null: not known.
    const Scope* access_scope() const { return written_elsewhere() ? access_context_.access : current_scope_; }
    struct AccessContextScope {
        Lowerer& l;
        AccessContext saved;
        AccessContextScope(Lowerer& lw, const Scope* access)
            : l(lw), saved(lw.access_context_) {
            l.access_context_ = {true, l.current_fn_, l.current_scope_, access};
        }
        ~AccessContextScope() { l.access_context_ = saved; }
        AccessContextScope(const AccessContextScope&) = delete;
        AccessContextScope& operator=(const AccessContextScope&) = delete;
    };

    struct BodyJob {
        Function* fn;
        const Node* fn_ast;
        Class* owning;
    };
    std::vector<BodyJob> pending_bodies_;
    // #2994 — the implicit (or `= default`ed) default constructors whose
    // body is still missing a subobject's constructor-TEMPLATE
    // specialisation (`template_default_subobjects`), in synthesis order,
    // until `complete_pending_default_ctors` finds them odr-used; and the
    // ones that pass hands back to `synthesize_implicit_constructors` to
    // rebuild.
    std::vector<std::pair<Class*, Function*>> pending_default_ctors_;
    std::unordered_map<const Class*, Function*> rebuild_default_ctors_;
    // #2963 — the moves that call a template, the same way.
    struct PendingMove {
        Class* cls;
        Function* function;
        bool assign;
    };
    std::vector<PendingMove> pending_moves_;
    std::vector<PendingMove> rebuild_moves_;
    std::map<std::tuple<const Class*, bool, bool>, MovedByTemplate> moved_by_template_;
    // #1092 — high-water mark of `pending_bodies_` entries already
    // lowered, so `lower_bodies()` can be RESUMED after the global /
    // member initializer passes queue late ctor-template bodies.
    std::size_t bodies_lowered_upto_ = 0;

    // Per-Block stacks of destructible locals — one frame per
    // enclosing block being lowered. `lower_block` pushes an empty
    // frame on entry, pops on exit and appends scope-exit dtor calls.
    // `lower_var_decl` registers class-typed locals into the topmost
    // frame. `lower_return` walks the whole stack innermost-first to
    // emit dtor calls for every live local before the actual return.
    std::vector<std::vector<Variable*>> block_locals_;
    // A namespace-scope initializer's full-expression is being lowered
    // (`lower_global_initializers`): `commit_temp` registers its
    // `Module::init_temps` slots with the open frame, so their
    // destructors become `GlobalVar::init_cleanup` ([class.temporary]/4).
    bool ginit_full_expr_ = false;
    // #1149 — one entry per try-block whose BODY is being lowered,
    // holding the `block_locals_` depth at its start; see
    // `operand_scope_ends_in_innermost_try`.
    std::vector<std::size_t> try_body_frames_;
    // #2937 — every handler's parameter (`catch (M m)`), with the
    // `block_locals_` depth of the handler's scope and the
    // exception-declaration it was built from (so a freed and re-used
    // `Variable` address never answers). Read by the implicit-move
    // predicate: such a parameter is an automatic object no frame of
    // `block_locals_` holds (the runtime destroys it).
    std::unordered_map<const Variable*, std::pair<std::size_t, const Node*>>
        handler_var_depth_;
    bool is_handler_var(const Variable* v) const {
        auto it = handler_var_depth_.find(v);
        return it != handler_var_depth_.end() && v
            && v->ast_back == it->second.second;
    }

    // (#696) Slots a constructor-call statement was actually emitted
    // for, keyed by the owning local and its flat element index.
    // Written by `mark_ctor_progress`, read by `guard_ctor_progress`
    // at scope close — a slot missing here keeps the old
    // unconditional destruction.
    std::set<std::pair<const Variable*, std::size_t>> ctor_progress_slots_;
    // The array of a list → the temporaries of its elements' initializers.
    std::unordered_map<const Variable*, std::vector<Variable*>> list_element_temps_;

    // (#495) Folded `initializer_list` constants: the InitList copy
    // `substitute_constexpr_locals` spliced into a `static_assert`
    // condition → the constexpr local it came from. Keys point into
    // the transient condition clone, so the map is cleared at the top
    // of every `substitute_constexpr_locals` call and is only read
    // during the `lower_expr` of that same clone.
    std::unordered_map<const Node*, const Declaration*> il_subst_decl_;

    // (#495) One hidden global backing array per folded IL constant,
    // so every `begin()` / `end()` of one variable shares an array
    // and their difference and ordering stay meaningful. Outlives
    // `il_subst_decl_` — the GlobalVar it points at is owned by
    // `module_->globals`.
    std::unordered_map<const Declaration*, GlobalVar*> il_const_backing_;

    // The same for a constexpr local array named in a `static_assert`: the
    // object its name means there (null: its list has no constant value).
    // Read only while the condition is lowered (`in_static_assert_`).
    std::unordered_map<const Declaration*, GlobalVar*> const_local_arrays_;
    bool in_static_assert_ = false;
    GlobalVar* const_local_array(const Declaration& d,
                                 std::unordered_set<const Declaration*>& in_progress);

    // Bumped each time `make_materialize` synthesises a temp Variable.
    // Per-function counter so temp names like `__tmp_3` are unique
    // within a function; collisions across functions are fine since
    // names are diagnostic-only at this point.
    std::size_t temp_counter_ = 0;

    // #776 — negative cache for `convert_arg_via_ctor`'s constructor-
    // template fallback: (target class, argument type) pairs whose
    // deduce-and-instantiate attempt already came back empty. The same
    // pair recurs at every call site in the program and each retry
    // costs a full deduction, so without this the fallback made
    // std-heavy programs ~50% slower. Only MISSES are cached: a hit
    // materialises a real ctor that `pick_constructor` finds by itself
    // from then on. Types are interned, so pointer identity is the
    // right key.
    struct CtorTmplConvKey {
        const Class* cls = nullptr;
        const Type* arg = nullptr;
        bool operator==(const CtorTmplConvKey& o) const {
            return cls == o.cls && arg == o.arg;
        }
    };
    struct CtorTmplConvKeyHash {
        std::size_t operator()(const CtorTmplConvKey& k) const {
            return std::hash<const void*>{}(k.cls)
                 ^ (std::hash<const void*>{}(k.arg) << 1);
        }
    };
    std::unordered_set<CtorTmplConvKey, CtorTmplConvKeyHash>
        ctor_tmpl_conv_misses_;
    // #1940 — the cacheability test of a miss (lower_call.cpp).
    bool ctor_tmpl_source_denotes(const Node& src, TypePtr t);
    // #2067 round 3 — how many candidates the ctor-template selector's
    // VALUE-CATEGORY viability step (an `X&&` parameter that is not a
    // forwarding reference never binds an lvalue argument) has refused
    // so far. A miss that step caused is a fact about the argument's
    // CATEGORY at one site, not about the (class, argument-type) pair
    // the cache above is keyed by, so `convert_arg_via_ctor` does not
    // cache it: `return r;` (an lvalue name before round 3's
    // implicit-move fix) poisoned every later `W<B> a = std::move(d);`
    // of the same pair, which then got no candidate at all.
    std::size_t ctor_tmpl_category_refusals_ = 0;

    // Innermost-last stack of `break` targets, one entry per enclosing
    // breakable construct in the function being lowered. A LOOP pushes
    // an empty string_view (its `break` stays `IrKind::Break`, which
    // the interpreter's FLoop frame catches); a SWITCH pushes its
    // `__switch_end_K` label, because a switch is lowered as a plain
    // Block and has no FLoop frame to catch a `Break` — so a `break`
    // directly inside it must become a `Goto` to that label instead.
    // Only the innermost entry is ever consulted, which is exactly
    // [stmt.break]/1 ("the nearest enclosing iteration OR switch").
    // `continue` always targets the nearest enclosing LOOP, and
    // `IrKind::Continue` propagates through the switch's Block frame
    // untouched — see `continue_ctx_` for the one loop whose
    // `continue` is a Goto.
    std::vector<std::string_view> break_ctx_;

    // Innermost-last stack of `continue` targets, one entry per
    // enclosing LOOP (a switch pushes nothing: [stmt.cont]/1 names the
    // nearest iteration statement). A loop pushes an empty string_view
    // (`IrKind::Continue`, caught by its FLoop frame); the one
    // exception is a `for` whose condition is a DECLARATION (#2834),
    // lowered as `while (true) { T k = e; if (!k) break; body;
    // step: iter; }` so that `k` outlives the iteration-expression
    // ([stmt.for]/1) — its `continue` must reach `step`, the label
    // it pushes, not the loop head.
    std::vector<std::string_view> continue_ctx_;

    // lower_suspend.cpp. The full-expression of the suspensions lowered in
    // the current statement (empty: none); the statement of a protocol that
    // leaves its suspensions to the enclosing one; how the temporaries of each
    // full-expression of the body end; whether the body asks for one.
    std::string_view suspend_group_;
    // The unwind cleanup of the array that the statement's initialization
    // store builds in the coroutine frame (`lower_init_store`), which
    // `lower_expr_stmt` puts around the full-expression.
    IrNodePtr built_array_ends_;
    const Node* unsplit_stmt_ = nullptr;
    std::unordered_map<std::string_view, IrNodePtr> suspend_ends_;
    bool suspend_marks_ = false;
    int suspend_labels_ = 0;

    // Bumped per lowered `switch`, so the labels of two switches in
    // one function (or a nested switch) never collide.
    int switch_counter_ = 0;

    // `case` / `default` labels that are NOT direct children of their
    // switch body — a case buried in an inner block or loop (Duff's
    // device, #587). `lower_switch` collects them in pass 1 and parks
    // the label name it minted for each one here; `lower_stmt` reads
    // the entry back when it later walks into the nesting statement
    // and emits an `IrKind::Label` instead of the "unsupported
    // statement kind" Placeholder. Each `lower_switch` erases the
    // entries IT parked once its pass 3 is done (#674), so no stale
    // `const Node*` key outlives the switch that made it — but it
    // erases only its own: an enclosing switch's entries must survive
    // the inner switch nested in its body, so this is never `clear()`d
    // wholesale.
    std::unordered_map<const Node*, std::string_view> nested_case_labels_;

    // Re-entry guard for `try_lower_udl`: while the literal operand of
    // `operator""_kg(...)` is being lowered, the literal node itself is
    // parked here so the recursive `lower_expr` yields the plain
    // constant instead of expanding the same UDL again.
    const Node* udl_expanding_ = nullptr;
};

}  // namespace detail
}  // namespace ir
