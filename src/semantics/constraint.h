#pragma once

#include "lexer/source_location.h"
#include "semantics/substitute.h"

#include <functional>
#include <optional>

struct Node;
struct Declaration;
struct AssociatedConstraints;
class SymbolTable;
struct Scope;

// Result of evaluating a constraint expression. `satisfied == true`
// means the candidate is admissible; `false` means the picker must
// drop it. `failed_at` points to the sub-expression that flipped the
// result to `false` — diagnostics-only, no semantic load.
//
// #1152 / #1521 — the answer is THREE-valued. `undecided == true`
// means the evaluator could not compute the value: an atom it does
// not model, a fold that made no progress, a name it cannot resolve,
// a requires-expression operand it cannot type. `satisfied` then
// carries the historical FAIL-OPEN value (true for a bare unknown
// atom, `!true` under a negation) so a consumer that reads only
// `satisfied` behaves exactly as before; a consumer that must not
// GUESS reads `undecided` and decides what it means for itself
// ([temp.constr.atomic]/3: a constraint that is not a constant
// expression is not satisfied — but cpplet's "cannot compute" is a
// limitation, not that rule, so no consumer may read it as `false`
// either). Logical operators propagate it Kleene-style: a DECIDED
// `false` conjunct (or `true` disjunct) decides the whole, an
// undecided operand otherwise leaves it undecided. When `undecided`
// is false, `satisfied` is the real value.
//
// What each consumer does with UNDECIDED (one policy, stated once):
// every consumer keeps the historical fail-open reading of
// `satisfied` — the viability arms (`rank_template_candidate`, the
// #1124 non-template arm, the #569 member collect step, the #1128 ctor
// selector) and the [temp.constr.order] tie-breaks alike. Measured on
// the review probes: refusing to crown an undecided clause turned a
// valid `requires Sized<Big>` pick (sizeof of a class, which the
// evaluator cannot fold) into a SILENT pick of the unconstrained
// sibling, because an unresolved call falls back by name downstream —
// so "refuse" is not "loud" there, and a valid program that the
// fail-open answer gets right must keep running.
//
// The guess is not final (#3449): `evaluate_constraint` notes an atom
// without a value, the backend computes it once there is a module, and
// the compilation begins again with the value (constraint_values.h).
// `CPPLET_DBG_CONSTRAINT=1` prints one `[constraint] undecided …`
// line per undecided clause at the template / member consumers of
// overload_*.cpp — the census of what is still guessed — and one
// `[constraint] atom at L:C by the backend: …` line per atom computed.
struct ConstraintResult {
    bool satisfied = true;
    const Node* failed_at = nullptr;
    bool undecided = false;
    // An atom that cannot be formed (`T::m` without such a member) is not satisfied
    // ([temp.constr.atomic]/3). Outside a constraint it has no value at all.
    bool ill_formed = false;
};

// Is `typename` written before `name`? The mark is on the first node of the name that was complete
// when `typename` was read.
bool stands_after_typename(const Node& name);

// Is there a `decltype` in `type`, or behind a name of it, whose expression has no type yet?
bool has_untyped_decltype(const Node& type, SymbolTable& st, const Scope* scope, int depth = 0);

// What a name has to be where it stands: a type accessible from the place that asks, an
// expression, or a constant of a fundamental type.
enum class MemberWanted { Any, Type, Value, Constant };
// Does `name`, `A::B::m`, name such a member of the class before the last `::`? Waiting: an
// instance is requested that will tell.
enum class MemberAnswer { Yes, No, Undecided, Waiting };
// With `make_classes`, makes or requests the instances that it needs.
MemberAnswer member_named(const Node& name, MemberWanted wanted, SymbolTable& st, const Scope* scope, const Scope* from,
                          bool make_classes);
// Are `members`, what the name `m` or `m<args>` finds in a class, what is wanted?
MemberAnswer members_are_wanted(const std::vector<Declaration*>& members, MemberWanted wanted, bool with_arguments);
// Does `e` call `T::m` or `T::template m<U>` that for these arguments is a type written without
// `typename`, or no type written with it ([temp.res.general]/4)?
bool calls_against_typename(const Node& e, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                 SymbolTable& st, const Scope* scope);
// The type that `C::m` or `C::template m<int>` names; null when it names none or that is not known yet.
NodePtr type_of_member_name(const Node& name, SymbolTable& st, const Scope* scope);
// What an argument for the template parameter `param` has to be.
MemberWanted wanted_by_parameter(const Node* param);

// The scope an expression of a function's declaration is read in: the function
// parameters `atom` names, with their types substituted, inside `scope`. A name
// without a pin is looked for in `function`, the function's own scope.
const Scope* parameter_scope_of_atom(const Node& atom, const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& packs, SymbolTable& st,
                                     const Scope* scope, const Scope* function = nullptr);
// Pins `n`'s names of the function parameters declared in `params`, such a scope,
// to those declarations: the function's own has the template's type.
void pin_parameters(Node& n, const Scope& params);

// `requires small` with `static constexpr bool small = Small<T>;`: the initializer, which is judged as the
// constraint that it is, for the folds of constants do not read a concept. Null for any other name.
const Node* requirement_behind_constant(const Node& name, int depth = 0);

// Evaluate a constraint expression against a candidate's template-
// argument mapping. The walker substitutes lazily — atoms that
// matter get substituted in isolation, so a single failing
// sub-expression inside a logical disjunction doesn't take down the
// whole constraint.
//
// Recognised shapes:
//   - boolean literals and logical `&&` / `||` / `!`;
//   - concept-ids (a `TemplateId` whose head resolves to a
//     `DeclKind::Concept`), evaluated by re-fetching the concept's
//     body from the live AST and recursing under a mapping keyed by
//     the concept's own parameters;
//   - `RequiresExpr` bodies, whose four requirement forms are all
//     walked: simple (`expr;`) and type (`typename T::name;`)
//     requirements go through substitution and piggy-back on
//     `SubstitutionResult.ok`; nested (`requires bool-expr;`)
//     requirements recurse into this same evaluator; compound
//     (`{ expr } -> Concept;`) requirements substitute the block's
//     expression and then check `Concept<decltype(expr), …>`;
//   - atoms that reduce to a constant after substitution —
//     `sizeof(T)` over a builtin type shape is folded in place first,
//     so `sizeof(T) >= 4`-style comparisons answer concretely.
//
// One-sided, like the validators: every shape the walker cannot
// introspect (and every lookup that comes back empty) falls open to
// `satisfied = true` AND sets `undecided` (#1152). A `true` answer
// with `undecided == false` means the walker computed it; with
// `undecided == true` it only means "no provable failure".
ConstraintResult evaluate_constraint(const Node& expr,
                                      const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st,
                                      const Scope* scope);

// #2845 — how many siblings of a requires-expression's body Block,
// starting at `i`, make up ONE requirement: `typename T` / `requires B`
// (keyword + operand), a compound requirement (`{ e }` [`noexcept`]
// [`->` type-constraint]), or a single simple requirement. 0 past the end.
std::size_t requirement_extent(const Node& body, std::size_t i);

// A declaration's associated constraints ([temp.constr.decl]/3) — the
// head root, then the trailing root, conjoined with the same Kleene
// `&&` as a written `head && trailing` (#2715). The ONE evaluator of
// `Declaration::associated_constraints()`; an unconstrained pair is
// satisfied and decided.
ConstraintResult evaluate_associated_constraints(
    const AssociatedConstraints& c, const SubstitutionMap& mapping,
    const SubstitutionPackMap& pack_mapping, SymbolTable& st,
    const Scope* scope);

// Is `tid`, with its arguments put in, an id of a class, alias or variable template whose
// constraints are not satisfied? It names nothing ([temp.names]/8). False when undecided.
// The satisfaction of a concept for given arguments is asked many times
// ([temp.constr.atomic]/3: it is the same everywhere). A decided answer is
// kept until a class or function is instantiated or the next pass begins.
void clear_satisfaction_cache();
// Does a default argument that a call uses refuse `template_decl` for the arguments `mapping`? `judge` answers once for
// the same template and types: every `<<` asks the constructor of `error_code` about its operand. "No", and what waited
// for a class, is judged again when there is a new instance; what was cut short is not kept.
bool kept_refusal(const Node& template_decl, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                  SymbolTable& st, const Scope* scope, const std::function<bool()>& judge);

// Adds to `out` everything that the tree `n` of a type or an expression says, its places in the
// source included: trees with one text are the same question.
void append_exact(const Node& n, std::string& out);

// An evaluation that needed its own result was cut short: what is
// being computed around it is no answer to keep.
void note_cut_evaluation();
// Where the atom stands that was asked first, asked itself and so has no value, since the last call.
std::optional<SourceLocation> take_atom_asking_itself();
// Thrown for a requirement that needs its own value, or that asks for another and that for one more without an end: an error
// of the program that ends the compilation, for nothing that has asked is known.
struct EndlessConstraint {
    SourceLocation at;
    std::uint32_t tu_index = 0;
    bool too_deep = false;
};
long cut_evaluation_count();

// Would `requires { atom; }` be false for these arguments?
bool refused_as_a_requirement(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                              SymbolTable& st, const Scope* scope);
bool class_constraints_fail(const Node& tid, SymbolTable& st, const Scope* scope);

// The first argument of `tid`, which names a template of a class, of variables or of aliases, that is no converted constant
// expression of the type of its parameter ([temp.arg.nontype]/1); `parameter` becomes that type. Null: none, or not known.
const Node* unconverted_template_argument(const Node& tid, SymbolTable& st, const Scope* scope, NodePtr* parameter = nullptr);

// The template-id in `n` for which the program has to have a definition - the class of an object, of a base, of what is
// measured or named with `::`, or a variable template that is named - if two partial specializations match its arguments and
// none is more specialized than the others ([temp.spec.partial.match]/1.3). `declared`: `n` declares an object and does not
// define it. A type that is only named, `CT<char, int>* p`, needs no definition. Null: none, or not known.
inline constexpr const char* kAmbiguousSpecialization =
    "ambiguous partial specializations: none of those that match these arguments is more specialized than the others";
const Node* ambiguous_specialization_in(const Node& n, SymbolTable& st, const Scope* scope, bool declared = false);
// The same for a type that has to be complete.
const Node* ambiguous_class_specialization(const Node* type, SymbolTable& st, const Scope* scope);

// Are the constraints of the template `of` not satisfied for the arguments written? Of a function
// those of its head alone. False when undecided.
bool template_constraints_fail(const Declaration& of, const Node& args, SymbolTable& st, const Scope* scope);

// #1518 — is a DECIDED "not satisfied" for `c` under this mapping a PROOF,
// good enough to reject the call? The evaluator answers some decided `false`
// wrongly (a `decltype` of another parameter, a base of a class still being
// named by its own base list, a comparison of `common_reference_t`s), and
// viability only needed a guess. True for a closed set of forms: literals,
// arithmetic, comparison and logical operators over them, `sizeof` of a type,
// a few `std::is_*_v` traits, and a concept whose body is again such a form —
// every type operand being a built-in type, a pointer, reference or
// cv-qualified form of one, or an ordinary complete class. Anything else
// answers false: undecided for the verdict.
bool unsatisfied_constraint_is_proof(const AssociatedConstraints& c,
                                     const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping,
                                     const Scope* scope);

// Does either root of `c` still name a dependent entity?
bool associated_constraints_dependent(const AssociatedConstraints& c);

// Does `expr` reach a requires-expression holding a simple or compound
// (expression) requirement — written in it, or in the body of a concept
// it names (transitively)? The requires-expression walker answers a
// DECIDED `true` for every expression requirement it cannot reject (a qualified call whose candidate set the ranker can neither
// pick from nor prove empty, the #2150 / std::variant FUN shape), so a
// caller that may act only on a PROVEN satisfaction refuses such a
// clause (lower_class_init.cpp's `RequireProven`, #2715).
bool constraint_reaches_requires_expr(const Node& expr, const Scope* scope);

// Expression-SFINAE oracle for an ALREADY-SUBSTITUTED expression.
// Answers "could this expression appear in valid C++ at this point?"
// using the same one-sided walker that decides a requires-expression's
// simple requirements: a member access / member call whose receiver
// resolves to a concrete class that provably has no such member is
// ill-formed; every shape the walker can't introspect passes.
//
// Used by `rank_template_candidate` for a `-> decltype(expr)` trailing
// return type, where [temp.deduct]/8 makes such a failure remove the
// candidate from the overload set rather than raise a hard error
// (#681). SILENCE IS NOT VALIDITY here either — a `true` answer only
// means no provable failure was found.
// `param_list`, when non-null, is a ParamList whose types are already
// concrete; its named parameters are exposed to the walker as ordinary
// variables so the `-> decltype(t.mem(), int())` spelling (receiver =
// a function parameter) resolves the same as the `T().mem()` one.
// Member-existence probes shared with overload_signature.cpp's signature-SFINAE
// oracle (#742). `bases_may_hide_member`: "not found directly" is not
// "provably absent" when the class has bases (#681).
// `resolve_class_decl_for_concept`: the class Declaration a type node
// names (pinned decl, TemplateId head, QualifiedName leaf, or a scope
// walk from `eval_scope`), canonicalised; null when it isn't a class.
bool bases_may_hide_member(const Scope* member_scope);
const Declaration* resolve_class_decl_for_concept(const Node& base,
                                                    SymbolTable& st,
                                                    const Scope* eval_scope);

// `name` is `C::m` with no `private` and no `protected` in the class `C`, its bases and
// specializations: a cheap reason not to ask for its access.
bool names_a_public_member(const Node& name, SymbolTable& st);

// Class member lookup of `name` in one class: a name in a class hides its bases'.
struct ClassMembers {
    const std::vector<Declaration*>* found = nullptr;   // null: nothing
    const Declaration* holder = nullptr;                // the class that has them
    bool behind_private_base = false;                   // no path of public bases to it
    bool unknown = false;                               // a base could not be read
    bool through_object = false;                        // named as `object.m`
};
ClassMembers class_member_lookup(const Declaration& cls, const Node& name, SymbolTable& st);
// Access as part of the substitution ([temp.deduct.general]/8), asked for a name written in
// `from` (null: not judged): nothing `naming::d` / `object.d` may use, or, for the qualified
// name `name`, no declaration of a component that may be used. One-sided.
bool class_member_provably_inaccessible(const Declaration& naming, const ClassMembers& members,
                                        const Declaration& d, const Scope* from);
bool qualified_name_provably_inaccessible(const Node& name, SymbolTable& st, const Scope* scope,
                                          const Scope* from);

// `access_scope` (#2240): the DEFINITION context of the probed
// expression, when the caller knows it — its access checks are then part
// of the verdict, as substitution's are. Null: access is not judged.
bool expression_well_formed(const Node& expr, SymbolTable& st,
                             const Scope* scope,
                             const Node* param_list = nullptr,
                             const Scope* access_scope = nullptr);

// True when `tid` is a TemplateId whose head names a concept
// reachable from `scope`. Used by the IR lowerer to spot
// `std::integral<T>` style expressions and fold them to a
// `BoolLit` before tree-interp evaluation, sidestepping the
// "unsupported expression kind" placeholder for TemplateId.
bool is_concept_id_node(const Node& tid, const Scope* scope);

// True when any `NameRef` under `n` still denotes a template
// parameter — the "this tree is not concrete yet" test every caller
// that evaluates a constraint against an EMPTY substitution mapping
// has to run first, because `evaluate_constraint` fails open and a
// dependent tree's `true` is meaningless.
//
// A pinned `resolved_decl` wins over the cached `is_dependent` flag:
// the flag survives `substitute()` verbatim, so a NameRef copied into
// an instance from a dependent primary body still carries it even
// though it now resolves to a concrete entity. `ir::detail::
// tree_has_dependent_name_ref` forwards here — one implementation.
bool tree_has_dependent_name_ref(const Node& n);
// Does the requires-clause of `member`, a function of a class made from a template, refuse every call? Then nothing that
// its signature or its body names has to be made ([temp.inst]/3).
bool member_is_refused(const Node& member, SymbolTable& st);


// Resolve the concept a TemplateId names. Ladder, in order:
// the head's pinned `resolved_decl`; a `QualifiedName` head's pinned
// leaf; a full `lookup()` over the head's name path (this is what
// reaches `ns::__detail::__has_x` from an unrelated use site); and
// finally the plain scope walk `lookup_concept` does on its own.
// Returns null when the head names no reachable concept.
const Declaration* resolve_concept_id_decl(const Node& tid,
                                            SymbolTable& st,
                                            const Scope* scope);

// Evaluate a concept-id (`C<Args...>`) to a boolean, pinning the
// resolved concept on the head first so `evaluate_constraint`'s
// internal `lookup_concept` cannot miss it and fail open. Returns
// false — leaving `out` untouched — when the head names no concept
// or its value is still undecided. A final value consumer must diagnose
// an unresolved concept, never treat the fail-open constraint bit as true.
//
// THE single entry point for "what does this concept-id evaluate to
// at a use site": the IR lowerer (`lower_expr.cpp`, TemplateId case)
// and the `if constexpr` fold (`fold_constants.cpp`) both go through
// it, so the branch the fold deletes is by construction the branch
// the lowering would have discarded at run time. Callers that run
// BEFORE the tree is fully concrete must gate on
// `tree_has_dependent_name_ref` themselves.
bool evaluate_concept_id_to_bool(const Node& tid,
                                  SymbolTable& st,
                                  const Scope* scope,
                                  bool& out);

// Standard-conformant subsumption tie-break. Returns true when
// candidate A is *strictly more constrained* than B per the
// [temp.constr.order] rules: A subsumes B but B does not subsume A,
// where "P subsumes Q" iff for every disjunctive clause P_i in
// `P_DNF` and every conjunctive clause Q_j in `Q_CNF` there exists
// an atomic constraint that is present in both.
//
// Normalization expands top-level `&&` / `||` and inlines concept-ids
// (substitute args through the outer mapping, recurse on the
// concept's body). Everything else — including `!E`, requires-
// expressions, comparison ops — is treated as an atomic constraint
// and compared structurally after substitution.
//
// Two atoms are the same only when they are one expression of the program
// ([temp.constr.atomic]/2): two concepts with textually identical bodies, and
// an expression written in two requires-clauses, stay distinct atoms (see
// `Atom` in constraint.cpp).
//
// `params_a`, `params_b`: the template parameter lists of two templates whose
// signatures are equivalent. Their parameters correspond by position, and the
// normal forms are compared over them and not over the arguments of this use.
//
// Each side is a declaration's whole associated constraints: the head
// and trailing roots are normalised as the conjunction `head &&
// trailing` ([temp.constr.decl]/3, #2715). An empty pair represents an
// unconstrained candidate (trivially true); the standard rule then
// gives "constrained beats unconstrained" for free.
//
// `st` and `scope` are needed to look up concept-ids during expansion.
bool is_more_constrained(const AssociatedConstraints& constraint_a,
                          const SubstitutionMap& mapping_a,
                          const SubstitutionPackMap& packs_a,
                          const AssociatedConstraints& constraint_b,
                          const SubstitutionMap& mapping_b,
                          const SubstitutionPackMap& packs_b,
                          SymbolTable& st,
                          const Scope* scope,
                          const Node* params_a = nullptr,
                          const Node* params_b = nullptr);

// The scope `written` as the instance sees it whose body is evaluated in `scope`: a copy of a
// template's body keeps the scopes of the template.
const Scope* scope_in_instance(const Scope* written, const Scope* scope);

// #3005 — [class.dtor]/4: of a class's satisfied PROSPECTIVE destructors
// the selected one is more constrained than every other viable one
// ([over.match.best.general]/2.6, [temp.constr.order]). Is member
// `a`'s trailing requires-clause strictly more constrained than member
// `b`'s (`~P() requires AB<T>` over `~P() requires A<T>` with `AB<T> =
// A<T> && …`)? Each member is a DtorDecl / DtorDef / function node whose
// RequiresClause child carries its trailing clause (none =
// unconstrained); the clauses are the instance's own, already
// substituted, so they are normalised with empty mappings. Shared by
// the lowerer's destructor selection (lower_collect.cpp) and the
// special-member model (intrinsics.cpp), so the two cannot drift.
bool member_more_constrained(const Node& a, const Node& b, SymbolTable& st,
                             const Scope* scope);

// Puts the value in for every `v<args>` and `X<args>::m` of `tree`, the body of a function
// template with its arguments filled in: a pick of a specialisation asks for it before
// `X<args>` is an instance. What cannot be read stays as it is.
void read_constants_of_specializations(Node& tree, SymbolTable& st, const Scope* scope);

// The value of `expr`, which names no template parameter, converted to `bool`, read with every
// template of the translation unit at hand. None where it cannot be computed; `trait_waits`
// says that a trait of the compiler has no answer yet.
std::optional<bool> condition_with_all_templates(const Node& expr, SymbolTable& st, const Scope* scope,
                                                 bool* trait_waits = nullptr);
