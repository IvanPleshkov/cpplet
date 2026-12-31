#pragma once

#include "parser/ast.h"
#include "semantics/canonical_name.h"
#include "semantics/key_id.h"
#include "semantics/substitute.h"

#include <cstdint>
#include <cstddef>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class SymbolTable;
class Diagnostics;
struct Declaration;

// One materialised template instance. Holds the substituted AST
// regardless of whether substitution succeeded — failed instances are
// kept so their ill-formed shape can be inspected in dumps and
// diagnostics, but they aren't registered in the symbol table and the
// recursive instantiation scan skips them.
struct Instance {
    // Mangled canonical name, e.g. `identity<int>` or `Box<Box<int>>`.
    // Owned by the registry; references in declarations point into
    // this string.
    std::string name;
    // #1049 A7 — `name` interned. Equal ids mean equal keys without a
    // string compare, and the interner is what `same_head` (and so the
    // CPPLET_DBG_KEYS explainer) buckets on. Purely additive: the
    // by-name index below is still the lookup path.
    KeyId key = KeyId::None;
    // The substituted AST subtree (FuncDef / ClassDecl / FuncDecl).
    NodePtr tree;
    // The Declaration the instantiator added to the symbol table.
    // Null when `pruned` is true. `decl` is the mangled-name entry
    // (e.g. `identity<int>`); `bare_name_alias` mirrors it under the
    // template's bare name (`identity`) so unqualified calls resolve
    // to a user-friendly name in dumps.
    Declaration* decl = nullptr;
    Declaration* bare_name_alias = nullptr;
    // Depth at which this instance was created. Top-level requests are
    // depth 1.
    int depth = 0;
    // Slice 6: true when SFINAE pruned this candidate. The instance
    // stays in the registry for visibility but doesn't participate in
    // lookup or further instantiation.
    bool pruned = false;
    // c6f5 — this instance belongs to a SUPERSEDED pattern closure
    // (`Declaration::superseded_pattern_closure`): a member of it
    // (`__lambda_N::operator()<int>`) or an instance whose key names
    // it (`dispatch<__lambda_N>`, `Box<__lambda_N>`) — filed from the
    // pattern's own resolution before any instance existed, so dead
    // with the closure. Stamped only by
    // `mark_superseded_pattern_closures`; the lowerer skips it like a
    // pattern.
    bool superseded_closure_decoy = false;
    // #2243 — the tree is the body of an EXPLICIT (full) specialisation
    // (`template<> struct S<int> { … }`), not a substitution of a
    // pattern: [temp.expl.spec] — an ordinary definition, instantiated
    // whether or not it is used. The lowerer's on-use origin
    // (`Lowerer::from_instance`) leaves it out.
    bool explicit_specialization = false;
    // …and the members of an implicit instance that an explicit MEMBER
    // specialisation replaced (`template<> int S<int>::g() { … }`,
    // spliced into this tree): the same rule, per member.
    std::vector<const Node*> explicit_member_specializations;
    // A specialization of a variable template that the body names is not chosen yet: its constraint
    // waits for a class it asked for, or the type of an argument, `decltype(v)`, is not known.
    // `refold_waiting_instances` asks again.
    bool awaits_variable_pick = false;
    // `explicit(c)` of a constructor template, with the arguments of this instance, where the value of `c` waits for a
    // class: `!is_convertible_v<decltype(get<0>(t)), T>`. Till it is known `decl` is explicit. The same pass asks again.
    NodePtr explicit_condition;
    // True once `instantiate_all` has scanned this instance's body for
    // nested TemplateId requests. Guards against re-scanning the same
    // tree on every cache hit — instances whose body still contains
    // unresolved references to the same template (e.g. a member-template
    // ctor inside `pair<T1,T2>` mentions `pair<U1,U2>`) would otherwise
    // queue the same nested requests forever, growing the queue by a
    // constant per iteration.
    bool scan_done = false;
    // #3158 — the scan above filed no request for the pointee of a
    // self-specialisation member pointer (`kPointeeDeferDepth`,
    // instantiate_internal.h), or for one in a member function: a later
    // request for this instance from a depth below this one scans it again.
    int scan_again_below = 0;
    // The scan above met a template-id whose argument depends on the type of a local
    // variable that is not known yet: `C<decltype(l)>` with `auto l = T(1);`. The next
    // `instantiate_all` scans the body again.
    bool scan_waits_for_locals = false;
    // Synthesised TemplateArgList from the instantiation mapping
    // (`<P, allocator<P>>` for `vector<P, allocator<P>>`). Kept so
    // downstream member-template instantiations under this class can
    // recover the outer template's args without re-deducing them.
    // Owned via the synth `Node` allocator inside SymbolTable; the
    // arg children are themselves deep-copied from the mapping.
    NodePtr synth_args_tree;
    // CB-200 — TemplateArgList owned by this Instance, pinned onto
    // both `decl->specialization_args` and `bare_name_alias->
    // specialization_args` so the picker's `spec_args_match`
    // filter (which keys off `specialization_args` to compare
    // against the call site's `<…>`) accepts whichever Decl
    // ordinary lookup surfaces first.
    NodePtr spec_args_owned;
};

// Append-only store of all instantiated templates, keyed by canonical
// spelling. Holds the substituted AST trees so their NameRef::text
// views (and the Instance's `name`) stay valid for the lifetime of
// the compilation unit.
class InstanceRegistry {
public:
    // #1049 A7 — under CPPLET_DBG_KEYS, reports the distinct-key
    // count the consolidation wave measures against (449 on the
    // spellers-probes `keys.in`). Nothing else.
    ~InstanceRegistry();

    // Returns nullptr if no instance with this canonical name exists.
    const Instance* find(std::string_view canonical_name) const;

    // Stricter lookup keyed on (template_decl_ptr, canonical_name).
    // Multiple function-template OVERLOADS can share the same
    // canonical (`mismatch<int*, int*>` from both the 3-arg and
    // 4-arg primaries); the instantiator uses this stricter lookup
    // for dedup so each overload gets its own Instance even when
    // the canonical name collides. Returns nullptr on miss.
    const Instance* find_for_template(
        const Node* template_decl,
        std::string_view canonical_name) const;

    // Add a new instance. Caller-supplied `name` is moved into the
    // entry; `tree` ownership transfers in. Returns a stable pointer
    // to the registered Instance. `template_decl` records which
    // primary produced this instance — used to disambiguate
    // overloaded function-template instances during `find_for_template`.
    Instance* add(std::string name, NodePtr tree, int depth,
                  const Node* template_decl = nullptr);

    const std::vector<std::unique_ptr<Instance>>& entries() const {
        return entries_;
    }

    // The entries whose key is `head<...>`, in the order of `entries()`.
    const std::vector<Instance*>& entries_of(std::string_view head) const {
        static const std::vector<Instance*> none;
        const auto it = by_head_.find(head);
        return it == by_head_.end() ? none : it->second;
    }

    // CB-183.c — Root AST pointer cache, populated by
    // `instantiate_all` so on-demand `instantiate_on_demand` calls
    // can collect templates without a separate root argument. Set
    // every batch pass; nulled when the registry outlives one
    // root (e.g. between TU parse / compile cycles).
    void set_root_ast(const Node* root) {
        root_ast_ = root;
        root_templates_ = RootTemplateIndex{};
    }
    const Node* root_ast() const { return root_ast_; }

    // time3 — `drain_pending_instances`' view of the root's templates
    // (`collect_templates(*root_ast())`), built on the first drain and
    // reused by every later one: the lowerer's late member-template
    // instantiations drain many times per lowering, and each rebuild
    // walked the WHOLE root. Valid for `root` with the root's
    // namespace-scope SHAPE it was built at (`decls`: declarations in the
    // root and every namespace body, `template_decls`: the TemplateDecls
    // among them — instantiate_requests.cpp `root_template_shape`); `set_root_ast`
    // — i.e. every `instantiate_all` — drops it, and a shape change
    // rebuilds it.
    struct RootTemplateIndex {
        const Node* root = nullptr;
        std::size_t decls = 0;
        std::size_t template_decls = 0;
        std::unordered_map<std::string_view, const Node*> templates;
    };
    RootTemplateIndex& root_templates() { return root_templates_; }

    // #2141 — a batch request whose key would spell a block-scope alias
    // of a `decltype` the inference cannot answer yet (instantiate_aliases.cpp
    // `local_decltype_alias_state`): keying it then would file the
    // alias's literal NAME — one decoy SHARED by every instance whose
    // body declares an alias of that name. It is kept here instead and
    // re-queued by the next `instantiate_all` / `drain_pending_instances`,
    // after a resolve round has pinned the operand's call. The use site
    // is an owned copy (pins included): the scan may have found it in a
    // substituted alias body that lives only for one pass.
    struct DeferredRequest {
        const Node* template_decl = nullptr;
        NodePtr template_id;
        int depth = 0;
    };
    std::vector<DeferredRequest>& deferred_requests() {
        return deferred_requests_;
    }

    // `template<class R, bool = forward_range<R>> struct S;`: a request for `S<X>` waits while the
    // value of the argument is unknown, because an `operator()` that the concept calls has no return
    // type before the next round. A key with the concept in it is one that no use of `S<X>` spells
    // once the value is known. When nothing else happens in a round the requests stop waiting.
    void note_argument_without_verdict() { argument_without_verdict_ = true; }
    void begin_round() { argument_without_verdict_ = false; }
    bool stop_waiting_for_verdicts() {
        const bool waited = argument_without_verdict_ && !arguments_are_final_;
        arguments_are_final_ = true;
        return waited;
    }
    bool arguments_are_final() const { return arguments_are_final_; }

    // w118 r4 (#2136) — the templates with a request `materialize_one`
    // REFUSED as having no identity (`reject no-identity`: an argument
    // no contract can spell, e.g. a `decltype` default nothing could
    // answer). The call that raised such a request is left unpinned,
    // and bind_callsites' by-name rescue must not bind it — or any
    // other unpinned call of that template — to an instance some
    // OTHER call created (`g(N::S{})` running `g<int, int>`).
    void note_refused_no_identity(const Node* template_decl) {
        refused_no_identity_.push_back(template_decl);
    }
    bool had_refused_no_identity(const Node* template_decl) const {
        for (const Node* t : refused_no_identity_) {
            if (t == template_decl) return true;
        }
        return false;
    }

    // #1049 A7 — every key this registry filed, interned. Read-only
    // for consumers: only `add` interns, so a probe for a key that was
    // never registered cannot create one.
    const KeyInterner& keys() const { return keys_; }

    // c6f1p r2 — a node a later pass cut OUT of an instance tree (the
    // backend NTTP fold replaces a template argument with its literal)
    // stays alive here for the rest of the compilation unit: views and
    // pointers into instance trees are handed out freely (NameRef text,
    // deduction mappings, IR nodes of the module lowered before the
    // fold), and "the registry keeps its trees valid" is the contract.
    void retire(NodePtr n) { retired_.push_back(std::move(n)); }
    // Measurement (the memory census): what `retire` holds.
    const std::vector<NodePtr>& retired() const { return retired_; }

private:
    std::vector<std::unique_ptr<Instance>> entries_;
    std::vector<NodePtr> retired_;
    KeyInterner keys_;
    std::unordered_map<std::string_view, Instance*> by_name_;
    std::unordered_map<std::string_view, std::vector<Instance*>> by_head_;
    // Per-template-decl name buckets. Each template_decl maps to
    // the set of instances it produced, keyed by their canonical
    // names. Lets `find_for_template` disambiguate same-canonical
    // overloads without disturbing the `by_name_` view that
    // canonical-name-only consumers (resolve_member_call etc.) use.
    std::unordered_map<
        const Node*,
        std::unordered_map<std::string_view, Instance*>>
        by_template_decl_;
    const Node* root_ast_ = nullptr;
    RootTemplateIndex root_templates_;
    std::vector<DeferredRequest> deferred_requests_;
    bool argument_without_verdict_ = false;
    bool arguments_are_final_ = false;
    std::vector<const Node*> refused_no_identity_;
};

// CB-212: build a `canonical::PreSpellHook` that reduces alias-
// template TemplateIds in template-arg positions. Use this hook
// with `canonical::spell(node, out, hook)` to produce the same
// canonical key as the instantiator's registration path
// (`spell_canonical` in instantiate_keys.cpp). Without the hook, two
// paths spelling the same C++ type (e.g. user-side `vector<int>`
// vs substituted-body `vector<decay_t<int&>>`) diverge in the
// registry under different keys and downstream lookups miss.
canonical::PreSpellHook alias_reduce_hook(SymbolTable& st);

// [dcl.ref]/6 and /1 for a template argument: `L&&` and `const L` with
// `using L = int&` are `int&`, also when `L` is an alias template, a member type
// or a `decltype`. The key spells it so; a specialisation is matched with, and a
// body gets, this type. So is `F` for `const F` with `using F = int()` ([dcl.fct]/7).
// Null when `arg` is no `&`, `&&` or cv over a reference, nor a cv over a function type.
// Names are looked up from `scope`, without one from the global scope.
NodePtr collapsed_reference_argument(const Node& arg, SymbolTable& st, const Scope* scope = nullptr);

// #2791 — ONE template argument spelled exactly as an instance KEY
// spells it (`spell_canonical`'s per-argument contract): an integral
// non-type argument by value against its parameter `param` (null: none
// known), else the registry contract through the CB-212 hook, so
// `Id<int>` / `Ptr<char>` / `decay_t<int>` key as `int` / `char*` /
// `int`. For identities that are not registry instances but must agree
// with them (a variable-template specialisation's object). False: the
// argument has no identity (`out` restored).
// #3143 r3 — a `T V`'s binding (canonical_name.h `spell_nttp_argument`)
// reduced the way the key spells it (`alias_reduce_hook`): `D` with
// `using D = decltype(E::a)` in an instance body, whose `D` no pin
// reaches, is `E`. `storage` owns a reduced tree; the binding itself
// when nothing reduces.
const Node* reduced_type_binding(const Node* type_binding, SymbolTable& st,
                                 NodePtr& storage);
// `type_binding`: canonical_name.h `spell_nttp_argument` (#3143 r2),
// reduced here by `reduced_type_binding`.
bool spell_template_argument_for_key(const Node& arg, const Node* param,
                                     std::string& out, SymbolTable& st,
                                     const Node* type_binding = nullptr);

// C-5a (#1193) — the environment half of the canonical engine's
// instance-member alias leg (`canonical::MemberAliasReduceFn`), and
// the ONLY half: it needs no instance, so the engine is given no way
// to ask for one (#1040). Turns a CONCRETE `Head::member`
// QualifiedName into the member's type by substituting the primary's
// body with the head's arguments — no registry, no materialisation,
// so the answer does not depend on how far instantiation has got.
// Null when the shape is still dependent or the reduction is not
// total. Ownership goes to the CALLER, which is the pipeline: the
// engine borrows the node for the spelling, `Compiler::run_pipeline`
// keeps it alive for the run and no longer.
NodePtr reduce_member_alias_for_key(const Node& qname, SymbolTable& st);

// The same type with the values in it still to compute (`S<int>::type` is
// `K<R<int>::n>`): no key, for a reader that evaluates them.
NodePtr member_alias_type_as_written(const Node& qname, SymbolTable& st);

// CB-212: reduce an alias-template TemplateId
// (`remove_cvref_t<vector<int>>`) to its underlying type by
// substituting the alias body and chain-reducing typename-member
// shapes. Returns null when:
//   * `tid` doesn't head a template UsingAliasDecl,
//   * the alias body isn't substitutable (build_mapping fails),
//   * the qname-member reduction can't fully resolve (the
//     underlying class instance isn't yet materialised),
//   * the reduced tree still carries a non-canonical residue
//     (`decay<int>::type`) that would key the registry under a
//     third spelling distinct from BOTH the alias form and the
//     underlying-class form.
//
// On null, callers fall back to the verbatim spelling so the
// canonical key stays stable even when the alias body's
// underlying instances haven't been materialised yet.
//
// Pure read of `st`; doesn't mutate `tid`.
NodePtr try_reduce_alias_template_id(const Node& tid, SymbolTable& st);

// What the first component of `ns::m::It::value_type` that is no namespace names,
// and its index `k`: the resolver pins the first component only. Null when that
// component is no name, or not one declaration.
const Declaration* declaration_past_namespaces(const Node& qname, SymbolTable& st,
                                               std::size_t& k);

// `S<int>::N::a` for `A::N::a` over `using A = S<int>;`, `S<int>::K<char>::u` for
// `ns::A::K<char>::u` and `S<int>::K` for `A::K`: the path behind the alias it begins
// with, null when it begins with none.
NodePtr path_behind_alias(const Node& qname, SymbolTable& st);

// #2172 — the same reduction, null when ANY specialisation pick on the
// way was UNDECIDED (specialize.h `SpecMatch::undecided`: no
// specialisation matched only because a non-type argument is not a
// value yet and the #2058 / #2171 evaluate-first pick could not make it
// one). The plain walker then reads the member from the primary — the
// answer keys and lowering have always used — but that answer is a
// guess, not a verdict: `cond_t<sm<T>::value, long, nofun<1>>` with
// `sm` an `integral_constant`-style trait is `long` for every T. A
// reader that ranks on the answer (overload_conversions.cpp `conversion_rank`)
// asks this one and keeps its own path on null.
NodePtr try_reduce_alias_template_id_decided(const Node& tid,
                                             SymbolTable& st);

// The type that the id of an alias template stands for ([temp.alias]/2), a node that `st` keeps:
// `X` for `Id<X>`. Null for any other type, a dependent id and where the reduction above is null.
const Node* type_behind_alias_template(const Node& t, SymbolTable& st, bool of_decltype = true);

// H3 root 1 — the count of undecided picks the walker above has made so
// far (monotonic). A reader that must not take a guess for a verdict
// reads it before and after a walk it does not drive itself (the
// environment's alias reductions — overload_types.cpp `same_type_by_structure`).
long undecided_alias_pick_count();
void note_undecided_alias_pick();   // for a kept answer that rests on one
// A question asked inside a pick whose guesses are not the pick's.
class UndecidedAliasPicksApart {
public:
    UndecidedAliasPicksApart();
    ~UndecidedAliasPicksApart();
    UndecidedAliasPicksApart(const UndecidedAliasPicksApart&) = delete;
    UndecidedAliasPicksApart& operator=(const UndecidedAliasPicksApart&) = delete;
private:
    long before_;
};

// True when `tid` is a TemplateId whose head names an ALIAS TEMPLATE
// (a `template<…> using X = …;`). Exported for #1846 (overload_signature.cpp's
// template-candidate ranker asks it before reducing a parameter type).
bool template_id_names_alias_template(const Node& tid);

// Replaces each alias in `t` by the type it stands for: `iter_difference_t<It>` by `long`. `Waits`: a class on the way, or
// a base of it, is not made yet, and is asked for. `NoType`: `typename T::value_type` with `T = double`, or of a class
// without it, which no later pass knows either.
enum class AliasReading { Read, NoType, Waits };
AliasReading read_aliases(NodePtr& t, SymbolTable& st, int depth = 0);

// The member alias template `ptr` that the class template `H` declares, for
// `H<args>::ptr<args>` with a head that is not pinned (it is once `H<args>`
// is an instance); null for any other shape. Read from the primary.
const Declaration* member_alias_template_of_class_template(const Node& tid, const SymbolTable& st);

// Of the tree made of the name of a type; one with more that names no type yet is given up for the name.
constexpr int kMaxNodesOfUndecidedType = 60;
// Are there more than `limit` nodes in `n`? `limit` is what is left of it after the walk.
bool has_more_nodes_than(const Node& n, int& limit);

// The type such a template-id names, read from the specialisation of `H` its
// arguments select. Null while they do not decide one.
NodePtr expand_member_alias_template(const Node& tid, SymbolTable& st);

// Is `tid` `Mk<1>::type::push<int>`, with `type` an alias, while there is no class `Mk<1>` to say of what?
bool owner_of_member_template_not_made(const Node& tid, SymbolTable& st);

// `Outer<char>::In<int, char>` for `Outer<char>::In<int>` with `template <class U, class W = T> struct In`, and that
// template in `named`: read from the class templates, so that no instance is needed. Null for any other shape.
NodePtr complete_member_template_id(const Node& tid, SymbolTable& st, const Declaration** named);

// #1618 — the declared-type sweep of the resolve fixpoint: every
// non-dependent `decltype` and alias-template id in the program (the
// root once, then each registry instance once) is typed the way the
// lowerer will type it, so that a call through an object of class
// type inside it (`iterator_t<V> = decltype(ranges::begin(
// declval<V&>()))`) whose template `operator()` has no instance yet
// RECORDS its request (overload_selection.cpp `defer_object_call_request`)
// while the fixpoint can still file it — the lowerer only reads.
// Uninstantiated primaries (TemplateDecl subtrees) are never walked.
struct DeclaredTypeSweepState {
    bool root_done = false;
    std::size_t instances_done = 0;
    // The concept-ids that had no answer yet; they are asked again.
    std::vector<NodePtr> waiting;
};
void sweep_declared_type_object_calls(SymbolTable& st, const Node& root,
                                      const InstanceRegistry& registry,
                                      DeclaredTypeSweepState& state);

// A bare injected class-template name in a TYPE slot still denotes the
// dependent current specialization; a template-template slot names the template.
bool is_dependent_injected_class_name_arg(const Node& param, const Node* arg);

// True when `arg` is a template-argument node that `build_mapping`
// synthesised in-place from a template parameter's DEFAULT (rather
// than one the user / deducer spelled). The instantiator mutates a
// short TemplateArgList (`deque<int>`) by appending the substituted
// trailing defaults (`deque<int, allocator<int>>`); the appended
// nodes are recorded so that downstream canonicalisation can tell a
// default-filled arg apart from an explicit one. The mark is keyed on
// the node pointer, so it survives for the lifetime of the AST (it is
// NOT propagated across `deep_copy` — see CB-120). Used by
// `lower_type`'s strip-defaults canonical retry (CB-167).
bool template_arg_is_default_filled(const Node& arg);

// #2171 — the argument at position `index` of a list headed by the
// template parameter list `params` sits in a NON-TYPE slot of a fixed
// (non-placeholder) type and is concrete but not yet a value the
// constant folder answers (`narrow<long, int>::value` substituted out
// of an alias template) — the cheap gate in front of the evaluate-first
// pick (fold_variable_templates.h), the same test #2033's instance-body
// fold applies before it evaluates an argument.
bool nttp_arg_wants_evaluation(const Node& arg, const Node& params,
                               std::size_t index, const target::TargetInfo& ti);
// The same of the bound of the array type `type`: `char[V<int>::k]`.
bool array_bound_wants_evaluation(const Node& type, const target::TargetInfo& ti);
// `S<Id<int>::v>` with `template <auto N> struct S`: a member, for a parameter that takes its type from it.
bool auto_argument_wants_evaluation(const Node& arg, const Node& params, std::size_t index, const target::TargetInfo& ti);

// The argument `index` of the template-id `tid`, a static data member
// (`A<int>::v`) for a parameter `auto N`, replaced by its value with the type of
// the member. False, and nothing changed, for any other argument and when the
// value is not known.
bool fold_member_for_auto_parameter(Node& tid, std::size_t index, SymbolTable& st);

// #2874 — a FUNCTION template's non-type default, filled by
// `deduce_template_args` ([temp.param]/14), folded to its VALUE by the
// folds G1 (`fold_default_filled_nttp_args`) applies to a class
// template's default-filled slot: `bool B = !is_en<T>::value` filled for
// `fn<int>()` is `false` in the key, not the expression ([temp.type]/1 —
// otherwise `fn<int, is_en<int>::value>` is a decoy beside `fn<int,
// true>`, and `!is_en<int>::value` has no identity at all and the call
// is left unresolved). `value` is the filled default at position `index`
// of `params`. Returns the literal it folds to, or null — not a slot the
// #2171 test wants evaluated, no literal reached, or (as for G1) some
// argument in `bound` is itself unreduced.
NodePtr fold_deduced_nttp_default(const Node& value, const Node& params,
                                  std::size_t index,
                                  const SubstitutionMap& bound,
                                  SymbolTable& st);

// `semantics::convert_objects_to_constants` over the program, making the classes it asks for.
void convert_objects_to_constants(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, Node& root);

// Drive instantiation across an entire (resolved + dependent-name-
// marked) AST. Walks `root`, finds every `TemplateId` whose head
// resolves to a `is_template` Declaration, queues an instantiation
// request, and processes the queue until exhaustion or until
// `max_depth` is exceeded. Each completed instance is added to
// `registry` and the symbol table.
//
// Skips TemplateIds whose arguments contain `is_dependent` nodes —
// those are nested instantiations inside an outer template body and
// will be picked up after the outer is itself instantiated.
//
// Returns the number of instances created. Depth-limit overflows
// emit a diagnostic and don't expand the offending request.
int instantiate_all(SymbolTable& st,
                    InstanceRegistry& registry,
                    Diagnostics& diagnostics,
                    Node& root,
                    int max_depth = 1024);

// #291 — reset this module's process-lifetime mutable state (the
// default-arg-fill NodeKey set, the synthesized pack-closure name
// counter, the borrowed member-specialization table). Called once per
// Compiler at the head of `run_pipeline` so the sequential
// compilations of one multi-input process stay bit-identical to N
// separate processes and hold no pointers into a freed AST.
void reset_instantiation_process_state();

// c6f5 — stamp `Declaration::superseded_pattern_closure` on every
// primary closure `__lambda_N` (hoisted from a lambda inside a template
// pattern) that an instance replaced with a per-instance closure and
// that no lowered code still constructs. Called right before each
// `ir::lower_to_ir`; idempotent.
// Also stamps `Instance::superseded_closure_decoy` on every instance
// that belongs to such a closure.
void mark_superseded_pattern_closures(SymbolTable& st, const Node& root,
                                      const InstanceRegistry& registry);
// The instance half alone, from the stamps already on the closures:
// re-run by the lowerer after a LATE drain (lower_class_init.cpp) so
// an instance minted during lowering is judged by the same rule.
// It CLOSES the dead set (c6f5 r2): a closure constructed only inside
// a decoy's tree (`root` and the non-decoy instances never build it)
// is stamped superseded too, and so is every instance keyed on it,
// to a fixpoint. A null `root` stamps the instance half only.
void stamp_superseded_closure_decoys(SymbolTable& st, const Node* root,
                                     const InstanceRegistry& registry);
// A template first instantiated while lowering runs (registry entries `from`
// on) had no instance when `mark_superseded_pattern_closures` looked: a lambda
// of it that needs no closure per instance is built with the pattern's, which
// is live after all. Returns the ClassDecls of the closures brought back.
std::vector<const Node*> revive_pattern_closures(SymbolTable& st,
                                                 const InstanceRegistry& registry,
                                                 std::size_t from);
// #2568 — the dead set above, remembered between the stamps of ONE
// lowering (the lowerer re-stamps after every late drain). The set is
// `{d : d->superseded_pattern_closure}` over `st.all_decls()`, which is
// append-only, and the flag is written ONLY by
// `mark_superseded_pattern_closures` and by the stamp's own closure
// step — each write bumps a process-wide generation. So while the
// generation is the one this index last saw, the set is the old one
// plus the flagged declarations appended since: only those are read,
// and a stamp whose dead set is empty (the common case) costs one pass
// over the registry instead of one over every declaration of the TU.
// Any other generation (a `mark_…` in between) rebuilds from scratch.
//
// The closing of the set is remembered too: the closure tags that lowered
// trees construct (`live`) and those only decoys do (`decoy`), over the
// registry entries read so far. An entry appended since adds its own; while
// no closure dies of it, no other tree is read again.
struct ClosureDecoyIndex {
    const SymbolTable* st = nullptr;
    std::uint64_t generation = 0;
    std::size_t decls_scanned = 0;
    std::unordered_map<std::string_view, Declaration*> dead;
    std::size_t dead_stamped = 0;     // `dead.size()` when `entries_closed` was
    std::size_t entries_closed = 0;   // the registry entries `live`/`decoy` cover
    std::unordered_set<std::string_view> live;
    std::unordered_set<std::string_view> decoy;
};
void stamp_superseded_closure_decoys(SymbolTable& st, const Node* root,
                                     const InstanceRegistry& registry,
                                     ClosureDecoyIndex* index);

// Reduce `Tmpl<ConcreteArgs>::member_alias` shapes sitting in
// TEMPLATE-ARGUMENT position anywhere under `root` to their
// underlying types (`duration<float, milli>::rep` → `float`).
// Must run BEFORE fold_variable_templates: the fold matches
// specializations structurally against the arg nodes, and the
// symbolic QualifiedName form always fell through to the primary
// (#494). The ONE caller since C-5 is the `reduce_member_alias_args`
// STEP in `Compiler::run_pipeline`; the per-round call at the head of
// `instantiate_all`, the `fold_intrinsics` call and the two
// `reduce_member_alias_args_all` calls in constraint.cpp were retired
// there on byte-identical unit+std captures (see the evidence written
// at each of those four sites).
void reduce_member_alias_args(Node& root, SymbolTable& st);

// Reduce alias-template TIDs and `Tmpl<Concrete>::alias` qualified
// names ANYWHERE in a (small) type tree, replacing the node in
// place — including the root. Used on substituted concept arguments
// (`const remove_reference_t<int&>&`) so nested alias spellings
// don't defeat structural matching downstream (#494).
void reduce_alias_types_deep(NodePtr& n, SymbolTable& st);

// #818 / #1122 / #1428 / #1052 — reduce every alias spelling inside a
// type cpplet INFERRED (an instantiated return slot, a `decltype`
// operand), in place, so it reads as the same type had it been
// WRITTEN. The ONE walker for that question: `fold_intrinsics`'
// `decltype` arguments, `resolve_var_decl`'s and `resolve_func_def`'s
// deduced slots all call it (it used to be two anonymous-namespace
// copies, intrinsics.cpp and resolve_auto.cpp, the second one grown a
// member-alias arm the first never got).
//
// Children first. An alias-template TemplateId goes through
// `try_reduce_alias_template_id`, a `Head<Concrete>::member`
// QualifiedName through `reduce_member_alias_for_key`; both commit
// only on a FULLY reduced shape, and a member-alias result whose leaf
// cannot be spelled at the use site (a bare class-scope name) is
// refused — so anything this cannot resolve is left byte-identical.
// Unlike `reduce_alias_types_deep` above it never guesses: that one
// takes a partially reduced qualified-name member too.
void reduce_inferred_alias_ids(NodePtr& slot, SymbolTable& st);
// What `t` stands for where it names an alias with arguments (`remove_reference_t<D>::pointer`),
// `t` itself otherwise; `hold` keeps it alive.
const Node& reduced_alias_with_arguments(const Node& t, SymbolTable& st, NodePtr& hold);

// w62 — the same reduction for an OPERAND's inferred type, applied ONCE
// by its one producer `infer_operand_type` (deduce.h), which every
// operator-site classifier, ADL and both rankers read:
// `reduce_inferred_alias_ids`
// plus ONE extra leaf expansion — a (member) alias NAME or chain of
// pinned bare aliases whose target is an alias-template id (`using
// IndexType = conditional_t<…, ptrdiff_t, Bound>;`) is replaced by that
// id's reduction ([temp.alias]/2: it names the aliased type). Wrappers
// on the alias target are never discarded. Anything not reducible
// stays byte-identical.
// `operand_type_spells_alias_template` is the cheap guard: true when
// the reduction could change anything.
void reduce_inferred_operand_type(NodePtr& slot, SymbolTable& st);
bool operand_type_spells_alias_template(const Node& t);

// w118 r3 (#2136) — the guard of the UNEVALUATED-operand readers only
// (`infer_decltype_type`'s answer; under an `UnevaluatedOperandScope`,
// an unpinned call's ranked return and a member call's receiver): the
// operand guard above, plus a `Head<Args>::member` qualified name
// anywhere in `t` — the substituted `typename ar<S>::type` a function
// template's return carries, which `reduce_inferred_alias_ids` reduces
// through `reduce_member_alias_for_key` with no instance. NOT the
// guard of `infer_operand_type`: an evaluated operator operand typed
// `move_iterator<std::vector<int>::iterator>` keeps its written member
// alias there (deduce.h `infer_operand_type` — reducing it re-keys
// deduction away from the instance filed under the written spelling;
// round 2 widened the shared guard and lost every `<=>` / `==` over
// `std::move_iterator<std::vector<int>::iterator>`).
bool unevaluated_type_spells_reducible_alias(const Node& t);

// w118 r3 (#2136) — the operand type's LEAF (under its reference / cv /
// pointer wrappers) is a `Head<Args>::member` qualified name: the
// operand IS spelled through a member alias of a template-id (a pinned
// `dv<long>()`'s substituted `arr<long>::type`). `infer_operand_type`
// adopts its reduction when that names a FUNDAMENTAL type or a PINNED
// name (`long&&`, `S2&&` decide which candidate is viable); a fresh
// class TEMPLATE-ID, or a member alias NESTED in a template argument
// (`std::move_iterator<std::vector<int>::iterator>`), stays as written.
bool operand_leaf_spells_template_id_member(const Node& t);

// c6f4 (#1496 family 4) — [temp.dep.candidate]'s definition-context
// half for an ALIAS TEMPLATE expansion: in `n` (a copy of the alias's
// type-id about to leave `def_scope`), pin every still-unbound
// unqualified callee of an ARGUMENT-LESS call (`declval<T&>()`) that
// ordinary lookup from `def_scope` resolves to exactly one function
// template / function — no arguments, so ADL adds nothing and this is
// the whole answer — within an unevaluated `decltype` operand, where
// only its TYPE is asked. Everything else is left for the picker. #2983:
// a closure-less immediately-invoked lambda (an alias template's lambda
// with a deduced return naming the alias's parameters) gets the type of
// its one `return` written in as its trailing return type. Called by
// both alias expanders (instantiate_aliases.cpp, fold_variable_templates.cpp).
struct Scope;
void bind_zero_arg_calls_at_definition(Node& n, const Scope* def_scope,
                                       SymbolTable& st);

// Pretty-print the registry: `== Instance: <name> ==` for successful
// instances, then `== Pruned: <name> ==` blocks for those rejected
// by SFINAE-shape detection. The pruned trees ARE printed so the
// reader can see why substitution failed.
void print_instances(const InstanceRegistry& registry, std::ostream& out);

// #854 / #1201 — THE question every site that RAISES an instantiation
// request must ask FIRST: "would this mapping be filed under a key
// that still names an unbound template parameter?"
//
// True means the request has no answer YET, not that it is wrong: the
// call / TemplateId sits in an UNINSTANTIATED PRIMARY body, and the
// per-instance resolve raises it again with concrete arguments. Filing
// it now creates a decoy under a key no use site can ever spell, whose
// body lowers with every type still dependent (#854's `move_iterator<
// Iter>` phantom; the 53 renaming decoys SCOPE 2 used to admit).
//
// `materialize_one` asks the SAME predicate as an ASSERTION — a `true`
// there is a compiler defect (a raising site that skipped the
// question), reported like the #298 / #316 parser fatals. One
// predicate, two roles; never a second notion of "dependent".
// w11-r2 — [temp.arg.nontype]/2: rebind every non-type parameter of
// `param_lists` whose argument in `mapping` is an IntegerLit to a copy
// typed as the PARAMETER (`S<2147483647>` for `template<long N>` binds a
// `long`), owned by `storage`. For BODY mappings only — the key speller
// reads a literal's value, never its suffix. w11-r4: with `packs`, every
// element of a non-type PACK argument is rebound the same way.
void stamp_nttp_arguments(const std::vector<const Node*>& param_lists,
                          SubstitutionMap& mapping,
                          std::vector<NodePtr>& storage, const target::TargetInfo& ti,
                          SubstitutionPackMap* packs = nullptr);

bool request_key_is_dependent(const SubstitutionMap& mapping,
                              const SubstitutionPackMap& pack_mapping);

// The type an explicit `decltype(expr)` TEMPLATE ARGUMENT denotes, as
// the registry key and the instance body read it (#1481 / #1203 — ONE
// authority, `infer_decltype_type`): `f<decltype(x)>(x)` with `x`
// declared `int&` is `f<int&>`. Null when the operand is dependent,
// untyped or unspellable — the caller keeps the DecltypeExpr as
// written. Used by overload ranking so a candidate is ranked with the
// same parameter types its instance will be built with. `scope`, when
// given, is the scope the operand is typed from — only for an operand
// whose `this` needs its member function (scope-less, `this` has no
// type); null keeps the pins-only answer.
NodePtr reduce_decltype_template_arg(const Node& a, SymbolTable& st,
                                     const Scope* scope = nullptr);

// True for a member template of a class template: a request for it has to name the instance that it is a member of.
namespace instantiate_internal {
bool request_needs_outer_instance(const Node& template_decl, const SymbolTable& st);
}

// #2141 — [temp.inst]/2–3: a class template specialisation named in a
// `decltype` operand is implicitly instantiated when the operand needs
// it complete (a member call, a qualified name). A tree that only
// INFERENCE sees — the substituted default argument of a function
// template parameter, which `deduce_template_args` builds while the
// picker ranks the candidate — is reached by no request scan, and
// inference never materialises (#854). So every concrete class-template
// TemplateId inside `tree`'s `decltype` operands is RECORDED through
// the deferred request door (overload.h `defer_object_call_request`,
// drained at the next resolve round's head through the one request
// path); the round after, the operand answers and the candidate ranks.
void request_decltype_operand_classes(const Node& tree, SymbolTable& st);

// #2845 — the same rule for ONE SUBSTITUTED constraint ATOM
// ([temp.constr.atomic]/3: an atom is checked after substitution, and
// the classes its `decltype` operands need COMPLETE are instantiated,
// [temp.inst]/2–3). The caller walks the normal form and asks only of
// an atom the short-circuit actually reaches ([temp.constr.op]/3–4).
// An atom names the `decltype` mostly THROUGH an alias template
// (`is_same_v<fun_t<T, Ts...>, Box>` with `fun_t =
// decltype(declval<fun_set<Ts...>&>().fun(declval<T>()))`), so every
// concrete alias-template id whose pattern holds a `decltype` is
// expanded (bounded) and walked in the alias's scope. Completeness is
// needed by a member access on an object of the class (`.`, `->`), a
// name qualified by it, and `sizeof` — never by a pointer / reference
// to it or a mention as a template argument. A class with no instance
// is requested through the deferred door; true when such a request is
// still PENDING (the atom cannot be decided before the next round).
bool request_constraint_decltype_classes(const Node& atom, SymbolTable& st,
                                         const Scope* scope);
// Which member class `name` has the specialisation `head` of `primary` (null: a class
// nested deeper)? `spec` is the ClassDecl of `template<> struct O<long>::name {…}`, or null
// when the class is the one the template's body defines. False: not decided.
bool explicit_member_class_of(SymbolTable& st, const Declaration* primary, const Node& head,
                              std::string_view name, const Node*& spec);

// The class template-id `tid` names is needed complete: files the request for its
// instance. True while the request waits for the next round; false when the instance
// exists or cannot be made.
bool request_class_instance(const Node& tid, SymbolTable& st);

// Does `n` read a member of a class whose base has no instance yet: `D::value` with
// `struct D : B<int> {}`? Nothing is to be asked for, `D` needs it.
bool names_member_of_base_to_be_made(const Node& n, SymbolTable& st);
// Is `n` `iterator_traits<It>::pointer` where the class is made and its base, which may have the member, is not?
bool member_of_base_not_made_yet(const Node& n, SymbolTable& st);
// Does the type `n` have a member type of a class template's instance in it that no reading of the templates gives:
// `F<int>::Pre<List<char>>::type`, that a partial specialization of `Pre` has? Known when that class is made.
bool holds_member_type_of_class_to_be_made(const Node& n, SymbolTable& st, int depth = 0);

// Ask for each class whose size the value `n` waits for: `sizeof(Bx<int>)`.
void request_measured_classes(const Node& n, SymbolTable& st);
// The same for every class that qualifies a name in `n`, `H<int>` in `H<int>::t(0)`
// ([temp.inst]/2); made at once where a pass allows it (`ClassInstancesForLayout`).
bool request_qualifying_classes(const Node& n, SymbolTable& st);
// How many times a request answered "waits" so far: a constraint that is undecided while
// this grew is to be asked again after the round.
long class_requests_waited_for();
void note_class_request_waited_for();   // for a kept answer that waits
// How many requests had no spelling so far: a type in them is not known yet.
long nameless_requests();
bool note_nameless_request();   // false
// Folds the bodies that wait (`Instance::awaits_variable_pick`) again, after a round has made the
// classes their constraints asked for. True while one of them still waits.
bool refold_waiting_instances(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics,
                              bool* decided = nullptr);
// Cheap pre-check (unsubstituted): does the constraint hold a
// `decltype`, directly or through an alias template's pattern?
bool constraint_reaches_decltype(const Node& constraint);


// On-demand materialisation of a single template instance from a
// known (TemplateDecl, SubstitutionMap). Returns the concrete
// Declaration registered in the symbol table, or nullptr if
// substitution was malformed / pruned. Idempotent: a repeated call
// with the same canonical spelling returns the previously-cached
// Declaration.
//
// Used by the overload picker (slice-C3) to materialise a template
// candidate after it wins overload resolution. The instantiator's
// batch path (`instantiate_all`) uses the same materialisation
// internally — both paths produce identical Instance / Declaration
// shapes.
//
// This call does NOT transitively materialise nested template
// references in the new instance's body. The caller may receive a
// Declaration whose body contains as-yet-unresolved TemplateIds /
// implicit-deduction calls; orchestration of transitive
// instantiation is the caller's responsibility.
// #1701 — the depth of an ON-DEMAND request. Every request funnels
// through one materialiser, which files it at
// max(passed depth, enclosing instance depth + 1) and refuses it past
// min(passed cap, the run cap). `EnclosingInstanceDepth` is held while
// an instance BODY is resolved (overload.cpp's registry walk), so a
// body that requests itself at `N + 1` without end climbs one level
// per instance and stops LOUDLY at `--max-instantiation-depth`
// ("instantiation depth exceeded") instead of filing every `f<k>` at
// depth 1 forever. `set_instantiation_depth_cap` is set once per run
// from the flag (compiler.cpp run_pipeline).
void set_instantiation_depth_cap(int cap);
int instantiation_depth_cap();
// True once a request raised from an instance BODY (under an
// `EnclosingInstanceDepth`) was refused for depth in this run; the
// resolve fixpoints stop on it (that chain can only re-request the same
// refused instance every pass — compiler.cpp run_pipeline).
bool instantiation_depth_exceeded();
// #2845 — the depth of the instance whose BODY is being resolved now (0 at
// namespace scope): a deferred request filed later keeps it (+1).
int enclosing_instance_depth();
class EnclosingInstanceDepth {
public:
    explicit EnclosingInstanceDepth(int depth);
    ~EnclosingInstanceDepth();
    EnclosingInstanceDepth(const EnclosingInstanceDepth&) = delete;
    EnclosingInstanceDepth& operator=(const EnclosingInstanceDepth&) = delete;
private:
    int prev_;
};

Declaration* instantiate_on_demand(
    const Node& template_decl,
    const SubstitutionMap& mapping,
    SymbolTable& st,
    InstanceRegistry& registry,
    Diagnostics& diagnostics,
    int depth = 1,
    int max_depth = 1024);

// Pack-aware overload: caller passes a `SubstitutionPackMap` for any
// parameter packs bound by deduction (or by an explicit TemplateId
// shape that included `pack...`). Single-value mapping continues to
// flow through `mapping`.
Declaration* instantiate_on_demand(
    const Node& template_decl,
    const SubstitutionMap& mapping,
    const SubstitutionPackMap& pack_mapping,
    SymbolTable& st,
    InstanceRegistry& registry,
    Diagnostics& diagnostics,
    int depth = 1,
    int max_depth = 1024);

// Member-template-of-class-template overload: when the picked
// template is a member function template of a class template
// (`template<class... Args> emplace_back(...)` inside
// `template<class T, class A> vector`), the caller may pass the
// substituted outer class instance (`outer_class_inst =
// vector<P, allocator<P>>::decl`) to:
//   * augment `mapping` with the outer template's params bound to
//     `outer_class_inst->specialization_args`,
//   * use the outer instance's name + scope for the new method
//     instance's canonical naming + registration, so the
//     materialised method is owned by the substituted class
//     instance (not by the primary template), and
//   * downstream `collect_functions` can find the right IR class
//     via `inst->decl->owning_scope`.
//
// `outer_class_inst` must be a class-template specialisation
// Declaration (its `specialization_args` carries the outer args
// to bind into the augmented mapping). Pass `nullptr` to fall
// back to the primary's class scope (the original behaviour).
// With `asks_for_class` nothing is made, and it is set, when the choice of the specialization has
// asked for a class that is still to be made.
Declaration* instantiate_on_demand(
    const Node& template_decl,
    const SubstitutionMap& mapping,
    const SubstitutionPackMap& pack_mapping,
    const Declaration* outer_class_inst,
    SymbolTable& st,
    InstanceRegistry& registry,
    Diagnostics& diagnostics,
    int depth = 1,
    int max_depth = 1024,
    bool* asks_for_class = nullptr);

// [temp.inst]/2 — `sizeof(Hold<long>)` needs the class complete, so it is
// what instantiates it. The layout (ast_layout.cpp) asks
// `class_instance_for_layout` for a class template-id with no instance yet;
// it makes one only while a pass that can add to the registry holds this
// guard, and answers null otherwise (a key or a lookup never files one).
class ClassInstancesForLayout {
public:
    ClassInstancesForLayout(InstanceRegistry& registry, Diagnostics& diagnostics);
    ~ClassInstancesForLayout();
    ClassInstancesForLayout(const ClassInstancesForLayout&) = delete;
    ClassInstancesForLayout& operator=(const ClassInstancesForLayout&) = delete;
private:
    InstanceRegistry* prev_registry_;
    Diagnostics* prev_diagnostics_;
};
const Declaration* class_instance_for_layout(const Node& template_id, SymbolTable& st);

// The instance, where there is one, of a class template-id that leaves an argument to a default which is
// read from another template: `Sub<int*>` with `template <class I, bool K = Tr<I>::value> struct Sub`.
const Declaration* class_instance_with_default_values(const Node& template_id, SymbolTable& st,
                                                      const InstanceRegistry& registry);

// c6f4b — the instance `instantiate_on_demand(template_decl, mapping,
// pack_mapping, outer_class_inst, …)` WOULD return, if it is already in
// the registry; null otherwise (and for a still-dependent mapping).
// Never files anything: the key is computed by the same code that
// files it, and the lookup stops before the cache-miss path. For
// callers that only INFER (`infer_type`), where materialising would
// break the #854 rule.
const Declaration* find_existing_instance(
    const Node& template_decl,
    const SubstitutionMap& mapping,
    const SubstitutionPackMap& pack_mapping,
    const Declaration* outer_class_inst,
    SymbolTable& st,
    const InstanceRegistry& registry);

// CB-183.c — Walk the registry for instances whose substituted bodies
// reference further class / function templates that the batch
// `instantiate_all` pass missed (because the missing references
// only crystallised after a later on-demand instantiation —
// `function(F) : p_(new __fn_holder<R, F, Args...>(f))` is the
// motivating shape). Each newly-discovered TemplateId triggers a
// fresh `materialize_one` whose body is itself scanned, so nested
// chains drain transitively.
//
// `instantiate_all` populates the root-AST cache on `registry`;
// callers MUST have run `instantiate_all` at least once before
// invoking this — otherwise the function is a no-op.
//
// Opt-in: callers from the IR layer drive this after their own
// on-demand call so the freshly-substituted ctor body's nested
// TemplateIds (e.g. `__fn_holder<int, F, int>`) get their
// matching class instances built before lowering walks the body.
void drain_pending_instances(SymbolTable& st,
                              InstanceRegistry& registry,
                              Diagnostics& diagnostics,
                              int depth = 1,
                              int max_depth = 1024);

// Shared explicit(condition) evaluation for viability and materialization. `waiting`: the condition, with the arguments,
// where it is undecided.
bool template_specialization_is_explicit(const Node& td, bool written_explicit,
    const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
    SymbolTable& st, const Scope* scope, bool* undecided = nullptr, NodePtr* waiting = nullptr);

// The argument list of a class-template instance (its explicit
// specialisation's, or the list it was materialised for); null when the
// registry does not know it.
const Node* instance_argument_list(const Declaration& inst,
                                   const InstanceRegistry* registry);

// Add the enclosing specialization's type/value packs before evaluating a
// member template's constraints or explicit condition. Inner bindings win.
void augment_class_template_bindings(const Declaration* outer_class_inst,
    SubstitutionMap& mapping, SubstitutionPackMap& packs,
    std::vector<NodePtr>& storage, SymbolTable& st, const InstanceRegistry* registry);
