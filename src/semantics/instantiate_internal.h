#pragma once

// What the files of the instantiation engine (instantiate.cpp and instantiate_*.cpp) share: types,
// constants, the state of a pass, and the prototypes of the functions that more than one of them
// calls. The interface is instantiate.h; nothing else includes this file. What only one file uses
// is in the unnamed namespace of that file.

#include "diagnostics/diagnostics.h"
#include "semantics/abbreviated_templates.h"
#include "semantics/adl.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/default_args.h"
#include "semantics/desugar_range_for.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/lookup.h"
#include "semantics/lower_lambdas.h"
#include "semantics/merge_out_of_line_template_members.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <optional>
#include <ostream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace instantiate_internal {}
using namespace instantiate_internal;

NodePtr try_reduce_alias_nameref_arg(const Node& a, SymbolTable& st);
// object_class.cpp: the scope holding a class's members — a class
// TEMPLATE's Declaration introduces its parameter scope, the members
// live one level in (c6f1p-k2 reads it in the member-alias reducer).
const Scope* class_scope_of(const Declaration& cls);

namespace instantiate_internal {

// CB-212: ST-aware variant of `spell` that routes through the alias-
// reduction hook. Use this for canonical-name spelling whenever a
// SymbolTable is available, so two-different-spellings-same-type
// pairs (e.g. `ref_view<remove_cvref_t<vector<int>>>` from a
// substituted pipe body and `ref_view<vector<int>>` from explicit
// user code) collapse to the same registry key.
//
// The hook is applied to the TOP-LEVEL node first (the
// `remove_cvref_t<vector<int>>` arg of `ref_view`) and then,
// recursively, to every nested template-arg position. This is the
// natural composition: the canonical key for `ref_view<X>` where
// `X` is an alias-template should be the canonical key for
// `ref_view<reduce(X)>`.
//
// #1228 — what an UNSPELLABLE argument was, for the refusal's
// diagnostic. `hit` is the refusal itself; `desc` names the offending
// node (#979 shape: AST kind + location) so the `reject no-identity`
// line and the Placeholder that follows it are attributable.
struct NoIdentityArg {
    bool hit = false;
    std::string desc;
};
bool spell_with_st(const Node& n, std::string& out, SymbolTable& st,
                   NoIdentityArg* noid = nullptr);
bool has_dependent(const Node& subtree);
bool type_contains_auto_placeholder(const Node& t);

// True when every leaf NameRef in `subtree` resolves to a CONCRETE
// (non-`TemplateParam`) Declaration. Unlike `has_dependent`'s cached
// flag (which `substitute` inherits verbatim from the dependent
// primary source — and so stays TRUE even after every NameRef has
// been substituted), this re-derives dependency from the live
// `resolved_decl` pin. An UNRESOLVED NameRef (no pin, no
// `is_dependent` flag) reads as CONCRETE by DEFAULT and as a REFUSAL
// under `unresolved_is_concrete=false`: C-4 rule (a) of
// docs/design/consolidation/instance-aliases.md, which the KEY gate
// asks (`mapping_binds_unresolved_name`) and which
// `arg_has_no_identity` asks at a non-type position. The default
// stays permissive because this same walk also answers what may be
// BUILT, not only what may be KEYED: a post-instantiate scan on a
// substituted body must still queue the inner instantiation. #1179
// found the comment here claiming the walk already refused an
// unpinned name while the code returned true unconditionally; #1192
// made the claim real, and made it explicit at each call site.
// Critical for post-instantiate scans on substituted bodies: a TemplateId like
// `alloc_size_type<allocator<int>>` materialised inside the
// `allocator_traits<allocator<int>>` instance still carries the
// stale `is_dependent` flag, but its NameRef leaves all resolve
// to concrete classes — so this check queues the inner
// instantiation correctly.
// Which names may be without a pin: none, the components of a qualified name, all.
enum class Unpinned { None, Components, All };
bool args_are_concrete_at(const Node& subtree,
                          bool unresolved_is_concrete = true,
                          Unpinned unpinned_ok = Unpinned::None,
                          std::vector<const Declaration*>* active_aliases = nullptr);
bool args_are_concrete(const Node& subtree);
std::string_view template_name_of(const Node& template_id);
bool class_template_has_body(const Node& wrapped);
const Node* class_template_name_node(const Node& wrapped);
std::string_view template_decl_name(const Node& wrapped);
extern std::unordered_map<std::string_view, std::vector<const Node*>> g_fn_overloads;
void collect_templates(const Node& n,
                        std::unordered_map<std::string_view, const Node*>& out);
void root_template_shape(const Node& n, std::size_t& decls,
                                std::size_t& template_decls);

// #357 — `collect_templates` above keys the whole TU by the BARE
// template name, so `A::X` and `B::X` collide and every request for
// either resolves to whichever was collected first (silently running
// the wrong body). This index keeps the enclosing namespace path
// alongside each class template so a qualified use site can pick its
// own namespace's declaration, and so the instance key can be
// namespace-qualified when — and only when — the bare name really is
// ambiguous. Function templates are deliberately excluded: two
// function-template overloads legitimately share one canonical name
// and are already disambiguated by `find_for_template`.
struct NamespacedTemplate {
    std::string_view name;
    std::string prefix;  // "A" / "N::M"; empty at global scope
    const Node* decl;
};

struct NsTemplateIndex {
    std::vector<NamespacedTemplate> entries;
    // Names carried by class templates in two DIFFERENT namespaces.
    // Everything below is gated on membership here, so a TU without a
    // clash behaves — and keys its registry — exactly as before.
    std::unordered_set<std::string_view> ambiguous;
};
NsTemplateIndex build_ns_template_index(const Node& root);
extern thread_local const NsTemplateIndex* g_ns_templates;

struct NsTemplateScope {
    const NsTemplateIndex* saved;
    explicit NsTemplateScope(const NsTemplateIndex* v)
        : saved(g_ns_templates) { g_ns_templates = v; }
    ~NsTemplateScope() { g_ns_templates = saved; }
};
bool template_name_is_ambiguous(std::string_view nm);
std::string namespace_prefix_of(const Node* decl);
void collect_alias_templates(const Node& n,
                              std::unordered_map<std::string_view, const Node*>& out);
NodeKeySet& default_filled_tids();

// Own the side-table entries created while probing a copied template-id.
bool build_mapping(const Node& template_decl, const Node& template_id,
                    SubstitutionMap& out, SubstitutionPackMap& out_packs,
                    SymbolTable& st);
void complete_default_arguments(const Node& n, SymbolTable& st);

struct DefaultFillScratch {
    const Node* root;
    ~DefaultFillScratch() { if (root) erase(*root); }
    static void erase(const Node& n) {
        default_filled_tids().erase(NodeKey{&n});
        for (const auto& c : n.children) if (c) erase(*c);
    }
};
bool is_default_filled(const Node& n);

// Reduce `typename Cls<args>::member` shapes within a substituted
// subtree by looking up `member` as a using-alias inside Cls<args>'s
// class body. Returns nullptr when the shape doesn't match or the
// reduction fails; otherwise returns a fresh substituted alias body.
//
// Necessary for default-arg filling at instantiation time: when a
// class template's default-arg spelling references a sibling param's
// nested type (`Compare = less<typename Container::value_type>`),
// `substitute` only rewrites Container → vector<int>. The remaining
// `typename vector<int>::value_type` keeps the canonical name from
// matching the registered `less<int>` instance, so a fresh
// `priority_queue<int>` materialisation can't find its Compare
// arg's canonical form in the registry and the surrounding class
// instance never lands. CB-74.
NodePtr try_reduce_qname_member(const Node& qname, SymbolTable& st);
bool tree_is_fully_reduced(const Node& n, SymbolTable* reducible_st);
bool names_type_of_instance(const Node& path, SymbolTable& st);
bool names_member_class(const Node& qname);
void reduce_typename_member_aliases(Node& n, SymbolTable& st);
void reduce_template_args_of(Node& n, SymbolTable& st);
void reduce_typename_member_aliases_in_template_args(Node& n,
                                                     SymbolTable& st);
void type_member_expressions(NodePtr& slot, const Node& qname, const Declaration& cls,
                             const SubstitutionMap& mapping,
                             const SubstitutionPackMap& pack_mapping, SymbolTable& st);
bool nested_class_member_specialized(SymbolTable& st,
                                     const Declaration* owner,
                                     std::string_view name,
                                     bool in_plain_class = false);
const Scope* class_scope_around(const Scope* s);
void reduce_sibling_alias_template_args(Node& tree, const Node& pattern, SymbolTable& st);
void reduce_member_alias_args_walk(Node& n, SymbolTable& st,
                                   bool in_static_assert);
bool names_plain_class(const Declaration& d);
bool is_concrete_nested_class(const Declaration& d);

// c6f1p-k2 — does the class `cls` itself, or one of its bases, declare
// `name` ([class.member.lookup]: the class's own members first, hiding
// the inherited ones)? Any member counts — a static data member, a
// static member function or member function template, an enumerator
// of an unscoped member enum, a nested class or enum, a member alias,
// a member class template — because a name the target's own class
// declares is bound THERE, and a use site outside the class reaches it
// only qualified. `Ambiguous` = two base paths contribute different
// declarations; the class's own name (its constructors, the
// injected-class-name) is never a member here.
enum class ClassMember { No, Yes, Ambiguous };
ClassMember class_declares_member(const Declaration& cls,
                                  std::string_view name,
                                  std::vector<const Declaration*>* found =
                                      nullptr);
bool holds_decltype(const Node& n, bool through_aliases);
extern long g_undecided_alias_picks;
NodePtr reduce_member_in_class_body(const Node& qname, const Node& leaf,
                                    const Declaration* body_decl,
                                    bool plain_body,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st);
const Declaration* pinned_class_template(const Node& tid);
const Declaration* type_of_instance(const Node& path, SymbolTable& st);
bool explicit_member_class_spec_for(
        SymbolTable& st, const Declaration& primary, const Node& head,
        const std::vector<const Node*>& requested_args,
        std::string_view name, const Node*& out);
bool holds_template_id(const Node& n);
bool holds_pending_ctad_name(const Node& n);
bool names_member_of_decltype(const Node& n);
void append_decltype_contexts(const Node& n, std::string& out);

// CPPLET_DBG_FOLD_MAPS: is the type kept for a name, or a `decltype`, the one that it stands for now?
template<class Read> void check_kept_type(const Node& kept, Read read) {
    static bool checking = false;   // the second reading takes the kept answers inside it as they are
    if (checking) return;
    struct Checking {
        Checking() { checking = true; }
        ~Checking() { checking = false; }
    } once;
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for(), guesses = undecided_alias_pick_count();
    const NodePtr now = read();
    // Inside another question the same one can end without an answer: that says nothing against the kept one.
    if (cuts != cut_evaluation_count() || waits != class_requests_waited_for() || guesses != undecided_alias_pick_count()) return;
    std::string was, is;
    semantics::append_structural_key(kept, was);
    if (now) semantics::append_structural_key(*now, is);
    if (was == is) return;
    std::fprintf(stderr, "cpplet: CPPLET_DBG_FOLD_MAPS: the type kept for a name is stale:\n  was %s\n  is  %s\n",
                 was.c_str(), is.c_str());
    std::abort();
}

// One pending request: which TemplateDecl to expand, which TemplateId
// triggered it (used to compute the canonical name + mapping), and
// the depth at which the request was queued (top-level = 1).
//
// `owned_template_id` holds storage for synthesised TemplateId nodes
// produced by slice-7 deduction; for explicit `f<args>` calls it
// stays null and `template_id` points into the source AST.
struct Request {
    const Node* template_decl;
    const Node* template_id;
    NodePtr owned_template_id;
    int depth;
    // CB-214 step 3: when this TemplateId was reached through a
    // `QualifiedName(OuterTID, InnerTID)` chain (`Outer<int,
    // Lam>::Inner<false>`), record the outer TID's use site so
    // the queue loop can find the materialised
    // `Outer<int, Lam>` instance and pass it as
    // `outer_class_inst` to `materialize_one`. Without this, the
    // nested class template `Inner<false>` substitutes only its
    // own params (`Const → false`) and leaves the outer params
    // (`V`, `F`) dependent, producing `(Param p (Reference ?))`
    // on the substituted ctor and breaking iteration through
    // any view that wraps `iterator_impl<bool>`.
    const Node* outer_use_site = nullptr;
    // #1175 — the value of the queue loop's `created` counter the
    // last time this request was pushed to the back waiting for its
    // `outer_use_site` instance; -1 = never waited. The wait is
    // granted again only while the loop is making PROGRESS (some
    // other request materialised something since), so a chain
    // `A<int>::B<char>::C<long>` can wait as many rounds as it has
    // levels, while an outer that never materialises costs one
    // fruitless pass and then runs unchanged. A fixed budget cannot
    // do both: one round is too few for depth 3 (round 2's review,
    // F4) and any constant is arbitrary.
    int outer_waited_at = -1;
    // #2141 — the same progress-gated wait, for a request whose key
    // would spell a block-scope alias of a `decltype` that cannot be
    // answered YET (`local_decltype_alias_state` below).
    int alias_waited_at = -1;
    // #3002 — the same progress-gated wait, for a request whose
    // specialisation pick rests on an undecided constraint
    // (`g_spec_pick_wait_out` below).
    int spec_waited_at = -1;
    int argument_waited_at = -1;   // the same for the type of an argument (`ArgumentWait`)
    // `Mk<1>::type::push` while nothing says what `type` is (`name_the_owner`): `outer_use_site` is no owner yet.
    Node* owner_path = nullptr;
    // The instance whose body the request was found in; null for one of the root.
    Instance* found_in = nullptr;
};
void prefill_nested_arg_defaults(
    const Node& n,
    const std::unordered_map<std::string_view, const Node*>& templates,
    SymbolTable& st, bool in_path = false);
const Declaration* specialized_declaration_of(const SymbolTable& st,
                                              const Declaration& definition);
bool name_the_owner(Node& path, SymbolTable& st);
const Node* pinned_class_template(const Node& tid, std::string_view nm);
bool subtree_has_decltype(const Node& n);
void fold_intrinsic_template_args(Node& n, SymbolTable& st);

// See instantiate_values.cpp.
bool names_constant_of_an_instance(const Node& a);

// #3158 — the TemplateIds a class instance's body names only as the
// pointee of a data member's pointer / reference type, that are
// specialisations of the instance's OWN template, and whose argument
// list strictly GROWS the instance's own (`Node<T*>* q` in `Node<int>`,
// `Wrap<Wrap<T>>* up` in `Wrap<char>`, `G<T, T, Ts...>*` in `G<T,
// Ts...>`), once the instance sits `kPointeeDeferDepth` deep:
// `scan_for_requests` files no request for them. A pointer to a
// specialisation does not require it to be complete, so it is not
// implicitly instantiated ([temp.inst]/2, /11) — and instantiating it
// eagerly never ends when each specialisation names a bigger one
// ("instantiation depth exceeded"; `Wrap<Wrap<T>>* up` grew its keys
// until the run timed out). So does a number that counts, `L<N + 1>* next`.
// A chain that shrinks (`TL<T...>*` in `TL<H, T...>`) may end on its own and
// is never cut, nor is one whose template has a specialisation
// to end it at; only an endless chain of a specialisation-free template
// already this deep is, so every finite chain a program reached before
// stays eager.
constexpr int kPointeeDeferDepth = 16;
// The same for such an id in a member function (`P<V<T>> many() const;` of `P<T>`), much earlier: there the
// chain never ended, whatever its length. And for one that counts, `Mat<N - 1> minor() const;` of `Mat<N>`.
constexpr int kMemberFunctionDeferDepth = 4;
extern const std::unordered_set<const Node*>* g_deferred_pointee_ids;
bool template_has_no_specialization(const SymbolTable& st,
                                    const Node* template_decl);
void collect_deferred_pointee_ids(const Node& tree, std::string_view self,
                                  const Node* own_args, int depth, const target::TargetInfo& ti,
                                  std::unordered_set<const Node*>& out);
// The same for an alias in the class or in a class of it, `using next = Mat<Row>;`, which names a class and does not
// need it either. The chain can lead over another template: `typename Mat<T>::template rebind<Row>::other`.
void collect_deferred_alias_ids(const Node& cls, std::string_view self, const Node* own_args, SymbolTable& st,
                                std::unordered_set<const Node*>& out);
extern thread_local bool g_scan_waits_for_locals;
// The aliases `using string = basic_string<char>;` in a namespace, as std::pmr, that the program
// `root` never names: a scan files no request for what they stand for.
std::unordered_set<const Node*> aliases_nobody_names(const Node& root);
void scan_for_requests(const Node& n,
                       const std::unordered_map<std::string_view, const Node*>& templates,
                       int depth,
                       std::deque<Request>& queue,
                       SymbolTable& st,
                       const std::unordered_map<std::string_view, const Node*>* alias_templates = nullptr,
                       std::vector<NodePtr>* expanded_storage = nullptr,
                       int alias_depth = 0,
                       const std::unordered_map<std::string_view, const Node*>* local_templates = nullptr,
                       const std::unordered_set<std::string_view>* surrounding_template_names = nullptr);
std::string spell_operator_name(const Node& op);
bool spell_canonical(const Node& template_decl,
                      const SubstitutionMap& mapping,
                      SymbolTable& st,
                      const SubstitutionPackMap& pack_mapping,
                      std::string& out,
                      NoIdentityArg* noid = nullptr);
bool holds_type_not_known_yet(const Node& n, SymbolTable& st, int depth = 0);
bool fold_nttp_slot_to_value(NodePtr& a, SymbolTable& st,
                             const Node* tu_root);
void expand_integer_seq(NodePtr& slot, SymbolTable& st, const Node* tu_root);
void fold_nttp_args_in_instance_body(Node& n, SymbolTable& st,
                                     const Node* tu_root, const Scope* scope = nullptr);
void name_decltypes_of_constant_members(Node& n, SymbolTable& st, const Scope* scope = nullptr);
void fold_per_instance_member_args(Node& n, SymbolTable& st,
                                   const Node* tu_root);

// G1 — the non-type DEFAULT arguments `build_mapping` appended to a
// request's TemplateId, folded to their values by the same folds
// (`fold_nttp_slot_to_value`). A default is substituted at REQUEST time
// ([temp.param]/15), after every fold the pipeline and #2033's
// instance-body fold apply to WRITTEN arguments, so a default whose
// value needs a fold — `bool = __is_enum(S)` / `is_en<S>::value` for
// `info<__underlying_type(S)>` named in an instance body — reached the
// key still spelled as an expression and the request was refused as
// no-identity: the base / member never existed. Only default-filled
// slots, and only those the #2171 slot test wants evaluated, are
// touched; the replacement keeps the default-filled marks (CB-120 /
// CB-167 / CB-201). Returns true when any slot changed — the caller's
// mapping must then be rebuilt. The replaced expression goes to
// `replaced`: a request scanned out of it (`Out<int>::M<char, char>` in
// `bool = Out<int>::M<char, char>::v`) may still wait in the queue.
bool arg_has_no_identity(const Node& v, const target::TargetInfo& ti);
bool fold_default_filled_nttp_args(const Node& template_decl,
                                   const Node& tid, SymbolTable& st,
                                   const Node* tu_root,
                                   std::vector<NodePtr>& replaced);
void fold_nttp_args_reading_sizes(const Node& template_decl, const Node& tid,
                                  SymbolTable& st, const Node* tu_root,
                                  std::vector<NodePtr>& replaced);
NodePtr synth_template_id(const Node& template_decl,
                           const SubstitutionMap& mapping,
                           SymbolTable& st,
                           const SubstitutionPackMap& pack_mapping = {},
                           const Node* tu_root = nullptr);

}  // namespace instantiate_internal

const Node* block_alias_target(const Node& n);
bool alias_template_body_has_decltype(const Node& tid);
const Node* decltype_computed_target(const Node* tgt);
bool decltype_computed_target_answers(const Node& tgt, SymbolTable& st);

// #2141 / #2149 — a request argument that names a BLOCK-SCOPE alias
// (`using X = decltype(E<T, char, long>::fun(dv<T>())); at<X, char,
// long>::pos()` in a function or constructor template). When the key's
// reduction cannot answer the alias, the engine's peel rolls back to the
// alias's literal NAME and files a decoy (`at<X, char, long int>`) that
// is SHARED by every instance declaring an `X`, and whose body never
// sees X's type — r_2141b's recursive walker never finds it (a run-time
// hang). Two states:
//   Deferred  — the alias's type is computed by a concrete `decltype`
//               (directly or through an alias template), whose answer
//               needs classes the SAME request queue is still
//               materialising: the class the operand names and its
//               BASES, which the scan queues behind it and which carry
//               the using-declared overload set. Asked early, inference
//               either fails (the literal-name decoy) or — worse —
//               answers from the incomplete class (`E<double, 0, char,
//               short, double>` alone offers only `fun(char)`, so X read
//               `char` for a `double` argument, w113 n29). The queue
//               loops let such a request WAIT while the queue makes
//               progress, and DEFER it to the next pass (after a resolve
//               round has pinned the operand's call) if the reduction
//               still cannot answer — never the decoy.
//   Dependent — the alias's type-id still names an unbound template
//               parameter (the alias sits in a member-template PATTERN
//               that a class instance's body carries; `using X = T;` is
//               #2149's `dd::same<X, long int>`): the argument is a
//               dependent type ([temp.dep.type]) and has no key at all,
//               like every other dependent request.
// Class- and namespace-scope aliases are not this rule's: their
// spelling is the cb105 / #1029 contract of the speller.
enum class LocalAliasState { None, Deferred, Dependent };
LocalAliasState local_decltype_alias_state(const Node& n, SymbolTable& st,
                                           int hops = 0);
LocalAliasState mapping_local_decltype_alias_state(
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, SymbolTable& st);
bool local_decltype_alias_answerable_at(const Node& n, SymbolTable& st,
                                        int hops = 0);
// Does an argument name a local alias, `using B = Box<decltype(h.t)>;`, whose type is not known yet? The key would have the
// name `B`, the same in each instance of the function.
bool mapping_names_local_alias_without_type(const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping, SymbolTable& st);
bool local_decltype_alias_answerable(const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping,
                                     SymbolTable& st);
bool reduce_answered_arguments(const Node& template_decl, SubstitutionMap& mapping, SymbolTable& st, InstanceRegistry& registry,
                               std::vector<NodePtr>& storage);
void defer_alias_request(InstanceRegistry& registry, Request& req, const char* why = "unanswered-local-alias");
bool asks_a_requirement(const Node& n);
void name_types_of_local_aliases(NodePtr& slot, SymbolTable& st);
bool names_type_without_answer(const Node& n, SymbolTable& st);

namespace instantiate_internal {

bool tree_is_fully_reduced(const Node& n);
extern bool g_alias_tid_depth_cut;
NodePtr try_reduce_alias_nameref(const Node& a, SymbolTable& st);

// #1122 — reduce every alias-template id inside a freshly INFERRED
// type, in place, before the deduction rules below look at its shape.
//
// #1052 — hoisted here from resolve_auto.cpp, and now ALSO the walker of
// #818's trait operands (intrinsics.cpp `fold_intrinsics`, whose own
// `reduce_alias_ids_in_type` copy was this walker WITHOUT the #1428
// arm below): a type cpplet INFERS from an instantiated return
// slot still carries the alias spelling the template-argument path
// would have reduced had the same type been WRITTEN. `std::move`'s
// instantiated return type is `ReferenceType(&&) -> remove_reference_t<
// vector<P>&>`, never `vector<P>&&`, so `auto local = std::move(v);`
// stamped `remove_reference_t<vector<P>&>` on the local. That spelling
// lowers fine (lower_type.cpp reduces it), but the SEMANTIC side never
// re-asks: a later `auto it = local.begin();` — the shape
// `desugar_range_for` synthesises for every `for (x : local)` — found
// no class on the receiver and left `it` (and therefore the loop
// variable) untyped, which is how `(Reference ?).first` reaches the
// interpreter as a Placeholder.
//
// Two ordering facts matter. Children first, so a nested alias
// argument is reduced before its parent is asked. And this runs BEFORE
// `decay_auto_inference` / `strip_top_reference`, because the
// reference the decay must strip can be *inside* the alias body
// (`add_lvalue_reference_t<int>` -> `int&` -> `int`).
//
// `try_reduce_alias_template_id` commits only on a fully reduced shape
// and returns null otherwise, so anything it cannot resolve is left
// byte-identical — this never guesses.
NodePtr try_reduce_decltype_arg(const Node& a, SymbolTable& st,
                                const Scope* scope = nullptr);
bool name_nested_decltypes(Node& n, SymbolTable& st);
bool mapping_binds_unresolved_name(const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping);
NodePtr try_reduce_plain_alias_tid(const Node& a, SymbolTable& st);

}  // namespace instantiate_internal

bool has_block_alias_of_template(const Node& n);
void write_block_aliases_out(NodePtr& n);

namespace instantiate_internal {

extern thread_local std::vector<semantics::MemberSpecialization> g_member_specs;
extern thread_local bool g_member_variable_specs;
extern int g_pack_closure_fresh_id;
extern std::unordered_set<std::string> g_synthesized_closure_tags;
void synthesize_pack_capture_closures(SymbolTable& st, Node& root,
                                      const Node* pattern);
extern bool* g_spec_pick_wait_out;
extern bool* g_spec_pick_asks_out;
extern bool g_spec_pick_pass_follows;
// The same for a request with an argument whose type is not known yet (`holds_type_not_known_yet`), when
// nothing else in the queue gets on.
struct ArgumentWait {
    bool may_wait = false;     // in: file nothing for such a request
    bool not_known = false;    // out: it is one
};
extern ArgumentWait* g_argument_wait;
extern thread_local int g_layout_instances_deep;
Instance* materialize_one(const Node& template_decl,
                          const SubstitutionMap& mapping,
                          const SubstitutionPackMap& pack_mapping,
                          SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          int depth,
                          int max_depth,
                          const Declaration* outer_class_inst = nullptr,
                          bool find_only = false);

}  // namespace instantiate_internal
