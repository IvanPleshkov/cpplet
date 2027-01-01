#pragma once

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "target/target.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

class Diagnostics;
class SymbolTable;
struct Scope;
struct Instance;
class InstanceRegistry;
struct Declaration;

namespace ir {
struct Module;
class ConstantEvaluator;
}

namespace semantics {

// Attempt to fold an AST expression to a literal node — IntegerLit
// or BoolLit. Returns null when the expression isn't a fold-able
// constant (anything beyond literals + arithmetic / comparisons /
// logical / bitwise / unary on literal operands).
//
// Notes:
//   * Function calls aren't folded yet — that needs the IR backend
//     and a pipeline reorder. Pure-literal `template<int N>` args
//     are the common case and what this targets.
//   * The returned node carries the source location of `expr` so
//     diagnostics that name the folded position still point at the
//     original spelling.
NodePtr try_fold_constant(const Node& expr, const target::TargetInfo& ti);
// The same with the calls of constexpr functions overload resolution has not pinned
// (`n<int>() == 4`) and the sizes of classes; a name is looked up from `scope`. `enumerators`:
// only the value counts, so an enumerator is one too (elsewhere it keeps its name and type).
NodePtr try_fold_constant(const Node& expr, SymbolTable& st, const Scope* scope, bool enumerators = false);

// #1840 — is the operator expression `expr` (a BinaryOp / UnaryOp) a CALL
// of an operator function rather than the built-in operator? True when
// the resolver pinned it to one, and — before resolution pins anything —
// when a non-member `operator@` with a parameter of exactly an
// enumerator operand's enumeration type is declared in that enumerator's
// scope chain and viable on the operands ([over.match.oper]/3.2). A
// constant evaluator must then not compute the built-in operator.
bool operator_may_call_user_function(const Node& expr);
// Does `tree`, the copy of the initializer `written` with the arguments of a template in it, hold an
// operator of the initializer over enumeration operands that a function may answer which only the
// overload resolution finds: a template, or one that is declared after the initializer (#3253)?
// An operator of an argument stands where the argument is written.
bool holds_unproven_operator(const Node& tree, const Node& written, const target::TargetInfo& ti, SymbolTable* st);

// True for an argument that is ALREADY a literal (IntegerLit / BoolLit /
// CharLit / FloatLit): there is nothing to fold, and replacing it with
// `try_fold_constant`'s result would change its TYPE — the folder builds
// an `int` IntegerLit for any integral value, so `fw<'z'>` would
// substitute `(IntegerLit 122)` for `C` and `pick(C)` would pick
// `pick(int)` ([temp.arg.nontype]/2: the argument is a converted
// constant of the PARAMETER's type, and a char literal already is one).
bool is_template_arg_literal(const Node& arg);

// #2058 — the VALUE a non-type template argument denotes, as an integer
// (`true` → 1, `'a'` → 97, an enumerator — of any enum, scoped or not,
// namespace-scope or not — its value, `(E)4` → 4, `sizeof(T) == 1 ?
// E::b : E::c` → E::b's value); nullopt when it does not fold. A VALUE
// question ([temp.type]/1.3: two non-type arguments are the same when
// their values are), never a key spelling — `try_fold_constant` is the
// key's folder and keeps a namespace-scope enumerator as written (#1040).
// An optional layout authority for sizeof/alignof leaves the builtin
// folder cannot answer. Its answer has size_t type; arithmetic, signedness
// and short-circuiting remain the folder's responsibility.
using SizeofQuery = std::function<std::optional<std::int64_t>(const Node&)>;
// The definition a call overload resolution has not pinned yet runs: a
// constexpr `function`, or for a function template `tree`, a copy with the
// template's parameters replaced, filed nowhere. `names` are the
// declarations of the copy's own parameters and variables, found in
// `scopes`, the function's first. Neither is set when the call's definition is not known.
// `built_in`: no function is a candidate for the operator, whatever is declared after it.
struct SelectedDefinition {
    bool built_in = false;
    const Declaration* function = nullptr;
    const Declaration* made_from = nullptr;   // the template or the function that `tree` is a copy of
    NodePtr tree;
    std::vector<std::unique_ptr<Scope>> scopes;
    std::vector<std::unique_ptr<Declaration>> names;
    // Of a template: the instance that a call has, for the backend. Null while there is none, and one is asked for then.
    std::function<const Declaration*()> instance;
};
// `constexpr_definition_of_call` (overload.h).
using SelectedDefinitionQuery =
    std::function<SelectedDefinition(const Node& call, Scope* scope)>;
std::optional<std::int64_t> nttp_value(const Node& arg,
                                       const target::TargetInfo& ti,
                                       const SizeofQuery& sizeof_query = {});
// How many evaluations of a constant ended at the limit of depth or of calls. What such a one leaves
// without a value may have one: a caller that would take "no value" for an answer compares the count.
long constant_evaluations_cut();
// While one lives, a call of a constexpr function that the folder has no value for, `g(3)` where `g` has a local
// reference, is written down for the backend: a constraint or a specialization is chosen by it.
struct AsksTheBackend {
    AsksTheBackend();
    ~AsksTheBackend();
    AsksTheBackend(const AsksTheBackend&) = delete;
    AsksTheBackend& operator=(const AsksTheBackend&) = delete;
};
bool asks_the_backend();
// How often such a call was read before it had a value: an answer given meanwhile is a guess.
long calls_left_to_the_backend();
// Is `arg`, given for a template parameter of the integral or enumeration type `type`, a call that nobody has evaluated
// yet, or a constant initialized with one? False for any other type.
bool argument_awaits_the_backend(const Node& arg, const Node& type, SymbolTable& st);
// Computes those calls. True: one has its value now, and what hung on it has to be asked again.
bool compute_calls_left_to_the_backend(ir::Module& module, ir::ConstantEvaluator& backend);
// `P(2)`, `(P)2`, `P::c`: a value of an enumeration as it stands. The folder
// keeps it as written (`fold_template_arg` is null for it).
bool is_enumeration_value(const Node& arg, const target::TargetInfo& ti);

// The array bounds of the type an alias expands to, as values: `int[L - 1]` of
// `template <int L> using A = int[L - 1]` is `int[5]` for `A<6>`, the type a partial
// specialisation is matched against (#2664). A bound this cannot read stays.
void fold_array_bounds(Node& type, const target::TargetInfo& ti);

// #2058 (round 2, F1) — [temp.type]/1.3: two non-type arguments are the
// same when they have the same TYPE and the same value. For a parameter
// of a fixed integral or enumeration type both arguments are converted
// to that type ([temp.arg.nontype]/2), so equal VALUES suffice
// (`K<false>` IS `K<0>` for `template<int N>`). For a placeholder
// parameter (`auto`, `decltype(auto)`, `C auto`) each argument keeps its
// OWN type: `Q<true>`, `Q<1>`, `Q<1u>` and `Q<'\1'>` are four different
// arguments. Any other parameter type (a pointer, a class, a type named
// by an earlier parameter, an unpinned name) is compared as it always
// was — structurally.
enum class NttpIdentity { Structural, Value, TypedValue };
NttpIdentity nttp_identity_of_param(const Node& param);
// Fixed integral parameter type after cv/alias peeling; enums and
// placeholders have no builtin kind.
std::optional<target::IntKind> nttp_parameter_int_kind(const Node& param);
// The same for a type.
std::optional<target::IntKind> integral_type_kind(const Node& type);
// decltype(auto) can deduce a reference from a glvalue argument; those
// arguments retain entity identity instead of their object's value.
NttpIdentity nttp_identity_of_argument(const Node& param, const Node& arg);

// The integral type of a constant non-type argument, including casts,
// constexpr objects and foldable arithmetic. Nullopt leaves non-integral
// or unresolved expressions to structural comparison.
// #3143 — or its ENUMERATION type: an enumerator, or a cast of a
// constant to an enumeration (`E(1)`, `(E)1`, `static_cast<E>(1)`,
// through pinned aliases of `E`), so that under a placeholder parameter
// (`template<auto V>`) `E(1)` and `E::b` are one argument
// ([temp.type]/1.3, [expr.type.conv]/2) and spell one key.
struct NttpLiteralType {
    int category = 0;            // 3 integral (including bool/character),
                                 // 4 enumeration (#3143)
    std::uint32_t detail = 0;    // category 3: target::IntKind
    const Declaration* enumeration = nullptr;   // category 4: its Type decl
    bool operator==(const NttpLiteralType& o) const {
        return category == o.category && detail == o.detail
            && enumeration == o.enumeration;
    }
};
std::optional<NttpLiteralType> nttp_literal_type(const Node& arg,
                                                 const target::TargetInfo& ti);

// #2204 — normalize fixed-type NTTP values before any specialization
// pick: nonliteral arguments of an int-or-wider fixed integral parameter
// use fold_nttp_argument_as_type, shared with instantiation. Reference,
// placeholder and unresolved parameter types retain their argument AST.
// #2058 (round 2, N1) — in every class-template-id under `n`: a BoolLit
// argument for a parameter of a fixed non-bool integral type becomes the
// IntegerLit 0 / 1, an IntegerLit 0 / 1 for a `bool` parameter the
// BoolLit — so `K<false>` and `K<0>` spell ONE registry key. Also done
// by `fold_template_arg_constants` for each template-id it visits.
void normalize_fixed_nttp_args_in(Node& n, const target::TargetInfo& ti);

// The ONE rewrite every site that REPLACES a template-argument node
// with its folded value goes through: null for an argument that is
// already a literal (kept as written), otherwise `try_fold_constant`.
// A folded non-literal argument is still an `int` / `bool` literal
// whatever the parameter's declared type — a named, pre-existing hole
// (`fw<'a' + 1>`, `fw<(char)97>` for `template<char C>`).
NodePtr fold_template_arg(const Node& arg, const target::TargetInfo& ti);
// The same with the layout of classes and calls of constexpr function templates:
// `sizeof(C) == 4`, `P(sz<char>())` as `P(1)`. Null for a dependent expression.
NodePtr fold_template_arg(const Node& arg, SymbolTable& st);

// #2698 — [temp.arg.nontype]/3: the argument at position `index` of a
// list headed by the template parameter list `params` sits in a
// REFERENCE non-type parameter's slot (`template<const int& R>`,
// `template<auto& R>`, a trailing pack of either), so it names an
// OBJECT, not a value: `S<c1>` and `S<c2>` over two `const int`s equal
// to 3 are two specialisations, and `&R` is `&c1`. Such an argument is
// never replaced by its folded value — every walker that rewrites a
// template-argument slot asks this first. `tid` form: the parameter
// list read off a TemplateId's head; false when the head names no
// template parameter list.
bool nttp_param_binds_object(const Node& params, std::size_t index);
bool template_arg_binds_object(const Node& tid, std::size_t index);
// One parameter: is its declared type a reference?
bool nttp_param_is_reference(const Node& param);
// Is `arg` the name of a variable (never a type)? Of one with automatic
// storage, which no reference parameter can bind?
bool names_a_variable(const Node& arg);
bool names_an_automatic_variable(const Node& arg);

// w11-r2 — stamp an IntegerLit that stands for a substituted non-type
// template argument with its PARAMETER's type ([temp.arg.nontype]/2):
// `type` peeled through cv and pinned aliases to an integral builtin,
// the value narrowed to it, the `u` / `l` bits set to its promoted
// type. False (literal untouched) for any other shape.
bool stamp_literal_as_type(Node& lit, const Node& type,
                           const target::TargetInfo& ti);

// w11-r3 — the rule above for a NON-IntegerLit argument (CharLit,
// BoolLit, enumerator, constexpr name, folded expression): a fresh
// IntegerLit of the parameter's type, for an int / long / long long
// parameter only; null when the argument does not fold or the
// parameter is narrower (the argument is then kept as written).
NodePtr fold_nttp_argument_as_type(const Node& arg, const Node& type,
                                   const target::TargetInfo& ti);

// #2605 — [temp.arg.nontype]/1 for a FLOATING argument: a constant
// expression of floating type (a literal, `+` / `-`, `+ - * /` under the
// usual arithmetic conversions, a static / C-style / functional cast to a
// floating builtin, a constant object of floating type) evaluated in the
// target's formats by the soft engine, as a fresh FloatLit of its TYPE —
// the node a source literal of that type and value is (`float_value`, the
// soft stamp, an exact spelling). Null when it does not fold.
NodePtr fold_floating_constant(const Node& arg, const target::TargetInfo& ti);
// The same converted to the floating builtin `type` (cv / pinned aliases
// peeled): the argument of a parameter of that type. Null when `type` is
// not a floating builtin of the target or the argument does not fold.
NodePtr fold_floating_constant_as(const Node& arg, const Node& type,
                                  const target::TargetInfo& ti);
// Is `type` (cv / pinned aliases peeled) a floating builtin of the target?
bool is_floating_nttp_type(const Node& type, const target::TargetInfo& ti);

// What an operator over constants of an enumeration means is told by the place where it is written: a
// using-directive around it, what is declared before it. The folds that follow read `sizeof(~N::a)`
// in a template argument or an initializer without that place, so where the program has a function
// that could be meant, this pass names it in the expression, or puts the value of the built-in operator there.
void settle_operators_of_enumerations(Node& root, SymbolTable& st);

// Array bounds, widths of bit-fields and enumerators that call a function, an operator of a class as well:
// their values are known once the functions are selected.
void fold_declared_sizes(Node& root, InstanceRegistry& registry, SymbolTable& st);

// Is `n` part of `tree` in the program, by the order of their tokens? Yes where the order of `n` is not known.
bool written_within(const Node& n, const Node& tree);

// While one is alive, the initializers of enumerators know the sizes of classes and the functions
// that calls select (`enum { bytes = sizeof(S), both = N::A | N::B };`): the values of enumerators are
// asked for with a Declaration alone.
class EnumeratorInitializerScope {
public:
    explicit EnumeratorInitializerScope(SymbolTable& table);
    ~EnumeratorInitializerScope();
    EnumeratorInitializerScope(const EnumeratorInitializerScope&) = delete;
    EnumeratorInitializerScope& operator=(const EnumeratorInitializerScope&) = delete;

    SymbolTable& st;
    const SizeofQuery sizes;
    const SelectedDefinitionQuery calls;

private:
    const EnumeratorInitializerScope* outer_;
};

// The VALUE of an enumerator ([dcl.enum]/2) — the ONE answer every
// reader asks (the lowerer's IntConst, its constexpr evaluator, the
// case-label validator; `enum_underlying_type` folds the same list).
// The enumerator's own initialiser through the ordinary constant
// folder, or its predecessor's value + 1; an initialiser may name an
// earlier enumerator of the same list (by name — an instance copy's is
// pinned to the primary's twin), any other enumerator, or a constant
// object (by its pin, so ask once names are resolved). Nullopt when any
// link does not fold — the caller must stay loud (a Placeholder, an
// unknown), never read 0: `Declaration` has no stored value since n1,
// because the scope-build fold ran BEFORE substitution and read
// `enum { K = sizeof(T) }` as 0 in every instance (#1607).
std::optional<std::int64_t> enumerator_value(const Declaration& d,
                                             const target::TargetInfo& ti);

// n1-r2 — the enumerator fold memoises each fully folded list per
// EnumDecl node (fold_constants.cpp `enum_list_memo`); a multi-input
// process (#291) clears it at `run_pipeline`'s head beside the other
// process-lifetime stores, so no entry outlives its AST.
void reset_fold_constants_process_state();

// The integral type an ENUMERATION is stored as and — when unscoped —
// integrally promotes to ([conv.prom]/3-4): the written enum-base for
// an enum with a fixed underlying type (returned AS WRITTEN — an alias
// `: u64` / `: std::size_t` is reduced by the caller's own type reader,
// the same hop every other type reader takes); `int` for a scoped enum
// with no enum-base; otherwise the type the target ABI stores it in
// (`semantics::unfixed_enum_underlying_kind`: `unsigned int` for `enum {
// a = 1 }`, #2314), synthesised into `storage`. Null when `ed` is not an
// EnumDecl or an enumerator value does not fold (the caller must not
// guess). The ONE answer to "what integral type is this enum" —
// `sizeof`, `std::underlying_type`, the IR's storage (lower_type.cpp).
// NOT the promotion: see `enum_promotion_type`. The slot layout is read
// through `ast_helpers::enum_decl_parts`.
const Node* enum_underlying_type(const Node& ed, NodePtr& storage,
                                 const target::TargetInfo& ti);


// [conv.prom]/3-4 — the type an UNSCOPED enumeration's prvalue is
// promoted from: for one with no fixed type, the [conv.prom]/3 type
// itself — the first of int, unsigned int, long, … holding every value
// of its range (`semantics::unfixed_enum_promoted_kind`, synthesised
// into `storage`), which is NOT its storage type when its values are all
// non-negative (`enum { a = 1 }` is stored in `unsigned int` and
// promotes to `int`, #2314); for one with a fixed type, that type AS
// WRITTEN (/4: the caller's ordinary promotion then applies to it).
// Null for a scoped enumeration (it does not promote), a non-EnumDecl,
// and values that do not fold. The ONE answer every promotion reader asks:
// deduce_operators.cpp's operand typing, overload_conversions.cpp's ranking, the folder.
const Node* enum_promotion_type(const Node& ed, NodePtr& storage,
                                const target::TargetInfo& ti);

// [dcl.enum]/8 — can the integral type `to` represent EVERY value of the
// enumeration `ed`? The values of an enumeration with a fixed underlying
// type (every scoped one: `int` when no enum-base is written) are that
// type's; otherwise they are those of the hypothetical integer type of
// minimal width M that represents every enumerator (an empty list as if
// one enumerator 0): 0 .. 2^M-1 when no enumerator is negative, and
// -2^M .. 2^M-1, M the bits of max(-(e_min+1), e_max), when one is —
// NOT the target's storage type (`enum { a = 0, b = 255 }` is stored in
// `unsigned int` and its values fit `unsigned char`). `bool` holds 0..1.
// The question [dcl.init.list]/7.4 asks of an enumeration source, read
// by `__enum_values_fit(E, T)` and by the narrowing test of
// `__variant_fun_index` (std/variant's FUN(T_i), #1978).
//
// A WRITTEN enum-base is resolved by the caller, which has the scope
// this folder lacks (`enum E : decltype(0L)`, `enum E : uint8_t`), and
// passed as `fixed_base`; nullopt there for an enum that has one is
// `BaseUnresolved`. Nullopt result = no answer, with the reason in
// `*why` — the caller must not guess:
//   NotAnEnum       `ed` is not an EnumDecl;
//   BaseUnresolved  the written enum-base did not resolve to an integer;
//   ValuesUnknown   an enumerator value does not fold — among them an
//                   enumeration still being defined ([dcl.enum]/6);
//   NoIntegralType  no integral type holds every enumerator (a negative
//                   one next to one above INT64_MAX): ill-formed, /7.
enum class EnumValuesRefusal { None, NotAnEnum, BaseUnresolved, ValuesUnknown, NoIntegralType };
std::optional<bool> enum_values_fit(const Node& ed, target::IntKind to,
                                    const target::TargetInfo& ti,
                                    std::optional<target::IntKind> fixed_base,
                                    EnumValuesRefusal* why = nullptr);

// `__underlying_type(E)` — std/type_traits' `underlying_type<T>::type`
// ([meta.trans.other]). The parser keeps it as the type-shaped
// TemplateId `__underlying_type<E>` (rules/underlying_type.cpp; it used
// to fold to `int` for EVERY enum). `underlying_type_intrinsic_arg`
// answers the argument of such a node (null for any other node);
// `underlying_type_for` answers a fresh copy of `enum_underlying_type`
// for the enumeration a TYPE node names through its pin — null when the
// node does not provably name one (still dependent, unpinned, a class):
// the intrinsic then stays, and an unreduced one reaches the lowerer as
// an unknown type (loud), never a guessed `int`. Reduced by
// `fold_intrinsics` (root + every instance) and by `substitute` as it
// produces a concrete argument.
const Node* underlying_type_intrinsic_arg(const Node& n);
// With `st` a `decltype(e)` stands for the type it denotes (#1737).
NodePtr underlying_type_for(const Node& type, const target::TargetInfo& ti,
                            SymbolTable* st = nullptr);

// #2893 — the enumeration (its EnumDecl) a TYPE node names through cv
// and pinned aliases; null when it does not provably name one.
const Node* enumeration_named(const Node& type);
// #3143 — the same answer as the enumeration's Type Declaration (the
// one scope_builder files for the EnumDecl's name), for a caller that
// must name or compare the enumeration TYPE.
const Declaration* enumeration_type_decl_named(const Node& type);
// #3143 r4 — whether a VALUE of `enumeration` may be keyed by value
// ([temp.type]/1.3): only when every spelling of every argument of
// that type provably reaches the same Declaration at spelling time.
// That holds for an enumeration at namespace scope or in a (chain of)
// plain non-template classes (an inline or unnamed namespace included:
// the key spells it since #3169); it does NOT for one inside a class
// template's pattern, an instance (`W<int>::type`), an explicit
// specialisation, or a function: there `W<int>::type::c` written
// outside the instance has no pin to the instance's enumerator, so
// keying the cast `W<int>::type(1)` by value would file a second
// instance beside the enumerator's by-name key. Such a value keeps
// base's behaviour — the enumerator spelled as written, the cast left
// with no identity (a loud trap, never a silent second instance).
bool enumeration_value_keyable(const Declaration& enumeration);
// #3143 r3 — the enumerator `name` of `enumeration` (its Type
// Declaration, or an alias of one), as a qualified name `E::name`
// reaches it; null when there is none or the enumeration belongs to a
// template's pattern.
const Declaration* enumerator_named_in(const Declaration& enumeration,
                                       std::string_view name);

// #2893 — the enumeration whose type the operand of `sizeof` / `alignof`
// has or names: an enumerator (after its enumeration's closing brace,
// [dcl.enum]/5), `E{}` / `E(x)` / a cast to E, or a type naming E. Null
// for any other operand.
const Node* enumeration_of_sizeof_operand(const Node& operand);

// #2893 — `sizeof` / `alignof` (`n`) of an operand of enumeration type
// or naming one: the underlying type's size / alignment ([expr.sizeof]/1,
// [expr.alignof]/3), and for `+e` / `-e` / `~e` of an unscoped one its
// promoted type's ([conv.prom]/3-4). -1 when the operand is no such
// thing or its enumeration's type is not known (a list still being
// folded, an enum-base only the caller can resolve) — never a guess.
std::int64_t enum_sizeof_or_alignof(const Node& n, const target::TargetInfo& ti);

// C++20 conditional `explicit(cond)`: `arg` is the parenthesised
// condition node the parser parks right after the `explicit` keyword
// inside a DeclModifierList. Returns true only when the condition
// provably folds to FALSE — i.e. the declaration is NOT explicit.
// Anything that doesn't fold (dependent expression, call) answers
// false, keeping the declaration conservatively explicit. Both the
// semantic `Declaration::is_explicit` (scope_builder.cpp) and the IR
// `Function::is_explicit` (lower_collect.cpp `collect_mods`) must
// read the condition through this one helper — a disagreement makes
// the AST and the IR pick different overload sets (#665).
bool explicit_condition_is_false(const Node& arg, const target::TargetInfo& ti);

// Byte size of a type-shape AST node, or -1 when the layout isn't
// computable from the AST alone (class types, unpeeled aliases,
// arrays of those, …). Mirrors the IR's `sizeof_of_type`
// (lower_type.cpp:36) widths — the two MUST agree, because a
// `sizeof` that ends up in a canonical template-instance key and the
// `sizeof` the interpreter later evaluates in that instance's body
// have to see the same number.
std::int64_t sizeof_of_type_ast(const Node& t, const target::TargetInfo& ti);

// Walks the AST and replaces each non-literal TemplateArgList entry
// with its folded literal form when foldable. Run BEFORE
// `instantiate_all` so the canonical-name builder sees
// `Buf<3+4>` as `Buf<7>` and the template machinery binds
// concrete-int values to NTTPs.
void fold_template_arg_constants(Node& root, const target::TargetInfo& ti);
// #2452 — the same fold with the AST layout authority answering a
// `sizeof` / `alignof` OF A CLASS, which the builtin width table cannot
// (`ast_sizeof_query`: the one record engine, as the IR's lowering lays
// the class out): `Buf<sizeof(P)>`, and `aligned_storage<16>`'s default
// `alignof(max_align_t)`. Without it such an argument folded to nothing,
// no instance was filed, and the use named the primary's member class.
// A still-dependent operand (a template parameter, a member written in
// one) answers unknown, so a pattern never folds.
// It also folds a template argument that is a CONCEPT-ID expression
// (`cond<Addable<L>, Y, N>`, `!C<int>`, `C<X> && D<Y>`) to the bool it
// denotes, when the verdict is definitive (`fold_concept_id_argument`).
void fold_template_arg_constants(Node& root, SymbolTable& st);

// `C<v>`, `int a[v]`, `constexpr int k = v;` with an object `v` of a class: the constant that its
// conversion function makes. A part of `fold_template_arg_constants`.
void convert_objects_to_constants(Node& root, SymbolTable& st);
// The same where a member has been replaced by its initializer: `sizeof(T)`
// for `static constexpr int v = sizeof(T);` has the value but not the type, so
// an argument that gives the parameter its type (`auto N`) is left alone.
void fold_template_arg_constants_of_known_type(Node& root, SymbolTable& st);

// The value of one template argument that is a concept-id expression —
// concept-ids under `!` / `&&` / `||` / parentheses, every head pinned to
// a concept — as a BoolLit; null for any other shape, a dependent
// argument, or an undecided verdict. The verdict is the one `if
// constexpr` folding and the IR lowering use (`evaluate_concept_id_to_bool`).
NodePtr fold_concept_id_argument(const Node& arg, SymbolTable& st);
// Does a name in `n` have a type that depends on a template parameter: `C<decltype(id(x))>` with a `T x`?
bool concept_arg_is_dependent(const Node& n, const SymbolTable& st);

// The scope that `fold_concept_id_argument` reads the names of an argument of
// an instance's body from (`this` of `noexcept(this->f())`), null while the
// body has no scopes. Outside of a body it is the global one.
class ArgumentsWrittenIn {
public:
    explicit ArgumentsWrittenIn(const Scope* scope);
    ~ArgumentsWrittenIn();
    ArgumentsWrittenIn(const ArgumentsWrittenIn&) = delete;
    ArgumentsWrittenIn& operator=(const ArgumentsWrittenIn&) = delete;
private:
    std::optional<const Scope*> saved_;
};

// d15 — the concept-id half of `fold_template_arg_constants` alone, as
// its own pass BEFORE the variable-template fold, the member-alias
// reduction and the intrinsic fold: those compare types and read
// argument values (`X<int[Yes<int> + 1]>::v`, `is_same_v<int[Yes<int>
// + 1], int[2]>`, `extent_v<int[Big<double> * 5]>`), and they ran
// before a concept-id in an array bound or inside a non-type argument
// (`array<int, Big<char> + 4>`) was folded, so they matched the bound
// as written and took the primary. Idempotent; the later pass folds
// what instantiation creates.
// The same walk reduces EVERY non-dependent array bound it can evaluate
// to its value, a bare IntegerLit (`int[1 + 1]`, `int[one + 1]`,
// `int[e2]`, `int[sizeof(S)]`, `int[2u]` are `int[2]` …, [dcl.array]/1),
// so a type compared by its spelling is compared by its value; a
// dependent bound (`T[N + 1]` in a pattern) stays as written.
void fold_concept_id_args(Node& root, SymbolTable& st);

// Diagnose proven volatile reads in concrete value template arguments, arguments that no converted constant
// expression makes the value of their parameter (`C<2>` with `template<double> struct C`), and arguments that
// two partial specializations match equally well where a definition is needed, before variable-template folding
// can replace the enclosing expression. `declared`: `root` declares an object and does not define it.
void validate_template_arguments(const Node& root, SymbolTable& st, const Scope* scope, Diagnostics& diag, bool declared = false);

// Diagnose a constant expression that reads a variable whose initializer comes later (`extern const int n; T<n> t;
// const int n = 3;`), before anything is folded, and one that calls a function whose definition comes later.
void validate_constant_reads(const Node& root, SymbolTable& st, Diagnostics& diag);

// The `noexcept(expr)` operator, and the exception specifications it
// reads.
//
// A function-like node — FuncDecl / FuncDef / CtorDecl / CtorDef /
// DtorDecl / DtorDef / OutOfLineDtorDef / LambdaExpr / FunctionType —
// records its exception specification the way the parser wrote it
// (`absorb_exception_spec`, rule_helpers.h): bare `noexcept` and
// `throw()` set `Node::is_noexcept`; `noexcept(condition)` leaves the
// flag clear and carries a `NoexceptSpec(condition)` child. The
// condition's VALUE is stamped on that child once it is known
// (`keyword_id` = True / False; Invalid while undecided) and mirrored
// into `Node::is_noexcept` / `Declaration::is_noexcept`, so every
// reader of the flag sees the evaluated specification. A FunctionType
// drops the child once it is decided (its identity is the flag alone).
//
// Pass 1, `fold_noexcept_operator`, runs BEFORE scope_builder: it
// decides every condition that is a constant expression on its own
// (`true && false`, `noexcept(0)`, `sizeof(int) == 4`, a condition
// whose `noexcept(e)` operands are decided), then replaces each
// `noexcept(expr)` with a BoolLit by the per-NAME throw-freedom index
// below. An operand calling a name whose declarations still carry an
// UNDECIDED condition (`noexcept(N > 0)`: the name `N` needs lookup)
// is left as a `NoexceptExpr` for pass 2.
void fold_noexcept_operator(Node& root, const target::TargetInfo& ti);

// Pass 2, after the PRELUDE has pinned names (`mark_dependent_names`):
// decide the remaining non-dependent conditions in their own scope
// (`evaluate_exception_condition`), stamp them onto the nodes and
// their Declarations, then fold every `NoexceptExpr` pass 1 left. A
// condition that still cannot be decided reads as potentially-throwing
// — the answer a dropped condition always gave. A condition that names
// a template parameter is never evaluated on the primary: instantiation
// substitutes it, and `function_is_nothrow` (overload.h) evaluates the
// instance's copy.
void stamp_exception_specs(Node& root, SymbolTable& st);

// Puts `true` or `false` in for `c` of `explicit(c)` ([dcl.fct.spec]/3) before each member of a
// class in `tree` and stamps its Declaration: the scope builder and the IR read a literal only
// (`explicit_condition_is_false`). A condition that cannot be computed stays. The TU, and each
// instance when it is made. True where one may have a value later, when a class it asked for is made.
bool decide_explicit_conditions(Node& tree, SymbolTable& st);

// #2943 — pass 3: a `noexcept(e)` whose operand depends on a template
// parameter ([temp.dep.constexpr]/3: `noexcept(T())`, `noexcept(f())`
// with `F f`) is left unfolded by passes 1 and 2 inside the pattern;
// each instance tree folds its substituted copy, with the conditions
// that waited on it. Run by `evaluate_if_constexpr_in_registry_tail`,
// i.e. wherever an instance tree is completed, and with `tu_root` by
// `evaluate_if_constexpr_with_instances` over the TU's own tree too,
// where `fold_intrinsics` inlines a specialisation's static member.
void fold_noexcept_operator_in_instances(InstanceRegistry& registry, SymbolTable& st,
                                         std::size_t from, Node* tu_root);

// #2942 — [except.spec]/2, [expr.const]/12: the condition of a
// noexcept-specifier is a contextually converted constant expression of
// type bool, which admits no narrowing conversion: `noexcept(2)` and
// `noexcept(sizeof(int))` are ill-formed. One-sided: a condition of a
// non-template that folds to an integer other than 0 and 1 is reported;
// a template's (instantiated per specialisation) and one that does not
// fold stay silent.
void validate_noexcept_conditions(const Node& root, Diagnostics& diag,
                                  const target::TargetInfo& ti);

// #2944 — [except.spec]/13: the exception specification of the
// specialisation a call selects is instantiated, so one that is
// ill-formed for it is an error. One-sided: a call (outside every
// template) whose name is pinned to the ONE function of that name in
// the translation unit, a function template with a still-dependent
// condition, its arguments deduced or written; reported when the
// substituted condition qualifies a name by a fundamental type
// (`T::value` with T = int).
void validate_selected_exception_specs(const Node& root, Diagnostics& diag, SymbolTable& st);

// Does `n` ask a type trait of the compiler (`__is_constructible(T)`)?
bool holds_type_trait(const Node& n);

// Is the call operator of the lambda a template: has it a template parameter list, or a parameter
// declared with a placeholder?
bool is_generic_lambda(const Node& lambda);

// The call operator of a closure without captures, which reads no object and is constexpr without
// the word where it can be ([expr.prim.lambda.closure]/5).
bool is_call_operator_of_a_stateless_closure(const Declaration& d);

// The NoexceptSpec child of a function-like node, or null.
const Node* exception_spec_of(const Node& fn);

// The value of a `noexcept(condition)` — a contextually converted
// constant expression of type bool ([except.spec]/2) — looked up from
// `scope`: a constant fold over pinned names (constexpr variables,
// static constexpr members, one-return constexpr functions, sizeof of
// builtins), then the constraint evaluator (traits, `Trait<T>::value`,
// concept-ids). nullopt when it cannot be decided, when it still names
// a template parameter, or when it holds an unfolded `noexcept(e)`;
// `trait_waits` as in `condition_with_all_templates` (constraint.h).
std::optional<bool> evaluate_exception_condition(const Node& condition,
                                                 SymbolTable& st,
                                                 const Scope* scope,
                                                 bool* trait_waits = nullptr);

// Files requests for the classes of the objects `C<int>{}` and `C<int>(1)` in `n`: true while one has
// no instance, which has the member function that gives an exception specification its value.
bool request_classes_of_objects(const Node& n, SymbolTable& st);

// #2943 — the same for the condition of a SPECIALISATION (the primary's
// with the arguments substituted, or one in an instance tree): a
// `noexcept(e)` it holds — the pattern left `noexcept(noexcept(T()))`
// unfolded — is folded first, for this specialisation's operand. Never
// for a pattern's own condition, whose operands may still depend on a
// parameter in ways no name records (`F f` in `noexcept(f())`).
// `settle` false leaves an operand that waits on another function's
// condition undecided. With `waits` a class template that has no instance yet
// is asked for, and there is no answer before it is made.
std::optional<bool> evaluate_instance_exception_condition(const Node& condition,
                                                          SymbolTable& st,
                                                          const Scope* scope,
                                                          bool settle = true,
                                                          bool waits = false);

// #3166 — [expr.prim.req.compound]/1.2 for `{ T() } noexcept` /
// `{ T{} } noexcept`: true only when the verdict cannot depend on a
// member, a base or an initialiser — T is a non-template class whose
// ONE non-template constructor admitting no argument is user-provided
// (declared, not defaulted or deleted) and potentially-throwing (no
// specification, `noexcept(false)`, or a condition decided false).
// Every other operand answers false: the requirement keeps its
// "satisfied".
bool value_initialization_known_throwing(const Node& operand, SymbolTable& st);

// Does the new-expression `expr` call an allocation function that may throw ([expr.new]/10), or the
// delete-expression `expr` a destructor that may?
bool new_or_delete_may_throw(const Node& expr, SymbolTable& st, const Scope* scope);

// Is that a question to the instance of a class template that nothing has made yet, for a `new` or a
// `delete` in `expr`? It is asked for.
bool new_or_delete_waits(const Node& expr, SymbolTable& st, const Scope* scope);

// Walks the AST and drops the dead branch of every `if constexpr`
// whose condition folds to a literal. The IfStmt (marked at parse
// time with `keyword_id == Constexpr`) is replaced in its parent's
// children list with the chosen branch — or an empty Block if the
// false branch has no `else`. Run AFTER instantiate_all so conds
// that depended on template params have been substituted.
//
// `if constexpr` whose condition doesn't fold is left as an
// ordinary IfStmt; lowering and the interpreter treat it like any
// runtime `if`.
//
// #876 — pass `st` to additionally fold CONCEPT-ID conditions
// (`if constexpr (has_f<T>)`), which are not constant expressions
// and so never reached `try_fold_constant`. The verdict comes from
// `evaluate_concept_id_to_bool` (constraint.h) — the same helper the
// IR lowerer uses to turn a concept-id into a `BoolConst`, so the
// arm this pass deletes is by construction the arm the lowering
// would have discarded at run time. Still-dependent conditions (the
// uninstantiated pattern) and every shape whose satisfaction is not
// definitively computable here are left intact. Passing `st ==
// nullptr` keeps the literals-only behaviour.
void evaluate_if_constexpr(Node& root, SymbolTable& st);

// The statements the `if constexpr` folds discard while one of these is
// alive, kept until the outermost ends. A DECLARATION made in one (a local
// class, a closure) and a Scope bound to one point into it (#2244), so they
// are cleared before the trees die: a later walk over `all_decls()` reads a
// null, never a freed node, and no freed address is recycled under a binding
// (CB-215). `forget_freed_nodes` reads every declaration of the program, so
// a pass that folds many trees (`resolve_overloads`) holds one for them all.
class DiscardedStatements {
public:
    explicit DiscardedStatements(SymbolTable& st);
    DiscardedStatements(const DiscardedStatements&) = delete;
    DiscardedStatements& operator=(const DiscardedStatements&) = delete;
    ~DiscardedStatements();

    // Takes a tree a fold cut off; one of these is alive.
    static void add(NodePtr tree);

private:
    static thread_local DiscardedStatements* current_;
    SymbolTable& st_;
    DiscardedStatements* outer_;
    std::vector<NodePtr> trees_;
};

// #1701 — [stmt.if]/2: in an instantiated template the discarded
// substatement is NOT instantiated. The registry walk of
// `resolve_overloads` visits every instance body the moment it is
// appended, BEFORE the next `evaluate_if_constexpr` pass, so a body
// whose discarded arm names the template at `N + 1` (`if constexpr
// (N < 1) { ... decltype(nx(I<N + 1>{})) ... }`) materialised `<N + 2>`
// from there, and so on without end. This folds, in ONE instance
// tree, the conditions that are decided already, a constant (the
// substituted `1 < 1`) or a concept-id, and marks the arm that waits
// for an undecided `requires { … }` (waiting_arm.h), so that neither
// the scan for requests nor the walk sees a discarded arm.
void evaluate_if_constexpr_of_new_instance(Instance& inst, SymbolTable& st);

// #1478 — which arm of an `if constexpr` still in the tree its condition
// selects, when the folder and the layout authority can tell. An ordinary
// function keeps such a statement for the check of its discarded arm; the
// deduction of its return type reads the selected arm alone
// ([dcl.spec.auto.general]/9).
std::optional<bool> if_constexpr_condition(const Node& if_stmt, SymbolTable& st,
                                           const Scope* scope);

// The conditions that only the last fold may take for true, `requires { a.size(); }` and `noexcept(f(a))`,
// decided in the instances of functions whose return type is still to be deduced: a `return` counts for it
// only when its arm is the selected one. For the caller that has resolved everything else; whether there
// was one. Of the registry entries at index >= `from`.
bool settle_if_constexpr_of_undeduced_returns(InstanceRegistry& registry, SymbolTable& st, std::size_t from = 0);

// Same, plus every instance body in `registry`. Instance trees live
// in the registry, NOT under the root AST, so the root-only walk
// above leaves their `if constexpr` intact — both branches then
// survive into `resolve_auto_types`, and a deduced return type whose
// two branches have DIFFERENT types (the whole point of the
// construct) collapses to a Placeholder (#368). Run wherever
// `evaluate_if_constexpr` was run, after the post-instantiate
// intrinsic fold that turns `__is_same(int, int)` into a literal.
void evaluate_if_constexpr_with_instances(Node& root,
                                          InstanceRegistry& registry,
                                          SymbolTable& st,
                                          bool final_pass = false);

// #2124 — the instance half of the above, restricted to the registry
// entries at index >= `from`.
void evaluate_if_constexpr_in_registry_tail(InstanceRegistry& registry,
                                            SymbolTable& st,
                                            std::size_t from, bool final_pass);

// Phase N v2.5 — second-wave NTTP folding that uses a fully-built
// ir::Module + ConstantEvaluator to evaluate `CallExpr`-bearing template args.
// Run AFTER the first lower_to_ir + ConstantEvaluator::load so callee
// Function*'s exist; the function returns true iff at least one
// template-arg slot was replaced (caller then re-instantiates and
// re-lowers to pick up the new specialisations).
bool fold_template_arg_constants_with_backend(Node& root, SymbolTable& st,
                                               ir::Module& module,
                                               ir::ConstantEvaluator& backend,
                                               Diagnostics& diag);

// The bounds, widths, alignments and enumerators that the lowering could not compute (`Module::unread_constants`):
// `char m[g(7)]` where `g` has a local reference. The backend's value takes their place. True: the program has to be
// lowered again.
bool fold_unread_constants_with_backend(Node& root, InstanceRegistry& registry,
                                        ir::Module& module, ir::ConstantEvaluator& backend);

// Evaluate constexpr calls in enumerator initializers after function bodies
// exist. Arithmetic and enum identity still go through enumerator_value.
bool fold_enum_constants_with_backend(Node& root, InstanceRegistry& registry,
                                      ir::Module& module, ir::ConstantEvaluator& backend,
                                      Diagnostics& diag);

// c6f1p r2 — the same backend fold over every INSTANCE tree. A template
// argument that is dependent in the pattern — a constexpr CALL
// (`using t = ratio<__ratio_gcd(P1::num, P2::num), 3>;` in a class
// template body or a partial specialisation's body) or a static member
// expression (`R<P1::num * P2::num, 3>`) — is concrete only in the
// instance's substituted copy, which lives in the registry, so the root
// walk above never saw it: the key stayed unspellable (or spelled the
// expression) and every name reached through the member alias was
// unresolved. A folded instance is marked for a re-scan (`scan_done =
// false`) so the caller's `instantiate_all#2` requests the now-literal
// template-ids; the replaced argument nodes are retired into the
// registry, never freed. No diagnostic is emitted here (an eagerly
// materialised instance body is not necessarily odr-used,
// [temp.inst]/3). Still NOT covered: an alias template's expansion
// (instantiate_all's transient storage), and every consumer that ran in
// wave 1 on the unfolded argument. True iff any argument was replaced.
bool fold_instance_template_args_with_backend(InstanceRegistry& registry,
                                                   ir::Module& module,
                                                   ir::ConstantEvaluator& backend);

// [dcl.enum]/5: each enumerator of an enumeration with a fixed underlying type has a value of
// that type: `enum E : unsigned char { A = 255, B };` is ill-formed. Asked of every enumeration
// outside of a template and of those in the instances; an initializer that the folder cannot
// read is left alone.
void validate_enumerators(const Node& root, const InstanceRegistry& registry, const target::TargetInfo& ti,
                          Diagnostics& diag);

// What in `expr`, evaluated for certain, keeps it from being a constant expression: the call of
// a function declared without `constexpr`, the order of the addresses of two variables
// ([expr.const]/5). Null: nothing is proven.
const Node* never_constant_in(const Node& expr);
// A comparison that `derive_comparison_ops` wrote for a defaulted one, which is constexpr without
// the word ([class.compare.default]/4). Its parameter has a name that no program can use.
bool is_implicitly_constexpr(const Node& function);
// A function without `constexpr` and `consteval`, that is not implicitly constexpr as the call
// operator of a lambda ([expr.prim.lambda.closure]/5) or a defaulted comparison.
bool is_not_constexpr(const Declaration& d);
// A variable that is not usable in constant expressions ([expr.const]/4), as its declaration `var`
// tells: neither constexpr nor a reference nor a `const` of an integral or enumeration type.
bool is_run_time_variable(const Node& var);

// The same with the functions of `module` for the constant expressions in declarations and
// statements that are not evaluated when they are read: a case label, the width of a bit-field,
// an enumerator, the condition of a noexcept- or explicit-specifier. Templates are not judged.
void validate_constants_of_declarations(const Node& root, ir::Module& module, ir::ConstantEvaluator& backend,
                                        Diagnostics& diag);

// Phase N v4 — `consteval` enforcement. Walks the AST and for every
// CallExpr whose callee resolves to a `consteval` function:
//   * If foldable via the backend → replaces the CallExpr in its
//     parent's children slot with the resulting literal.
//   * Otherwise → emits a diagnostic ("consteval function call
//     could not be evaluated at compile time").
//
// Returns true iff at least one call was successfully folded —
// caller re-instantiates + re-lowers to pick up the rewrites.
//
// A call in a template pattern whose arguments are value- or type-
// dependent is checked per specialization instead (#3247), and so is
// every call in a closure class hoisted from a lambda in a pattern
// that `mark_superseded_pattern_closures` retired (`st` answers that).
bool enforce_consteval_calls(Node& root,
                              const SymbolTable& st,
                              ir::Module& module,
                              ir::ConstantEvaluator& backend,
                              Diagnostics& diag);

// The same rule for the bodies that templates made, which are not in `root`: files a
// `Module::deferred_error_sites` entry for each call with an argument that is provably no constant.
void record_immediate_calls_in_instances(const Node& root, SymbolTable& st, ir::Module& module);

}  // namespace semantics
