#pragma once

// What the files of the overload resolver (overload.cpp and overload_*.cpp) share: types,
// constants, the state of the walk, and the prototypes of the functions that more than one of
// them calls. The interface of the resolver is overload.h; nothing else includes this file.
// What only one file uses is in the unnamed namespace of that file.

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/adl.h"
#include "semantics/aggregate.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/desugar_range_for.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/key_id.h"
#include "semantics/lookup.h"
#include "semantics/lower_coroutines.h"
#include "semantics/lower_lambdas.h"
#include "semantics/object_class.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/ref_binding.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_aggregate_init.h"
#include "semantics/validate_ambiguous_calls.h"
#include "semantics/validate_member_access.h"
#include "semantics/validate_narrowing.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace overload_internal {}
using namespace overload_internal;

extern thread_local const Scope* g_substitution_scope;
const Scope* written_scope(const Declaration& d, SymbolTable& st);

namespace overload_internal {

// ---------------------------------------------------------------------
// #1394 — the viability VERDICT.
//
// `pick_best` already drops every `kRankIncompat` candidate and returns
// nothing when none survives, but `resolve_callee`'s pin site did
// `if (picked) callee.resolved_decl = picked;` with no else and no
// diagnostic: a call NO candidate can accept simply kept the pin
// ORDINARY LOOKUP gave it (declaration order, not rank) and lowered and
// ran. `int b = 3; g(b);` against `int g(A&)` ran; so did every #1394
// probe (`Holder<int>` bound to `g(n::Holder<int>&)`).
//
// The verdict is not decidable DURING the resolve cascade: a candidate
// that is not viable YET can become viable once a later instantiation
// round materialises what it needs (compiler.cpp's `run_pipeline`
// fixpoints — `--max-overload-hops` / `--max-resolve-rounds`,
// `CPPLET_DBG_CHAIN=1`). So the refusal is RECORDED per full walk (the
// record is cleared at the start of every `resolve_overloads`, and the
// registry-tail walk of `resolve_overloads_in_new_instances` records
// nothing because its walk is partial), and `run_pipeline` drains the
// LAST walk's records once nothing changes any more. "Nothing changed"
// is exactly the round the loop breaks on, so what survives there is
// "never", not "not yet".
//
// The record is TU-ROOT-ONLY. Only the walk of the tree WRITTEN in the
// translation unit can produce a verdict; every instance body is
// walked with recording disarmed (`resolve_one_instance_tree`), because
// cpplet instantiates a class template's members EAGERLY while C++
// instantiates a member only on use ([temp.inst]/3, gap #1398) — a
// member the program never calls exists here and would be judged
// against the instance's own T, rejecting valid programs. Until #1398
// makes instantiation lazy, a call inside any instance body is not
// judged at all.
struct UnviableCall {
    DiagnosticLocation loc;
    std::string message;
};
extern thread_local std::vector<UnviableCall> g_unviable_calls;
extern thread_local bool g_record_unviable;
extern thread_local int g_template_body_depth;
extern thread_local int g_requirement_depth;
extern thread_local int g_decltype_depth;
bool return_needs_deduction(const Node& n);
extern thread_local int g_instance_body_depth;
std::uint32_t unit_of_written(const Node& n);
extern thread_local int g_verdict_mute_depth;
extern thread_local bool g_ranker_proofs_only;

// Pull the lookup-path out of a CallExpr's callee, returning empty if
// it's a shape we don't (yet) resolve overloads on — MemberAccess,
// ParenExpr-of-NameRef, etc.
//
// `TemplateId(NameRef, TemplateArgList)` is treated as a lookup of
// the inner NameRef plus a side-channel set of explicit template
// args (extracted separately by `explicit_template_args_of`). The
// picker seeds those args into the candidate's mapping before
// deduction so non-deducible NTTPs (`f<0>(x)` where `I` is a NTTP)
// still resolve.
// `allow_owner_prefix` (#657): mirrors the engine's rule — a NameRef
// naming a class-NESTED plain Type spells with its enclosing-class
// qualification, except as a non-first QualifiedName component
// (where the path already spells it). MUST stay byte-identical to
// canonical_name.cpp's spell_impl on these shapes; both route the
// prefix through canonical::spell_owner_class_prefix.
//
// `allow_ns_prefix` (#989): the same axis one level out — a NameRef
// naming a class/enum that lives in a NAMESPACE spells with that
// namespace chain. ARG positions only, exactly as in the engine
// (canonical_name.cpp's `spell_impl`), because that is where the
// registry key carries it: `vector<drv::Tok, allocator<drv::Tok>>`.
// A path component (a top-level component, a TemplateId HEAD, a
// QualifiedName piece) stays bare — those name a Declaration the
// scope walk looks up by its own unqualified name.
bool spell_tid_canonical(const Node& n, std::string& out, const target::TargetInfo& ti,
                          bool allow_owner_prefix = true,
                          bool allow_ns_prefix = false);
bool spell_tid_canonical_fill_defaults(const Node& n, std::string& out, const target::TargetInfo& ti);
bool spell_tid_canonical_arg_strip_filled(const Node& n, std::string& out, const target::TargetInfo& ti);
std::vector<std::string_view> callee_path(const Node& callee, SymbolTable& st);
const Node* explicit_template_args_of(const Node& callee);
int param_count(const Declaration& decl);
bool decl_has_c_ellipsis(const Declaration& decl);
int param_count_min(const Declaration& decl);
std::size_t ctor_needs_arguments(const Declaration& ctor);
bool callable_with_one_arg(const Declaration& decl);

// Yield the i-th ParamDecl's declared type slot. Returns nullptr on
// shape mismatch.
//
// #1241 — the ParamList index is per NODE KIND, exactly as
// `param_count` / `param_count_min` / `decl_has_c_ellipsis` above
// already spell it: a ctor is `(NameRef, ParamList, …)` and keeps its
// list at children[1]; a FuncDef/FuncDecl is `(ReturnType, Name,
// ParamList, …)` and keeps it at children[2]. This function used to
// read children[2] unconditionally, so for EVERY constructor it
// handed `rank_args_vec` a MemInitList / Block, found no ParamDecl,
// returned null — and `rank_args_vec` answered `kRankIncompat`. The
// consequence was that `pick_best` rejected every constructor taking
// at least one argument, so `resolve_callee` never pinned a
// constructor-call-by-class-name (`return S(v + n);` inside a member
// body, the injected-class-name shape) and the IR layer's by-name
// callee rescue was left to pick among the class's ctors by arity and
// SOURCE ORDER (bind_callsites.cpp; #1238's census: 6414 of 6498
// firings). The arity helpers were already ctor-aware, which is why
// the ctors looked viable to the rescue but ranked as incompatible
// here.
// The same read off a function NODE — `pick_best`'s [over.ics.rank]
// /3.2.3 arm asks it of a template's wrapped declaration, which is not
// the Declaration's `ast_node`.
const Node* param_type_at_node(const Node& d, int i);
const Node* param_type_at(const Declaration& decl, int i);

// Conversion ranks. Lower = better match. Used by the overload
// picker to choose among arity-matching candidates: total rank
// across all arg positions decides the winner.
//
//   rank 0  : exact structural match (`int` vs `int`).
//   rank 1  : cv-qualification adjustment (`int` ↔ `const int`).
//   rank 2  : integer / floating promotion (`char → int`,
//             `float → double`). Other widenings are conversions.
//   rank 3  : numeric *conversion* — any other inter-numeric pair
//             (narrowing within a family, or any int↔float crossing).
//   rank 4  : user-defined conversion via `operator T()` on the
//             argument's class. Single hop only (no chains).
//   rank -1 : incompatible.
//
// The ladder is deliberately small. Standard C++ has many more sub-
// ranks (e.g. integral promotion vs floating-point promotion vs
// lvalue transformations); we don't need that fidelity yet.
// Ranks are scaled by 10 so each major step can carry a small
// 0..9 sub-rank offset used for tie-breaks per [over.ics.rank] —
// e.g. pointer-to-bool conversion loses to other pointer conversions.
// The picker sums ranks across arg positions; the scaling keeps
// cross-band comparisons stable (any sub-rank fits inside one
// band's width).
constexpr int kRankExact          = 0;
constexpr int kRankCvAdjust       = 10;
constexpr int kRankPromotion      = 20;
constexpr int kRankConversion     = 30;
constexpr int kRankUserConversion = 40;
// [over.ics.ellipsis] — an argument matched by a C-style `...`
// parameter forms the *worst* conversion sequence, below every
// user-defined conversion. That ordering is the whole point of the
// `f(int)` / `f(...)` detection idiom: the ellipsis arm only wins
// when every other arm is non-viable.
constexpr int kRankEllipsis       = 50;
constexpr int kRankIncompat       = -1;
// [over.ics.rank]/4.3 (C++23, #2571): a floating argument's conversion
// to an arithmetic type whose floating-point conversion rank is NOT its
// own (`_Float32` → `double` / `int`) is worse than its conversion to
// the floating type of equal rank (`_Float32` → `float`). Two ticks, so
// the `const T&`-binding-a-prvalue tick (one) never closes the gap.
constexpr int kSubConvFloatingOtherRank = 2;
bool is_bool_builtin(const Node& t);
const Node& strip_const(const Node& t);

// cv-qualifier bits used by the qualification-direction checks in
// `conversion_rank`. `strip_const` deliberately answers "are these
// the same type modulo const?" symmetrically; these helpers answer
// the direction question the standard actually asks.
constexpr unsigned kCvConst    = 1u;
constexpr unsigned kCvVolatile = 2u;
unsigned top_cv_quals(const Node& t);
bool class_derives(const Declaration* derived, const Declaration* base, SymbolTable& st);
NodePtr base_whose_assignment_takes(const Declaration& cls, const Declaration& from, SymbolTable& st,
                                    const InstanceRegistry& registry, bool& directly, bool* barred = nullptr,
                                    int depth = 0);
// Does `declval<target>() = declval<source>()` call an implicit operator of such a base, rather than a declared one?
bool assigned_by_implicit_of_base(const Node& target, const Node& source, SymbolTable& st, const Scope* scope);
// ... the assignment `x = y`, an expression?
bool implicit_of_base_is_chosen(const Node& assignment, SymbolTable& st, const Scope* scope,
                                const InstanceRegistry& registry);
// The pointer to function a captureless closure gives where a `to` is wanted. A generic one makes it
// from the parameters of `to` ([expr.prim.lambda.closure]/9), and returns what its body returns for
// them. `*guessed`: that is not known, and taken to be the wanted type.
NodePtr closure_function_pointer(const Node& from, const Declaration& cls, const Node& to, SymbolTable& st,
                                 const Scope* scope, bool* guessed = nullptr);
bool is_concrete_referent(const Node& t);
NodePtr array_without_cv(const Node& t, unsigned& cv, SymbolTable& st, const Scope* scope);
bool class_converts_to_by_name(const Scope& cls_scope, const Node& target,
                               SymbolTable& st);
NodePtr type_a_decltype_denotes(const Node& t, SymbolTable& st, const Scope* scope);

// Forward decl: `conversion_rank` has two trailing inputs —
// `allow_udc` suppresses further user-defined-conversion recursion
// when matching a constructor's parameter type, and `arg_cat` is the
// argument EXPRESSION's value category, which the reference arm hands
// to `refbind::ref_binding` ([dcl.init.ref]/5: `T&&` refuses a related
// lvalue, a non-const `T&` an rvalue). There is no default: every
// caller states the category it knows — `Unknown` when it ranks a
// bare TYPE (a referent, a probe's unwrapped type, a by-value
// parameter) or an expression whose category it cannot prove. A
// proven rvalue (`XValue` / `PRValue`) is what lets the predicate
// PROVE `RvalueToNonConstLref`; `Unknown` keeps every historical
// "not known to be an lvalue" answer.
int conversion_rank(const Node& arg_type, const Node& param_type,
                     SymbolTable& st, const Scope* scope,
                     const Scope* param_scope,
                     bool allow_udc,
                     refbind::Category arg_cat);

// #2172 — reference compatibility ([dcl.init.ref]/4), as a TEST, not
// as a rank band. The reference arm of `conversion_rank` (and every
// consumer reading "inner <= kRankCvAdjust" as "reference-related")
// used the rank of the REFERENT conversion as the answer — but that
// rank is an implicit-conversion-sequence rank: `int*` → `volatile
// int*` / `const int*` is a qualification ADJUSTMENT, Exact Match
// ([conv.qual], [over.ics.scs]/3), and still `volatile int*&` /
// `const int*&` can NOT bind an `int*` lvalue — `int**` → `const
// int**` is not a qualification conversion, so the referent is not
// reference-compatible and the binding needs a temporary, which a
// non-const (or volatile) lvalue reference refuses ([dcl.init.ref]
// /5.4). The same for `B*&` from `D*`, `void*&` from `int*`, `long&`
// from `int`.
//
// ONE-SIDED: answers `Unknown` unless both sides are shapes it can
// read completely — a chain of pointers (cv at every level) ending in
// a fundamental type or a concrete class on BOTH sides, or two
// fundamental types. A class referent at the top (derived → base
// binding, a conversion function) and every dependent / alias-template
// spelling stay `Unknown`, so the caller keeps its historical answer.
enum class RefBinding {
    Unknown,
    Compatible,          // binds directly ([dcl.init.ref]/5.1)
    RelatedNotCompatible,// similar types, not a qualification conversion
    Unrelated,           // not similar: the binding needs a temporary
};

// Defined with the operator-candidate helpers below: the enumeration a
// TYPE node names (through cv, aliases and — when `peel_refs` —
// references), or null.
const Declaration* enum_decl_of_type_node(const Node* probe,
                                          bool peel_refs,
                                          SymbolTable& st,
                                          const Scope* scope);

bool names_nullptr_type(const Node& t, SymbolTable& st, const Scope* scope);
RefBinding classify_reference_binding(const Node& arg_type,
                                      const Node& referent,
                                      SymbolTable& st,
                                      const Scope* scope,
                                      const Scope* param_scope);

const Declaration* template_id_identity(const Node& tid,
                                        const Declaration* found);
const Declaration* resolve_class_decl(const Node& t,
                                       SymbolTable& st,
                                       const Scope* from);
const Declaration* resolve_templateid_instance(const Node& tid, const target::TargetInfo& ti);

// Is `d` an object of a namespace declared after `name`?
bool is_object_declared_after(const Declaration& d, const Node& name);

// Is `t` a function type, spelled as one or through an alias?
bool names_function_type(const Node& t, SymbolTable& st, const Scope* scope);

// The reference / constness shape of a probe argument or parameter
// type *as written* — exactly what `unwrap_type_for_probe` erases.
// Both spellings of const are folded (`const T&` parses as
// ReferenceType(QualifiedType) west and QualifiedType(ReferenceType)
// east).
// A pinned alias is read through (`using CB = const B; N(CB&)` is
// `const B&`), as `unwrap_type_for_probe` does. `unread` is set when the
// walk ends at a type that may hide a reference or a cv-qualifier it
// cannot see — a template parameter (`using E = T; H(E&)` read through
// the primary's alias), an unpinned or dependent name, an alias-template
// id (`add_const_t<B>&`), a `decltype`: a reader that would REFUSE on
// the shape must not, then.
struct ProbeRefShape {
    bool is_ref = false;
    bool is_rvalue_ref = false;
    bool is_const = false;
    bool is_volatile = false;
    bool unread = false;
};
ProbeRefShape probe_ref_shape(const Node& t);
int probe_bind_score(const ProbeRefShape& p, const ProbeRefShape& a);

// Is the constructor template `d` explicit whatever its arguments are, `explicit` and not `explicit(...)`? No candidate of
// a copy-initialisation ([over.match.copy]/1): neither its guard nor its parameters are asked.
bool is_always_explicit(const Declaration& d);

// Path (b) of `user_defined_conversion`, over an already-resolved
// target class: a non-explicit constructor of `target_cls` callable
// with ONE argument of type `arg_type` ([over.match.copy]/1.1). Shared
// with `user_conversion_exists` (#1939) so the converting-ctor rule has
// one statement.
//   * `source == nullptr` — the overload-ranking reader: "is ANY
//     non-explicit constructor viable" (a deleted one included — the
//     ranking asks only whether a user conversion sequence exists).
//   * `source != nullptr` — the `is_convertible` reader
//     ([meta.rel]/5, [over.match.copy]/1.1): `arg_type` is the
//     cv/ref-STRIPPED source type and `*source` the value category
//     (`is_ref` = lvalue) and constness of the source EXPRESSION. A
//     reference parameter binds that expression directly when its
//     referent is reference-related to the source ([dcl.init.ref]/5 —
//     `probe_bind_score`: an lvalue never binds `T&&`, a const source
//     never binds `T&`), else it binds a temporary, which a non-const
//     lvalue reference refuses. Deleted constructors TAKE PART in the
//     choice ([dcl.fct.def.delete]/2): true only when one usable
//     candidate is strictly better than every other candidate, deleted
//     or not (a tie is ambiguous — ill-formed — or not provable).
// #3109 — with `st`, an inherited constructor entry registered from a
// class-template PATTERN denotes the named base instance's constructors.
// `complete` becomes false when a base whose constructors `cls` inherits
// cannot be read: the set then proves no conversion impossible.
std::vector<const Declaration*> class_constructor_candidates(
    const Declaration& cls, SymbolTable* st = nullptr, int depth = 0,
    bool* complete = nullptr);
void drop_inherited_ctors_hidden_by_own(std::vector<const Declaration*>& ctors,
                                        const Declaration& cls, SymbolTable& st,
                                        std::size_t arg_count, const Declaration* object = nullptr);
bool is_template_parameter_of(const Declaration& d, std::string_view name);
const Declaration* constructor_inherited_from(const Declaration& ctor, const Declaration& cls);
// Is what makes an object of `cls` without arguments its implicit default constructor, or one inherited from a base
// without constructors of its own? `ctors`: class_constructor_candidates(cls).
bool default_constructor_is_implicit(const std::vector<const Declaration*>& ctors, const Declaration& cls, SymbolTable& st);
// The bases that a using-declaration of `cls` names for their constructors.
std::vector<const Declaration*> bases_whose_constructors_are_inherited(const Declaration& cls, SymbolTable& st, bool* waits = nullptr);
bool all_constructors_inherited(const std::vector<const Declaration*>& ctors, const Declaration& cls);
bool converting_ctor_accepts(const Declaration& target_cls_ref,
                             const Node& arg_type,
                             SymbolTable& st,
                             const Scope* scope,
                             const ProbeRefShape* source,
                             bool ranking = false,
                             const Declaration** selected = nullptr,
                             bool* undecided = nullptr,
                             const Declaration** refused = nullptr);

// Check user-defined conversion paths between `arg_type` and
// `param_type`:
//   (a) `arg_type` is a class with `operator <param_type>()` —
//       conversion via the source's conversion operator.
//   (b) `param_type` is a class with a non-explicit constructor
//       accepting `arg_type` (possibly via a standard conversion).
//       Single-non-default-arg constructors only; multi-arg ctors
//       qualify when all-but-the-first param has a default.
//
// Both paths skip `is_explicit` declarations — those are reserved
// for explicit-cast contexts. Returns `kRankUserConversion` on
// match, `kRankIncompat` otherwise.
const Node* alias_target_type(const Node& n, SymbolTable& st,
                              const Scope* scope);
int user_defined_conversion(const Node& arg_type,
                             const Node& param_type,
                             SymbolTable& st,
                             const Scope* scope);
const Declaration* resolve_qname_member(const Node& qname,
                                          SymbolTable& st,
                                          const Scope* scope);
const Node* nullptr_t_builtin_node();
const Node* reduce_structural_alias(const Node& t);
const Declaration* pinned_type_decl(const Node& n);
bool same_pinned_type(const Node& a, const Node& b);

// #1454 — `types_equal` (deduce_types.cpp) is a STRUCTURAL comparison: it
// reads `kind` / `text` / `punct_id` and NEVER the pin, so two classes
// that share a LEAF name in two different namespaces — `a_logic::Match`
// and `b_logic::Match`, both written bare inside their own namespace —
// compare EQUAL. `conversion_rank`'s identity shortcut then handed a
// parameter naming one of them kRankExact against an argument of the
// other, and an already-materialised `commit<a_logic::Match>` (a
// CONCRETE candidate, so it outranks the template it came from) swallowed
// every later `commit(b_logic::Match&)` call: the second instance was
// never requested and the wrong body ran (silently, when the two layouts
// happen to agree — cpplet's own ten `*_logic::Match` structs).
//
// The fix is the rule `provably_different_canonical_type` (#1394)
// already states for NAMED types: two types the registry-key contract
// spells DIFFERENTLY are two types. It is not asked on every identity
// hit, though — the two nodes are structurally identical by
// construction here, so the only thing that can separate them is a
// PIN, and `pins_disagree` is the cheap question that says whether it
// is worth spelling at all.
bool provably_different_canonical_type(const Node& a, const Node& b, const target::TargetInfo& ti);
bool same_function_signature(const Node& a, const Node& b,
                             const target::TargetInfo& ti);

// #1394's resolver, used by the #1396 base walk below; defined after
// `conversion_rank` because its TemplateId leg belongs with the other
// registry probes.
const Declaration* class_decl_of_type(const Node& t, SymbolTable& st,
                                      const Scope* scope);
bool derives_from_spelled_base(const Declaration* derived, const Node& target,
                               SymbolTable& st, int depth,
                               std::unordered_set<const Declaration*>& seen);

// [dcl.init.ref]/5 as ONE predicate — see semantics/ref_binding.h. The
// reference arm of `conversion_rank` below decides through it and maps
// the verdict onto the rank ladder.
//
// `kSubRefBindInvalid` is the historical FINITE penalty of the two
// distrusted bindings — `T&&` from an lvalue, a non-const `T&` from an
// argument not known to be an lvalue — kept ONLY on the `Unknown`
// verdicts the predicate cannot decide (a dependent or aliased referent,
// an unknown category, a class relation it does not read). A binding it
// PROVES forbidden is `NotViable` and rejected outright (refbind S3:
// before, `LvalueToRref` / `RvalueToNonConstLref` paid this penalty and
// the candidate stayed in the set, where it could cross a viable
// sibling's ranks or beat the implicit copy / move).
constexpr int kSubRefBindInvalid = 100;
// #3021 — the class has no base and, provably, no conversion function
// (`class_has_no_conversion_function`): an expression of it is
// reference-related to its own class only and converts to nothing by
// itself. For the reference-binding verdict below (defined after the
// conversion-function reader).
bool class_reaches_no_other_type(const Declaration& cls, SymbolTable& st);
// Neither the class nor a base of it is a specialisation of a template of that name.
bool class_provably_no_specialization_of(const Declaration& cls, std::string_view name, SymbolTable& st,
                                         int depth = 0);
// Does an rvalue reference `p` bind what the conversion function chosen for the
// object of `arg_type` returns ([dcl.init.ref]/5.3.2, /5.4.1)? Not the lvalue of a
// related type. No value where no conversion function is chosen or it is not read.
std::optional<bool> converted_object_binds(const Node& arg_type, unsigned arg_cv, bool src_lvalue,
                                           const Node& p, SymbolTable& st, const Scope* scope,
                                           const Scope* param_scope);

}  // namespace overload_internal

namespace refbind {

bool class_bases_fully_read(const Declaration* d);
const Node* peel_ref_and_cv(const Node* x);
const Declaration* class_of(const Node& t, SymbolTable& st,
                            const Scope* scope);
bool class_has_lvalue_ref_conversion(const Declaration& cls);
NodePtr reference_behind_alias(const Node& p, SymbolTable& st);

}  // namespace refbind

bool conversion_is_ambiguous(const Node& arg, const Node& type, const Node& param, SymbolTable& st,
                             const Scope* scope, const Scope* param_scope);

namespace overload_internal {

NodePtr collapsed_reference(const Node& t, SymbolTable& st, const Scope* scope);
NodePtr add_cv_wrappers(NodePtr out, unsigned q);
NodePtr alias_cv_exposed_type(const Node& arg_type, SymbolTable& st,
                              const Scope* scope, bool through_reference);
NodePtr reference_to(NodePtr referent, PunctuatorId form, const Node& at);
NodePtr alias_cv_exposed_reference(const Node& p, SymbolTable& st, const Scope* scope);
NodePtr prvalue_cv_adjusted_type(const Node& t, SymbolTable& st,
                                 const Scope* scope);

bool names_scalar_type(const Node* type, SymbolTable& st, const Scope* scope, bool enums);
void by_value_param_views(const Node*& arg, const Node*& param, SymbolTable& st,
                          const Scope* scope, const Scope* param_scope);

// Each `decltype` in `n` becomes the type it denotes, where that is known.
void name_decltypes(NodePtr& n, SymbolTable& st, const Scope* scope);

// Names the types in `condition`, that of an exception specification with the arguments of a specialization in it: what an
// alias stands for, the class that is deduced for `Box(t)`, and with `own_parameters`, where `scope` declares the
// parameters of the function with their types, each `decltype(t)`.
void name_types_of_condition(NodePtr& condition, SymbolTable& st, const Scope* scope, bool own_parameters);

// Sum the per-position conversion ranks for an arg sequence against
// a candidate's declared params. Returns kRankIncompat if any
// position is incompatible; otherwise the sum. Un-inferable arg
// positions contribute 0 (and don't disqualify).
// `pre_arg_types` (#638): per-CALL-SITE cache of the args' inferred
// types, computed once by pick_best and shared across every candidate
// of that call. Without it this function re-ran infer_type (a deep
// AST copy per arg) for EACH candidate — N call sites against an
// N-strong overload set paid N² infer_type walks PER RESOLVE ROUND,
// the measured ~x²·⁰ frontend blowup on large overload sets. A null
// entry in the cache means "uninferable" and keeps the historical
// kRankIncompat rejection for concrete candidates.
// w73 — defined with the [over.over] selector below.
int rank_function_set_argument(const Node& arg, const Node& param_type,
                               SymbolTable& st, const Scope* param_scope,
                               const Scope* call_scope);

// A braced argument has no type of its own ([over.ics.list]). Rank it
// against the destination, keeping post-selection errors separate from
// conversion viability. Unknown candidates must not disappear from a set.
struct ListConversion {
    int rank = kRankIncompat;
    bool known = true;
    const char* error = nullptr;
};
std::vector<const Declaration*> member_call_candidates(
    const std::vector<Declaration*>& hit_set, bool is_dtor_call);
const Node* list_type_core(const Node* t, SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry);
const Node* initializer_list_element(const Node& type, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry);
bool verdict_bases_known(const Declaration& cls,
                         const std::vector<const Declaration*>* concrete = nullptr);

// Is `operand`, in the body of a lambda, made of a class of the copy of that body, the `operator()` of the closure class? A
// lambda inside returns such an object. The names of the body itself mean another declaration of the class.
bool is_of_a_copied_body(const Node& operand, SymbolTable& st, const Scope* scope);

ListConversion list_conversion(const Node& list, const Node& target,
                               SymbolTable& st, const Scope* scope,
                               const Scope* target_scope,
                               const InstanceRegistry* registry,
                               bool direct = false);
int list_argument_rank(int rank, bool initializer_list);
bool arg_is_lvalue(const Node& arg, const Node* inferred);
refbind::Category proven_rvalue_category(const Node& arg,
                                         const Node* inferred);

refbind::Category arg_category(const Node& arg, const Node* inferred,
                               SymbolTable& st, const Scope* scope,
                               int depth = 0);
bool unpinned_field_type_is_class(const Declaration& f, SymbolTable& st);
refbind::Category member_access_category(const Node& e, SymbolTable& st,
                                         const Scope* scope, int depth,
                                         bool& answered);

bool conditional_converts_scalars(const Node* x, const Node* y, SymbolTable& st, const Scope* scope);
refbind::Category category_of_cast(const Node& e, SymbolTable& st, const Scope* scope);

// A type read level by level through cv and aliases: pointers, pointers to members and arrays from
// the outside in, then the builtin type, function type, class or enumeration
// they end in. The cv of an array is its elements' ([basic.type.qualifier]/3).
struct TypeShape {
    struct Level {
        NodeKind kind = NodeKind::BuiltinType;   // PointerType, MemberPointerType, ArrayType, or the core's own
        unsigned cv = 0;
        std::int64_t extent = -1;
        const Declaration* of = nullptr;   // the class of a pointer to member
    };
    std::vector<Level> levels;
    const Node* core = nullptr;
    const Declaration* named = nullptr;   // the class or enumeration
    bool is_class = false;

    bool pointer() const { return levels[0].kind == NodeKind::PointerType; }
    bool pointer_to_member() const { return levels[0].kind == NodeKind::MemberPointerType; }
    bool array() const { return levels[0].kind == NodeKind::ArrayType; }
    bool function() const { return levels.size() == 1 && core->kind == NodeKind::FunctionType; }
    bool builtin(KeywordId k) const {
        return levels.size() == 1 && core->kind == NodeKind::BuiltinType && core->keyword_id == k;
    }
    // Neither pointer, array, function nor class.
    bool scalar_core() const {
        return levels.size() == 1 && !is_class && core->kind != NodeKind::FunctionType;
    }
    // The first level whose cv is not the type's own top-level cv.
    std::size_t inner() const {
        std::size_t i = 0;
        while (levels[i].kind == NodeKind::ArrayType) ++i;
        return i + 1;
    }
};
bool is_scoped_enumeration(const Declaration& e);
std::optional<TypeShape> type_shape(const Node& type, SymbolTable& st, const Scope* scope,
                                    std::optional<std::int64_t> unknown_bound = std::nullopt);
bool same_shape_core(const TypeShape& a, const TypeShape& b, SymbolTable& st,
                     bool any_noexcept = false);
bool similar_shapes(const TypeShape& a, const TypeShape& b, SymbolTable& st);

// The standard conversion sequence of one argument at one parameter
// ([over.best.ics], [over.ics.scs]).
struct StandardSequence {
    enum class State { Unknown, NotViable, Viable };
    State state = State::Unknown;
    int rank = kRankExact;       // the band, with the sub-rank of an arithmetic conversion
    bool identity = true;        // but for an lvalue transformation
    bool to_bool = false;        // from a pointer
    bool to_void = false;
    bool from_null = false;      // from a null pointer constant
    const Declaration* from_class = nullptr;   // derived-to-base, of the object
    const Declaration* to_class = nullptr;     // or of what the pointer points to
    const Declaration* to_member_of = nullptr; // base-to-derived, of a pointer to member
    int reference = 0;           // 1 an lvalue reference, 2 an rvalue reference
    bool binds_rvalue = false;   // a temporary included
    bool binds_function = false;
    bool any_object = false;     // the object of a member without a ref-qualifier ([over.ics.rank]/3.2.3)
    TypeShape yields;            // the parameter's type, a reference's referent
};

// `arg_type` is the type of the expression `arg`.
bool null_pointer_constant_for(const Node& arg, const Node& param, SymbolTable& st,
                               const Scope* param_scope, const InstanceRegistry* registry);
StandardSequence standard_sequence(const Node& arg, const Node& arg_type,
                                   refbind::Category category, const Node& param,
                                   SymbolTable& st, const Scope* scope,
                                   const Scope* param_scope);
std::optional<bool> array_reference_binds(const Node& reference, const Node& from, refbind::Category category,
                                          SymbolTable& st, const Scope* scope, const Scope* reference_scope,
                                          bool* related = nullptr);
StandardSequence sequence_from_result(const Node& result, const Node& param, SymbolTable& st,
                                      const Scope* result_scope, const Scope* param_scope);
int compare_standard_sequences(const StandardSequence& a, const StandardSequence& b,
                               SymbolTable& st);
bool same_parameter(const StandardSequence& a, const StandardSequence& b, SymbolTable& st);

// The rank of an argument that is no class object: what the sequence says where
// `rank` finds no conversion or distrusts the binding, and none where the sequence
// is proven not to exist.
bool object_has_no_conversion_function(const Declaration& cls, bool is_const, SymbolTable& st,
                                       const Node* param = nullptr, const Scope* param_scope = nullptr,
                                       refbind::Category category = refbind::Category::Unknown, int depth = 0);
bool verdict_is_closure_class(const Declaration* cls);
bool closure_not_made_from(const Declaration& closure, const std::vector<const Node*>& arguments, SymbolTable& st,
                           const Scope* scope);
const Node& strip_cv_ref(const Node& t);
const Declaration* closure_call_operator(const Declaration& cls);
bool function_pointer_reaches_not(const Node& param, SymbolTable& st, const Scope* scope);
int decided_standard_rank(int rank, const Node& arg, const Node& arg_type,
                          refbind::Category category, const Node& param, SymbolTable& st,
                          const Scope* scope, const Scope* param_scope);
int rank_args_vec(const Declaration& cand,
                   const std::vector<const Node*>& args,
                   SymbolTable& st,
                   const Scope* scope,
                   std::vector<int>* out_ranks = nullptr,
                   const std::vector<NodePtr>* pre_arg_types = nullptr,
                   const InstanceRegistry* registry = nullptr,
                   bool* undecided = nullptr,
                   bool* ambiguous = nullptr);

// Result of overload picking. Exactly one of `concrete` / `template_decl`
// is set on success; both null means no winner. Template wins carry the
// deduced SubstitutionMap and lifetime storage so the caller can
// materialise the instance via `instantiate_on_demand`.
//
// This split contract is the slice-C3 design: the picker analyses
// candidates and produces a verdict, but does not mutate the symbol
// table. Materialisation is the caller's responsibility — keeps
// pick_best pure and side-effect-free.
struct PickResult {
    const Declaration* concrete = nullptr;
    const Declaration* template_decl = nullptr;
    SubstitutionMap template_mapping;
    SubstitutionPackMap template_pack_mapping;
    std::vector<NodePtr> mapping_storage;
    bool on_trust = false;   // the constraints of `template_decl` had no answer yet
};

// The bindings as the registry keys them ([temp.arg]/9). One deduced from a type that is no declaration's
// (`vector<T>`, what `make<T>(x)` returns, or an alias argument written `vector<int>`) was never
// default-filled in place, and spells a second key: `f<vector<int>>` beside `f<vector<int, allocator<int>>>`,
// two instances with a closure class each. `storage` owns what is completed.
void complete_deduced_arguments(SubstitutionMap& mapping, SubstitutionPackMap& pack_mapping,
                                std::vector<NodePtr>& storage, const target::TargetInfo& ti);

// #1394 — what a caller needs to tell "this call has no viable
// candidate" from "this call was not decidable here". `pick_best`
// answers only with a winner, and a null winner conflates four very
// different things: nothing matched the ARITY (that shape keeps its
// own #294-family diagnostic), an argument had no readable type (the
// ranker had nothing to rank — silence), every candidate ranked
// `kRankIncompat` (the real verdict), and an ambiguity (already
// reported by `validate_ambiguous_calls`). The probe carries the two
// facts the pin site cannot recompute for free: how many candidates
// passed the arity gate, and the per-argument inferred types the
// ranker actually read.
struct PickProbe {
    bool undecided = false;
    int arity_matches = 0;   // candidates that passed the arity gate
    int viable = 0;          // candidates the ranker did NOT refuse
    int braced_non_deduced = 0; // proved missing bindings, not ranker gaps
    // Associated constraints that evaluated to false.
    int constrained_out = 0;
    // Associated constraints that evaluated to false, those included, or a
    // signature with no type for the deduced arguments: enough to refuse
    // the candidate in a requirement, not for an error.
    int substitution_fails = 0;
    // Candidates left out because the value of their associated constraints is not known.
    int constraint_undecided = 0;
    // Those of the viable ones whose associated constraints nobody can judge yet.
    int viable_on_trust = 0;
    // #2043 r2 — the pick returned "no unique best" because two maximal
    // candidates' conversion vectors cross ([over.match.best]/2).
    bool ambiguous = false;
    bool reference_ambiguity = false; // proven in identity-reference comparison
    bool namespace_ambiguity = false; // tied candidates denote distinct namespace entities
    // The templates that take the arguments alike, are equally specialized and equally constrained.
    std::vector<const Declaration*> tied_templates;
    std::vector<NodePtr> arg_types;
};

// The compound type `t` cannot be formed from its parts: a pointer to a reference, an array of `void`.
bool compound_type_cannot_be_formed(const Node& t, SymbolTable& st, const Scope* scope);

bool signature_type_prunes(const Node& t, const SubstitutionMap& mapping,
                           const SubstitutionPackMap& pack_mapping,
                           SymbolTable& st, const Scope* scope,
                           const Node* param_list, MemberWanted wanted = MemberWanted::Type);
bool constant_does_not_convert(const Node& value, const Node& type, SymbolTable& st, const Scope* scope,
                               const Scope* type_scope);
bool holds_requires_or_fold(const Node& n);
// `typename Q::template in<int>` or `typename Q::K::template in<int>::type` with a class put in for `Q`: `K` and `in` are
// the members of that class from now on.
void name_member_templates(Node& type, SymbolTable& st);
// `Derived::in<int>` where a base of `Derived` declares `in`: it is `Base::in<int>`, one class, and is named so from now
// on. `Waits`: `Derived`, or one of its bases that may have the name, is no instance yet.
enum class InheritedTemplate { None, Named, Waits };
InheritedTemplate name_inherited_member_template(Node& id, SymbolTable& st, InstanceRegistry& registry);

}  // namespace overload_internal

extern thread_local long g_operator_classes_waited_for;
// Is the class of a parameter of the type `t` a specialization without an instance yet? It is requested.
bool request_parameter_class(const Node& t, const Scope* scope, SymbolTable& st);

bool one_type_in_two_scopes(const Node& a, const Scope* sa, const Node& b, const Scope* sb, SymbolTable& st);

namespace overload_internal {

int rank_template_candidate(const Declaration& cand,
                             const std::vector<const Node*>& args,
                             SymbolTable& st,
                             const Scope* scope,
                             const Node* explicit_template_args,
                             SubstitutionMap& out_mapping,
                             SubstitutionPackMap& out_pack_mapping,
                             std::vector<NodePtr>& out_storage,
                             std::vector<int>* out_ranks = nullptr,
                             const InstanceRegistry* registry = nullptr,
                             bool* undecided = nullptr,
                             bool* braced_non_deduced_failure = nullptr,
                             bool* constraint_undecided = nullptr,
                             bool* constraint_failure = nullptr,
                             bool* substitution_fails = nullptr);
// `scope`: where the call stands.
const Declaration* materialise_pick(PickResult& pick,
                                     SymbolTable& st,
                                     InstanceRegistry& registry,
                                     Diagnostics& diagnostics,
                                     const Scope* scope);
const Declaration* materialise_pick_with_outer(
    PickResult& pick,
    const Declaration* outer_class_inst,
    SymbolTable& st,
    InstanceRegistry& registry,
    Diagnostics& diagnostics,
    const Scope* scope);
std::vector<const Declaration*> drop_templates(
    const std::vector<const Declaration*>& in);

// Method ref-qualifier from the FuncDef's punct_id (recorded by the
// parser): Amp = `&`, LogicalAnd = `&&`, else none. CB-162.
enum class MemberRefQual { None, Lvalue, Rvalue };
MemberRefQual member_ref_qual(const Declaration* d);

// #2043 — the IMPLICIT OBJECT ARGUMENT of a member call
// ([over.match.funcs]/4-5): the receiver's cv and value category. A
// member-call ranker hands it to `pick_best`, which ranks it as the
// FIRST argument through `object_param_rank` — the one predicate for
// "may this member be called on this object, and how well does the
// object bind". Absent (null) for a non-member call.
struct ObjectArg {
    bool is_const = false;
    bool is_volatile = false;
    bool is_rvalue = false;
};
// [over.match.best]/2: a STATIC member has no implicit object
// parameter, and its (invented) one is neither better nor worse than
// any other candidate's — this sentinel compares EQUAL to every rank.
constexpr int kNoObjectIcs = -2;
int object_param_rank(const Declaration& d, const ObjectArg& obj);
bool expression_object_arg(const Node& recv, const Scope* scope,
                           ObjectArg& obj, SymbolTable* st, bool pointee = false);
bool variable_object_arg(const Declaration& var, const Scope* scope,
                         ObjectArg& obj, SymbolTable& st);
bool is_ctor_decl(const Declaration& d);
const Node* conversion_call_result_type(const Node& declared, SymbolTable& st,
                                       const Scope* scope);

// The user-defined conversion of one argument at one parameter ([over.ics.user]).
struct UserSequence {
    const Declaration* conversion = nullptr;
    int second_rank = kRankIncompat;
    NodePtr result_type;
    std::string specialization;
    const Declaration* target_class = nullptr;
    bool target_reference = false;
    StandardSequence second;
    bool ambiguous = false;   // [over.best.ics.general]/10
};
UserSequence user_sequence_of(const Node& arg, const Node& at, const Node& pt, SymbolTable& st,
                              const Scope* scope, const Scope* param_scope,
                              const InstanceRegistry* registry);

bool candidate_refused_by_proof(SymbolTable& st, const Declaration* d,
                                const std::vector<const Node*>& args,
                                const std::vector<NodePtr>& arg_types,
                                const std::vector<const Declaration*>& raw,
                                const Scope* scope, bool object_given = false);

// Definition beside `function_constraints_equivalent`.
void drop_members_hidden_by_derived(std::vector<const Declaration*>& functions, SymbolTable& st);

bool templates_have_other_parameters(const Declaration& a, const Declaration& b, const target::TargetInfo& ti);
PickResult pick_best(const std::vector<const Declaration*>& all_functions,
                      const std::vector<const Node*>& args,
                      SymbolTable& st,
                      const Scope* scope,
                      const Node* explicit_template_args = nullptr,
                      const InstanceRegistry* registry = nullptr,
                      PickProbe* probe = nullptr,
                      const ObjectArg* object = nullptr,
                      bool report_equal_sequences = false,
                      bool namespace_ambiguity_only = false);
const Node* chosen_param_type(const PickResult& pick, std::size_t i, const SymbolTable& st,
                              NodePtr& signature);

struct ConstructorChoice {
    enum class Result { Unknown, None, Refused, Found };   // Refused: an ambiguity, a deleted or barred one
    Result result = Result::Unknown;
    const Declaration* constructor = nullptr;   // null for `Found`: an implicit one
    bool implicit_move = false;
    bool converted = false;   // by a conversion function of the argument first
    bool deleted = false;     // with `Refused`
    PickResult pick;
};
// What a conversion function of an argument of another class makes for a new object of the class `cls`:
// the object `Itself` (a prvalue of the class, [dcl.init.general]/16.6.1), or a `Glvalue` that the copy or move
// constructor takes. `Refused`: a constructor is as good a candidate. `Unknown`: there is no such function, or a
// constructor (a template among them) is not compared with it here.
struct ConvertedObject {
    enum class Way { Unknown, Refused, Itself, Glvalue };
    Way way = Way::Unknown;
    const Declaration* conversion = nullptr;
    NodePtr result;
};
ConvertedObject converted_object(const Node& target, const Declaration& cls, const std::vector<const Declaration*>& ctors,
                                 const Node& argument, SymbolTable& st, const Scope* scope, bool copy_init);
ConstructorChoice choose_constructor(const Node& type, const Declaration& cls,
                                     const std::vector<const Declaration*>& declared,
                                     const std::vector<const Node*>& arg_types, SymbolTable& st,
                                     const Scope* scope, bool copy_init, bool* undecided,
                                     const std::vector<bool>* prvalues = nullptr, const Node* zero = nullptr);
std::optional<bool> parameter_initialised(const Node& type, const Scope* type_scope, const Node& arg,
                                          SymbolTable& st, const Scope* scope);
bool takes_a_deleted_copy(const Declaration& d, const std::vector<const Node*>& args,
                          const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope,
                          const PickResult* pick = nullptr);
bool drop_explicit_constructors(std::vector<const Declaration*>& ctors, const Declaration& cls,
                                const std::vector<const Node*>& args, SymbolTable& st,
                                const Scope* scope, const InstanceRegistry* registry);
bool function_has_body(const Declaration* d);
std::unordered_map<std::string_view, int> tparam_index_map(
    const Declaration* d);
bool types_equal_modulo_tparams(
    const Node& a, const Node& b,
    const std::unordered_map<std::string_view, int>& ma,
    const std::unordered_map<std::string_view, int>& mb);
std::optional<bool> builtin_param_types_same(const Node* a, const Node* b,
                                             const target::TargetInfo& ti);
bool function_param_lists_equal(const Declaration* a, const Declaration* b,
                                const target::TargetInfo* ti = nullptr,
                                bool returns_too = true);
bool function_param_lists_provably_differ(const Declaration* a, const Declaration* b,
                                          const target::TargetInfo& ti);

// Drop forward declarations from a function-template candidate set
// when a body-bearing sibling with the same signature is present.
// CB-69: `<utility>::exchange` carries a duplicate `template<…> T
// exchange(T&, U&&)` redeclaration (a noexcept-only forward decl
// without a body) right after the defined template. The picker
// would otherwise see two equally-ranked candidates, partial
// ordering finds them mutually-equivalent, and the call resolves
// as ambiguous — even though the standard semantics is "the
// forward and the definition declare the SAME function template,
// the body is the one that owns the implementation."
// #638 — memoization for the dedup below. Every CALL SITE against
// the same overload set used to re-run the two all-pairs
// signature-compare loops (deep type equality per pair): N call
// sites × an N-strong set = O(N³) work per resolve round, the
// measured frontend blowup on large overload sets (the profiler put
// ~45% of the whole compile inside drop_forward_redeclarations).
// The candidate set for a given name is the same Declaration
// pointers in the same order at every site, so the result is keyed
// by the input vector (hash of the pointers, full-vector equality on
// hit). Cleared at every resolve_overloads entry — instances
// materialised between rounds change the buckets, and nothing may
// dangle across passes.
struct DropFwdCacheEntry {
    bool canonical_types = false;
    std::vector<const Declaration*> in;
    std::vector<const Declaration*> out;
};
extern thread_local std::unordered_map<std::size_t,
                                 std::vector<DropFwdCacheEntry>>
    g_drop_fwd_cache;
const Node* function_param_list_node(const Node& fn);
const Node* function_param_list_node(const Declaration& d);
void carry_default_args_forward(const Declaration* from,
                                 const Declaration* to);
bool function_return_types_equal(const Declaration* a, const Declaration* b,
                                 const target::TargetInfo* ti);
bool function_constraints_equivalent(const Declaration* a,
                                     const Declaration* b);
void drop_forward_redeclarations(
    std::vector<const Declaration*>& functions,
    const target::TargetInfo* ti = nullptr);
std::vector<const Declaration*> function_decls_of(const LookupResult& res);
std::vector<const Declaration*> filter_functions(const LookupResult& res,
                                                  const Node* call_site = nullptr,
                                                  const target::TargetInfo* ti = nullptr);
std::vector<const Declaration*> dedupe_by_ast_node(
    const std::vector<const Declaration*>& a,
    const std::vector<const Declaration*>& b);
bool adl_allowed(const LookupResult& ordinary);
bool call_adl_allowed(const LookupResult& ordinary);
std::string callee_spelling(const Node& callee);

// #1394 — the reference / cv wrappers peeled off a type node, with
// what was peeled reported. Local twin of `probe_ref_shape` (declared
// 2500 lines below, after this pin site); both spellings of const are
// folded (`const T&` west, `T const&` east).
struct RefCvShape {
    const Node* core = nullptr;
    bool is_ref = false;
    bool is_rvalue_ref = false;
    bool is_const = false;
    bool other_wrapper = false;   // pointer / array / function / …
};
RefCvShape peel_ref_cv(const Node& t);
bool verdict_has_pack_param(const Declaration& d);
const Node* verdict_class_body(const Declaration& cls);

}  // namespace overload_internal

NodePtr member_asked_in_instance(const Node& name);

namespace overload_internal {

// `to`: one that yields what no standard conversion takes there is none either
// ([over.best.ics]/4).
struct ConversionTarget {
    const Node& param;
    SymbolTable& st;
    const Scope* scope;
    bool const_object = false;   // for a member that is not `const`: not callable
    bool no_null = false;        // instead of `param`: anything but a `nullptr_t`
    bool function = false;       // instead of `param`: a function or a pointer to one
    // The `operator()`s of the object that is called: the pointer that a closure among its bases converts to takes
    // the arguments of the closure's own, and adds nothing beside it.
    const std::vector<Declaration*>* called = nullptr;
    // `param` is initialized from an argument: by no `explicit` function. Not set where a call is diagnosed:
    // the lowering names the function.
    bool argument = false;
    mutable bool uncallable = false, refused = false;   // what was met

    // A class with uncallable ones only is the lowering's to name.
    bool proven() const { return refused || !uncallable; }
};

bool may_name_a_function(const Node& t, SymbolTable& st, const Scope* scope);
bool class_has_no_conversion_function(const Declaration& cls, int depth,
        SymbolTable* st = nullptr, const InstanceRegistry* registry = nullptr,
        const ConversionTarget* to = nullptr);

// No converting constructor ([class.conv.ctor]) in `cls`: every
// user-declared constructor takes no parameter, or is a non-explicit
// constructor whose FIRST parameter is a copy / move form (`[cv] X&` /
// `[cv] X&&`) — which [over.best.ics]/4 does not consider for this
// conversion. No constructor template, no `explicit` constructor with a
// parameter (see below), no `...` / pack parameter and no inheriting
// `using` may exist at all.
//
// With `source` (an argument), a constructor whose first parameter that
// argument PROVABLY cannot initialise converts nothing either: `H(B*)`
// for the address of a `const D` (#2498), `Box(M&&)` for an `M` lvalue
// (#1388). [over.best.ics]/4 allows no second user-defined conversion
// there, so the proof is asked for with `nested` set.
struct ConversionSource {
    const Node& type;
    const Node& arg;
    SymbolTable& st;
    const Scope* scope;
};

bool arg_provably_cannot_bind(const Node& pt, const Node& at, const Node& arg,
                              const Declaration& cand, SymbolTable& st,
                              const Scope* scope, std::string& why,
                              bool ranker_refused = true, bool nested = false);
bool ctor_param_refuses(const Node& p0, const Declaration& ctor,
                        const ConversionSource& source);
bool lvalue_proven_for_verdict(const Node& arg, SymbolTable& st,
                               const Scope* scope);
bool constraints_proven_unsatisfied(const Declaration& d, SymbolTable& st,
                                    const Scope* scope);
bool candidate_provably_nonviable(const Declaration& d,
                                  const std::vector<const Node*>& args,
                                  const std::vector<NodePtr>& arg_types,
                                  SymbolTable& st, const Scope* scope,
                                  std::string& why, bool ranker_refused = true);
bool verdict_arg_list(const std::vector<const Node*>& args,
                      const std::vector<NodePtr>& arg_types,
                      std::string& out, const target::TargetInfo& ti);
void note_undecided_using(const Scope* class_scope, std::string_view name,
                          const Node& at, const target::TargetInfo& ti);
void note_nondeduced_braced_call(const Node& callee,
                                const std::vector<const Node*>& args,
                                const PickProbe& probe);
bool explicit_args_exceed_every_candidate(
        const std::vector<const Declaration*>& functions,
        const Node* tpl_args, std::size_t* widest);
bool adl_set_complete(const Node& callee, const std::vector<NodePtr>& arg_types,
                      std::size_t n_args, const target::TargetInfo& ti);
void note_excess_explicit_args(Node& callee,
                               const std::vector<const Declaration*>& functions,
                               const Node* tpl_args,
                               const PickProbe& probe,
                               std::size_t n_args,
                               bool member_call, const target::TargetInfo& ti);
bool unviable_verdict_wanted();
void record_or_stamp_unviable(Node& stamp_on, const Node& at,
                              std::string message,
                              bool needs_use_proof = false);

template <class Note>
void note_ranker_refusal(const Node& stamp_on, const Note& note) {
    if (!g_record_unviable && g_instance_body_depth > 0) {
        g_ranker_proofs_only = true;
        note();
        g_ranker_proofs_only = false;
        if (stamp_on.call_proven_unviable) return;
    }
    note();
}
void note_unviable_call(Node& callee,
                        const std::vector<const Node*>& args,
                        const std::vector<const Declaration*>& functions,
                        const PickProbe& probe,
                        SymbolTable& st,
                        const Scope* scope);
const Declaration* sole_function_named(
        const std::vector<const Declaration*>& functions);
bool instance_beside_its_template(const Declaration* d,
                                  const std::vector<const Declaration*>& set);
bool every_candidate_constrained_out(const PickProbe& probe);
bool candidate_substitution_fails(SymbolTable& st, const Declaration* d,
                                 const std::vector<const Node*>& args, const Scope* scope,
                                 const Node* explicit_template_args = nullptr);
bool note_constrained_out_call(Node& stamp_on, const std::string& name,
                               const std::vector<const Node*>& args,
                               const PickProbe& probe, SymbolTable& st);
void note_sole_candidate_unviable(Node& stamp_on, const std::string& name,
                                  const std::vector<const Node*>& args,
                                  const std::vector<const Declaration*>& functions,
                                  const Declaration* picked,
                                  const PickProbe& probe, SymbolTable& st,
                                  const Scope* scope);
bool object_converts_to_nothing(const std::vector<const Declaration*>& found,
                                SymbolTable& st, const Scope* scope);

}  // namespace overload_internal

void reduce_probe_type(NodePtr& type, SymbolTable& st, const Scope* scope);

namespace overload_internal {

std::vector<NodePtr> explicit_template_parameters(const Declaration& d, const Node* tpl_args, std::size_t arity,
                                                  SymbolTable& st);

bool explicit_specialization_refused(const Declaration& d, const Node* tpl_args,
                                     const std::vector<const Node*>& args,
                                     const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope);
bool explicit_template_provably_nonviable(
        const std::vector<const Declaration*>& functions, const Node* tpl_args,
        const std::vector<const Node*>& args,
        const std::vector<NodePtr>& arg_types, SymbolTable& st,
        const Scope* scope, std::string& why_out);

bool list_argument_refused(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st,
                           const Scope* scope);
bool uses_a_barred_conversion(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st,
                           const Scope* scope);
bool signature_refused(const Declaration& like, std::vector<NodePtr> params, const std::vector<const Node*>& args,
                       const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope);
bool explicit_specialization_no_worse(const Declaration& a, const Declaration& b, const Node* tpl_args,
                                      std::size_t arity, SymbolTable& st);
void note_explicit_template_unviable(Node& stamp_on, const std::string& name,
                                     const std::vector<const Node*>& args,
                                     const std::vector<const Declaration*>& functions,
                                     const Node* tpl_args,
                                     const PickProbe& probe, SymbolTable& st,
                                     const Scope* scope);

bool instance_member_proven_unviable(
        const Declaration& d, const std::vector<const Node*>& args,
        const std::vector<NodePtr>& arg_types, SymbolTable& st,
        const Scope* scope, std::string* why_out,
        bool* by_constraint_only);
void note_unviable_member_call(Node& method, std::string_view name,
                               const std::vector<const Declaration*>& fns,
                               const std::vector<const Node*>& args,
                               const PickProbe& probe,
                               const ObjectArg& object,
                               SymbolTable& st, const Scope* scope);
void note_unviable_assignment(Node& op_node,
                              const std::vector<const Node*>& args,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry);
void note_unviable_operator(Node& op_node,
                            const std::vector<const Node*>& args,
                            std::string_view name,
                            const std::vector<const Declaration*>& functions,
                            SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry);

// #1940 — the core of the collector, keyed on the OBJECT's type node
// rather than on a variable: [over.call.object]/1 asks only for the
// class type of the postfix-expression, so a named object (`l(1, 2)`)
// and a class prvalue (`Less{}(1, 2)`, `Less()(1, 2)`) reach ONE
// candidate set. `from` is the scope the type is spelled in (the
// variable's declaring scope for a named object).
bool collect_call_operators_of_type(
        SymbolTable& st, const Node* t, const Scope* from,
        const InstanceRegistry* registry,
        std::vector<const Declaration*>& functions);

bool has_nested_template_head(const Node& type);
bool collect_object_call_operators(SymbolTable& st,
                                   const Declaration& d,
                                   const Scope* scope,
                                   std::vector<const Declaration*>& functions,
                                   const InstanceRegistry* registry);

// c6f4b — CB-135's receiver half, hoisted with the collector above:
// when the variable `d` has a class-template-INSTANCE type (`S<int> s;
// s(42)`), the instance Declaration that owns the member-template
// `operator()` a pick materialises / looks up under
// (`S<int>::operator()<int>`). Null for a non-template class.
const Declaration* outer_class_instance_of_type(
        SymbolTable& st, const InstanceRegistry& registry,
        const Node* rt, const Scope* from);
const Declaration* object_call_outer_class_instance(
        SymbolTable& st, const InstanceRegistry& registry,
        const Declaration& d);

// #2031 — the candidate set of an ordinary call `f(args)`: lookup at
// the call (the #1601 pin re-scope included), the #682 filter, the
// callable-object re-target and the ADL merge. ONE collection shared by
// `resolve_callee` and the unevaluated ranker `pick_unevaluated_call`,
// so a `decltype` operand ranks exactly the set a real call does.
// False when the callee spells no lookup path.
struct CallCandidates {
    LookupResult res;
    std::vector<const Declaration*> functions;
    std::vector<const Node*> args_v;
    bool went_callable_object = false;
    // INPUT, set by the picker (`resolve_callee`) only: run the ADL half
    // at the call's position outside a template (#3127, below). The
    // other callers rank substituted expressions (a requirement, a
    // `decltype` / trait probe) whose nodes carry a TEMPLATE's
    // `tu_order` under a scope that need not say so; they keep the
    // whole associated set.
    bool adl_at_call = false;
};
// [over.call.func]/3 — the object of a call `f(x)` / `B::f(x)` whose
// candidates are members is `(*this)`: an lvalue with the cv of the
// function it stands in. False when that cv is not known, or when a
// candidate is no member.
bool implicit_this_object(const CallCandidates& cc, const Scope* scope, ObjectArg& object);
bool object_of_the_call(const CallCandidates& cc, const Scope* scope, ObjectArg& object, SymbolTable& st);
bool collect_call_candidates(SymbolTable& st, const Node& callee,
                             Scope* scope, const Node& args,
                             const InstanceRegistry* registry,
                             CallCandidates& out);
void resolve_callee(SymbolTable& st,
                     InstanceRegistry& registry,
                     Diagnostics& diagnostics,
                     Node& callee, Scope* scope,
                     const Node& args);
bool member_receiver_is_rvalue(const Node& e, SymbolTable* st = nullptr,
                               const Scope* scope = nullptr);

// #2043 — the receiver's cv, three-valued: a member ranker applies the
// implicit object parameter ONLY when the answer is KNOWN, and an
// Unknown receiver keeps the pre-#2043 ranking (no object ICS) — so a
// receiver whose const-ness this does not model can never pin a member
// the object cannot call. Known shapes: a variable / parameter of a
// declared class or cv-class type (through references, and a pointer's
// pointee for `->`), `this` in a member function, `a.b` / `p->b` over a
// known base and a non-`mutable` field, a call's declared return.
enum class RecvCv { NonConst = 0, Const = 1, Volatile = 2, ConstVolatile = 3, Unknown = 4 };

RecvCv expr_object_cv(const Node& e, const Scope* scope, bool pointee,
                      SymbolTable* st = nullptr);
bool member_object_arg(const Node& member_access, const Scope* scope,
                       ObjectArg& obj, SymbolTable* st);
void narrow_ref_qualified_members(std::vector<const Declaration*>& cands,
                                   const Node& member_access, SymbolTable* st,
                                   const Scope* scope);
const Declaration* concrete_member_class_pin(const Node& type);
const Declaration* block_local_class_pin(const Node& type);
const Declaration* namespace_class_pin(const Node& type);
void resolve_member_call(SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          Node& member_access, Scope* scope,
                          const Node& args,
                          const Scope** receiver_class_out = nullptr,
                          bool* names_functions_only_out = nullptr);
bool operand_is_class_typed(const Node& expr, SymbolTable& st,
                             const Scope* scope,
                             const InstanceRegistry* registry);

// Try a member-operator lookup: if `args[0]` has a class type, look
// up `name` inside that class's introduced scope and run pick_best
// against args[1..] (since `this` is the implicit first argument).
// Returns the picked Declaration or nullptr.
//
// When `registry`/`diagnostics` are non-null, a templated winner gets
// materialised on demand via `materialise_pick` — needed for
// templated member operators (`template<class X> C& operator+=(const
// C<X>&)`). The two-arg overload below preserves the caller's
// concrete-only behaviour for paths that don't (yet) thread the
// instance registry through.
bool names_function_template(const Node* operand);
const Declaration* try_member_operator(SymbolTable& st,
                                        const std::vector<const Node*>& args,
                                        const Scope* scope,
                                        std::string_view name,
                                        InstanceRegistry* registry = nullptr,
                                        Diagnostics* diagnostics = nullptr,
                                        PickProbe* outcome = nullptr,
                                        const Declaration** selected = nullptr,
                                        const InstanceRegistry* query_registry = nullptr);

}  // namespace overload_internal

bool type_fully_read(const Node* n, bool spec_args = false);
bool operator_args_fully_read(SymbolTable& st,
                              const std::vector<const Node*>& args,
                              const Scope* scope,
                              bool spec_args = false);

namespace overload_internal {

bool arg_reaches_no_class_param(SymbolTable& st, const Declaration& d, const Node& pt,
                                const Node& at, const Node& arg, const Scope* scope);
bool param_provably_unreachable(const Node& param_type, const Node& arg_type, const Node& arg, SymbolTable& st,
                                const Scope* scope);

}  // namespace overload_internal

bool operator_candidate_may_be_viable(SymbolTable& st,
                                      const Declaration* d, bool member,
                                      const std::vector<const Node*>& args,
                                      bool args_read, const Scope* scope);

namespace overload_internal {

bool converts_to_base(const Declaration* cls, const Declaration* base, SymbolTable& st);

const Node* ctor_param_type_at(const Declaration& decl, std::size_t i);   // below
void resolve_operator(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& op_node, Scope* scope,
                       const std::vector<const Node*>& args,
                       std::string_view name);
void resolve_udl(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics,
                 Node& lit, Scope* scope);
void ask_constructor_constraints(SymbolTable& st, const Node& node, const Scope* scope);
void maybe_instantiate_template_ctor(SymbolTable& st,
                                     InstanceRegistry& registry,
                                     Diagnostics& diagnostics,
                                     Node& var_decl, Scope* scope);
extern thread_local int resolve_overloads_change_count;
bool operand_provably_non_class(const Node& expr, SymbolTable& st,
                                const Scope* scope,
                                const InstanceRegistry* registry);

namespace w73_over_over {

const Node* target_function_type(const Node* t, SymbolTable& st,
                                 const Scope* scope,
                                 const InstanceRegistry* registry,
                                 bool* of_member = nullptr);
bool has_c_ellipsis(const Node& fn, std::size_t pl_idx);
bool split_function_type(const Node& ft, const Node*& ret,
                         std::vector<const Node*>& params);
bool same_type(const Node& a_in, const Node& b_in, SymbolTable& st);
const Declaration* deduce_from_target(const Declaration& cand,
                                      const Node* explicit_args,
                                      const Node* target_ft,
                                      SymbolTable& st,
                                      InstanceRegistry* registry,
                                      Diagnostics* diagnostics,
                                      bool allow_deducible_pack = false,
                                      NodePtr* signature = nullptr,
                                      bool* waits = nullptr);
Node* function_name_operand(Node& e);
bool is_function_like(const Declaration* d);

}  // namespace w73_over_over

bool pin_single_non_template_function(SymbolTable& st, Node& operand,
                                      const Scope* scope);
bool pin_single_specialization(SymbolTable& st, InstanceRegistry& registry,
                               Diagnostics& diagnostics, Node& operand,
                               const Scope* scope, bool allow_empty_pack);
bool declares_placeholder_type(const Node& type);

PickResult best_constructor(
        const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry, bool allow_explicit = true);
void select_by_target_sites(SymbolTable& st, InstanceRegistry& registry,
                            Diagnostics& diagnostics, Node& node,
                            const Scope* here);
void fingerprint(const Node& n, std::uint64_t& h);
std::uint64_t fingerprint(const Node& n);
std::size_t ctor_param_count(const Declaration& decl);
const Node* unwrap_type_for_probe(const Node* t);
Scope* probe_class_body_scope(const Declaration& cls);
const Declaration* probe_resolve_class_decl(const Node& name_node,
                                             SymbolTable& st,
                                             const Scope* scope);
bool probe_inaccessible(const Declaration& d);
// [class.copy.ctor]/5: a constructor template of `X` is never instantiated to make `X(X)`. Would `cand`, of the
// declaration `fn` with the parameters `params`, be that for these arguments?
bool makes_a_constructor_by_value(const Declaration& cand, const Node& fn, const Node& params,
                                  const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                  SymbolTable& st, const Scope* scope);
NodePtr probe_argument_expression(const Node& type);
bool defaulted_without_exception_spec(const Node& fn);
bool inherited_constructor_deleted(const Declaration& ctor, const Declaration& cls, SymbolTable& st, bool* undecided);
bool probe_construct(const Node& target_type,
                      const std::vector<const Node*>& arg_types,
                      SymbolTable& st,
                      const Scope* scope,
                      bool require_trivial,
                      bool require_nothrow,
                      bool copy_init, bool* usable_copy = nullptr,
                      bool* undecided = nullptr);

bool initializer_proven_nothrow(const Node& e, SymbolTable& st, const Scope* scope, bool* undecided);
void drop_strange_friends(CallCandidates& cc, SymbolTable& st, const Scope* scope);

}  // namespace overload_internal

std::optional<bool> declared_nothrow(const Declaration& d, SymbolTable& st, const PickResult* picked,
                                     std::optional<std::size_t> given = std::nullopt);

namespace overload_internal {

bool converts_by_barred_functions_alone(const Node& type, SymbolTable& st, const Scope* scope, const Scope* access_from);
bool type_reaches_no_builtin_operator(SymbolTable& st, const Node& type,
                                      const Scope* scope, bool takes_null = true, bool implicitly = false);
RefCvShape named_shape(const Node& t, SymbolTable& st, const Scope* scope);
int merged_param_count_min(SymbolTable& st, const Declaration& d,
                           const std::vector<const Declaration*>& raw);
bool param_list_has_pack(const Declaration& d);
// A member call `recv.m(args)` / `p->m(args)` read for a proof: the
// receiver's class, its own declarations of `m` (the whole set, see
// `read_member_call_set`), the explicit arguments and their types.
struct MemberCallSet {
    const Declaration* cls = nullptr;
    std::vector<const Declaration*> raw;
    std::vector<const Node*> args;
    std::vector<NodePtr> arg_types;
    const Node* written = nullptr;   // the template arguments of `x.f<int>(1)`
    const std::vector<Declaration*>* found = nullptr;   // `raw` and what the object cannot be used for
    ObjectArg receiver;
    bool receiver_known = false;
    // The object and the arguments, which a function with an explicit object parameter takes
    // ([over.match.funcs.general]/3); empty where `raw` holds none.
    std::vector<const Node*> with_object;
    std::vector<NodePtr> with_object_types;
    NodePtr object;                  // `*p` of `p->f(1)`
};
bool read_member_call_set(const Node& e, SymbolTable& st, const Scope* scope,
                          MemberCallSet& out);
bool member_call_candidates_refused(const MemberCallSet& m, SymbolTable& st,
                                    const Scope* scope, bool& any_deleted,
                                    bool ranker_proof, const Scope* access_from = nullptr,
                                    bool throwing = false);
bool deduction_provably_fails(SymbolTable& st, const Declaration& d,
                              const std::vector<const Node*>& args,
                              const std::vector<NodePtr>& arg_types, const Scope* scope,
                              bool object_given = false);
bool call_ties(SymbolTable& st, const std::vector<const Declaration*>& functions, const Node* callee,
               const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
               const Scope* scope, const std::function<bool(const Declaration*)>& refused,
               const ObjectArg* receiver = nullptr,
               const std::function<bool(const Declaration*)>& barred = nullptr);
struct DeducedTypeView;
bool constructor_may_be_accessible(const Declaration& cls, SymbolTable& st, const Scope* scope);
bool candidate_provably_not_viable(SymbolTable& st, const Declaration* d,
                                   const std::vector<const Node*>& args,
                                   const std::vector<NodePtr>& arg_types,
                                   const std::vector<const Declaration*>& raw,
                                   const Scope* scope, bool object_given = false);
bool ranker_models_the_call(const std::vector<const Declaration*>& functions, const std::vector<const Node*>& args,
                            const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope,
                            const std::function<bool(const Declaration*)>& refused, bool members = false,
                            const std::function<bool(const Declaration&)>& reads_it = {}, bool zeros = false,
                            bool packs = false, bool defaults = false);

}  // namespace overload_internal

bool declared_throwing(const Declaration& d, SymbolTable& st, const PickResult* picked);

namespace overload_internal {

// `written`: the template arguments of the call, `f<int>(x)`.
bool no_deduction_takes(const Declaration& d, const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
                        SymbolTable& st, const Scope* scope, bool members, const Node* written = nullptr);
bool decl_is_deleted(const Declaration* d);
// Is `d`, a `==` or a `<=>` that its class defaults, deleted because a base or a member has none that can be
// used ([class.compare.default])? One-sided: `false` is "no, or not known". Defined in overload_operators.cpp.
bool defaulted_comparison_is_deleted(const Declaration& d, SymbolTable& st);
// Does argument-dependent lookup for the operator expression `op`, asked at `scope`, find the functions that are
// declared after it: is `op` in a template or in an instance ([temp.dep.candidate])? Defined in overload_operators.cpp.
bool sees_later_operators(const Node& op, const Scope* scope);
// The place `written`, or the end of the outermost class around it that is complete there: a function body in a class
// sees the friends that the class declares further down. `functions`: the candidates; without a later friend among
// them nothing is looked for.
Node place_that_sees_friends(const Node& written, const Scope* scope, const std::vector<const Declaration*>& functions);
std::uint32_t last_written_in(const Node& tree);   // the largest `tu_order` of its nodes
bool deleted_or_inaccessible(const Declaration* d, const Scope* access_from,
                             const Declaration* naming, SymbolTable& st);

// The deduced type `t`, its alias names followed: `core` is what the name stands
// for with `const` / `volatile` read off on the way, null when that is not known.
struct DeducedTypeView {
    const Node* core = nullptr;
    bool is_const = false;
    bool is_volatile = false;
    bool is_lvalue_ref = false;
    bool is_rvalue_ref = false;
};
DeducedTypeView view_deduced_type(const Node& t, SymbolTable& st, const Scope* scope);
bool is_value_literal(const Node& arg);
bool is_rvalue(refbind::Category c);

// How the argument `arg` of the type `at` reaches a parameter `pt` ([over.best.ics]): by
// `standard` alone, or by `conversion`, a constructor or a conversion function (the class a
// braced list makes), and then by `standard`. Its state is `Unknown` where that is not known.
struct ArgumentSequence {
    const Declaration* conversion = nullptr;
    std::string specialization;  // of `conversion`, a conversion function template: `operator T()`
    StandardSequence standard;
    bool null_pointer = false;   // a null pointer conversion, or `{}`
    bool to_list = false;        // a list converts to a `std::initializer_list`
    bool ellipsis = false;       // `...` takes it
    bool ambiguous = false;      // by two conversion functions ([over.best.ics.general]/10)
    bool deleted = false;        // `conversion` is a deleted function
};

ArgumentSequence argument_sequence(const Node& arg, const Node& at, const Node& pt, SymbolTable& st,
                                   const Scope* scope, const Scope* param_scope);
// [over.ics.rank]/2, /3.3: -1 where `a` is the better one, 1 where `b` is, 0 where neither.
int compare_argument_sequences(const ArgumentSequence& a, const ArgumentSequence& b, SymbolTable& st);

// The deleted constructor or conversion function that the implicit conversion of `arg`, of the type `at`, to a
// parameter of the type `pt` selects ([over.best.ics.general]/2), or null. `result`: what a conversion function gives.
const Declaration* deleted_conversion(const Node& arg, const Node& at, const Node& pt, SymbolTable& st,
                                      const Scope* scope, const Scope* param_scope, NodePtr* result);

// A candidate function of a call or an operator expression.
struct CallCandidate {
    const Declaration* decl = nullptr;
    bool of_object = false;   // the first argument is the object of this member, `a` in `a + 1`
    bool rewritten = false;   // `operator==` for `a != b` ([over.match.oper]/3.4)
    bool reversed = false;    // its first parameter takes the second operand
    int guide = 0;            // of a class template, from 1: its place in [over.match.best.general]/2.10 to /2.12
};

// The type of each element of the function parameter pack `param`, `const A&... a`. False where it cannot be expanded.
bool element_types_of_pack(const Node& param, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                           std::vector<NodePtr>& types, SymbolTable& st);

// The call has no best function ([over.match.best.general]/2), or that one is `barred`: but for the
// `refused` ones and for templates that cannot be the best, every conversion is known, and none of
// the other functions is better than all others. One that is declared after the call, which only
// argument-dependent lookup finds, is not known to be a candidate. `callee` is null for a member,
// of the object `receiver`, and for an operator, which has `ranked`.
struct RankedCandidates {
    std::vector<CallCandidate> viable;
    std::vector<std::vector<ArgumentSequence>> sequences;   // of `viable`
    std::size_t best = SIZE_MAX;                            // provably; the call is no tie then
    bool none = false;                                      // provably no candidate is viable
};
bool candidates_tie(SymbolTable& st, const std::vector<CallCandidate>& functions, const Node* callee,
                    const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
                    const Scope* scope, const std::function<bool(const CallCandidate&)>& refused,
                    const ObjectArg* receiver, const std::function<bool(const Declaration*)>& barred,
                    RankedCandidates* ranked = nullptr);

}  // namespace overload_internal

NodePtr lvalue_reference_to(NodePtr type);
bool class_has_unfolded_operator_member(const Declaration& cls);
bool select_user_conversion(const Node& from_type,
                     const Declaration* from_cls,
                     const Node& to_type,
                     const Declaration* to_cls,
                     SymbolTable& st,
                     const Scope* scope,
                     bool src_lvalue,
                     bool src_const,
                     bool to_lvalue_ref,
                     bool allow_explicit,
                     const Declaration** selected_conversion,
                     bool ranking,
                     int* second_standard_rank,
                     NodePtr* selected_result,
                     std::string* specialization_identity,
                     bool* undecided,
                     const Declaration** refused,
                     bool* tie = nullptr, bool* none = nullptr, bool* binds = nullptr);
