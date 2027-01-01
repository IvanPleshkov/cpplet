#pragma once

#include "semantics/substitute.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_set>
#include <vector>

class SymbolTable;
struct Node;
struct Scope;
struct Declaration;
class InstanceRegistry;

// Expression type inference and template-argument deduction — the
// helpers `resolve_overloads`/`pick_best` (overload.h) call to turn a
// call's arguments into a `SubstitutionMap` before constraints are
// checked and the body is instantiated, plus the two partial-ordering
// predicates the picker uses as tie-breaks. Subsystem map:
// docs/maps/resolve.md.

// Infer the type of `expr` in `scope`. Returns a freshly-allocated
// AST subtree (BuiltinType for literals, deep-copy of the Decl's
// type slot for NameRefs, the TemplateId itself for TemplateIds).
// Returns nullptr for expressions whose type we can't (yet) infer.
//
// `registry` (#731, optional): when provided, the MemberAccess
// receiver lookup falls back to a STRUCTURAL match against the
// instance registry after every string-key spelling missed. A
// receiver whose declared type omits defaulted template args
// (`vector<unique_ptr<Leaf>>`) can never be spelled into the
// registered key (`vector<unique_ptr<Leaf, default_delete<Leaf>>,
// allocator<...>>`) — the defaults are dependent and require
// substitution — so string reconstruction is a dead end; the
// registry's own arg trees are compared instead, modulo trailing
// defaults. Passing nullptr keeps the historical string-only
// behaviour.
// w12-r2 — the engine behind `value_category::
// ternary_arms_provably_differ_in_type` (installed by compiler.cpp):
// true iff the conditional `ternary`'s two result arms have PROVABLY
// different types, cv and references aside. Asked only of non-class
// types — a class arm may convert to an lvalue reference to the other
// arm's type ([expr.cond]/4.1: `c ? derived : base` IS an lvalue), so a
// class on either side answers "not provably different".
bool ternary_arm_types_provably_differ(const Node& ternary, SymbolTable& st);

// A name copied out of a template was looked up where it is written: is `n`
// pinned to a namespace's variable, so that `found`, the answer of lookup from
// `scope`, the place of the copy, is not what it names?
bool names_variable_of_its_definition(const Node& n, const Declaration& found,
                                      const Scope* scope);

NodePtr infer_type(const Node& expr,
                    SymbolTable& st,
                    const Scope* scope,
                    const InstanceRegistry* registry = nullptr);

// While one is alive, `infer_type` answers a name that a capture list declares
// with the type of what it captures.
struct ReadThroughCaptures {
    ReadThroughCaptures();
    ~ReadThroughCaptures();
};

// `std::initializer_list<E>` for a non-empty braced list, `E` being its
// first element's type; null when that is not known yet. `infer_type` of a
// ONE-element list is the element's type instead (`auto p{x}`): a caller
// that knows the list copy-initialises a placeholder asks here.
NodePtr infer_initializer_list_type(const Node& list, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry = nullptr);

// wave d20 F13 — the class (or class-template instance, or a class
// nested in one: `V<int>::it`, through `V<int>::iterator`) a written
// type names, read through its aliases AND its wrappers (cv, pointer,
// reference are stripped — a caller asking for IDENTITY must check the
// shape itself). Null when it names no class or cannot be resolved.
const Declaration* class_declaration_of_type(const Node& t, SymbolTable& st,
                                             const Scope* scope,
                                             const InstanceRegistry* registry);

// #731 — an `auto` / `decltype(auto)` anchor under a Reference /
// Qualified / Pointer wrapper chain: a type that carries no information
// yet (an undeduced return read back as an expression's type).
bool type_contains_auto_anchor(const Node& t);
// Does `n` name a variable without a type yet: `auto r = f(a);` where the return type of `f` is waited for?
bool names_undeduced_variable(const Node& n);

// Is a `decltype` or an `auto` in the type that nothing has replaced? In the body of a generic lambda
// the type of `decltype(a) v` is not there before the call.
bool type_awaits_arguments(const Node& type, SymbolTable& st, const Scope* scope, int depth = 0);

// The pointer to function a captureless closure of the type `type` converts to; null for any other
// type, and for a generic closure.
NodePtr closure_pointer_type(const Node& type, const Node& src, SymbolTable& st, const Scope* scope,
                             const InstanceRegistry* registry);

// The type of the function `function` declares, or null; `at` gives the locations.
NodePtr function_type_of(const Declaration& function, const Node& at);

// #2678 r5 / #2760 — a type that is still the bare NAME of a class
// template (under any reference / cv wrapper): a placeholder for a
// deduced class type ([dcl.type.class.deduct]/1) that `apply_ctad` has
// not replaced yet — `B b(3);`'s slot, `std::pair{1, 2}`'s callee. Not
// a type: a reader that answers from it must wait for the deduction.
bool type_is_pending_ctad_name(const Node& t);

// The variable whose declared type `decltype(v)` / `decltype((v))` reads, `v` a
// name, qualified or not (`ns::v`, `C::v`); null for any other operand.
const Declaration* decltype_named_variable(const Node& decltype_expr);

// The class `cls` as a type: its name, for an instance of a class template with the
// arguments ([temp.local]/1). #2257: a name spelling the registry key hides them from the
// deduction of `C<T>`, from the associated types of ADL and from `types_equal`.
NodePtr named_class(const Declaration& cls, const Node& at);

// The lexical `this` pointer, including the enclosing member's cv.
// Also used to type a lambda's captured `this` before body rewriting.
NodePtr infer_this_type(const Node& source, const Scope* scope);

// #2509 — what `!x` is, when no user `operator!` is pinned on it:
//   Builtin              the built-in, provably well-formed: `bool`;
//   BuiltinIfWellFormed  no user `operator!` can be selected, so `!x` is
//                        the built-in — `bool` ([expr.unary.op]/9) — IF it
//                        is well-formed, which is not decided (a class
//                        whose contextual conversion needs [over.match.best]);
//   IllFormed            provably ill-formed (a scoped enumeration, a class
//                        with no conversion function that could be a
//                        candidate — and no `operator!` that could take it);
//   Undecided            nothing known (a user `operator!` may be selected).
// `t` is the operand's inferred type (null: Undecided); `operand` the
// operand expression, `loc_src` the `!` node. deduce_operators.cpp has the rules;
// infer_type types both Builtin answers as `bool`, and the expression-
// SFINAE oracle (constraint.cpp) prunes on IllFormed alone.
enum class LogicalNotVerdict { Builtin, BuiltinIfWellFormed, IllFormed, Undecided };

// w118 r7 / #2509 — could a non-member operator function `op` taking `n`
// arguments be declared ANYWHERE in the TU (namespace or block scope, a
// template, a friend — hidden ones included)? Over-approximates both halves
// of [over.match.oper]/3.2's non-member set for a caller with no scope to
// look up from: false PROVES that set empty.
bool tu_may_declare_nonmember_operator(const SymbolTable& st,
                                       std::string_view op, std::size_t n);
// A class (or a base of it) whose body still holds an `operator` name the
// parser did not fold into a member declaration (#2531, #2530): its
// operator / conversion-function member set is not known. Shared by the
// `!` verdict and the object-call verdict (#2790, overload_selection.cpp).
bool class_has_unfolded_operator_member(const Declaration* cls);
// `definition_point` (#2537): `operator_candidates`' — the expression-
// SFINAE oracle passes the requirement's own `!` node.
LogicalNotVerdict logical_not_verdict(const Node* t, const Node& operand,
                                      const Node& loc_src, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry,
                                      const Node* definition_point = nullptr);

// The type of a `[*this]` capture's closure member ([expr.prim.lambda.
// capture]/10: the type of `*this`): `object` (the class, as the caller
// spells it) made `const` when `infer_this_type(source, scope)` — the
// enclosing member function's `this` — points to const. A copy taken in
// a const member function is a `const T`, mutable lambda or not; every
// reader of the copy's cv (infer_type's `[*this]` arm, expr_object_cv,
// the lowering's receiver-const probe) reads it from this one type.
// The two builders of the field — bind_capture_types (the primary
// closure) and instantiate_closures.cpp (a per-instance closure) — both call it.
NodePtr star_this_capture_type(NodePtr object, const Node& source, const Scope* scope);

// #2076 — the DATA MEMBER a member access `a.m` / `p->m` names: its
// pin when the resolver set one, otherwise the declaration the class
// lookup of `infer_type`'s MemberAccess arm finds (the ONE lookup the
// access's type comes from). Null for a member function, an unresolved
// receiver or a dependent name. The receiver readers of overload_calls.cpp
// read a field's cv / reference / `mutable` facts through it.
const Declaration* member_access_field_decl(
    const Node& member_access, SymbolTable& st, const Scope* scope,
    const InstanceRegistry* registry = nullptr);

// w62 — the ONE producer of an OPERAND's type for overload resolution:
// `infer_type`, then an operand spelled through an ALIAS TEMPLATE
// (`IndexType` = `conditional_t<…, long, Bound>`) reduced to the type it
// names ([temp.alias]/2) by `reduce_inferred_operand_type`. Every reader
// of an operator site's operand type (`infer_type_memo`: the class /
// enum classifiers, `try_member_operator`, ADL's associated entities)
// and both rankers (`pick_best`'s per-call-site argument types,
// `rank_args_vec`, `rank_template_candidate`) take it from here, so
// none of them reads `long` as a class. A member alias is reduced only
// as the operand's WHOLE type naming a fundamental or pinned type (w118
// r3, `arr<long>::type`); nested in a template argument it is NOT —
// reducing it re-keys deduction away from the instance filed as written.
NodePtr infer_operand_type(const Node& expr,
                           SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry = nullptr);

// time7 — the OPERAND-TYPE memo of one operator site. `resolve_operator`
// asks its operand classifiers (`operand_provably_non_class` in the walk,
// `try_member_operator`, `operand_is_class_typed`, `operand_is_enum_typed`,
// `associated_entities`) for the type of the SAME operand five to eight
// times per operator per round, each a full `infer_type` (lookup + deep
// copy) — 15 % of a src/compiler.cpp resolve round. While a scope is
// alive `infer_type_memo` remembers each answer per (node SERIAL — never
// an address — scope, registry) and lends the tree, owned by the memo.
//
// `infer_type` only READS the AST, the symbol table and the registry (it
// writes fresh nodes only), so its answer changes only when one of those
// does: the operator site calls `operand_type_memo_invalidate()` after
// every step that can instantiate or pin (`try_member_operator`,
// `pick_best`, `materialise_pick`, …), and the memo is consulted only
// while no canonical reduction / alias / member expansion is running
// (`canonical::spell_state_quiescent`), and an answer is stored only when
// computing it raised no spelling side effect. A scope belongs to ONE
// operator site (the node): a nested scope for the SAME site (the walk's
// built-in precheck, then `resolve_operator`) shares it; one for another
// site (a walk nested inside an instantiation) gets its own and restores
// the outer one when it closes, so no site sees another's answers.
// CPPLET_INFER_MEMO_VERIFY=1 recomputes every hit and aborts on a
// disagreement.
class OperandTypeMemoScope {
public:
    explicit OperandTypeMemoScope(const Node& site);
    ~OperandTypeMemoScope();
    OperandTypeMemoScope(const OperandTypeMemoScope&) = delete;
    OperandTypeMemoScope& operator=(const OperandTypeMemoScope&) = delete;

private:
    bool owner_ = false;
};

// RAII: hide the current memo (if any) for the scope's lifetime — the
// ranking / instantiation steps an operator site calls run in contexts of
// their own and must never be served (or fill) the site's answers. The
// entries stay alive, so a tree the memo lent out stays valid.
class OperandTypeMemoSuspend {
public:
    OperandTypeMemoSuspend();
    ~OperandTypeMemoSuspend();
    OperandTypeMemoSuspend(const OperandTypeMemoSuspend&) = delete;
    OperandTypeMemoSuspend& operator=(const OperandTypeMemoSuspend&) = delete;

private:
    void* prev_;
};

// Forget every remembered answer (a step that can change `infer_type`'s
// inputs ran). A no-op without a scope.
void operand_type_memo_invalidate();

// `infer_type(expr, st, scope, registry)`, through the memo when one is
// alive and usable. The returned tree is borrowed: from `hold` (always
// set when the memo is not used) or from the memo (valid until the next
// invalidation or the scope's end — so the caller must not keep it
// across a step that invalidates).
const Node* infer_type_memo(const Node& expr, SymbolTable& st,
                            const Scope* scope,
                            const InstanceRegistry* registry,
                            NodePtr& hold);

// #1203 — the ONE authority for "what type does this `decltype(expr)`
// denote". Takes the `DecltypeExpr` NODE (parentheses included: they
// change the answer) and returns a freshly built type node, or null
// when the operand cannot be typed here — `decltype(auto)`, an operand
// whose type is still an `auto` placeholder, or a shape nothing can
// resolve.
//
// It composes the three pieces the answer needs, each of which already
// existed but was re-implemented, and differently, at every consumer:
//   * `infer_type` on the paren-peeled operand (plus the `resolved_decl`
//     fallback the SCOPE-LESS callers need);
//   * `unique_callee_return_type` for `decltype(f())`, whose CallExpr
//     never carries an overload-resolution pin;
//   * `apply_decltype_category` for [dcl.type.decltype]/1's category
//     rule (entity -> declared type, lvalue -> `T&`, xvalue -> `T&&`,
//     prvalue -> `T`), which also STAMPS the synthesised reference's
//     `punct_id`.
//
// Two consumers must agree here or a program silently runs the wrong
// code: the registry KEY spelled for a `decltype` template argument
// (`try_reduce_decltype_arg`, instantiate_aliases.cpp) and the IR TYPE the
// lowerer gives the same spelling (`lower_type.cpp`). When they
// disagreed, `bump<decltype(a)>` and `bump<decltype(b)>` over an `int`
// and a `double` shared one key — one body, one `static`, one counter.
//
// `scope` may be null; the pinned `resolved_decl` answers then.
// c6f4 — the alias peel `infer_type` uses (`peel_alias_by_name`):
// follows a type spelling through its alias chain — the node's own
// pin first, then name lookup, member-type paths through the named
// class's (instance) scope — to the shape it stands for. Never peels
// pointer / reference / cv wrappers. Returns `t` itself when it is
// not an alias, null for a null `t`.
const Node* peel_type_alias_chain(const Node* t, SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry);

// The base of the class `type_node` that is a specialization of the class template
// `owner_name`, as its template-id: `Base<int>` of `D` with `struct D : Base<int>`.
// Null when it is not reachable. `storage` keeps what an alias template stands for.
const Node* owner_base_specialization(const Node* type_node, std::string_view owner_name,
                                      SymbolTable& st, const Scope* scope,
                                      const InstanceRegistry* registry, int depth,
                                      std::vector<NodePtr>& storage);

// #3031 — [dcl.constexpr]/10: "A constexpr specifier used in an object
// declaration declares the object as const." The `const` is carried on
// the declaration (`Declaration::is_constexpr`), not in its type slot
// (nor in a deduced `auto` slot), so every reader of a NAMED variable's
// type — `infer_type`'s NameRef / QualifiedName arms (overload ranking,
// template deduction, `&v`, a conditional's arms) and `decltype(v)` —
// passes the slot through here: `ty` gains a top-level `const` when `d`
// is a constexpr variable whose type is not a reference (a reference is
// not an object, and its referent does not become const) and is not
// const already. Anything else is left as it is.
void qualify_constexpr_object(NodePtr& ty, const Declaration& d,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry);

// The cv of an array type is its elements' ([dcl.array]/6): `const A` over
// `using A = int[2];` is `const int[2]`, whose decay keeps the `const`. Null
// unless `type` is a cv written over a type that names an array.
NodePtr array_with_element_cv(const Node& type, SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry = nullptr);

// [dcl.fct]/5: `ty`, the DECLARED type of `d`, becomes "pointer to T"
// when `d` is a function parameter declared with the type "array of
// T" (and "pointer to F" for a function type F), read through cv and
// aliases (a cv on an alias of an array type is the element's). A
// reference to an array is not adjusted. True when it was.
bool adjust_array_parameter_type(NodePtr& ty, const Declaration& d,
                                 SymbolTable& st, const Scope* scope,
                                 const InstanceRegistry* registry);

// #3160 — [dcl.fct]/5 on a WRITTEN parameter type node, for the call
// deduction and the template-candidate ranking: `T a[3]` / `T a[]` is
// `T*` and `R g(A)` is `R (*)(A)`. An owned `PointerType`, or null when
// `written` is neither an ArrayType nor a FunctionType at its top (a
// reference to an array keeps its array). An alias template is looked
// through, and names a reference, too.
NodePtr adjusted_parameter_pattern(const Node& written);

// The same of a type after the substitution, seen through its aliases: `R::fn` for `using fn = int(int);`
// becomes `int (*)(int)`, any other type stays.
void adjust_parameter_type(NodePtr& type, SymbolTable& st, const Scope* scope);

// The alias TEMPLATE a TemplateId head names, or null — the head
// resolution `deduce_pattern`'s alias-template arm reads.
const Declaration* alias_template_head_decl(const Node& tid);

// Substitute an alias-template-id's written arguments into its target.
// An owned result; null when the argument shape cannot be expanded.
NodePtr expand_alias_template_pattern(const Node& pattern,
                                      const Declaration& alias_decl);

// Identity of the standard class template, independent of its spelling.
bool is_std_initializer_list_template(const Declaration* decl,
                                      const SymbolTable& st);

// The type of the variable a variable template's `tid` names; null for any
// other template-id and while it is not known (deduce_names.cpp).
NodePtr variable_template_specialization_type(const Node& tid, SymbolTable& st,
                                              const Scope* scope,
                                              const InstanceRegistry* registry);

// The object of `mk<int>(1)`, with a variable template `mk`, or of `mk<int>.f`: asks for the class of the variable where it is
// a specialization that is not made. True while it waits (deduce_names.cpp).
bool waits_for_class_of_variable(const Node& object, SymbolTable& st, const Scope* scope);

// While one is alive the answers of `infer_decltype_type` are kept: a question about a
// specialization asks for the type of one `decltype` thousands of times, and makes no class, binds
// no name between them. An answer that was cut short is not kept, nor any beyond the next instance.
class DecltypeAnswersKept {
public:
    DecltypeAnswersKept();
    ~DecltypeAnswersKept();
    DecltypeAnswersKept(const DecltypeAnswersKept&) = delete;
    DecltypeAnswersKept& operator=(const DecltypeAnswersKept&) = delete;
    static unsigned long question();   // a number of the outermost one alive; 0 without one
};
// While one is alive the type of an `auto` variable is read from its initializer once: the resolver has been through
// that expression, and until it comes back to the function nothing binds a name in it. The outermost one keeps.
class AutoTypesKept {
public:
    AutoTypesKept();
    ~AutoTypesKept();
    AutoTypesKept(const AutoTypesKept&) = delete;
    AutoTypesKept& operator=(const AutoTypesKept&) = delete;
    static void initializer_resolved(const Node& variable);
};
// While one is alive the type of a function does not say what the condition of its `noexcept(condition)` is: for a
// function that is called, whose parameters are asked. The condition can ask again what is being asked (`swap` of a
// pair asks whether its parts can be swapped), and an answer that was cut short for that is not kept.
class ExceptionSpecsNotAsked {
public:
    ExceptionSpecsNotAsked();
    ~ExceptionSpecsNotAsked();
    ExceptionSpecsNotAsked(const ExceptionSpecsNotAsked&) = delete;
    ExceptionSpecsNotAsked& operator=(const ExceptionSpecsNotAsked&) = delete;
};
// While one is alive a copy of an operand has the type that is known of the operand itself.
class OperandCopies {
public:
    OperandCopies();
    // The type of each operand of `expr` is asked for once, and of the operands of a conditional among them, down the chain.
    explicit OperandCopies(const Node& expr);
    ~OperandCopies();
    OperandCopies(const OperandCopies&) = delete;
    OperandCopies& operator=(const OperandCopies&) = delete;
    void add(const Node& copy, const Node& of);
private:
    static void add_operands(const Node& expr);
    std::size_t before_;
};
// The types to which the arms of a conditional are converted ([expr.cond]/4), null for an arm that stays.
struct ArmConversions {
    std::array<NodePtr, 2> to;
    bool waits = false;   // a class that is not there yet decides
};
// What `ask` says of the conditional `e`. It is asked once while an operator is looked at that has `e` as an operand:
// the type of a conditional and its category both start with it, at each level of `a ? x : b ? y : c ? x : y`.
ArmConversions arm_conversions_once(const Node& e, SymbolTable& st, const Scope* scope,
                                    const std::function<ArmConversions()>& ask);
// Are the aliases in the answer of a `decltype` being replaced? One asked for within keeps its own.
bool decltype_answer_being_reduced();

NodePtr infer_decltype_type(const Node& decltype_expr,
                             SymbolTable& st,
                             const Scope* scope,
                             const InstanceRegistry* registry = nullptr);

// #2867 — does `operand` name, through its pin, a function PARAMETER or a local
// variable that ordinary lookup from `scope` does not reach, finding another
// declaration under that name instead? (A nested lambda's body is its own scope
// and is not looked into.)
bool names_local_hidden_from(const Node& operand, SymbolTable& st, const Scope* scope, int depth = 0);

// #2868 — is `infer_decltype_type` answering THIS specifier node right
// now, further up the stack? Its answer then needs itself, and the
// nested ask is answered "unknown": a function whose return type is
// that specifier (`decltype(f()) f()`) is no source of `f()`'s type.
bool decltype_type_in_progress(const Node& decltype_expr);

// w118 (#2136) — while one of these is alive, `infer_type` is typing an
// UNEVALUATED operand (a `decltype` operand): an UNPINNED call by name
// inside it — the receiver of `declval<S>().f(1)`, the argument of
// `E<T...>::fun(declval<T>())`, not only the outermost call — answers
// with the return type of the candidate the one unevaluated ranker
// picks (`call_expr_return_type` → `pick_unevaluated_call`), the type
// the call's later pin gives it. `infer_decltype_type` opens one; so
// does every other reader of a `decltype` operand (fold_intrinsics).
// `scope` is the operand's scope (null: a pinned callee ranks from its
// own declaration's scope). Nests; restores the outer one.
class UnevaluatedOperandScope {
public:
    explicit UnevaluatedOperandScope(const Scope* scope);
    ~UnevaluatedOperandScope();
    UnevaluatedOperandScope(const UnevaluatedOperandScope&) = delete;
    UnevaluatedOperandScope& operator=(const UnevaluatedOperandScope&) = delete;
    const Scope* scope() const { return scope_; }

private:
    const Scope* scope_;
    const UnevaluatedOperandScope* saved_;
};

// `infer_type` of `expr` as an unevaluated operand (inside its own
// `UnevaluatedOperandScope`) — for readers in other TUs, so the RAII
// object stays in this one.
// The type of the string literal `lit` itself, `const charT[N]`
// ([lex.string]/6-10), before the array-to-pointer conversion
// `infer_type` reports it after.
NodePtr string_literal_array_type(const Node& lit);
// The string literal whose array type, and lvalue, the expression `e` has: the literal,
// `(e)`, the last operand of a built-in comma ([expr.comma]/1), a conditional between two
// of one type ([expr.cond]/4). Null for any other. `infer_type` reports the decayed pointer
// for each; a comma that may still be a user's has no type there, ask that first.
const Node* string_literal_operand(const Node& e);
// #3134 — `const charT (&)[N]` when `e` is a string literal or has its type
// (`string_literal_operand`) — an lvalue of its array type ([expr.prim.literal]/1) — and
// null otherwise: the type `decltype(e)` denotes, and the one a
// reference placeholder (`auto&&`, `auto&`, `decltype(auto)`) deduces from.
NodePtr string_literal_lvalue_type(const Node& e);

NodePtr infer_unevaluated_type(const Node& expr, SymbolTable& st,
                               const Scope* scope);

// w118 r2 (#2136) — is `answer` (what `infer_decltype_type` answered
// for `decltype_expr`, null: no answer) not yet a value? Two arms.
// NO ANSWER for an unpinned call, or for a TYPE-DEPENDENT operand
// ([temp.dep.expr]/3 — a
// dependent name, or a variable / parameter declared with a dependent
// type, the `x` of a generic lambda's `auto x`): the operand is typed
// in the substituted instance, not in the pattern; a reader that
// evaluated the raw `DecltypeExpr` instead (a trait reads a non-name
// shape as "not a class") would commit a wrong answer into the
// PATTERN — `if constexpr (isc<decltype(ov(x)), int>::value)` in a
// generic lambda dropped its true branch before any instance existed.
// AN EARLY ANSWER: true
// when the operand still holds a call by name nothing has pinned (the
// unevaluated ranker answered it, see `UnevaluatedOperandScope`) AND
// the answer names a member nothing has looked up: a qualified name
// `Q::m` with neither the name nor its last component pinned. That is
// the shape the ranker's substituted return carries when the callee is
// a function template whose return type is a dependent qualified name
// — `template<class T> typename T::In nested(T)` answers
// `decltype(nested(Out{}))` with `Out::In` copied from the pattern's
// `T::In`, `In` never looked up (no `nested<Out>` filed yet). A
// WRITTEN `Out::In` is pinned by the resolver; this copy is not, so a
// reader that resolves a class by its pins (fold_intrinsics' traits,
// scope-less) finds no class and would answer `false` for a valid
// `__is_constructible`. Such a reader DECLINES and retries after
// resolve_overloads has pinned the call: from then on `infer_type`
// answers from the pin (the filed instance's return type) and this
// predicate is false, so the reader answers exactly as before the
// unevaluated ranker existed — the decline is never permanent.
// #2643 widens both halves of the EARLY arm. The operand may reach the
// unpinned call through a variable it names — `decltype(r)` for `auto
// r = f(2);` (the authority types `r` from its initializer) or for
// `decltype(f(2)) r;` — and the answer may carry the early spelling as
// an alias-template id the reducer could not reduce (`eit<
// __is_integral(int), double>`, the `std::enable_if_t` shape) or as
// the variable's own `decltype` slot handed back verbatim. Each is the
// same early answer, and a trait that committed it read the primary
// (`numeric_limits<decltype(r)>::digits` 0).
bool decltype_answer_not_yet_a_value(const Node& decltype_expr,
                                     const Node* answer);

// #2729 — is `decltype_expr` a DEPENDENT TYPE ([temp.dep.type]/10:
// `decltype(e)` with a type-dependent `e`)? The operand test is the one
// `decltype_answer_not_yet_a_value` asks: a dependent name in it, an
// id-expression naming a variable / parameter / member whose declared
// type is dependent, or a variable declared with a placeholder type
// whose initializer is type-dependent ([temp.dep.expr]/3.3, `auto x =
// u;` for `U u`). `mark_dependent_names` stamps the answer into the
// node's `is_dependent`, so every reader that walks a type for the
// flag — a trait fold's bail, a key's dependence gate, an alias fold —
// sees a `decltype` nested in a template-id the way it sees `T`.
// `st` (optional) lets a dependent name that is a non-type template
// parameter of a concrete type (`N` of `template<int N>`) read as
// value-dependent only; without it every dependent name counts.
bool decltype_is_type_dependent(const Node& decltype_expr,
                                const SymbolTable* st = nullptr);

// Is `d` declared in a template, or in a closure of one? A variable that is not depends on
// nothing ([temp.dep.type]), whatever names its initializer declares itself, as
// `[]<class A>(A) {}` does. True when nothing is known.
bool declared_in_template(const Declaration& d);

// The ALIAS that a type node names by identity (w41): the node can be a copy,
// carried out of the scope it was written in, to a place where the same text
// names something else or nothing.
const Declaration* alias_pin(const Node& type);

// Whether a type means the same in every instance of the class template whose
// pattern it is written in: `using reference = R;` does, `using reference = T&;`
// does not, and the by-name lookup reaches the instance's.
bool means_one_type(const Node& type, int depth = 0);

// #2729 — is `decltype_expr` type-dependent through a VARIABLE it names
// (a declared type, or an `auto` initializer, that is dependent) rather
// than only through a dependent name? Substitution replaces the names;
// the variable's pin stays the pattern's until the instance is
// re-marked, so `substitute` keeps the stamp for these.
bool decltype_dependent_through_variable(const Node& decltype_expr);

// #3247 r2 — is the expression `n`, read in a template PATTERN, type- or
// value-dependent: does it spell a dependent name (every one counts, a
// non-type template parameter's included) or name a variable whose
// declared type is dependent (`sizeof(x)` with `T x`, the `auto x` of a
// generic lambda) or deduced from a dependent initializer? The question
// `operand_is_type_dependent` answers for a `decltype` operand, asked of
// any expression. With `scope`, where `n` is written, a name that is not
// bound yet is looked up from there.
bool expr_is_dependent_in_pattern(const Node& n, const Scope* scope = nullptr);

// w118 r4 (#2136) — the type of an UNPINNED operator expression
// (`PostfixUnaryOp`, `UnaryOp`, `BinaryOp`) whose left operand is of
// class type, when its candidate set is MEMBER-ONLY: unqualified
// lookup of `operator@` from `scope` finds no non-member and ADL over
// the operands' associated entities finds none ([over.match.oper]/3).
// Then the expression IS the member call `(a).operator@(b)` /
// `(a).operator@()` / `(a).operator@(0)` and is answered as that call
// by the one member ranker. Null otherwise — a non-member candidate,
// an untyped operand, a non-class left operand, no member, no scope,
// or an equality / relational / `<=>` operator (rewritten candidates,
// [over.match.oper]/3.4) — and the caller keeps its own arms. Used by
// `infer_type` inside a `decltype` operand, where nothing pins an
// operator, and by the substituted-default rule below.
//
// #2869 — `comparison` lifts the equality / relational cut for a caller
// that has ruled the rewritten candidates out as the question (they all
// yield `bool`, `class_comparison_reading`): the written-name candidate
// the ranker selects is answered, a non-class left operand asking the
// non-member half alone.
NodePtr unevaluated_member_operator_type(const Node& expr, SymbolTable& st,
                                         const Scope* scope,
                                         const InstanceRegistry* registry,
                                         bool comparison = false);

// w118 r6 (#2136) — the return type of the `operator@` that overload
// resolution SELECTS for an unpinned operator expression over a class
// operand (`*x`, `++x`, `x--`, `a + b`, and `x[i]` — `(x).operator[](i)`,
// member-only by [over.sub]/1): the selection above, ranked by the one
// member ranker over arity, the object's cv and its value category
// against each member's cv- and ref-qualifier (`object_param_rank`).
// With no scope, the open `decltype` operand's scope is used. Null when
// nothing is SELECTED — no viable member, no single best, a mixed
// member / non-member set, an untyped operand, no scope — and then
// nobody may read a return type or a category as the selected
// operator's: a by-name first `operator@` is not a selection.
NodePtr selected_operator_return_type(const Node& expr, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry);

// The flat list `a, b, c` as the tree `(a, b), c` that it means ([expr.comma]/1), where each pair may call an
// `operator,`; null for two operands.
NodePtr nested_commas(const Node& comma);

// w118 r4 (#2136) — a function or class template parameter's DEFAULT
// argument ([temp.param]/14), substituted through the bindings
// `mapping` / `pack_mapping` hold. ONE rule for a NAMED parameter
// (`deduce_template_args`' default fallback) and an UNNAMED one
// (instantiate_values.cpp's key synthesis): the calls in its `decltype`
// operands are bound at the template's DEFINITION, the classes they
// need are requested, and a default that IS a `decltype` is answered
// from the definition scope — unless a call or operator in it may
// reach a candidate the definition scope cannot see (ADL at the point
// of instantiation, a non-member operator), in which case the default
// is substituted afresh and left exactly as written (#2141 R2). Null
// when the substitution fails.
NodePtr substitute_template_param_default(const Node& default_node,
                                          const Node& template_decl,
                                          const SubstitutionMap& mapping,
                                          const SubstitutionPackMap& pack_mapping,
                                          SymbolTable& st);

// #1635 — the comparison-category CLASS a built-in `<=>` yields
// ([expr.spaceship]/4-8): `std::partial_ordering` when the converted
// operands are floating (`partial == true`), `std::strong_ordering` for
// integral / enumeration / pointer operands. Returned as a fresh
// `std::<cat>` QualifiedName pinned (both the QualifiedName and its last
// component) to the class Declaration the program's own <compare>
// declares. Null when <compare> was not included: [expr.spaceship]/8
// makes that program ill-formed, and the answer is "no type" (loud),
// never an `int`. The ONE authority both `infer_type` (the TYPE) and
// the IR lowering of a built-in `<=>` (the VALUE) ask.
NodePtr std_comparison_category_type(SymbolTable& st, bool partial,
                                     const Node& loc_src);

// #291 / c6f4b3 — drop `infer_type`'s call-through-object memo
// (deduce_expressions.cpp, `c6f4b_object_call_memo`). Its entries hold AST, scope
// and registry POINTERS of the compilation that filled them, and its
// only other invalidation is "the SymbolTable's address changed" —
// which a second Compiler of the same process can defeat by reusing
// the stack slot. Called once per Compiler at the head of
// `run_pipeline`, beside the other process-state resets.
void reset_deduce_process_state();

// While one exists, `infer_type` remembers which calls of an object (`std::ranges::min(v)`) have no
// type yet, until an instance is filed or `pins`, the calls the walk has bound, changes: each mention
// of `auto r = std::ranges::min(v);` asks again, several times.
class UntypedObjectCalls {
public:
    explicit UntypedObjectCalls(const int& pins);
    ~UntypedObjectCalls();
    UntypedObjectCalls(const UntypedObjectCalls&) = delete;
    UntypedObjectCalls& operator=(const UntypedObjectCalls&) = delete;

private:
    const int* before_;
};

// Appends the structure of `t` to `out`: kinds, names, values and the
// declarations the names are pinned to. Equal strings, equal trees.
void append_node_shape(const Node& t, std::string& out);

// The class Declaration a TYPE node names, after peeling reference /
// cv wrappers and any alias chain: a plain / qualified name resolves
// through its `resolved_decl` (else ordinary lookup), a `TemplateId`
// through the instance-key ladder and, with a `registry`, the
// structural instance match. Null when the node does not name a class
// this TU can introspect — never a wrong pin.
//
// Exposed for the [dcl.struct.bind] member-wise walk (#1231), which
// needs the INSTANCE's own `ClassDecl` so the i-th member's declared
// type comes back already substituted (`pair<const string,
// vector<D*>>::second` -> `vector<D*>`, not `T2`).
const Declaration* class_decl_for_type(const Node& type_node,
                                        SymbolTable& st,
                                        const Scope* scope,
                                        const InstanceRegistry* registry);

// Recursive structural equality on type-shape nodes. Same-kind +
// same-payload + same-children, locations ignored. Used by deduction
// to check consistency across multiple template-param occurrences,
// and by overload resolution to filter candidates whose param types
// don't match the inferred arg types.
bool types_equal(const Node& a, const Node& b);

// D7 (docs/design/consolidation/dups.md item 7) — "are these two alias
// declarations the same declaration". ONE predicate for the two places
// that used to answer it independently: scope_builder's within-TU
// redeclaration check (#1024, structural `types_equal` on the targets)
// and merge_program's cross-TU Opaque dedup (which compared the whole
// declaration's raw SPELLING, so `using P = Cell*;` and
// `using P = ::Cell *;` were two entities). Structural, per
// [dcl.typedef]/2: same alias kind-agnostic shape, `types_equal`
// targets. A non-alias node is equivalent to nothing, including itself.
bool alias_decls_equivalent(const Node& a, const Node& b);

// [temp.deduct.call]/2 — array-to-pointer decay is suppressed when the
// parameter is a reference type, so a string-literal argument has type
// `const charT[N]` (N = code units + terminator), not the
// `const charT*` that `infer_type` always reports (the decayed pointer
// is the right answer everywhere else). Returns the un-decayed array
// type when `arg` is a string literal AND `param_type` is an
// array-reference pattern (`T (&)[N]`, cv on the element allowed, in
// either its written or substituted form); nullptr otherwise, meaning
// the caller keeps `infer_type`'s answer.
//
// Scope note: a reference to a bare (possibly cv-qualified) parameter —
// `T&`, `const T&`, `T&&` — un-decays the literal too, but in
// `adjust_arg_for_param` (deduce.cpp, #3114), which knows the
// template's own parameter names; this predicate stays the
// array-reference-pattern half. `const T&` deducing `T = charT[N]` was
// gated on cv-on-array normalisation (#353): substitute.cpp now pushes
// the `const` of `const (charT[N]) &` onto the element (#3043).
NodePtr undecayed_string_literal_arg(const Node& arg,
                                      const Node& param_type);

// What the function parameter type `param_type` of the function
// template `template_decl` (its TemplateDecl node; null for a non-
// template function) IS after alias expansion and reference collapsing
// ([dcl.ref]/6; `LRef<T>&&` with `using LRef = X&` is `T&`): not a
// reference, an lvalue reference, a FORWARDING reference
// ([temp.deduct.call]/3 — an rvalue reference to a cv-unqualified type
// parameter of THAT template, seen through aliases: `Id<T>&&`,
// `RRef<T>&&`), a plain rvalue reference — which never binds an lvalue,
// [dcl.init.ref]/5.4.4 — or Unknown (a shape the walk cannot read; no
// caller refuses on it). The one test deduction's reference arm uses.
enum class ReferenceParamKind { NotReference, LValue, RValue, Forwarding,
                                Unknown };
ReferenceParamKind reference_param_kind(const Node* template_decl,
                                        const Node& param_type);
// The same for the template whose parameters are `type_param_names`; `*fwd_param` is the
// name of the one that a forwarding reference refers to, maybe a node of `storage`.
ReferenceParamKind classify_reference_param(const Node& param_type,
                                            const std::unordered_set<std::string_view>& type_param_names,
                                            std::vector<NodePtr>& storage, const Node** fwd_param);

// Try to deduce a SubstitutionMap for `template_decl` from the
// argument list of a CallExpr. `call_args` is the `ArgList` child of
// the CallExpr. `owned_storage` keeps the synthesised type subtrees
// alive for the caller (the returned map's values point into them).
//
// Returns true on success and populates `out_mapping`. Returns
// false on any of: not a function template, parameter count
// mismatch, inconsistent deduction across multiple uses of the
// same parameter, or any parameter left undeducible.
bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           std::vector<NodePtr>& owned_storage);

// The scope that a parameter or a variable which `e` names is declared in: where an operand is that is asked about
// without a scope. Null: it names none.
const Scope* scope_of_named_variable(const Node& e);

// The composite type of two pointers ([expr.type]/4), null where there is none or it is not known.
NodePtr composite_pointer_type(const Node& t, const Node& e, SymbolTable& st, const Scope* scope,
                               const InstanceRegistry* registry);

// Pack-aware deduction. Identical to the single-map overload except
// that when the template's parameter list contains a trailing pack
// parameter (`template<typename... Args> void f(Args... args)`), the
// pack's bindings land in `out_pack_mapping[name]` as a list of
// inferred arg types. Mandatory for variadic templates; the
// single-map overload would fail at the param-count check.
//
// `ignore_non_deduced_params` turns on the [temp.deduct.call]/4 rule
// that a parameter whose type mentions no deducible template
// parameter takes no part in deduction — it is matched by ORDINARY
// implicit conversion instead, which includes a user-defined
// converting constructor. Only a caller that goes on to rank every
// position through `conversion_rank` may pass true; deduction is the
// ONLY viability filter for the IR-side constructor pickers, and
// relaxing it there lets a candidate whose non-deduced parameter is
// not even convertible stay in the running (see
// tests/unit/tree_interp/ctor_template_arithmetic_param_deduction).
// The strict mode still admits such a parameter when the argument
// PROVABLY reaches it (#3124 r2): through the `is_convertible`
// user-defined leg (`user_conversion_exists`) or the derived-to-base
// conversion — `template<class U> B(U, Z)` from `(2.5, 8)` with
// `Z(int)` (tests/unit/tree_interp/
// ctor_template_non_deduced_class_param_converts).
// `braced_non_deduced_failure`, when supplied, is a one-sided proof:
// a required binding is absent because a bare template parameter (or an
// empty initializer_list parameter) cannot deduce from a braced list,
// or an unseeded bare parameter-pack slot was given a braced list.
// Other failures, including unsupported type patterns, leave it false.
bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           SubstitutionPackMap& out_pack_mapping,
                           std::vector<NodePtr>& owned_storage,
                           bool ignore_non_deduced_params = false,
                           bool* braced_non_deduced_failure = nullptr);

// Function-template partial-ordering ([temp.func.order]). True iff
// `a` is strictly more specialised than `b` — i.e. b's parameter
// patterns can match a's parameter types (treating a's template
// type-params as opaque names), but a's patterns can NOT match b's.
//
// Both arguments must be TemplateDecl nodes whose wrapped decl is a
// FuncDef / FuncDecl. Returns false when the relation is "equally
// specialised" or "unrelated".
//
// Used by the overload picker as a tie-break among template
// candidates that all rank equally after deduction-and-synth-rank.
//
// `call_args` (B2, #1855 H3) is the number of EXPLICIT call arguments
// (the object of a member call excluded) when the ordering is for a
// function call: [temp.deduct.partial]/3.1 uses only the parameters
// that have arguments, so a defaulted trailing parameter and a
// trailing pack that receives nothing are dropped first, and /11 then
// prefers the template without a trailing pack over the one whose pack
// went unused. SIZE_MAX (the default) = not a call — [over.over]
// address-of, a deduction from a target type — and orders on the
// whole parameter list. `pack_elements_ranked` = false: the conversions to the elements of a
// pack were not compared, so two packs of references are not ordered by /9 either.
bool is_more_specialized(const Node& a, const Node& b, const target::TargetInfo& ti,
                         std::size_t call_args = SIZE_MAX, bool pack_elements_ranked = true);

// refbind S2 — true iff partial ordering PROVES the pair unordered:
// each template is at least as specialised as the other
// ([temp.deduct.partial]/10 both ways) and the /11 trailing-pack rule
// does not decide it (`g(U)` vs `g(U&&)`, `f(const U&, int = 0)` vs
// `f(const U&)` called with one argument). "Neither deduces from the
// other" (a shape the deducer cannot read) is NOT this answer. Same
// `call_args` contract as `is_more_specialized`.
bool partial_order_equivalent(const Node& a, const Node& b, const target::TargetInfo& ti,
                              std::size_t call_args = SIZE_MAX);

// [temp.func.order]/6.2: between two function templates of which neither is more
// specialized, the more constrained one is chosen only if their template parameters are
// equivalent and their parameters have the same types. False where the numbers of the
// parameters show that this is not so (`template <class U> requires C<U> f(U&&)` and
// `template <class U> f(U&&, int = 0)`).
bool constraints_may_order(const Node& a, const Node& b);

// Class-template partial-ordering ([temp.class.order]). Same
// algorithm as the function-template version but compares
// specialisation arg-patterns rather than function param-types.
//
// `a_args` / `b_args` are the spec's specialization_args
// (TemplateArgList nodes); `a_type_params` / `b_type_params` are the
// names declared by the corresponding spec's own
// TemplateParamList. Returns true iff `a` is strictly more
// specialised than `b`.
bool patterns_more_specialized(
    const std::vector<const Node*>& a_args,
    const std::unordered_set<std::string_view>& a_type_params,
    const std::vector<const Node*>& b_args,
    const std::unordered_set<std::string_view>& b_type_params, const target::TargetInfo& ti);

// #2753 — true iff each pattern list absorbs the other: the two
// partial specialisations are EQUIVALENT under deduction alone, the one
// case [temp.func.order]/6.4 hands to the associated constraints
// ([temp.spec.partial.order]/1). Same arguments as above.
bool patterns_equivalent(
    const std::vector<const Node*>& a_args,
    const std::unordered_set<std::string_view>& a_type_params,
    const std::vector<const Node*>& b_args,
    const std::unordered_set<std::string_view>& b_type_params, const target::TargetInfo& ti);

// c6-r2 (#1657) — the template-parameter list the template-template-
// parameter arm of `deduce_pattern` reads a ttp's OWN parameter list
// from ([temp.arg.template]/3 fit check: `template<class, class...>
// class Tm` never binds `Arr<class, int N>`). Set by the two callers
// that register a ttp as deducible — `deduce_template_args` (the
// per-call path, #683) and specialize.cpp's `try_match_spec_list`
// (a class partial specialisation) — for the extent of that
// deduction; nests (the previous list is restored). A ttp the
// current list does not declare is bound unchecked, as before.
class TtpParamListScope {
public:
    TtpParamListScope(const Node* template_param_list, SymbolTable* symbols);
    ~TtpParamListScope();
    TtpParamListScope(const TtpParamListScope&) = delete;
    TtpParamListScope& operator=(const TtpParamListScope&) = delete;
private:
    const Node* prev_;
    SymbolTable* prev_symbols_;   // for the type of a non-type argument
};

// Two deductions of the parameter `name` of the `TtpParamListScope` list
// agree ([temp.deduct.type]/2): one type, or one value of it (`N` from
// `A<int, 3>*` and from `A<int, 3u>*`).
bool same_deduction(std::string_view name, const Node& a, const Node& b,
                    const target::TargetInfo& ti);

// [temp.deduct.type]/17, /20: `P<I>` deduces the non-type parameter `I` only
// when its type is the type of the parameter it stands for — `template<int I>
// struct P<I>` of `template<auto V> struct P` takes neither `P<true>` nor
// `P<1L>` — and a type parameter in that type (`template<class T, T V>`) is
// deduced from it. False when the two types provably differ. `slot_params` is
// the parameter list of the template the arguments `args` name, `index` the
// argument's position; the deducing template's own list is the current
// `TtpParamListScope`.
bool match_nttp_slot_type(const Node& pattern, const Node* slot_params,
                          const std::vector<const Node*>& args, std::size_t index,
                          const std::unordered_set<std::string_view>& names,
                          SubstitutionMap& mapping, std::vector<NodePtr>& owned_storage,
                          const target::TargetInfo& ti, SubstitutionPackMap* pack_mapping);

// The two templates' patterns match each other. `template<int V> P<V>` is
// still more specialised than `template<auto V> P<V>`: `auto` is deduced from
// an `int`, not the reverse. True when each non-type parameter of `b` that
// `a` types is a placeholder one and none is the other way round.
bool nttp_types_more_specialized(const Node& a_params, const Node& a_pattern,
                                 const Node& b_params, const Node& b_pattern);

// #3268 — how many times the STRICT (partial-specialisation /
// partial-ordering) leg of `deduce_pattern` accepted a position it
// could not compare as a non-deduced WILDCARD (CB-55's qualified name,
// the alias-template fallback, #746's dependent decltype). A matcher
// that snapshots it around one match learns whether that match leaned
// on a wildcard — i.e. is not a proof that the arguments match.
long strict_wildcard_accept_count();
void add_strict_wildcard_accepts(long n);

// Pure pattern-deduction helper. Walks `pattern` against `arg`,
// binding any NameRef whose text is in `type_param_names` into
// `out_mapping`. Returns true on successful match. Used by the
// specialisation matcher and by the function-template overload
// picker.
//
// On success the new bindings in `out_mapping` reference subtrees
// owned by `owned_storage` (deep-copies of the matching arg
// fragments). Caller must keep `owned_storage` alive for as long as
// the mapping is in use.
bool deduce_pattern_public(
    const Node& pattern,
    const Node& arg,
    const std::unordered_set<std::string_view>& type_param_names,
    SubstitutionMap& out_mapping,
    std::vector<NodePtr>& owned_storage, const target::TargetInfo& ti,
    bool strict_partial_spec = false,
    SubstitutionPackMap* out_pack_mapping = nullptr,
    // The argument is an lvalue: a forwarding reference takes `A&` ([temp.deduct.call]/3).
    bool arg_is_lvalue = false);

// Is the call argument `arg`, whose inferred type is `inferred`, an lvalue?
bool arg_is_lvalue_for_deduction(const Node& arg, const Node& inferred, SymbolTable& st, const Scope* scope);

// Conversion-function template ordering uses the return type ([temp.deduct.partial]/3.2).
// `whole_function_type`: for a declaration and not for a conversion, where a reference counts: `operator T&` is more
// specialized than `operator T` ([temp.deduct.partial]/3.3).
bool conversion_template_more_specialized(const Node& a, const Node& b, const target::TargetInfo& ti,
                                          bool whole_function_type = false);

// The declaration of the bit-field that `e` names, null when it names none.
const Node* bit_field_named_by(const Node& e, SymbolTable& st, const Scope* scope, const InstanceRegistry* registry);

// Expand a reversed user spaceship with a builtin arithmetic result into
// 0 <=> (rhs <=> lhs). Null for every other shape. The caller owns the AST;
// lowering must keep it in its synthetic-node arena.
NodePtr rewrite_reversed_builtin_spaceship(const Node& expr, SymbolTable& st,
                                           const Scope* scope,
                                           const InstanceRegistry* registry = nullptr);
