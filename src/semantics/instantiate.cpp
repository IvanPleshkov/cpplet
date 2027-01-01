// Instances of templates: the passes that make the instances of a program (`instantiate_all`,
// `drain_pending_instances`), an instance on demand, and the registry.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"
#include "semantics/constraint_values.h"
#include "semantics/overload_internal.h"

bool asks_a_requirement(const Node& n);

// Puts the types in for the local aliases that a `decltype` computes, `__is_same(int, int)` for `__is_same(B, int)`.
void name_types_of_local_aliases(NodePtr& slot, SymbolTable& st) {
    if (slot->kind == NodeKind::DecltypeExpr) {
        if (NodePtr type = reduce_decltype_template_arg(*slot, st)) slot = std::move(type);
    } else if (const Node* const target = block_alias_target(*slot)) {
        if (local_decltype_alias_state(*slot, st) != LocalAliasState::Deferred) return;
        slot = deep_copy(*target);
        name_types_of_local_aliases(slot, st);
    } else {
        for (auto& c : slot->children)
            if (c) name_types_of_local_aliases(c, st);
    }
}

// `D<cv<rr<I>>>` with `using I = decltype(v.begin());`, whose arguments could not be read
// when they were substituted: the body takes the types they stand for. And the value of
// `cond<is_same<B, int>::value, X, Y>` with such a `B`, which had none when the constants were folded. False where it
// has none yet: the names in the body of an instance are bound in the next round.
bool reduce_answered_arguments(const Node& template_decl, SubstitutionMap& mapping, SymbolTable& st, InstanceRegistry& registry,
                               std::vector<NodePtr>& storage) {
    const Node* const tu_root = registry.root_ast();
    const Node& params = *template_decl.children[0];
    for (std::size_t i = 0; i < params.children.size() && tu_root; ++i) {
        const Node& param = *params.children[i];
        if (param.kind != NodeKind::TemplateNonTypeParam || param.is_pack || param.children.size() < 2 || !param.children[1]) continue;
        const auto bound = mapping.find(param.children[1]->text);
        if (bound == mapping.end() || !bound->second || !nttp_arg_wants_evaluation(*bound->second, params, i, st.target_info())
            || local_decltype_alias_state(*bound->second, st) != LocalAliasState::Deferred) continue;
        const long guesses = undecided_alias_pick_count();
        NodePtr value = deep_copy(*bound->second);
        name_types_of_local_aliases(value, st);
        if (!fold_nttp_slot_to_value(value, st, tu_root) || undecided_alias_pick_count() != guesses) {
            if (registry.arguments_are_final()) continue;
            registry.note_argument_without_verdict();
            return false;
        }
        bound->second = value.get();
        storage.push_back(std::move(value));
    }
    // `same<A, A>` matches `same<B, int*>` with a local `using B = decltype(h.v)*;` by the type of `B`.
    for (auto& [name, bound] : mapping) {
        if (!bound || local_decltype_alias_state(*bound, st) != LocalAliasState::Deferred) continue;
        NodePtr type = deep_copy(*bound);
        name_types_of_local_aliases(type, st);
        bound = type.get();
        storage.push_back(std::move(type));
    }
    for (auto& [name, bound] : mapping) {
        if (!bound || (bound->kind != NodeKind::TemplateId && bound->kind != NodeKind::QualifiedName)
            || !args_are_concrete(*bound)) continue;
        const long guesses = undecided_alias_pick_count();
        NodePtr type = deep_copy(*bound);
        reduce_inferred_alias_ids(type, st);
        if (!type || undecided_alias_pick_count() != guesses || tree_has_dependent_name_ref(*type)
            || types_equal(*type, *bound)) continue;
        type->start_loc = bound->start_loc;
        type->end_loc = bound->end_loc;
        bound = type.get();
        storage.push_back(std::move(type));
    }
    return true;
}

void defer_alias_request(InstanceRegistry& registry, Request& req, const char* why) {
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr,
            "[DBG-CHAIN] materialize_one defer %s %s\n", why,
            std::string(template_name_of(*req.template_id)).c_str());
    }
    InstanceRegistry::DeferredRequest d;
    d.template_decl = req.template_decl;
    d.template_id = req.owned_template_id
                        ? std::move(req.owned_template_id)
                        : deep_copy(*req.template_id);
    d.depth = req.depth;
    registry.deferred_requests().push_back(std::move(d));
}

// Does the value `n` ask a concept or a requires-expression?
bool asks_a_requirement(const Node& n) {
    if (n.kind == NodeKind::RequiresExpr) return true;
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
        if (d && d->kind == DeclKind::Concept) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && asks_a_requirement(*c); });
}

// Is `s` in the body of a lambda with an `auto` parameter, or in the closure class of one?
bool in_generic_lambda(const Scope* s) {
    for (; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr && semantics::is_generic_lambda(*s->ast_node)) return true;
        const bool closure = s->kind == ScopeKind::Class && (s->lambda_enclosing || s->lambda_site);
        const auto* const calls = closure ? s->find_direct(std::string_view("operator()")) : nullptr;
        if (calls && std::any_of(calls->begin(), calls->end(), [](const Declaration* d) { return d && d->is_template; })) return true;
    }
    return false;
}

// Does `n` name a local alias, `using B = decltype(h.v);`, whose type is computed when the class of `h` is made?
bool names_type_known_later(const Node& n, SymbolTable& st) {
    return (block_alias_target(n) && local_decltype_alias_state(n, st) == LocalAliasState::Deferred)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_type_known_later(*c, st); });
}

// Has such an alias in `n` no type yet? In the template `decltype(r.get())` has none where the class of `r` is deduced.
bool names_type_without_answer(const Node& n, SymbolTable& st) {
    if (block_alias_target(n) && local_decltype_alias_state(n, st) == LocalAliasState::Deferred) {
        NodePtr type = deep_copy(n);
        name_types_of_local_aliases(type, st);
        return subtree_has_decltype(*type);
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_type_without_answer(*c, st); });
}

// The initializer of the local constant that `a` names (`constexpr bool u = C<T>; S<u> s;`) if it
// asks a requirement or a type that is known later, else null. The folds of constants do not read a concept there.
const Node* late_value_of_local_constant(const Node& a, SymbolTable& st) {
    const Declaration* const d = a.kind == NodeKind::NameRef ? a.resolved_decl : nullptr;
    const Scope* const in = d && d->kind == DeclKind::Variable ? d->owning_scope : nullptr;
    if (!in || (in->kind != ScopeKind::Block && in->kind != ScopeKind::Function)) return nullptr;
    const Node* const var = d->ast_node;
    if (!var || !d->is_constexpr || var->kind != NodeKind::VarDecl || var->children.size() < 3 || !var->children[2]) return nullptr;
    // (Elsewhere the folds of the instance know the type.)
    return asks_a_requirement(*var->children[2]) || (in_generic_lambda(in) && names_type_known_later(*var->children[2], st))
        ? var->children[2].get() : nullptr;
}

// Does the parameter take a value? A reference or a pointer names an object.
bool takes_a_value(const Node& param) {
    const Node* const type = param.children.empty() ? nullptr : ast_helpers::peel_cv(param.children[0].get());
    return type && type->kind != NodeKind::ReferenceType && type->kind != NodeKind::PointerType;
}

// The value arguments of `tid` with their parameters.
template<class F> void for_each_value_argument(const Node& template_decl, const Node& tid, F&& visit) {
    if (template_decl.children.empty() || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList
        || tid.children.size() < 2 || !tid.children[1]) return;
    const auto& params = template_decl.children[0]->children;
    auto& args = const_cast<Node&>(*tid.children[1]).children;
    for (std::size_t i = 0; i < args.size() && i < params.size(); ++i)
        if (args[i] && params[i] && !params[i]->is_pack && params[i]->kind == NodeKind::TemplateNonTypeParam)
            visit(args[i], *params[i]);
}

// `S<u>` over such a constant, and `S<C<T> ? 1 : 2>`, become `S<true>` and `S<1>` when the requirement
// has a value; what the values replace goes to `replaced`.
bool fold_args_asking_requirements(const Node& template_decl, const Node& tid, SymbolTable& st,
                                   const Node* tu_root, std::vector<NodePtr>& replaced) {
    bool changed = false;
    for_each_value_argument(template_decl, tid, [&](NodePtr& a, const Node& param) {
        if (!tu_root || template_arg_is_default_filled(*a)) return;
        const Node* const init = late_value_of_local_constant(*a, st);
        const bool of_instance = takes_a_value(param) && names_constant_of_an_instance(*a);
        NodePtr value = init ? deep_copy(*init) : of_instance || asks_a_requirement(*a) ? deep_copy(*a) : nullptr;
        if (!value) return;
        if (init && names_type_without_answer(*init, st)) return;
        if (init) name_types_of_local_aliases(value, st);
        if (!fold_nttp_slot_to_value(value, st, tu_root)) return;
        a->live_ticket_.edited();
        std::swap(a, value);
        replaced.push_back(std::move(value));
        changed = true;
    });
    return changed;
}

// Is an argument of `tid` a requirement that has no value yet, or such a constant
// (`InstanceRegistry::note_argument_without_verdict`)?
bool argument_has_no_verdict(const Node& template_decl, const Node& tid, SymbolTable& st, InstanceRegistry& registry) {
    if (registry.arguments_are_final()) return false;
    bool waits = false;
    for_each_value_argument(template_decl, tid, [&](NodePtr& a, const Node& param) {
        waits = waits || asks_a_requirement(*a) || late_value_of_local_constant(*a, st)
            || (takes_a_value(param) && names_constant_of_an_instance(*a));
    });
    if (waits) registry.note_argument_without_verdict();
    return waits;
}

// Scans the body of `inst`; each request knows where it was found.
void scan_body_for_requests(Instance& inst, const std::unordered_map<std::string_view, const Node*>& templates,
                            int depth, std::deque<Request>& queue, SymbolTable& st,
                            const std::unordered_map<std::string_view, const Node*>* alias_templates,
                            std::vector<NodePtr>* alias_expanded_storage,
                            const std::unordered_map<std::string_view, const Node*>* local_templates = nullptr) {
    g_scan_waits_for_locals = false;
    const std::size_t queued = queue.size();
    scan_for_requests(*inst.tree, templates, depth, queue, st, alias_templates, alias_expanded_storage,
                      /*alias_depth=*/0, local_templates);
    for (std::size_t i = queued; i < queue.size(); ++i) queue[i].found_in = &inst;
    inst.scan_waits_for_locals = g_scan_waits_for_locals;
}

// The request is found again in the body, whose arguments the next pass reads.
void wait_for_verdict(InstanceRegistry& registry, Request& req) {
    if (req.owned_template_id) defer_alias_request(registry, req, "argument-without-verdict");
    else if (req.found_in) req.found_in->scan_waits_for_locals = true;
}

InstanceRegistry::~InstanceRegistry() {
    if (!keydbg::enabled()) return;
    std::fprintf(stderr, "[key-stat] %zu instances, %zu distinct keys\n",
                 entries_.size(), keys_.size());
}

const Instance* InstanceRegistry::find(std::string_view canonical_name) const {
    // #1049 A7 — the CPPLET_DBG_KEYS miss explainer. Only the by-NAME
    // view is hooked: a `find_for_template` bucket miss is the ordinary
    // "this overload has not been materialised yet" answer that
    // `materialize_one` asks on every instantiation, so reporting it
    // would bury the real drifts. Both arms are one branch on a cached
    // static bool when the env var is unset.
    auto it = by_name_.find(canonical_name);
    if (it != by_name_.end()) {
        if (keydbg::enabled()) keydbg::note_hit();
        return it->second;
    }
    if (keydbg::enabled()) keydbg::report_miss(*this, canonical_name);
    return nullptr;
}

void InstanceRegistry::note_made_on_trust(const Declaration* made, std::size_t before) {
    for (std::size_t i = before; made && i < entries_.size(); ++i)
        if (entries_[i]->decl == made || entries_[i]->bare_name_alias == made) entries_[i]->made_on_trust = true;
}

void prune_refused_instances(const InstanceRegistry& registry, SymbolTable& st) {
    for (const auto& i : registry.entries()) {
        const Declaration* const of = i && i->made_on_trust && !i->pruned && i->decl ? i->decl->specialization_of : nullptr;
        const Node* const args = of ? i->synth_args_tree.get() : nullptr;
        if (args && template_constraints_fail(*of, *args, st, of->owning_scope)) i->pruned = true;
    }
}

const Instance* InstanceRegistry::find_for_template(
    const Node* template_decl,
    std::string_view canonical_name) const {
    if (!template_decl) return find(canonical_name);
    // Lookup ONLY in this template_decl's bucket. Returning a
    // by-name hit from a different template_decl's bucket would
    // alias overloaded function-template instances together
    // (`mismatch<int*, int*>` from 3-arg vs 4-arg overloads).
    // A cache miss here forces a fresh instantiation, which
    // populates this template_decl's bucket and gives the second
    // overload its own Instance.
    auto it_td = by_template_decl_.find(template_decl);
    if (it_td == by_template_decl_.end()) return nullptr;
    auto it = it_td->second.find(canonical_name);
    if (it == it_td->second.end()) return nullptr;
    return it->second;
}

Instance* InstanceRegistry::add(std::string name, NodePtr tree, int depth,
                                 const Node* template_decl) {
    auto entry = std::make_unique<Instance>();
    entry->name = std::move(name);
    entry->key = keys_.intern(entry->name);
    entry->tree = std::move(tree);
    entry->depth = depth;
    Instance* raw = entry.get();
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[inst-add] depth=%d key=%s\n", depth, raw->name.c_str());
    }
    // Map key uses the moved-in name's storage — stable for the
    // entry's lifetime.
    std::string_view name_sv(raw->name);
    by_name_[name_sv] = raw;
    if (const std::size_t open = name_sv.find('<'); open != std::string_view::npos)
        by_head_[name_sv.substr(0, open)].push_back(raw);
    if (template_decl) {
        by_template_decl_[template_decl][name_sv] = raw;
    }
    entries_.push_back(std::move(entry));
    return raw;
}

void reset_instantiation_process_state() {
    semantics::reset_evaluate_first_pick_memo();   // #2171
    // #291 — this TU's cross-pass mutable state outlives the Compiler
    // (function-local static / namespace scope / thread_local), so a
    // second compilation in the same process would start from the
    // first one's leftovers. Reset everything here, once per Compiler
    // (run_pipeline head), so N inputs behave exactly like N
    // sequential processes.
    //   * default_filled_tids — NodeKeys into the previous
    //     compilation's freed AST. The serial half of NodeKey (CB-215)
    //     already makes a stale entry unmatchable, so this is a leak
    //     fix, not an output fix.
    //   * g_pack_closure_fresh_id — the `__lambda_X_<seq>` suffix
    //     counter; carrying it over renames run 2's synthesized
    //     closures (observable in --dump-instantiations /
    //     --dump-instance-symbols / --dump-tree-ir).
    //   * g_member_specs — borrowed Node* into the previous root;
    //     cleared at each `instantiate_all` head anyway, but a stale
    //     table must not be readable even before that.
    default_filled_tids().clear();
    g_pack_closure_fresh_id = 0;
    g_synthesized_closure_tags.clear();
    g_member_specs.clear();
    g_member_variable_specs = false;
}

// #1700 — [stmt.if]/2: the classes a discarded `if constexpr` arm of an
// instance names are not instantiated by it. Before the scan for requests,
// where the substituted condition is decided already.
static void drop_discarded_arms(Instance& inst, SymbolTable& st) {
    semantics::evaluate_if_constexpr_of_new_instance(inst, st);
}

namespace instantiate_internal {
namespace {

// The names in the members of `classes` and of those derived from them, and in the lambdas there, bound to a
// declaration around the class that a member of a base hides ([basic.lookup.unqual]): the next marking binds them.
// `in`: the scope of `n`.
void unpin_names_hidden_by_bases(Node& n, const Scope* in, const std::vector<Declaration*>& classes, const SymbolTable& st) {
    if (const Scope* const own = st.scope_for(&n)) in = own;
    if (n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess) {
        if (!n.children.empty() && n.children[0] && !n.is_global_qualified)
            unpin_names_hidden_by_bases(*n.children[0], in, classes, st);
        for (std::size_t i = 1; i < n.children.size(); ++i)
            if (n.children[i] && n.children[i]->kind != NodeKind::NameRef)
                unpin_names_hidden_by_bases(*n.children[i], in, classes, st);
        return;
    }
    if (n.kind == NodeKind::NameRef && n.resolved_decl && !n.is_global_qualified) {
        const Declaration* cls = nullptr;   // the innermost of them around the name
        const Scope* s = in;
        for (; s && s != n.resolved_decl->owning_scope; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
            if (!cls && s->kind == ScopeKind::Class && s->owning_decl && is_or_derives_from(*s->owning_decl, classes))
                cls = s->owning_decl;
        std::vector<Declaration*> members;
        bool ambiguous = false;
        if (s && cls) collect_class_base_members(cls, n.text, members, ambiguous);
        if (!members.empty()) n.resolved_decl = nullptr;
    }
    for (const auto& c : n.children)
        if (c) unpin_names_hidden_by_bases(*c, in, classes, st);
}

// #3048 — `struct A : pick<true>::type {}` for `using type = row<short>`: the
// base is the instance `row<short>`, which no scope walk can name before it exists.
void name_bases_of_instances(SymbolTable& st, const InstanceRegistry& registry, Node& root) {
    auto& waiting = st.classes_with_unnamed_base;
    std::vector<Declaration*> with_new_base;
    const auto named = [&](Declaration* cls) {
        if (cls->template_decl_node || !cls->ast_node || !cls->introduced_scope
            || scope_inside_template(cls->owning_scope)) return true;
        std::vector<const Node*> specs;
        for (const auto& c : cls->ast_node->children) {
            if (!c) continue;
            if (c->kind == NodeKind::BaseSpec) specs.push_back(c.get());
            if (c->kind != NodeKind::BaseSpecList) continue;
            for (const auto& bs : c->children)
                if (bs && bs->kind == NodeKind::BaseSpec) specs.push_back(bs.get());
        }
        if (specs.size() != cls->bases.size()) return true;
        bool all = true, some = false;
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const Declaration* now = cls->bases[i];
            if (now && !(now->ast_node && ast_helpers::alias_target_of(*now->ast_node))) continue;
            const long guesses = g_undecided_alias_picks;
            const Declaration* inst = specs[i]->children.empty() || !specs[i]->children[0]
                ? nullptr : class_instance_for_type(*specs[i]->children[0], st,
                                                    cls->owning_scope, &registry);
            // `If<bool(T::value), A, B>::type` while the base of `T` waits here, too.
            if (g_undecided_alias_picks != guesses) inst = nullptr;
            if (inst && inst != cls && !inst->template_decl_node && inst->introduced_scope) {
                cls->bases[i] = const_cast<Declaration*>(inst);
                some = true;
            } else {
                all = false;
            }
        }
        if (some) with_new_base.push_back(cls);
        return all;
    };
    waiting.erase(std::remove_if(waiting.begin(), waiting.end(), named), waiting.end());
    if (with_new_base.empty()) return;
    unpin_names_hidden_by_bases(root, &st.root(), with_new_base, st);
    for (const auto& inst : registry.entries())   // `template <class T> struct D : Wrap<int>::type {...};`
        if (inst && inst->tree && !inst->pruned)
            unpin_names_hidden_by_bases(*inst->tree, inst->decl ? inst->decl->owning_scope : &st.root(), with_new_base, st);
}

}  // namespace
}  // namespace instantiate_internal

void convert_objects_to_constants(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, Node& root) {
    // For the classes made here alone: a fold before the instantiator tells by the root that it is one.
    const Node* const outside = registry.root_ast();
    registry.set_root_ast(&root);
    g_member_specs.clear();
    semantics::collect_member_specializations(root, g_member_specs);
    const ClassInstancesForLayout classes(registry, diagnostics);
    semantics::convert_objects_to_constants(root, st);
    registry.set_root_ast(outside);
    st.constants_wait_for_classes = false;
}

int instantiate_all(SymbolTable& st,
                    InstanceRegistry& registry,
                    Diagnostics& diagnostics,
                    Node& root,
                    int max_depth) {
    // #3296 — this pass writes into the root only arguments (a filled
    // default, a folded value: `edited` / a destroyed node reports the
    // ones the maps read) and the closure classes of
    // `synthesize_for_lambda` (`bump_named_node_epoch`); instances are
    // filed in the registry, never under the root.
    semantics::FoldMapWindow fold_maps(st, "instantiate_all");
    const semantics::DiscardedStatements discarded(st);   // one for all instances of the round
    // CB-183.c — cache root on the registry so on-demand callers
    // can drain nested TemplateId requests without an explicit
    // root parameter.
    registry.set_root_ast(&root);
    // #556 — refresh the member-specialization table for this round.
    // Shallow (declaration lists only) and re-collected each call: the
    // resolve/instantiate fixpoint keeps rewriting `root`, and the
    // entries are borrowed pointers into it.
    g_member_specs.clear();
    semantics::collect_member_specializations(root, g_member_specs);
    g_member_variable_specs = std::any_of(
        g_member_specs.begin(), g_member_specs.end(),
        [](const semantics::MemberSpecialization& ms) {
            return ms.variable_template;
        });
    // A per-round `reduce_member_alias_args_walk(root, …)` used to run
    // here, so the `Tmpl<Args>::alias` args of USER-written code
    // (`is_same_v<duration<float, milli>::rep, float>`) reduced before
    // the request/spec matching read them (#494).
    // C-5 (instance-aliases.md §4): this pre-reduction was RETIRED on
    // measurement — the A9 recipe, one site at a time, 0 diffs on the
    // 1567-file unit+probe capture and 0 on the 373-file std capture
    // (`CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`), and
    // `[key-stat]` unmoved on the three probes. The ONE surviving
    // caller is the `reduce_member_alias_args` STEP in
    // `Compiler::run_pipeline` (compiler.cpp), which by itself
    // reproduces every capture byte for byte; without it four
    // `static_assert`s of tests/unit/tree_interp/
    // {member_alias_as_template_arg,partial_spec_alias_pack_identity}
    // fail (#494's shape), so the STEP stays.
    std::unordered_map<std::string_view, const Node*> templates;
    g_fn_overloads.clear();  // #742
    collect_templates(root, templates);
    // #357 — the namespace-aware view of the same declarations. Owned
    // here; `g_ns_templates` points at it for the duration of the pass.
    const NsTemplateIndex ns_templates = build_ns_template_index(root);
    NsTemplateScope ns_scope(&ns_templates);
    std::unordered_map<std::string_view, const Node*> alias_templates;
    collect_alias_templates(root, alias_templates);
    // Storage for substituted alias-template bodies — keeps the
    // synthesised nodes alive across the whole instantiate_all
    // walk. Local `NodePtr`s would dangle after each
    // scan_for_requests call returned.
    std::vector<NodePtr> alias_expanded_storage;

    std::deque<Request> queue;
    // Only explicit-TemplateId requests are pre-materialised here.
    // Implicit deduction from `f(args)` calls is handled later by the
    // C3 overload picker through `instantiate_on_demand`, so partial-
    // ordering tie-breaks across overloaded function templates work
    // uniformly (an earlier batch-pass version pre-picked one template
    // by name and hid the rest from the picker).
    if (std::exchange(st.constants_wait_for_classes, false)) {
        const ClassInstancesForLayout classes(registry, diagnostics);
        semantics::fold_template_arg_constants(root, st);
    }
    if (!st.unnamed_aliases) st.unnamed_aliases = aliases_nobody_names(root);
    scan_for_requests(root, templates, /*depth=*/1, queue, st,
                       &alias_templates, &alias_expanded_storage);

    // Pick up instances created previously (e.g. by the C3 picker
    // through `instantiate_on_demand` during a prior
    // `resolve_overloads` cycle) whose substituted bodies haven't yet
    // been scanned for nested explicit TemplateIds. Without this an
    // instance like `wrap<int>` — created on-demand from a call
    // `wrap(1, 2)` — would never trigger materialisation of nested
    // class-template references such as `LessTmpl<int>` in the body,
    // leaving the IR's class lookup unable to resolve the variable's
    // type. Scanning here is idempotent: the `scan_done` flag prevents
    // a second pass on the same instance.
    // By index: a scanned body can ask for the size of a class, and the class
    // is added (`ClassInstancesForLayout`), to be scanned in turn.
    const ClassInstancesForLayout sizes(registry, diagnostics);
    std::size_t scanned_entries = 0;
    const std::size_t entries_before = registry.entries().size();
    const auto scan_new_instances = [&] {
    for (std::size_t& entry = scanned_entries; entry < registry.entries().size(); ++entry) {
        Instance* const inst = registry.entries()[entry].get();
        if (!inst || inst->pruned || !inst->tree
            || (inst->scan_done && !(inst->scan_waits_for_locals && entry < entries_before))) {
            continue;
        }
        inst->scan_done = true;
        drop_discarded_arms(*inst, st);
        // CB-206: collect class-template declarations LOCAL to the
        // instance's substituted body. A nested `template<int N>
        // class Iter { … }` inside `Wrap<int>` carries the outer
        // substitution already (e.g. `Iter`'s body sees `V→int`),
        // so a TemplateId like `Iter<1>` encountered inside the
        // instance must instantiate from THIS local version rather
        // than from the primary (where V is still dependent and the
        // produced inner instance's fields land typed `?`).
        std::unordered_map<std::string_view, const Node*>
            inst_local_templates;
        collect_templates(*inst->tree, inst_local_templates);
        scan_body_for_requests(*inst, templates, inst->depth + 1, queue, st,
                               &alias_templates, &alias_expanded_storage, &inst_local_templates);
    }
    };
    scan_new_instances();

    // #2141 — requests a previous pass could not key yet go first.
    for (auto& d : registry.deferred_requests()) {
        const Node* tid = d.template_id.get();
        queue.push_back(Request{d.template_decl, tid,
                                std::move(d.template_id), d.depth});
    }
    registry.deferred_requests().clear();

    int created = 0;
    bool arguments_are_final = false;   // a request got on without the type of an argument: all do now
    for (;;) {
        if (queue.empty()) scan_new_instances();
        if (queue.empty()) break;
        Request req = std::move(queue.front());
        queue.pop_front();

        // `typename Mk<1>::type::template push<1>` waits for `Mk<1>` and what its `type` names.
        if (req.owner_path) {
            if (name_the_owner(*req.owner_path, st)) {
                req.outer_use_site = req.owner_path->children[0].get();
                req.owner_path = nullptr;
            } else {
                if (req.outer_waited_at != created && !queue.empty()) {
                    req.outer_waited_at = created;
                    queue.push_back(std::move(req));
                } else if (req.found_in) {
                    req.found_in->scan_waits_for_locals = true;   // found again in the next pass
                }
                continue;
            }
        }
        // #1175 — ORDER. `scan_for_requests` pushes a TemplateId's own
        // request BEFORE it recurses into the head, so the inner
        // request of `Outer<int>::Box<int*>` is dequeued while
        // `Outer<int>` is still further down the queue. The CB-214
        // block below then looked the outer up, missed, and left
        // `outer_class_inst` null — so the key lost the outer
        // INSTANCE's identity and both `Outer<int>::Box<int*>` and
        // `Outer<char>::Box<int*>` were filed under the one key
        // `Outer::Box<int*, eq<void>>` (the else-branch owner walk
        // spells the primary's NAME), the second silently reusing the
        // first's body. Let the outer go first: push this request to
        // the back ONCE. It is a wait, not a dependency — an outer
        // that never materialises just runs this request unchanged on
        // the second visit.
        if (req.outer_waited_at != created && req.outer_use_site
            && req.outer_use_site->kind == NodeKind::TemplateId
            && !queue.empty()) {
            std::string wait_canon;
            spell_with_st(*req.outer_use_site, wait_canon, st);
            if (!wait_canon.empty() && !registry.find(wait_canon)) {
                req.outer_waited_at = created;
                queue.push_back(std::move(req));
                continue;
            }
        }
        // `D<int>::in<char>` with the `in` of a base of `D<int>` is a request for `B::in<char>`.
        if (const Node* const cls = template_wrapped_decl(*req.template_decl); cls && cls->kind == NodeKind::ClassDecl) {
            const auto inherited = overload_internal::name_inherited_member_template(
                const_cast<Node&>(*req.template_id), st, registry);
            if (inherited == overload_internal::InheritedTemplate::Named) {
                const std::size_t queued = queue.size();
                scan_for_requests(*req.template_id, templates, req.depth, queue, st, &alias_templates, &alias_expanded_storage);
                for (std::size_t i = queued; i < queue.size(); ++i) queue[i].found_in = req.found_in;
                continue;
            }
            if (inherited == overload_internal::InheritedTemplate::Waits && req.outer_waited_at != created && !queue.empty()) {
                req.outer_waited_at = created;
                queue.push_back(std::move(req));
                continue;
            }
        }
        // #845 — nested arg TIDs get their defaults BEFORE the outer's
        // key is first spelled (see prefill_nested_arg_defaults).
        if (req.template_id && req.template_id->children.size() >= 2
            && req.template_id->children[1]) {
            for (const auto& arg : req.template_id->children[1]->children) {
                if (arg) prefill_nested_arg_defaults(*arg, templates, st);
            }
        }

        // Default arguments of one function overload are never written
        // back as explicit arguments of the source call (#2267).
        NodePtr function_id;
        const Node* request_id = req.template_id;
        const Node* wrapped = template_wrapped_decl(*req.template_decl);
        if (wrapped && (wrapped->kind == NodeKind::FuncDef
                        || wrapped->kind == NodeKind::FuncDecl)) {
            function_id = deep_copy(*request_id);
            request_id = function_id.get();
        }
        DefaultFillScratch scratch{function_id.get()};
        // [temp.inst]/2 — the classes whose size a non-type argument reads
        // are instantiated here, and the argument is its value.
        fold_nttp_args_reading_sizes(*req.template_decl, *request_id, st, registry.root_ast(),
                                     alias_expanded_storage);
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        if (!build_mapping(*req.template_decl, *request_id,
                            mapping, pack_mapping, st)) {
            // Malformed request — count mismatch, etc. Silent skip.
            continue;
        }
        // G1 — a non-type default just appended is a VALUE in the key.
        if (fold_default_filled_nttp_args(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)
            | fold_args_asking_requirements(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)) {
            mapping.clear();
            pack_mapping.clear();
            if (!build_mapping(*req.template_decl, *request_id,
                                mapping, pack_mapping, st)) {
                continue;
            }
        }
        if (argument_has_no_verdict(*req.template_decl, *request_id, st, registry)) {
            wait_for_verdict(registry, req);
            continue;
        }

        // CB-214 step 3: resolve `outer_use_site` to a registered
        // outer class instance so `materialize_one` can thread
        // the outer template's args (V, F) into the inner
        // instance's substitution. Spell the outer use site as
        // a canonical name and look it up in the registry; if
        // the outer instance is materialised, prefer ITS LOCAL
        // copy of the inner template (whose body already has
        // V, F substituted from the outer materialisation) over
        // the global primary. Without the local-template swap,
        // the inner template's typedefs that reference the
        // outer's injected class name (`using Parent =
        // conditional_t<Const, const Outer, Outer>`) stay
        // pinned at the unsubstituted primary's `Outer` and
        // lower as `(Reference ?)`.
        const Declaration* outer_class_inst = nullptr;
        const Node* effective_template_decl = req.template_decl;
        if (req.outer_use_site
            && req.outer_use_site->kind == NodeKind::TemplateId) {
            std::string outer_canon;
            // #359: the registry is keyed through the alias-reduce
            // hook (both `spell_canonical` and the slow path above);
            // spelling the outer use site hookless here makes this
            // lookup miss whenever the use site carries an alias-TID
            // arg the key spelling reduced (e.g. an appended
            // `= Id<T>` default) — silently skipping the CB-214
            // local-template swap.
            spell_with_st(*req.outer_use_site, outer_canon, st);
            keydbg::Context kctx(req.outer_use_site, &st,
                                 "engine spell_with_st (CB-214 outer use site)");
            if (!outer_canon.empty()) {
                if (const Instance* o = registry.find(outer_canon)) {
                    if (o->decl && o->decl->is_specialization) {
                        outer_class_inst = o->decl;
                    }
                    // Local-template swap: find the inner template
                    // matching `nm` inside `o->tree`'s class body
                    // and use its TemplateDecl instead of the
                    // global primary's.
                    if (o->tree) {
                        const std::string_view nm =
                            template_name_of(*req.template_id);
                        std::unordered_map<std::string_view, const Node*>
                            local_templates;
                        collect_templates(*o->tree, local_templates);
                        auto it = local_templates.find(nm);
                        if (it != local_templates.end()) {
                            effective_template_decl = it->second;
                        }
                    }
                }
            }
        }
        SubstitutionMap effective_mapping_seed;
        SubstitutionPackMap effective_pack_seed;
        if (effective_template_decl != req.template_decl) {
            // Rebuild mapping against the local template (its
            // params are the inner's only, V/F come via the
            // outer-augment branch in materialize_one).
            if (!build_mapping(*effective_template_decl,
                                *request_id,
                                effective_mapping_seed,
                                effective_pack_seed, st)) {
                effective_template_decl = req.template_decl;
                effective_mapping_seed = std::move(mapping);
                effective_pack_seed = std::move(pack_mapping);
            }
        } else {
            effective_mapping_seed = std::move(mapping);
            effective_pack_seed = std::move(pack_mapping);
        }
        // F5 / C-4 rule (a) — a member template of a CLASS TEMPLATE
        // whose request carries no outer instance would be filed
        // OWNERLESS: `Outer::Box<int*>` beside the correct
        // `Outer<int>::Box<int*>` (run/local/1175rv/p6-neverouter,
        // where the head is written inside another primary — `Holder<
        // U>`'s `typename Outer<U>::template Box<int*> b;` — so the
        // outer TID's own argument is still `U` and CB-214's registry
        // probe above has nothing to find). The ownerless twin then
        // WINS the receiver lookup over the correctly owned one and
        // runs a body whose `id<O>::v()` never resolved. There is no
        // instance identity to file: the request is dependent on an
        // outer template nobody has instantiated yet.
        if (!outer_class_inst
            && request_needs_outer_instance(*effective_template_decl, st)) {
            // Review note N2 asked for this refusal to be as LOUD as
            // rule (b)'s. MEASURED AND REVERTED: a `diagnostics.error`
            // here costs 58 unit tests, because a member template of a
            // class template legitimately reaches this loop with no
            // outer use site all over ordinary std code (`vector<T>`'s
            // member templates, every `program/` and `multi_input/`
            // case). The discriminator the note wants — "this refusal
            // actually cost the use site its type" — is not knowable
            // here; it needs the Placeholder-at-the-request-site
            // mechanism (an IR-side signal, like rule (b)'s consumers
            // get), not a Diagnostics error from the instantiator. The
            // trace line stays. (`using OI = Outer<int>; OI::Box<char>`
            // names its outer instance: `path_behind_alias`.)
            if (std::getenv("CPPLET_DBG_CHAIN")) {
                std::fprintf(stderr,
                    "[DBG-CHAIN] materialize_one reject ownerless-key %s\n",
                    std::string(template_name_of(*req.template_id)).c_str());
            }
            continue;
        }
        // #1201 — a request root. The scan queues a TemplateId whose
        // own arguments looked concrete at the WRITTEN site; the
        // mapping `build_mapping` derives from it can still bind an
        // unbound parameter (a defaulted argument spelled in the
        // primary's own parameters, a pack element). Ask before asking.
        if (request_key_is_dependent(effective_mapping_seed,
                                     effective_pack_seed)) {
            continue;
        }
        std::vector<NodePtr> answered_arguments;
        // #2141 — see `local_decltype_alias_state`.
        if (const LocalAliasState las = mapping_local_decltype_alias_state(
                effective_mapping_seed, effective_pack_seed, st);
            las != LocalAliasState::None) {
            if (las == LocalAliasState::Dependent) {
                if (std::getenv("CPPLET_DBG_CHAIN")) {
                    std::fprintf(stderr,
                        "[DBG-CHAIN] materialize_one reject"
                        " dependent-local-alias %s\n",
                        std::string(template_name_of(*req.template_id))
                            .c_str());
                }
                continue;
            }
            if (req.alias_waited_at != created && !queue.empty()) {
                req.alias_waited_at = created;
                queue.push_back(std::move(req));
                continue;
            }
            // The queue is quiet and the operand still has no answer
            // (an overloaded call no resolve round has pinned yet):
            // keep the request for the next pass, never the decoy.
            if (!local_decltype_alias_answerable(effective_mapping_seed,
                                                 effective_pack_seed, st)) {
                defer_alias_request(registry, req);
                continue;
            }
            if (!reduce_answered_arguments(*effective_template_decl, effective_mapping_seed, st, registry, answered_arguments)) {
                defer_alias_request(registry, req);
                continue;
            }
        }
        bool spec_pick_waits = false;   // #3002 — see g_spec_pick_wait_out
        bool spec_pick_asks = false;
        ArgumentWait argument;
        // First the requests that wait for something else: one of them can be the class it waits for.
        const bool argument_turn = req.argument_waited_at != created && !queue.empty();
        if (req.spec_waited_at != created && !queue.empty()) {
            g_spec_pick_wait_out = &spec_pick_waits;
        } else {
            g_spec_pick_asks_out = &spec_pick_asks;
            g_spec_pick_pass_follows = created > 0;
            // Without a new instance or a class asked for, this can be the last round.
            argument.may_wait = !arguments_are_final && (argument_turn || has_object_call_requests(st)
                                                         || registry.entries().size() > entries_before);
            g_argument_wait = &argument;
        }
        Instance* inst = materialize_one(*effective_template_decl,
                                          effective_mapping_seed,
                                          effective_pack_seed, st,
                                          registry, diagnostics,
                                          req.depth, max_depth,
                                          outer_class_inst);
        g_spec_pick_wait_out = g_spec_pick_asks_out = nullptr;
        g_argument_wait = nullptr;
        if (argument.not_known && argument.may_wait) {
            if (argument_turn) {
                req.argument_waited_at = created;
                queue.push_back(std::move(req));
            } else {
                defer_alias_request(registry, req, "argument-without-type");
            }
            continue;
        }
        arguments_are_final = arguments_are_final || argument.not_known;
        if (spec_pick_waits) {
            req.spec_waited_at = created;
            queue.push_back(std::move(req));
            continue;
        }
        if (spec_pick_asks) {
            defer_alias_request(registry, req, "unanswered-constraint");
            continue;
        }
        if (!inst) continue;
        ++created;
        if (inst->pruned) continue;
        if (req.template_id && !req.owned_template_id)
            remember_class_of_template_id(*req.template_id, st.primary_for_template_decl(req.template_decl), inst->decl);

        // Rescan the substituted subtree for nested explicit TemplateIds.
        // Implicit-deduction calls inside the body are handled by the
        // C3 picker when resolve_overloads walks this instance.
        //
        // Guard against re-scanning a cached instance: when an instance's
        // body still contains a TemplateId that canonicalises to the
        // same instance (e.g. `pair<T1,T2>` has a member-template ctor
        // mentioning `pair<U1,U2>` where U1/U2 aren't seen as dependent),
        // every cache hit would otherwise re-queue the same children and
        // grow the worklist by a constant forever.
        // #3158 — an instance whose scan deferred a member pointee is
        // scanned again, in full, when it is requested from shallower
        // than `kPointeeDeferDepth` (a type named directly restarts
        // the chain there).
        if (inst->scan_done && req.depth >= inst->scan_again_below) {
            continue;
        }
        inst->scan_done = true;
        drop_discarded_arms(*inst, st);
        // CB-206 — same local-template override as the seed
        // instance-scan loop above. Nested class templates in the
        // substituted body carry the outer mapping already; a
        // TemplateId reference inside the body should instantiate
        // from THIS local version rather than from the global
        // primary.
        std::unordered_map<std::string_view, const Node*>
            inst_local_templates;
        collect_templates(*inst->tree, inst_local_templates);
        // #3158 — a deep chain of self-specialisations named only
        // through a member pointer stops here (see above).
        std::unordered_set<const Node*> deferred_pointees;
        if ((req.depth >= kMemberFunctionDeferDepth || inst->scan_again_below) && req.template_id
            && req.template_id->kind == NodeKind::TemplateId
            && req.template_id->children.size() >= 2
            && template_has_no_specialization(st,
                                              effective_template_decl)) {
            // A constraint of the class can end the chain through its member functions too.
            const Declaration* const primary = st.primary_for_template_decl(effective_template_decl);
            const bool may_end = req.depth < kPointeeDeferDepth && primary && primary->associated_constraints();
            collect_deferred_pointee_ids(*inst->tree,
                                         template_name_of(*req.template_id),
                                         req.template_id->children[1].get(),
                                         may_end ? 0 : req.depth, st.target_info(), deferred_pointees);
        }
        if (req.depth >= kPointeeDeferDepth && req.template_id && req.template_id->kind == NodeKind::TemplateId
            && req.template_id->children.size() >= 2 && inst->tree->kind == NodeKind::ClassDecl)
            collect_deferred_alias_ids(*inst->tree, template_name_of(*req.template_id), req.template_id->children[1].get(), st,
                                       deferred_pointees);
        inst->scan_again_below = deferred_pointees.empty() ? 0
            : req.depth >= kPointeeDeferDepth ? kPointeeDeferDepth : kMemberFunctionDeferDepth;
        const std::unordered_set<const Node*>* saved_deferred =
            g_deferred_pointee_ids;
        if (!deferred_pointees.empty())
            g_deferred_pointee_ids = &deferred_pointees;
        scan_body_for_requests(*inst, templates, req.depth + 1, queue, st,
                               &alias_templates, &alias_expanded_storage, &inst_local_templates);
        g_deferred_pointee_ids = saved_deferred;
    }

    name_bases_of_instances(st, registry, root);
    return created;
}

void drain_pending_instances(SymbolTable& st,
                              InstanceRegistry& registry,
                              Diagnostics& diagnostics,
                              int depth,
                              int max_depth) {
    const Node* root_ast = registry.root_ast();
    if (!root_ast) return;
    const semantics::DiscardedStatements discarded(st);
    // time3 — the root's index is built ONCE per `instantiate_all` (whose
    // `set_root_ast` drops it) and reused by every later drain; the
    // lowerer drains after each late member-template / ctor-template
    // instantiation, and rebuilding walked the whole root each time
    // (9.8 % of src/compiler.cpp's compile). What the index reads cannot
    // change between drains: instances are filed in the registry, never
    // under the root, and their own inner templates are indexed per
    // instance tree. The shape check is the backstop — a pass that DID
    // add or remove a namespace-scope declaration rebuilds the index,
    // `g_fn_overloads`' root arms with it (the walk fills both; with the
    // root unchanged since `instantiate_all` refilled them it adds none).
    std::size_t decls = 0, template_decls = 0;
    root_template_shape(*root_ast, decls, template_decls);
    InstanceRegistry::RootTemplateIndex& cache = registry.root_templates();
    if (cache.root != root_ast || cache.decls != decls
        || cache.template_decls != template_decls) {
        cache.root = root_ast;
        cache.decls = decls;
        cache.template_decls = template_decls;
        cache.templates.clear();
        collect_templates(*root_ast, cache.templates);
    }
    const std::unordered_map<std::string_view, const Node*>& templates =
        cache.templates;
    // An alias-template id in a late instance's body requests what its
    // alias denotes, as in `instantiate_all` — a constructor template
    // instantiated while lowering a conversion (`p = v` through
    // `variant(T&&)`) is drained only here, and its block-scope
    // `using J = alt_t<T, Ts...>;` named an instance nothing requested.
    // The index is empty: a head in an instance body is pinned to its
    // alias template (#1496), which is all the expansion needs, and the
    // root's index is not rebuilt per drain (see the cache above). The
    // expansions live as long as the queue that points into them.
    const std::unordered_map<std::string_view, const Node*> no_alias_index;
    std::vector<NodePtr> alias_expanded_storage;
    std::deque<Request> queue;
    // Seed: every registered instance whose body still has
    // unscanned nested TemplateIds. Restricted to fn-shape trees
    // (FuncDef/CtorDef/DtorDef variants) so cached class bodies
    // that downstream passes haven't normalised aren't re-walked
    // (`std::queue<int>` default-container shorthand regressed
    // when class trees went through this).
    for (const auto& entry : registry.entries()) {
        if (!entry || entry->pruned || !entry->tree
            || (entry->scan_done && !entry->scan_waits_for_locals)) {
            continue;
        }
        const NodeKind k = entry->tree->kind;
        const bool is_fn_shape =
            k == NodeKind::FuncDef
            || k == NodeKind::FuncDecl
            || k == NodeKind::CtorDef
            || k == NodeKind::CtorDecl
            || k == NodeKind::DtorDef
            || k == NodeKind::DtorDecl;
        if (!is_fn_shape) continue;
        entry->scan_done = true;
        drop_discarded_arms(*entry, st);
        scan_body_for_requests(*entry, templates, depth + 1, queue, st, &no_alias_index, &alias_expanded_storage);
    }
    // #2141 — requests a previous pass could not key yet.
    for (auto& d : registry.deferred_requests()) {
        const Node* tid = d.template_id.get();
        queue.push_back(Request{d.template_decl, tid,
                                std::move(d.template_id), d.depth});
    }
    registry.deferred_requests().clear();
    int drained = 0;   // #2141 — progress counter for the alias wait
    while (!queue.empty()) {
        Request req = std::move(queue.front());
        queue.pop_front();
        // #845 — same nested-arg default pre-fill as the main loop.
        if (req.template_id && req.template_id->children.size() >= 2
            && req.template_id->children[1]) {
            for (const auto& arg : req.template_id->children[1]->children) {
                if (arg) prefill_nested_arg_defaults(*arg, templates, st);
            }
        }
        // Default arguments of one function overload are never written
        // back as explicit arguments of the source call (#2267).
        NodePtr function_id;
        const Node* request_id = req.template_id;
        const Node* wrapped = template_wrapped_decl(*req.template_decl);
        if (wrapped && (wrapped->kind == NodeKind::FuncDef
                        || wrapped->kind == NodeKind::FuncDecl)) {
            function_id = deep_copy(*request_id);
            request_id = function_id.get();
        }
        DefaultFillScratch scratch{function_id.get()};
        // [temp.inst]/2 — the classes whose size a non-type argument reads
        // are instantiated here, and the argument is its value.
        const ClassInstancesForLayout sizes(registry, diagnostics);
        fold_nttp_args_reading_sizes(*req.template_decl, *request_id, st, registry.root_ast(),
                                     alias_expanded_storage);
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        if (!build_mapping(*req.template_decl, *request_id,
                            mapping, pack_mapping, st)) continue;
        // G1 — see the main queue loop above.
        if (fold_default_filled_nttp_args(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)
            | fold_args_asking_requirements(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)) {
            mapping.clear();
            pack_mapping.clear();
            if (!build_mapping(*req.template_decl, *request_id,
                                mapping, pack_mapping, st)) {
                continue;
            }
        }
        if (argument_has_no_verdict(*req.template_decl, *request_id, st, registry)) {
            wait_for_verdict(registry, req);
            continue;
        }
        // #1201 — a request root (see the main queue loop above).
        if (request_key_is_dependent(mapping, pack_mapping)) continue;
        std::vector<NodePtr> answered_arguments;
        // #2141 — the main loop's local-alias wait.
        if (const LocalAliasState las =
                mapping_local_decltype_alias_state(mapping, pack_mapping, st);
            las != LocalAliasState::None) {
            if (las == LocalAliasState::Dependent) continue;
            if (req.alias_waited_at != drained && !queue.empty()) {
                req.alias_waited_at = drained;
                queue.push_back(std::move(req));
                continue;
            }
            if (!local_decltype_alias_answerable(mapping, pack_mapping, st)) {
                defer_alias_request(registry, req);
                continue;
            }
            if (!reduce_answered_arguments(*req.template_decl, mapping, st, registry, answered_arguments)) {
                defer_alias_request(registry, req);
                continue;
            }
        }
        bool spec_pick_waits = false;   // #3002 — see g_spec_pick_wait_out
        bool spec_pick_asks = false;
        if (req.spec_waited_at != drained && !queue.empty()) {
            g_spec_pick_wait_out = &spec_pick_waits;
        } else {
            g_spec_pick_asks_out = &spec_pick_asks;
            g_spec_pick_pass_follows = drained > 0;
        }
        Instance* sub = materialize_one(*req.template_decl, mapping,
                                          pack_mapping, st, registry,
                                          diagnostics, req.depth, max_depth);
        g_spec_pick_wait_out = g_spec_pick_asks_out = nullptr;
        if (spec_pick_waits) {
            req.spec_waited_at = drained;
            queue.push_back(std::move(req));
            continue;
        }
        if (spec_pick_asks) {
            defer_alias_request(registry, req, "unanswered-constraint");
            continue;
        }
        if (sub) ++drained;
        if (!sub || sub->pruned) continue;
        if (sub->scan_done) continue;
        sub->scan_done = true;
        drop_discarded_arms(*sub, st);
        scan_body_for_requests(*sub, templates, req.depth + 1, queue, st, &no_alias_index, &alias_expanded_storage);
    }
}

namespace instantiate_internal {
namespace {

thread_local InstanceRegistry* g_layout_registry = nullptr;
thread_local Diagnostics* g_layout_diagnostics = nullptr;

}  // namespace
}  // namespace instantiate_internal

static long operands_in(const Node& n) {
    long count = n.kind == NodeKind::NoexceptExpr || n.kind == NodeKind::RequiresExpr;
    for (const auto& c : n.children) if (c) count += operands_in(*c);
    return count;
}

// The value of the substituted condition of `explicit(c)`, null while it is not known.
static std::optional<bool> explicit_condition_value(const Node& condition, SymbolTable& st, const Scope* scope) {
    const Node* expression = &condition;
    while ((expression->kind == NodeKind::ParenExpr || expression->kind == NodeKind::ParenGroup)
           && expression->children.size() == 1 && expression->children[0])
        expression = expression->children[0].get();
    const semantics::AskingForACondition asks(*expression);
    const ConstraintResult value = evaluate_constraint(*expression, {}, {}, st, scope);
    return value.undecided ? condition_with_all_templates(*expression, st, scope) : std::optional<bool>(value.satisfied);
}

bool refold_waiting_instances(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, bool* decided) {
    if (!registry.root_ast()) return false;
    const ClassInstancesForLayout sizes(registry, diagnostics);
    const semantics::FoldMapWindow fold_maps(st, "refold_waiting_instances");
    bool waiting = false;
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        Instance* const inst = registry.entries()[i].get();
        if (!inst || inst->pruned || !inst->tree) continue;
        if (inst->explicit_condition && inst->decl) {
            if (const auto is = explicit_condition_value(*inst->explicit_condition, st, inst->decl->owning_scope)) {
                inst->decl->is_explicit = *is;
                inst->explicit_condition = nullptr;
            }
        }
        if (inst->awaits_explicit_conditions) {
            inst->awaits_explicit_conditions = semantics::decide_explicit_conditions(*inst->tree, st);
            waiting |= inst->awaits_explicit_conditions;
        }
        if (!inst->awaits_variable_pick) continue;
        const long no_verdict = semantics::variable_picks_without_a_verdict();
        const long no_type = semantics::arguments_without_a_type();
        const long operands = operands_in(*inst->tree);
        fold_nttp_args_in_instance_body(*inst->tree, st, registry.root_ast());
        if (operands_in(*inst->tree) != operands) {
            inst->scan_done = false;   // `Bo<noexcept(e)>` is `Bo<true>` now, which is to be made
            if (decided) *decided = true;
        }
        semantics::materialize_var_template_objects_in(*inst->tree, st, registry.root_ast());
        semantics::fold_variable_templates_in(*inst->tree, {registry.root_ast()}, &st);
        complete_array_bounds_in_instance(st, *inst->tree);
        const bool no_pick = semantics::variable_picks_without_a_verdict() != no_verdict;
        inst->awaits_variable_pick = no_pick || semantics::arguments_without_a_type() != no_type;
        waiting |= no_pick;
    }
    return waiting;
}

ClassInstancesForLayout::ClassInstancesForLayout(InstanceRegistry& registry,
                                                 Diagnostics& diagnostics)
    : prev_registry_(g_layout_registry), prev_diagnostics_(g_layout_diagnostics) {
    g_layout_registry = &registry;
    g_layout_diagnostics = &diagnostics;
}

ClassInstancesForLayout::~ClassInstancesForLayout() {
    g_layout_registry = prev_registry_;
    g_layout_diagnostics = prev_diagnostics_;
}

namespace instantiate_internal {
namespace {

// The class template-id `id` as a request for its instance files it: defaults filled, their values put in.
struct RequestedClass {
    const Node* decl = nullptr;   // null: no class template, or an argument is not known
    NodePtr id;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    DefaultFillScratch scratch{nullptr};
};

void read_requested_class(const Node& template_id, SymbolTable& st, const InstanceRegistry& registry,
                          RequestedClass& out) {
    const Node* id = &template_id;
    if (id->kind == NodeKind::QualifiedName && !id->children.empty()) id = id->children.back().get();
    if (!id || id->kind != NodeKind::TemplateId || id->children.size() < 2 || !id->children[0]
        || !id->children[1] || !args_are_concrete(*id)) return;
    const Declaration* primary = class_template_primary(*id->children[0]);
    const Node* decl = primary ? primary->template_decl_node.get() : nullptr;
    const Node* cls = decl ? template_wrapped_decl(*decl) : nullptr;
    if (!cls || cls->kind != NodeKind::ClassDecl || request_needs_outer_instance(*decl, st)) return;
    out.id = deep_copy(*id);
    // `Ref<Vec<int>>` is the instance `Ref<Vec<int, Al<int>>>`, as `prefill_nested_arg_defaults` spells every other request.
    for (auto& arg : out.id->children[1]->children)
        if (NodePtr full = arg ? complete_defaulted_template_args(*arg, st.target_info()) : nullptr) arg = std::move(full);
    out.scratch.root = out.id.get();
    if (!build_mapping(*decl, *out.id, out.mapping, out.packs, st)) return;
    std::vector<NodePtr> replaced;
    if (fold_default_filled_nttp_args(*decl, *out.id, st, registry.root_ast(), replaced)
        | fold_args_asking_requirements(*decl, *out.id, st, registry.root_ast(), replaced)) {
        out.mapping.clear();
        out.packs.clear();
        if (!build_mapping(*decl, *out.id, out.mapping, out.packs, st)) return;
    }
    if (!request_key_is_dependent(out.mapping, out.packs)) out.decl = decl;
}

}  // namespace
}  // namespace instantiate_internal

const Declaration* class_instance_for_layout(const Node& template_id, SymbolTable& st) {
    // A size that needs a larger class of the same template, and so on.
    constexpr int kMaxNested = 64;
    if (!g_layout_registry || g_layout_instances_deep >= kMaxNested) return nullptr;
    RequestedClass asked;
    read_requested_class(template_id, st, *g_layout_registry, asked);
    if (!asked.decl) return nullptr;
    if (argument_has_no_verdict(*asked.decl, *asked.id, st, *g_layout_registry)) {
        note_class_request_waited_for();
        return nullptr;
    }
    if (mapping_names_local_alias_without_type(asked.mapping, asked.packs, st)) {
        note_class_request_waited_for();
        return nullptr;
    }
    struct Deeper {
        Deeper() { ++g_layout_instances_deep; }
        ~Deeper() { --g_layout_instances_deep; }
    } deeper;
    // An instance is for good, and which specialization it is of may wait for a class that the next round makes: a
    // constraint with `typename traits<T>::type` in it. The primary template would be a guess.
    bool asks_for_class = false;
    return instantiate_on_demand(*asked.decl, asked.mapping, asked.packs, /*outer_class_inst=*/nullptr, st, *g_layout_registry,
                                 *g_layout_diagnostics, g_layout_instances_deep, /*max_depth=*/1024, &asks_for_class);
}

static const Instance* find_instance(const Node& template_decl, const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping, const Declaration* outer_class_inst,
                                     SymbolTable& st, const InstanceRegistry& registry);

static const Declaration* declared_as(const Instance& inst) {
    return inst.bare_name_alias ? inst.bare_name_alias : inst.decl;
}

const Declaration* class_instance_with_default_values(const Node& template_id, SymbolTable& st,
                                                      const InstanceRegistry& registry) {
    // The value of a default can ask for the class whose argument it is.
    constexpr int kMaxNested = 4;
    static thread_local int deep = 0;
    if (deep >= kMaxNested || template_id.kind != NodeKind::TemplateId || template_id.children.size() < 2
        || !template_id.children[0] || !template_id.children[1]) return nullptr;
    const Declaration* const primary = class_template_primary(*template_id.children[0]);
    const Node* const params = primary && primary->template_decl_node && !primary->template_decl_node->children.empty()
        ? primary->template_decl_node->children[0].get() : nullptr;
    bool computed = false;
    for (std::size_t i = template_id.children[1]->children.size(); params && i < params->children.size(); ++i) {
        const Node* const p = params->children[i].get();
        const Node* const value = p && p->kind == NodeKind::TemplateNonTypeParam ? ast_helpers::template_param_default(*p) : nullptr;
        computed |= value && holds_template_id(*value);
    }
    if (!computed) return nullptr;
    struct Deeper {
        Deeper() { ++deep; }
        ~Deeper() { --deep; }
    } deeper;
    RequestedClass asked;
    read_requested_class(template_id, st, registry, asked);
    const Instance* const found = asked.decl
        ? find_instance(*asked.decl, asked.mapping, asked.packs, nullptr, st, registry) : nullptr;
    if (!found) return nullptr;
    // The members are with the declaration of the instance, not with the one that has the plain name of the template.
    return found->decl && found->decl->introduced_scope ? found->decl : declared_as(*found);
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth) {
    SubstitutionPackMap empty_pack;
    return instantiate_on_demand(template_decl, mapping, empty_pack, st,
                                  registry, diagnostics, depth, max_depth);
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth) {
    Instance* inst = materialize_one(template_decl, mapping, pack_mapping, st,
                                      registry, diagnostics,
                                      depth, max_depth);
    if (!inst) return nullptr;
    if (inst->pruned) return nullptr;
    if (inst->bare_name_alias) return inst->bare_name_alias;
    return inst->decl;
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    const Declaration* outer_class_inst,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth,
                                    bool* asks_for_class) {
    g_spec_pick_asks_out = asks_for_class;
    Instance* inst = materialize_one(template_decl, mapping, pack_mapping, st,
                                      registry, diagnostics,
                                      depth, max_depth,
                                      outer_class_inst);
    g_spec_pick_asks_out = nullptr;
    if (!inst) return nullptr;
    if (inst->pruned) return nullptr;
    if (inst->bare_name_alias) return inst->bare_name_alias;
    return inst->decl;
}

static const Instance* find_instance(const Node& template_decl, const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping, const Declaration* outer_class_inst,
                                     SymbolTable& st, const InstanceRegistry& registry) {
    // A still-dependent mapping has no key to look up (#1201: the
    // question every request site asks first).
    if (request_key_is_dependent(mapping, pack_mapping)) return nullptr;
    // The find-only path never mutates the registry (it returns at the
    // `find_for_template` probe) and its diagnostics are refusals of a
    // request nobody is making: a local sink drops them.
    Diagnostics quiet;
    Instance* inst = materialize_one(
        template_decl, mapping, pack_mapping, st,
        const_cast<InstanceRegistry&>(registry), quiet,
        /*depth=*/1, /*max_depth=*/1024, outer_class_inst,
        /*find_only=*/true);
    return inst && !inst->pruned ? inst : nullptr;
}

const Declaration* find_existing_instance(
        const Node& template_decl,
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping,
        const Declaration* outer_class_inst,
        SymbolTable& st,
        const InstanceRegistry& registry) {
    const Instance* const inst = find_instance(template_decl, mapping, pack_mapping, outer_class_inst, st, registry);
    return inst ? declared_as(*inst) : nullptr;
}

void print_instances(const InstanceRegistry& registry, std::ostream& out) {
    // Successful instances first, then the SFINAE-pruned ones so the
    // healthy-instance section of the dump stays uncluttered.
    for (const auto& entry : registry.entries()) {
        if (entry->pruned) continue;
        out << "== Instance: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
    for (const auto& entry : registry.entries()) {
        if (!entry->pruned) continue;
        out << "== Pruned: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
}

static bool holds_packs_of_two_lengths(const Node& n) {
    return n.pack_length_mismatch || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
        return c && holds_packs_of_two_lengths(*c);
    });
}

// The same explicit(condition) answer is needed before overload viability
// and after materialization; the primary's conservative bit is not final.
bool template_specialization_is_explicit(const Node& td, bool written_explicit,
        const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
        SymbolTable& st, const Scope* scope, bool* undecided, NodePtr* waiting) {
    const auto& ti = st.target_info();
    if (!written_explicit) return false;
    for (const auto& child : td.children) {
        for (const Node* mods = child.get(); mods && mods->kind == NodeKind::DeclModifierList;
             mods = mods->children.empty() ? nullptr : mods->children.back().get()) {
            for (std::size_t k = 0; k + 2 < mods->children.size(); ++k) {
                const Node* kw = mods->children[k].get();
                const Node* cond = mods->children[k + 1].get();
                if (!kw || kw->kind != NodeKind::TokenKw || kw->keyword_id != KeywordId::Explicit || !cond)
                    continue;
                auto result = substitute(*cond, mapping, packs, ti);
                if (!result.ok || !result.tree) continue;
                // `(is_same_v<U, T> && ...)` for packs of two lengths: there is no such
                // specialization ([temp.variadic]/8), and nothing to wait for.
                if (holds_packs_of_two_lengths(*result.tree)) return true;
                if (semantics::explicit_condition_is_false(*result.tree, ti)) return false;
                const std::optional<bool> value = explicit_condition_value(*result.tree, st, scope);
                if (value == false) return false;
                if (!value && undecided) *undecided = true;
                if (!value && waiting) *waiting = std::move(result.tree);
            }
        }
    }
    return true;
}

const Node* instance_argument_list(const Declaration& inst,
                                   const InstanceRegistry* registry) {
    // Auto-generated instances (`vector<P>` from `vector<P> v;`)
    // don't have `specialization_args` set — only user-declared
    // explicit / partial specs do. Fall back to the Instance's
    // stashed `synth_args_tree` from the original materialisation.
    if (inst.specialization_args || !registry) return inst.specialization_args;
    for (const auto& other : registry->entries()) {
        if (other && !other->pruned && other->decl == &inst
            && other->synth_args_tree) {
            return other->synth_args_tree.get();
        }
    }
    return nullptr;
}

namespace {

// `augment_class_template_bindings` for the one class `outer_class_inst`.
void bind_arguments_of_class(const Declaration* outer_class_inst,
        SubstitutionMap& effective_mapping, SubstitutionPackMap& effective_pack_mapping,
        std::vector<NodePtr>& outer_binding_storage, SymbolTable& st,
        const InstanceRegistry* registry) {
    if (outer_class_inst && outer_class_inst->specialization_of) {
        const Declaration* outer_primary = outer_class_inst->specialization_of;
        const Node* outer_tdecl = outer_primary->template_decl_node;
        const Node* outer_args =
            instance_argument_list(*outer_class_inst, registry);
        if (outer_tdecl
            && outer_tdecl->kind == NodeKind::TemplateDecl
            && !outer_tdecl->children.empty()
            && outer_tdecl->children[0]
            && outer_tdecl->children[0]->kind == NodeKind::TemplateParamList
            && outer_args
            && outer_args->kind == NodeKind::TemplateArgList) {
            // The members of an instance of a partial specialization are written
            // in its parameters: `O` of `Q<O*>` is `char` for `Q<char*>`.
            if (!outer_class_inst->template_decl_node && !st.specializations_of(outer_primary).empty()) {
                std::vector<const Node*> requested;
                for (const auto& a : outer_args->children) requested.push_back(a.get());
                EnclosingInstance around;
                if (const Scope* s = class_scope_around(outer_class_inst->owning_scope))
                    around.instance = s->owning_decl;
                SpecMatch m = select_specialization(st, *outer_primary, requested, around);
                if (m.spec && !(m.spec_mapping.empty() && m.spec_pack_mapping.empty())) {
                    for (const auto& [name, arg] : m.spec_mapping)
                        if (!effective_pack_mapping.count(name)) effective_mapping.emplace(name, arg);
                    for (const auto& [name, args] : m.spec_pack_mapping)
                        if (!effective_mapping.count(name)) effective_pack_mapping.emplace(name, args);
                    std::move(m.mapping_storage.begin(), m.mapping_storage.end(),
                              std::back_inserter(outer_binding_storage));
                    return;
                }
            }
            // #2127 — the outer instance's arguments are bound by
            // `build_mapping`, the builder that filed the outer instance
            // itself (and, through its substituted class body, the
            // member templates the member-call route picks — CB-106):
            // head / PACK / tail by [temp.arg]/1's layout. The
            // positional loop this replaced paired a PACK parameter
            // (`template<class... Types> struct V`) with the FIRST
            // argument alone, in the value map, so a member template
            // picked from the PRIMARY — every operator template
            // `try_member_operator` ranks there, `x = 7L` — substituted
            // `is_alt<T, Types...>` as `is_alt<long, PackExpansion(int)>`
            // and the qualified name never resolved (an empty pack left
            // `Types...` unexpanded altogether). The arguments are
            // deep-copied into a TemplateId this function owns, so the
            // builder's default fill (a short explicit-specialisation
            // list) never touches the instance's own list. A name the
            // member template binds itself is never overridden, and
            // an UNNAMED outer parameter binds nothing here (its
            // per-position synthetic key belongs to the list it was
            // built for — the inner template keys its own the same
            // way).
            auto outer_tid = std::make_unique<Node>();
            outer_tid->kind = NodeKind::TemplateId;
            auto outer_head = std::make_unique<Node>();
            outer_head->kind = NodeKind::NameRef;
            outer_head->text = outer_primary->name;
            outer_tid->children.push_back(std::move(outer_head));
            outer_tid->children.push_back(deep_copy(*outer_args));
            SubstitutionMap outer_map;
            SubstitutionPackMap outer_packs;
            (void)build_mapping(*outer_tdecl, *outer_tid, outer_map,
                                outer_packs, st);
            for (const auto& tp : outer_tdecl->children[0]->children) {
                if (!tp) continue;
                const Node* name_node =
                    ast_helpers::template_param_name_node(*tp);
                if (!name_node) continue;
                const std::string_view nm = name_node->text;
                if (effective_mapping.count(nm)
                    || effective_pack_mapping.count(nm)) {
                    continue;
                }
                if (tp->is_pack) {
                    auto pit = outer_packs.find(nm);
                    if (pit != outer_packs.end()) {
                        effective_pack_mapping[nm] = pit->second;
                    }
                    continue;
                }
                auto it = outer_map.find(nm);
                if (it != outer_map.end() && it->second) {
                    effective_mapping[nm] = it->second;
                }
            }
            outer_binding_storage.push_back(std::move(outer_tid));
        }
    }
}

}  // namespace

void augment_class_template_bindings(const Declaration* outer_class_inst,
        SubstitutionMap& mapping, SubstitutionPackMap& packs,
        std::vector<NodePtr>& storage, SymbolTable& st,
        const InstanceRegistry* registry) {
    // `count(pair<U, W>{}...)` in `packs<U...>::inner<V>::g<W...>` waits for `W` in an instance of `inner`.
    while (outer_class_inst) {
        bind_arguments_of_class(outer_class_inst, mapping, packs, storage, st, registry);
        const Scope* const around = class_scope_around(outer_class_inst->owning_scope);
        outer_class_inst = around ? around->owning_decl : nullptr;
    }
}
