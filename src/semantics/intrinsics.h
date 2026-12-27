#pragma once

#include "target/cxx_abi.h"

#include "parser/ast.h"
#include "semantics/fold_constants.h"

#include <string_view>
#include <vector>

class SymbolTable;
class InstanceRegistry;
class Diagnostics;
struct Scope;

namespace semantics {

// The declared return type of the function a callee name refers to,
// or null when the name does not UNAMBIGUOUSLY name one (an overload
// set declines: picking from it needs the arguments, which is
// overload resolution's job).
//
// `decltype(f(args))` needs this because a `decltype` operand is never
// resolved as a call — it is a type, so overload resolution leaves no
// pin on the CallExpr and `infer_type` has nothing to answer from
// ([dcl.type.decltype]/1). Shared since #1203 by the two consumers
// that type a `decltype` operand: the intrinsic-argument fold here and
// `try_reduce_decltype_arg` (instantiate_aliases.cpp), which spells the
// registry KEY. They must agree — a key the reduction cannot spell
// degrades to a BARE `<expr>` shared by every unspellable argument.
//
// Answers scope-lessly when the callee carries a `resolved_decl` pin;
// `from_scope` may be null.
const Node* unique_callee_return_type(const Node& callee,
                                       SymbolTable& st,
                                       Scope* from_scope);

// #2031 — the declared return type of the call `call` (a CallExpr whose
// callee is a name) in an UNEVALUATED operand: `unique_callee_return_type`
// for a single function, otherwise the overload set ranked by the one
// ranker (`pick_unevaluated_call`, overload_selection.cpp) with the call's own
// arguments (a template winner's return type substituted with its
// deduced bindings). Null when no single best candidate answers.
NodePtr call_expr_return_type(const Node& call,
                              SymbolTable& st,
                              Scope* from_scope);

// Walk the AST and fold every recognised compiler intrinsic call to a
// literal (BoolLit / IntegerLit / StringLit / FloatLit) or simpler
// AST shape. Intrinsics are name-mangled with `__is_*`, `__has_*`,
// `__builtin_*`, `__underlying_type`, `__make_integer_seq`,
// `__enum_values_fit` — the
// full surface required by `<type_traits>`, `<utility>`, `<memory>`,
// `<source_location>`, `<coroutine>`, etc. (tracked in
// plan/intrinsics.md).
//
// Run AFTER `mark_dependent_names` so type-argument NameRefs already
// carry `resolved_decl`, and BEFORE `fold_template_arg_constants` so
// the folded literal flows into NTTP slots (e.g.
// `bool_constant<__is_enum(T)>` becomes `bool_constant<true>`).
//
// `file_name` powers `__builtin_FILE()`; the walker tracks the
// enclosing FuncDef's name for `__builtin_FUNCTION()`. Both strings
// are interned via SymbolTable so the synthesised StringLit's `text`
// view stays valid for the AST's lifetime.
//
// Intrinsics with dependent arguments are left untouched — they will
// be re-attempted after substitution via the post-instantiate pass.
// `registry` + `diagnostics` are optional — pass null when no
// caller has constructed them yet. The metafunctions that need them
// (`std::meta::substitute(^^Tmpl, {^^T…})` — bridges to the
// instantiator) silently defer when either is absent; everything
// else continues to fold without them.
//
// `__builtin_LINE/FILE/FUNCTION` written in a default argument are NOT
// folded here — a default argument is evaluated at each call of the
// enclosing function, so the pass copies those defaults into the call
// site's own arg list and folds the copy against the caller's location.
// `final_pass` (the pipeline's last fold, just before lowering) folds
// whatever is left at its declaration site as a backstop.
void fold_intrinsics(Node& root, SymbolTable& st,
                     std::string_view file_name = {},
                     InstanceRegistry* registry = nullptr,
                     Diagnostics* diagnostics = nullptr,
                     bool final_pass = false);

// #2124 — the instance half of `fold_intrinsics`, restricted to the
// registry entries at index >= `from`: the fold an instance born at
// LOWERING time owes, run by the late-instantiation funnel
// (`Lowerer::instantiate_member_template_late`).
void fold_intrinsics_in_registry_tail(SymbolTable& st,
                                      std::string_view file_name,
                                      InstanceRegistry& registry,
                                      Diagnostics* diagnostics,
                                      std::size_t from, bool final_pass);

// One function-body-local `using X = TARGET;` the fold walk entered.
// Instantiation re-pins a class-MEMBER alias NameRef to the instance's
// own declaration, but a block-scope alias keeps pointing at the
// GENERIC declaration — and its dependent target — even inside an
// instance body, so the trait peel cannot go through `resolved_decl`
// there. `fold_intrinsics` records the block-scope aliases it walks
// past, innermost last, and hands the list to the fold (#578).
struct LocalTypeAlias {
    std::string_view name;
    const Node*      target = nullptr;
};

// Single-call entry point: try to fold a CallExpr if its callee names
// a known intrinsic. `enclosing_function_name` powers
// `__builtin_FUNCTION()`; empty when called outside any function.
NodePtr try_fold_intrinsic_call(const Node& call_expr, SymbolTable& st,
                                  std::string_view file_name = {},
                                  std::string_view enclosing_function_name = {},
                                  InstanceRegistry* registry = nullptr,
                                  Diagnostics* diagnostics = nullptr,
                                  const Node* enclosing_class = nullptr,
                                  const std::vector<LocalTypeAlias>*
                                      local_aliases = nullptr,
                                  // The scope the call is written in.
                                  // A `CallExpr` binds no scope of its
                                  // own, so `scope_for(call)` cannot
                                  // recover it — the walker threads it
                                  // down instead. Null means "resolve
                                  // from pins only", which is what the
                                  // off-tree instance walk and the
                                  // constraint evaluator both get.
                                  Scope* enclosing_scope = nullptr);

// The integer kind a TYPE spelling denotes — through cv, pinned
// aliases, alias templates and `decltype` (deduce_decltype.cpp
// `infer_decltype_type`, the one authority) — or nullopt when it is not
// (yet) an integral type. `scope` is where the spelling is looked up.
std::optional<target::IntKind> resolved_int_kind(const Node& type,
                                                 SymbolTable& st,
                                                 const Scope* scope);

// fold_constants.h `enum_values_fit` for the enumeration `ed`, its
// written enum-base resolved by `resolved_int_kind` in the scope the
// enumeration is declared in (`enum E : decltype(0L)` is `long`).
std::optional<bool> enum_values_fit_resolved(const Declaration& ed,
                                             target::IntKind to,
                                             SymbolTable& st,
                                             EnumValuesRefusal* why = nullptr);

// Is this the last fold of the pipeline? What it cannot read stays unread.
bool in_final_fold();

// Is `type`, a scalar, a class or an array of them, trivially copyable ([basic.types.general]/9)? Null where a class
// is not known yet.
std::optional<bool> type_trivially_copyable(const Node& type, SymbolTable& st, const Scope* scope);

// Is the destructor of `type` accessible from everywhere and not deleted ([class.dtor]), and,
// with `nothrow`, known not to throw? True for a scalar; null where the class is not known yet.
// `waits` is set when a base or a member is not known yet, which then counts as one that is.
std::optional<bool> destructor_callable(const Node& type, SymbolTable& st, const Scope* scope,
                                        bool nothrow, bool* waits = nullptr);

// Shared public, unambiguous derived-to-base conversion proof.
bool derived_to_base_convertible(const Declaration* derived,
                                 const Declaration* base);

// The access and `virtual` marker of each base specifier of `cls`, one
// entry per slot of `Declaration::bases` (and of `concrete_member_bases`,
// which keeps the positions).
struct BaseSpecifierFacts {
    bool is_public = true;
    bool is_virtual = false;
};
std::vector<BaseSpecifierFacts> base_specifier_facts(const Declaration* cls);

// No public path reaches this base. Unknown graphs return false; unlike
// a conversion this does not require a unique subobject (static access).
// The caller must first prove its context has no member/friend privilege.
// A pointer-to-member conversion may not cross a virtual base ([conv.mem]).
bool base_provably_virtual(const Declaration* derived, const Declaration* base);
bool base_provably_ambiguous(const Declaration* derived, const Declaration* base);
bool base_provably_inaccessible(const Declaration* derived,
                                const Declaration* base);

// #2300 T4 (review B1) — the facts of a class's own declaration that the
// C++ ABI's "POD for the purpose of layout" rule reads
// (`target::ClassDeclFacts`: a user-declared constructor, a user-provided
// copy assignment / destructor, a non-public or reference data member, a
// default member initializer). THE one statement of them:
// the AST layout description (ast_layout.cpp) and the lowerer's
// `ir::Class::decl_facts` stamp both read it; the RULE is the ABI's
// (target/itanium_cxx_abi.cpp `itanium_pod_for_layout`).
target::ClassDeclFacts class_decl_facts(const Declaration* d, SymbolTable& st);

// Implicit assignment signatures from the same subobject/special-member
// analysis as trivial copyability. Unknown classes provide no candidates.
struct ImplicitAssignmentSignatures {
    bool known = false;
    bool copy_present = false;
    bool copy_const = true;
    bool copy_deleted = false;
    bool move_present = false; // deleted implicit moves are excluded
    // #2839 — the SHAPE half alone, when `known` is false only because
    // no definitive selection proof exists (a subobject with an
    // `operator=` template, a constrained member): `copy_present` and
    // `copy_const` hold, `move_suppressed` says a user-declared special
    // member suppresses the implicit move ([class.copy.assign]/4);
    // `copy_deleted` and `move_present` stay unproven.
    bool shape_known = false;
    bool move_suppressed = false;
};
ImplicitAssignmentSignatures implicit_assignment_signatures(const Declaration* cls, SymbolTable& st);

// [class.copy.assign]/2,4,7 for `__is_assignable` (overload_constructors.cpp
// `probe_assign`), from the same subobject analysis as the two above:
// bases, class-type members (through arrays), const / reference
// members, access to a subobject's operator, the user-declared special
// members that suppress or delete an implicit one, and a capturing
// closure's deleted copy assignment. `known` is false when a base or a
// member type cannot be analysed (a class template specialisation not
// resolved at all — `pending`, below, then marks it — or a member type
// with no classification);
// `probe_assign` then reads the implicit operators as declared and
// usable, the answer from the class's own operators.
// The lowering states the same rules over its IR
// `Class` (ir/lower_collect.cpp `implicit_copy_assign_deleted` and the
// #1337 deleted-subobject scan); a use of a deleted operator is refused
// by ir/lower_operators.cpp `refuse_deleted_assign`.
struct AssignmentOperatorFacts {
    bool known = false;
    // A subobject is a class template specialisation whose instance is
    // not materialised (or not found) yet, and this is not the
    // pipeline's last fold: a trait asked now waits for a later fold
    // (#2902). The facts are still those of the read the analysis made
    // (the primary template), for a reader that does not wait. Never
    // set on the last fold.
    bool pending = false;
    // No copy assignment is user-declared, so the implicit one exists:
    // `C& operator=(const C&)`, or `C& operator=(C&)` when a subobject's
    // copy assignment takes a non-const reference (/2).
    bool implicit_copy_declared = false;
    bool implicit_copy_const = true;
    bool implicit_copy_deleted = false;   // /2 (a move member) or /7
    // The implicit move assignment exists (/4) and is not deleted; a
    // deleted defaulted one is ignored by overload resolution (/7).
    bool implicit_move_usable = false;
    // A user-declared `= default` copy / move assignment the subobjects
    // define as deleted ([dcl.fct.def.default]/5).
    bool defaulted_copy_deleted = false;
    bool defaulted_move_deleted = false;
    // The implicit one, or the one defaulted on its first declaration,
    // calls none that is not trivial for a subobject (/9).
    bool copy_trivial = true;
    bool move_trivial = true;
};
AssignmentOperatorFacts assignment_operator_facts(const Declaration* cls, SymbolTable& st);

// [class.copy.ctor]/6,8,10 for `__is_constructible` (overload_constructors.cpp
// `probe_construct`), the constructor twin of the facts above and from
// the same subobject analysis: which implicit copy / move constructors
// the class declares, and which of them — and of its user-declared
// `= default` ones — are defined as deleted (a subobject whose copy /
// move constructor is deleted, inaccessible, ambiguous or not viable, a
// subobject whose destructor is, an rvalue-reference member, a variant
// member with a non-trivial one). `known` is false exactly when it is
// for `AssignmentOperatorFacts`; `probe_construct` then reads the
// implicit constructors as declared and usable.
struct ConstructorFacts {
    bool known = false;
    bool pending = false;   // as `AssignmentOperatorFacts::pending`
    // No copy constructor is user-declared, so the implicit one exists:
    // `C(const C&)`, or `C(C&)` when a subobject's copy constructor
    // takes a non-const reference (/7).
    bool implicit_copy_declared = false;
    bool implicit_copy_const = true;
    bool implicit_copy_deleted = false;   // /6 (a move member) or /10
    // The implicit move constructor exists (/8) and is not deleted; a
    // deleted defaulted one is ignored by overload resolution (/10).
    bool implicit_move_usable = false;
    // A user-declared `= default` copy / move constructor the
    // subobjects define as deleted ([dcl.fct.def.default]/5).
    bool defaulted_copy_deleted = false;
    bool defaulted_move_deleted = false;
    // As those of `AssignmentOperatorFacts` ([class.copy.ctor]/11).
    bool copy_trivial = true;
    bool move_trivial = true;
};
ConstructorFacts constructor_facts(const Declaration* cls, SymbolTable& st);

// The destructor of the class ([class.dtor]).
struct DestructorFacts {
    bool known = false;
    bool deleted = false;            // `= delete`, or defaulted and defined as deleted (/7)
    bool declared_deleted = false;   // the former
    KeywordId access = KeywordId::Public;
};
DestructorFacts destructor_facts(const Declaration* cls, SymbolTable& st);

}  // namespace semantics
