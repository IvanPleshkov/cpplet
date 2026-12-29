// Instances of templates: the arguments of an instance and its key — are they concrete, default arguments,
// parameters to arguments (`build_mapping`), the spelling (`spell_canonical`).
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"
#include "semantics/requirement_parameters.h"

// #1496 family 2 — "is this argument, bound to a TYPE parameter, the
// injected-class-name of a class template seen from inside that
// template's own definition?" [temp.local]/1: a class template's name
// used WITHOUT an argument list is the template itself only as the
// argument of a template TEMPLATE parameter; everywhere else it is the
// injected-class-name and means the CURRENT specialisation —
// `basic_format_context<Out, CharT>` inside `basic_format_context`'s
// own body. Nowhere else is a bare class-template name a well-formed
// TYPE argument (a template argument is never a CTAD placeholder), so
// the pin alone decides: a `Type` Declaration that `is_template` (the
// primary or a partial specialisation — both carry their own
// parameters, so the current specialisation is DEPENDENT) at a type
// parameter's slot is that current specialisation. An instance body
// never reaches here with the bare name: `materialize_one`'s
// `InjectedClassNameMap` rewrites it into the synth TemplateId
// (`Ctx<void*, int>`) before any scan sees it. Binding it as it stands
// filed `Arg<Ctx>` under a key naming no specialisation at all, and
// that decoy's body spelled `typename Ctx::char_type` as the primary's
// unbound alias — `basic_format_arg<basic_format_context>` →
// `basic_format_parse_context<basic_format_context::char_type>` →
// `basic_string_view<basic_format_context::char_type, …>`, the 168
// untyped operands per <format> TU. A full explicit specialisation's
// Declaration does not `is_template`, so its concrete injected name is
// left alone. (A bare ALIAS-template name is no type argument either.)
bool is_dependent_injected_class_name_arg(const Node& param,
                                          const Node* arg) {
    if (param.kind != NodeKind::TemplateTypeParam || !arg) return false;
    const Declaration* d = nullptr;
    if (arg->kind == NodeKind::NameRef) {
        d = arg->resolved_decl;
    } else if (arg->kind == NodeKind::QualifiedName
               && !arg->children.empty() && arg->children.back()
               && arg->children.back()->kind == NodeKind::NameRef) {
        d = arg->resolved_decl ? arg->resolved_decl
                               : arg->children.back()->resolved_decl;
    }
    return d && d->kind == DeclKind::Type && d->is_template;
}

namespace instantiate_internal {
namespace {

// CB-212: build a PreSpellHook over `st` that reduces alias-template
// TIDs (`remove_cvref_t<vector<int>>` → `vector<int>`). The hook
// captures `st` by reference; the caller's stack frame owns the
// `std::function` while spelling happens. Spell uses returning a
// null replacement as the "spell verbatim" signal, so the hook
// safely no-ops on non-alias-template nodes — `try_reduce_alias_
// template_id` already returns null for those.
canonical::PreSpellHook make_alias_reduce_hook(SymbolTable& st) {
    return ::alias_reduce_hook(st);
}

}  // namespace

// #1228 — the fallback that used to fill an unspellable argument
// position with the BARE string `<expr>` is RETIRED. It was the same
// string for EVERY unspellable argument in the TU, so `Box<decltype(
// p.i)>` and `Box<decltype(q.j)>` were both filed as `Box<<expr>>`:
// one body, one `static`, one set of members, and the second request
// silently reused the first's instance. That is exactly the key C-4
// rule (a) of docs/design/consolidation/instance-aliases.md forbids —
// a key is NEVER filed holding a name with no identity — and no
// CONSUMER-side speller (lower_type.cpp, overload_types.cpp's scope walk,
// deduce_types.cpp's as-registered) ever produced `<expr>` at all, so such an
// instance could only ever be found again by this file's own two
// lookups.
//
// The answer is now FALSE and `out` is left exactly as it was, so the
// caller DECLINES: `materialize_one` turns it into a loud refusal
// (`materialize_one reject no-identity <key>` under
// CPPLET_DBG_CHAIN=1, the reason the request-scan path already prints)
// and the use site becomes a Placeholder with a location, never a
// shared body; the two LOOKUP callers treat it as a miss, which is what
// an unfindable key already meant.
bool spell_with_st(const Node& n, std::string& out, SymbolTable& st,
                   NoIdentityArg* noid) {
    auto hook = make_alias_reduce_hook(st);
    const std::size_t pre = out.size();
    if (NodePtr reduced = hook(n)) {
        if (canonical::spell(*reduced, out, st.target_info()) && out.size() > pre) {
            return true;
        }
        out.resize(pre);
    }
    if (canonical::spell(n, out, st.target_info())) return true;
    out.resize(pre);
    std::string desc(node_kind_name(n.kind));
    desc += " at ";
    desc += std::to_string(n.start_loc.line);
    desc += ':';
    desc += std::to_string(n.start_loc.column);
    if (std::getenv("CPPLET_DBG_KEYS")) {
        std::fprintf(stderr, "[key-noid] %s\n", desc.c_str());
    }
    if (noid && !noid->hit) {
        noid->hit = true;
        noid->desc = std::move(desc);
    }
    return false;
}

// True if any node in `subtree` carries the `is_dependent` flag. Used
// to skip TemplateIds whose args are still dependent on an enclosing
// template — those must wait until the outer template is itself
// instantiated.
bool has_dependent(const Node& subtree) {
    if (subtree.is_dependent) return true;
    for (const auto& c : subtree.children) {
        if (has_dependent(*c)) return true;
    }
    return false;
}

// True when `t` still contains the bare `auto` placeholder anywhere
// (`auto`, `auto&&`, `const auto&`, `decltype(auto)`).
bool type_contains_auto_placeholder(const Node& t) {
    if (ast_helpers::is_auto_builtin(t)) return true;
    for (const auto& c : t.children) {
        if (c && type_contains_auto_placeholder(*c)) return true;
    }
    return false;
}

namespace {

// `decltype(x)` whose `x` is declared with a type that still contains
// the `auto` placeholder has no type to denote yet: the id-expression is
// type-dependent ([temp.dep.expr]/3 — "a placeholder type"). The two
// shapes that reach a request with it: a generic lambda's parameter
// read in the ORIGINAL LambdaExpr body (`[](auto&& x){ … forward<
// decltype(x)>(x) … }` — that body is the pattern; the closure's
// `operator()` template carries its own invented parameter), and an
// `auto` local before `resolve_auto_types` spliced its deduced type.
// Neither is a type any more than the bare `auto` rule below admits,
// and the key speller spells the declared placeholder verbatim
// (`forward<auto&&>`, a decoy whose body cannot lower).
bool decltype_of_placeholder_typed_name(const Node& dt) {
    if (dt.kind != NodeKind::DecltypeExpr || dt.children.size() != 1
        || !dt.children[0]) {
        return false;
    }
    const Node& e = *dt.children[0];
    if (e.kind != NodeKind::NameRef || !e.resolved_decl) return false;
    const Declaration* d = e.resolved_decl;
    if (d->kind != DeclKind::Variable) return false;
    if (d->synthesized_type) {
        return type_contains_auto_placeholder(*d->synthesized_type);
    }
    if (!d->ast_node
        || (d->ast_node->kind != NodeKind::ParamDecl
            && d->ast_node->kind != NodeKind::VarDecl)
        || d->ast_node->children.empty() || !d->ast_node->children[0]) {
        return false;
    }
    return type_contains_auto_placeholder(*d->ast_node->children[0]);
}

}  // namespace

bool args_are_concrete_at(const Node& subtree,
                          bool unresolved_is_concrete,
                          Unpinned unpinned_ok,
                          std::vector<const Declaration*>* active_aliases) {
    if (decltype_of_placeholder_typed_name(subtree)) return false;
    // #2729 — `decltype(e)` with a type-dependent `e` is a dependent
    // type ([temp.dep.type]/10; stamped by `mark_dependent_names`). In
    // a freshly substituted instance body the stamp is still the
    // pattern's until the instance is re-marked, and so is the
    // operand's pin: a reduction run then (`reduce_typename_member_
    // aliases_in_template_args`) read `Rc<decltype(y)>::type` through
    // the PATTERN's `y` and committed the primary's `type`.
    if (subtree.kind == NodeKind::DecltypeExpr && subtree.is_dependent) {
        return false;
    }
    // A `BuiltinType auto` anchor is a PLACEHOLDER, not a type: it has
    // no identity until `resolve_auto_types` replaces it with the
    // deduced one ([dcl.spec.auto]/1 — a placeholder "is replaced" by
    // deduction; a template argument may not be one). It reaches here
    // when a call deduces against a local whose declared type still
    // spells `const auto` — the deduction runs in the resolve fixpoint
    // BEFORE the auto is pinned — and until now the walk read it as
    // concrete because the node is neither a NameRef nor has children.
    // The request was filed, and the decoy `make<const auto&, int&>`
    // got a body whose `args_0` parameter type does not lower: the
    // family-H census sites (`emplace_back<const auto&, std::size_t&>`,
    // `allocator_traits<…>::construct<…, const auto&, std::size_t&>`).
    // The same rule #1192 armed for an unresolved NAME, for the one
    // placeholder that is not a name. The REAL instance is filed by the
    // next resolve round, once the auto is pinned, so nothing is lost
    // by refusing now. `decltype(auto)` is a `DecltypeExpr` over this
    // same anchor and is refused through it — note the `DecltypeExpr`
    // arm below only relaxes the UNPINNED-NAME rule, not this one.
    // The refusal fires in the DEFAULT permissive mode too, so it
    // reaches the non-gate callers that ask "may this be BUILT" (the
    // sites of instantiate_*.cpp), not only `request_key_is_dependent` — right in
    // each: an `auto` placeholder is not a type in either question.
    if (ast_helpers::is_auto_builtin(subtree)) return false;
    if (semantics::names_class_pattern(subtree)) return false;
    if (subtree.kind == NodeKind::NameRef) {
        // `is_dependent` on a leaf NameRef is the reliable signal:
        // the resolver sets it at template-DEFINITION scope for
        // names that bind to template parameters, and `substitute`
        // REPLACES such leaves wholesale (deep-copying the mapping's
        // target, which carries `is_dependent=false`). Surviving
        // dependent leaves in a substituted subtree therefore
        // accurately mark unresolved template-param references.
        if (subtree.is_dependent) return false;
        const Declaration* d = subtree.resolved_decl;
        if (d && d->kind == DeclKind::TemplateParam) return false;
        // `static constexpr bool value = test(0);` of a class template, with a `test` of that template.
        if (d && d->kind == DeclKind::Variable && scope_pred::is_class(d->owning_scope)
            && semantics::constant_of_dependent_value(subtree)) return false;
        // A local alias can hide a still-dependent lambda/function
        // parameter (using X = T*). Such an alias has no class-instance
        // remapping context: its target must itself be concrete before
        // a request may acquire an identity (#2200).
        if (d && !d->is_template && d->ast_node && d->owning_scope
            && (d->owning_scope->kind == ScopeKind::Block
                || d->owning_scope->kind == ScopeKind::Function)) {
            // `constexpr int n = sizeof(T);` has a value in an instance only.
            if (semantics::constant_of_dependent_value(subtree)) return false;
            // `n` in `[](auto n) { return sum<0, n>(); }`: its type is a template argument.
            if (d->ast_node->kind == NodeKind::ParamDecl && !d->synthesized_type && !d->ast_node->children.empty()
                && d->ast_node->children[0] && type_contains_auto_placeholder(*d->ast_node->children[0])) return false;
            if (const Node* target = ast_helpers::alias_target_of(*d->ast_node)) {
                std::vector<const Declaration*> local_aliases;
                auto* active = active_aliases ? active_aliases : &local_aliases;
                if (std::find(active->begin(), active->end(), d) != active->end())
                    return false;
                active->push_back(d);
                const bool concrete = args_are_concrete_at(
                    *target, unresolved_is_concrete, unpinned_ok, active);
                active->pop_back();
                return concrete;
            }
        }
        // C-4 rule (a), ARMED by #1192. Refusing an unpinned name here
        // was measured by C-4 and cost eight tree_interp tests
        // (run/local/991-appendix.md section 1), because phase 1 was
        // leaving three CONCRETE declaration kinds unpinned. #1192
        // fixed each at its own root: a lambda closure type (born in
        // `infer_type` after the resolver had walked the tree), an
        // enum type (pinned at the ENCLOSING class, or at nothing for
        // a scoped enum), and a class name that unqualified lookup
        // reached through a base class CONSTRUCTOR set (the ctors
        // stopped the scope walk before the class template). What
        // still reaches this refusal is a name with no identity to
        // have: #1194 cross-TU `using QT` conflict, whose two
        // conflicting aliases must not share one `Box<QT>` key.
        if (!d && !unresolved_is_concrete && unpinned_ok == Unpinned::None) return false;
        // NOTE (#1201): there used to be a second, WIDER mode here
        // (`peel_primary_aliases`, #1179 measurement only) that peeled
        // a class-scope alias of a template PRIMARY before answering,
        // so `reverse_iterator<iterator>` — `array<T, N>`'s `using
        // iterator = T*;` reached as the bare name — read dependent.
        // The GATE was never allowed to ask it (an instance that binds
        // the parameters resolves the same name concretely, and
        // refusing those keys costs real instances: cb74,
        // search_searcher, move_iterator_spaceship), so it existed only
        // to STAMP the residue the gate deliberately kept. With SCOPE 2
        // retired that residue is empty on every corpus we can measure
        // (0 stamped instances over 2 115 unit + 872 std inputs, the
        // two spellers probes and four self-interp TUs), so the mode
        // and the stamp went with it. If a `#991`-shaped decoy ever
        // comes back it is a FILED instance with an unresolvable body,
        // which the Placeholder census sees directly.
        return true;
    }
    // A NameRef only reads UNRESOLVED where phase 1 would have pinned
    // it. Three positions it deliberately never pins, and in which the
    // rule above must therefore stay silent:
    //  * every component of a QualifiedName - neither the namespace
    //    qualifier (`std` in `std::uint64_t`) nor the member tail
    //    (`iterator_traits<InputIt>::difference_type`). Measured:
    //    without this `array<std::uint64_t, 2>` and
    //    `is_execution_policy<execution::parallel_policy>` stop being
    //    filed and #991's repro gains three Placeholders in `main`;
    //  * a MemberAccess member slot, which `mark_walk` skips because
    //    ordinary lookup runs in the WRONG scope for it (the object
    //    class's scope is the right one, and `lower_member_access`
    //    does that at lower time);
    //  * the operand of a `decltype`, whose identity IS the type it
    //    computes and whose leaves are an EXPRESSION - member names,
    //    and overload sets, which phase 1 leaves unbound on purpose so
    //    the picker can narrow at the call site. Measured (#1192, the
    //    FULL std gate): without this, `visit`'s
    //    `using __R = decltype(vis(v.__store_.head_));` makes the
    //    deduced `R` of `__variant_detail::vrun<V, R, Head, Tail...>`
    //    read unresolved on `__store_` / `head_`, the whole variant
    //    visit chain stops being instantiated and tests/std/variant/
    //    visit_basic traps - the same shape C-4 round 3 hit and the
    //    reason the design doc says a request-gate change needs the
    //    full std in the author's own gate.
    // A position that really IS dependent still says so through
    // `is_dependent` and the TemplateParam pin, both still tested.
    // The arguments in `remove_cvref<I2>::type` are pinned like any others: `iterator_traits<typename
    // remove_cvref<I2>::type>` with an `I2` that nobody binds was filed as `iterator_traits<I2, void>`.
    if (subtree.kind == NodeKind::MemberAccess || subtree.kind == NodeKind::DecltypeExpr) {
        unpinned_ok = Unpinned::All;
    } else if (subtree.kind == NodeKind::QualifiedName && unpinned_ok == Unpinned::None) {
        unpinned_ok = Unpinned::Components;
    } else if (subtree.kind == NodeKind::TemplateArgList && unpinned_ok == Unpinned::Components) {
        unpinned_ok = Unpinned::None;
    }
    // A parameter inside a FUNCTION TYPE argument (`function<void(
    // string_view message)>`, `Fn<int(int x)>`) may carry a declarator
    // NAME: it declares, it does not refer, and the resolver rightly
    // pins nothing on it. Only the parameter's TYPE (child 0) is part
    // of the argument's identity — [temp.type]/1 compares function
    // types by parameter TYPES. Walking the name as if it were a use
    // made #1192's unresolved-name refusal drop `function<void(
    // string_view message)>` whole-program (the ladder: `callbacks_.
    // report_error(message)` in src/preprocessor lost `operator()` and
    // `operator bool`), while the same field without the name kept
    // its key. A default argument after the name is ill-formed here
    // ([dcl.fct.default]/3) and is not walked either.
    if (subtree.kind == NodeKind::ParamDecl) {
        if (subtree.children.empty() || !subtree.children[0]) return true;
        return args_are_concrete_at(*subtree.children[0],
                                    unresolved_is_concrete, unpinned_ok, active_aliases);
    }
    // #1496 — the injected-class-name one level down: `View<Arg<Ctx>>`
    // in `Ctx`'s own body binds `Arg`'s TYPE parameter to the current
    // (dependent) specialisation, so the WHOLE argument is dependent even
    // though every leaf is pinned. `build_mapping` refuses the top level
    // (it pairs the parameter with the argument); a nested TemplateId is
    // paired here, through the head's own parameter list, so a mapping
    // that CONTAINS one — a root-scan `View<Arg<Ctx>>`, a deduced
    // `T = Arg<Ctx>` — reads dependent in THE predicate too.
    if (subtree.kind == NodeKind::TemplateId && subtree.children.size() >= 2
        && subtree.children[0] && subtree.children[1]
        && subtree.children[1]->kind == NodeKind::TemplateArgList) {
        const Node& head = *subtree.children[0];
        const Declaration* hd = head.resolved_decl;
        if (!hd && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            hd = head.children.back()->resolved_decl;
        }
        const Node* td = hd ? hd->template_decl_node : nullptr;
        if (td && !td->children.empty() && td->children[0]
            && td->children[0]->kind == NodeKind::TemplateParamList) {
            const auto& params = td->children[0]->children;
            const auto& targs = subtree.children[1]->children;
            std::size_t pack_at = params.size();
            for (std::size_t k = 0; k < params.size(); ++k) {
                if (params[k] && params[k]->is_pack) { pack_at = k; break; }
            }
            for (std::size_t i = 0; i < targs.size(); ++i) {
                // From the pack on, every argument binds to the pack.
                const std::size_t pi = i < pack_at ? i : pack_at;
                if (pi >= params.size()) break;
                const Node* p = params[pi].get();
                if (p && is_dependent_injected_class_name_arg(
                             *p, targs[i].get())) {
                    return false;
                }
            }
        }
    }
    // `If_t<__is_reference(Ref), int*, char>`: the name of a trait has no declaration and is not an unknown one.
    if (subtree.kind == NodeKind::CallExpr && subtree.children.size() == 2 && subtree.children[0] && subtree.children[1]
        && subtree.children[0]->kind == NodeKind::NameRef && !subtree.children[0]->resolved_decl
        && !subtree.children[0]->is_dependent && subtree.children[0]->text.substr(0, 2) == "__")
        return args_are_concrete_at(*subtree.children[1], unresolved_is_concrete, unpinned_ok, active_aliases);
    for (const auto& c : subtree.children) {
        if (c && !args_are_concrete_at(*c, unresolved_is_concrete, unpinned_ok, active_aliases)) {
            return false;
        }
    }
    return true;
}

bool args_are_concrete(const Node& subtree) {
    return args_are_concrete_at(subtree);
}

// Per-`instantiate_all` set of TemplateId nodes whose default-arg
// fill has already happened. Kept as a function-scope static set
// because we need the membership check to survive across the queue
// loop AND across subsequent `instantiate_all` passes (the chain
// loop in compiler.cpp calls us twice). Marking via a Node flag
// doesn't work — `deep_copy` would propagate the marker into
// substituted body subtrees, which would then incorrectly skip
// THEIR own default-arg fill (vector<int>'s allocator default).
// Node-pointer membership avoids that since deep_copy gives the
// copy a fresh address. CB-120.
// CB-215: NodeKeySet (composite ptr+serial) — the previous
// `unordered_set<const Node*>` was vulnerable to Apple's libmalloc
// address reuse. A TemplateId freed during one instantiation phase
// left a stale entry; a fresh TemplateId at the same address tested
// as "already default-filled" and skipped a legitimate mutation.
NodeKeySet& default_filled_tids() {
    static NodeKeySet s;
    return s;
}

// Gives the class template-ids in `n`, a default argument put in, the default arguments they leave
// out: `U = Pr<T>` of `S<int>` is `Pr<int, int>` where `Pr` has a default for its second parameter
// ([temp.arg]/4), and the key of `S<int>` says so from the start.
void complete_default_arguments(const Node& n, SymbolTable& st) {
    for (const auto& c : n.children) if (c) complete_default_arguments(*c, st);
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2 || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList || has_dependent(n)) return;
    const Node* const head = n.children[0].get();
    const Declaration* d = head->resolved_decl;
    if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
        d = head->children.back()->resolved_decl;
    if (!d || !d->is_template || d->kind != DeclKind::Type || !d->template_decl_node
        || d->template_decl_node->children.empty() || !d->template_decl_node->children[0]) return;
    const auto& params = d->template_decl_node->children[0]->children;
    const auto& args = n.children[1]->children;
    if (args.size() >= params.size()
        || std::any_of(params.begin(), params.end(), [](const NodePtr& p) { return !p || p->is_pack; })) return;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    build_mapping(*d->template_decl_node, n, mapping, packs, st);
}

namespace {

void mark_default_filled(const Node& n) {
    if (n.kind == NodeKind::TemplateId) {
        default_filled_tids().insert(NodeKey{&n});
    }
    for (const auto& c : n.children) {
        if (c) mark_default_filled(*c);
    }
}

}  // namespace

bool is_default_filled(const Node& n) {
    return default_filled_tids().count(NodeKey{&n}) > 0;
}

namespace {

// The same reduction, restricted to nodes in TEMPLATE-ARGUMENT
// position. Run over a freshly substituted instance body: a body
// spelling `Box<typename Trait<A>::type>` only gets `A → int`
// rewritten by `substitute`, leaving `Box<typename Trait<int>::type>`.
// That args-spelling keys the nested instance
// `Box<Trait<int>::type>` — a spelling no other site ever produces
// (the non-dependent form folds to `Box<int>` in
// `fold_variable_templates`), so the member's type never lowers and
// every use of it is a Placeholder.
//
// Deliberately NOT the whole-subtree `reduce_typename_member_aliases`:
// a qualified alias in ordinary type position (`typename
// vector<int>::iterator it;`) lowers fine as-is, and reducing it
// would rewrite instance bodies across std for no gain. Only the
// registry-key-bearing positions need the canonical spelling.
//
// Guarded by `args_are_concrete`: with a still-dependent argument the
// `select_specialization` call inside the reduction cannot pick the
// right specialisation, and the outer template's own instantiation
// will revisit this node with the substitution applied.
// #2033 — the TYPE operand slots of a non-type template argument's
// expression: `sizeof(T)` / `alignof(T)` (SizeofType / SizeofExpr —
// `sizeof(a)` with a type `a` parses as SizeofExpr) and a cast's target
// type (CastExpr / NamedCast child 0). A concrete alias-template id or
// `Head<args>::member` there is reduced with the SAME reducers
// `reduce_template_args_of` applies to a whole argument; nested
// template-argument lists are left to the caller's own walk.
//
// ONE-SIDED: the reducers pick a partial specialisation by matching
// the operand's arguments, and a non-type argument that is still an
// EXPRESSION (`__is_same(int, double)`, `N + 1`, `Tr<int>::value`) does
// not match a value pattern (`conditional<false, T, F>`), so the pick
// falls to the PRIMARY — a wrong type, silently (the same happens to a
// whole argument today; filed with this change). An operand whose
// value arguments are not ALL literals after the pipeline's own
// constant fold is therefore left as written: the argument then stays
// unfoldable, which is the loud `reject no-identity` it was before.
bool value_args_all_literal(const Node& n) {
    if (n.kind == NodeKind::TemplateArgList) {
        for (const auto& a : n.children) {
            if (!a) continue;
            switch (a->kind) {
                case NodeKind::IntegerLit:
                case NodeKind::BoolLit:
                case NodeKind::CharLit:
                case NodeKind::BuiltinType:
                case NodeKind::PointerType:
                case NodeKind::ReferenceType:
                case NodeKind::QualifiedType:
                case NodeKind::TemplateId:
                case NodeKind::PackExpansion:
                    break;
                case NodeKind::NameRef:
                case NodeKind::QualifiedName: {
                    // A name is a TYPE argument only when it is pinned
                    // to a type; an unpinned or value-pinned name may
                    // be an unfolded constant.
                    const Declaration* d = a->resolved_decl;
                    if (!d && a->kind == NodeKind::QualifiedName
                        && !a->children.empty() && a->children.back()) {
                        d = a->children.back()->resolved_decl;
                    }
                    if (!d || (d->kind != DeclKind::Type
                               && d->kind != DeclKind::TypeAlias)) {
                        return false;
                    }
                    break;
                }
                default:
                    return false;
            }
            if (a->kind == NodeKind::TemplateId && !a->children.empty()
                && a->children[0] && a->children[0]->resolved_decl
                && a->children[0]->resolved_decl->kind
                       == DeclKind::Variable) {
                return false;   // a variable template: a value
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && !value_args_all_literal(*c)) return false;
    }
    return true;
}

void reduce_type_operand_slot(NodePtr& slot, SymbolTable& st) {
    if (!slot) return;
    if (slot->kind != NodeKind::TemplateId
        && slot->kind != NodeKind::QualifiedName) {
        return;
    }
    semantics::fold_template_arg_constants(*slot, st);
    if (!value_args_all_literal(*slot)) return;
    NodePtr rep;
    if (slot->kind == NodeKind::TemplateId && args_are_concrete(*slot)) {
        rep = try_reduce_alias_template_id(*slot, st);
    } else if (slot->kind == NodeKind::QualifiedName
               && args_are_concrete(*slot)) {
        rep = try_reduce_qname_member(*slot, st);
    }
    if (rep) {
        rep->start_loc = slot->start_loc;
        rep->end_loc = slot->end_loc;
        slot = std::move(rep);
    }
}

void reduce_type_operands_in_nttp_expr(Node& e, SymbolTable& st) {
    // A nested template-id's own argument list is reached by the
    // caller's walk (`reduce_typename_member_aliases_in_template_args`
    // visits every TemplateArgList), so stop there.
    if (e.kind == NodeKind::TemplateArgList) return;
    switch (e.kind) {
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr:
            if (e.children.size() == 1) reduce_type_operand_slot(e.children[0], st);
            break;
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
            if (e.children.size() == 2) reduce_type_operand_slot(e.children[0], st);
            break;
        default:
            break;
    }
    for (auto& c : e.children) {
        if (c) reduce_type_operands_in_nttp_expr(*c, st);
    }
}

}  // namespace

void reduce_template_args_of(Node& n, SymbolTable& st) {
    // Intrinsic type-trait calls (`__is_convertible_to(From, To)`)
    // carry TYPE arguments in their ArgList — the same alias shapes
    // in the same "must match structurally" role, read by
    // fold_intrinsics' peels which don't know alias templates.
    // Restricted to `__`-prefixed callees so ordinary call args are
    // never rewritten (#494 concepts cluster).
    bool intrinsic_args = false;
    if (n.kind == NodeKind::CallExpr
        && n.children.size() >= 2
        && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef
        && n.children[0]->text.size() >= 2
        && n.children[0]->text[0] == '_'
        && n.children[0]->text[1] == '_'
        && n.children[1]
        && n.children[1]->kind == NodeKind::ArgList) {
        intrinsic_args = true;
    }
    if (n.kind != NodeKind::TemplateArgList && !intrinsic_args) return;
    Node& arg_holder = intrinsic_args ? *n.children[1] : n;
    // `R<A<int>::v, int>::type` read from the primary template because `A<int>::v`
    // is not a value yet: the argument stays as written for the fold that decides.
    auto put = [&](NodePtr& slot, NodePtr rep, long guesses) {
        if (!rep || undecided_alias_pick_count() != guesses) return;
        rep->start_loc = slot->start_loc;
        rep->end_loc = slot->end_loc;
        slot = std::move(rep);
    };
    for (auto& a : arg_holder.children) {
        if (!a) continue;
        // #2033 — a NON-TYPE argument written as an EXPRESSION
        // (`Mx<sizeof(a) == sizeof(B) ? 5 : 1, …>`, which is what the
        // pre-instantiation `fold_variable_templates` STEP leaves in a
        // PATTERN when it lifts a dependent `Rk<T, H>::value` whose
        // initializer names a class-scope alias or a defaulted
        // parameter: `sizeof(typename Id<T>::type)`, `sizeof(id_t<T>)`)
        // carries TYPES in its operands, and after substitution they
        // are the same `Trait<int>::type` / `alias_t<int>` shapes this
        // function reduces when they stand as a whole argument. The
        // argument's identity is its VALUE ([temp.type]/1), and both
        // the folder (`fold_template_arg_constants`) and the key
        // speller size a type from the AST alone (`sizeof_of_type_ast`
        // has no alias peel), so an unreduced operand left the value
        // unfoldable and the instance was REFUSED (`reject no-identity`)
        // — the direct use from a non-template context folds because
        // the STEP's own type-alias inlining reached it there. Same
        // reduction, one level down: the type OPERANDS of the
        // expression (sizeof / alignof, cast targets), nothing else.
        if (a->kind != NodeKind::TemplateId
            && a->kind != NodeKind::NameRef
            && a->kind != NodeKind::QualifiedName) {
            reduce_type_operands_in_nttp_expr(*a, st);
            continue;
        }
        // Alias-template TID in arg position
        // (`is_same_v<common_reference_t<X, Y>, Z>`): the spelling
        // hook reduces it for registry KEYS, but the var-template
        // fold matches specializations against the arg NODES —
        // reduce in place so both agree (#494 concepts cluster).
        if (a->kind == NodeKind::TemplateId && args_are_concrete(*a)) {
            const long guesses = undecided_alias_pick_count();
            put(a, try_reduce_alias_template_id(*a, st), guesses);
            continue;
        }
        // Plain NameRef naming an alias whose chain ends in a
        // `TID::member` shape (`using CR = common_reference<…>::type;
        // is_same_v<CR, …>`): same reduction, one indirection away.
        // NOT a spelling — this REWRITES the arg node the var-template
        // fold matches specializations against (#494), which the
        // engine's C-5a leg cannot do for it.
        if (a->kind == NodeKind::NameRef) {
            const long guesses = undecided_alias_pick_count();
            put(a, try_reduce_alias_nameref_arg(*a, st), guesses);
            continue;
        }
        if (a->kind != NodeKind::QualifiedName) continue;
        if (!args_are_concrete(*a)) continue;
        const long guesses = undecided_alias_pick_count();
        put(a, try_reduce_qname_member(*a, st), guesses);
    }
}

void reduce_typename_member_aliases_in_template_args(Node& n,
                                                     SymbolTable& st) {
    const semantics::RequirementParameters requirement(n);
    for (auto& c : n.children) {
        if (!c) continue;
        reduce_typename_member_aliases_in_template_args(*c, st);
    }
    reduce_template_args_of(n, st);
}

bool build_mapping(const Node& template_decl, const Node& template_id,
                    SubstitutionMap& out, SubstitutionPackMap& out_packs,
                    SymbolTable& st) {
    if (template_decl.children.size() < 2) return false;
    if (template_id.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node& args = *template_id.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;

    // Locate the (at most one) pack template-param. Pack position
    // may be anywhere (head, middle, tail). Multiple packs in the
    // same list are ill-formed.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (params.children[i]->is_pack) {
            if (pack_idx != SIZE_MAX) return false;
            pack_idx = i;
        }
    }
    const std::size_t head_count =
        (pack_idx == SIZE_MAX) ? params.children.size() : pack_idx;
    const std::size_t tail_count =
        (pack_idx == SIZE_MAX) ? 0
                                 : (params.children.size() - pack_idx - 1);
    if (pack_idx == SIZE_MAX) {
        // Short arg-lists are accepted when the missing tail params
        // all carry defaults (`vector<int>` against `template<class
        // T, class A = allocator<T>>`). The default expressions get
        // substituted with the head bindings built below and stored
        // back into the same TemplateArgList so downstream passes
        // see the full arg list.
        if (args.children.size() > params.children.size()) return false;
    } else {
        // A trailing pack can be empty after completing the defaulted
        // prefix. A non-trailing pack still requires its fixed tail.
        if (tail_count && args.children.size() < head_count + tail_count) return false;
    }

    // Which child of a parameter is its name and which its default is
    // ONE rule, `ast_helpers::template_param_name_node` /
    // `template_param_default` — including the UNNAMED shape
    // `template<class A, class = void>`, whose second parameter is
    // [BuiltinType(void)]: the default alone, no NameRef. The name is
    // null for an unnamed parameter — the substitution path skips it
    // (nothing to bind in the SubstitutionMap, the default just gets
    // carried through into the canonical TemplateArgList).
    using ast_helpers::template_param_default;
    using ast_helpers::template_param_name_node;

    // Head positions.
    const std::size_t bound_head = std::min(head_count, args.children.size());
    // #1496 — decided here, answered at the very end: the default
    // fill below still runs (its in-place append to the use site is
    // what every later scan of this TemplateId relies on, CB-120), but
    // no caller gets a mapping that binds the current, still-dependent
    // specialisation under its bare name.
    bool binds_dependent_injected_name = false;
    for (std::size_t i = 0; i < bound_head; ++i) {
        if (is_dependent_injected_class_name_arg(*params.children[i],
                                                 args.children[i].get())) {
            binds_dependent_injected_name = true;
        }
        const Node* name_node = template_param_name_node(*params.children[i]);
        if (!name_node) {
            // CB-183 — Unnamed primary param
            // (`template<class> class function;`). Bind the arg
            // under a synthetic per-position key so spell_canonical
            // and synth_template_id can recover it when iterating
            // the primary's params. Without this the canonical name
            // collapses to `function<>` and every spec of a
            // body-less primary instantiates as the same empty
            // class.
            std::string syn = "__cpplet_unnamed_t_";
            syn += std::to_string(i);
            out[st.intern(syn)] = args.children[i].get();
            continue;
        }
        if (name_node->kind != NodeKind::NameRef) return false;
        // #2605 r3 — [temp.arg.nontype]/1, [expr.const]/10: a floating
        // argument is never a converted constant expression of an
        // INTEGRAL type. No mapping, so no instance: the template-id
        // stays without a target (loud), never `N` = the truncated value
        // (`ai<2.5 * 2>` silently 5). The ranker refuses the same
        // candidate (overload_signature.cpp `rank_template_candidate`), so another
        // overload can take the argument.
        if (args.children[i] && semantics::nttp_parameter_int_kind(*params.children[i])
            && (args.children[i]->kind == NodeKind::FloatLit
                || semantics::fold_floating_constant(*args.children[i], st.target_info())))
            return false;
        out[name_node->text] = args.children[i].get();
    }
    // Fill missing fixed-prefix arguments, including before an empty
    // trailing pack, through the shared default-argument core (#2166).
    // The default may reference earlier params (`allocator<T>` after T
    // bound), so each fill runs through `substitute` with the mapping
    // built so far. Substituted nodes are appended to the template-id's
    // TemplateArgList so subsequent passes (lower, canonicalize) see
    // the full arg list. The TemplateId is the source AST node, so we
    // intentionally const_cast to mutate the children vector.
    //
    // Idempotency: subsequent `instantiate_all` passes can re-queue
    // the SAME template_id node (root scan walks the now-filled
    // outer args and re-discovers nested TIDs). On a re-visit the
    // mutation block must NOT add the SAME defaults again — that
    // would chain-fill nested TIDs' nested defaults, drifting the
    // canonical away from the registered instance name and turning
    // `c.empty()` on a `W<int>` member into "non-class type" at
    // lowering. We mark the TemplateId via `is_destructor_name`
    // (currently unused on TemplateId nodes) after the first fill;
    // re-entries detect the marker and skip the mutation. CB-120.
    if (tail_count == 0 && bound_head < head_count
        && !is_default_filled(template_id)) {
        Node& mut_args =
            const_cast<Node&>(*template_id.children[1]);
        for (std::size_t i = bound_head; i < head_count; ++i) {
            const Node* name_node = template_param_name_node(*params.children[i]);
            const Node* defv = template_param_default(*params.children[i]);
            if (!defv) return false;
            // #1375 — the shared core (semantics/default_args.h): the
            // default is substituted with the bindings built so far
            // ([temp.param]/15) and the result is OWNED by the caller.
            // Here the home is the use-site TemplateArgList below; on
            // the fold path (fold_variable_templates.cpp) it is the
            // caller's `owned_defaults`. A failed substitution is a
            // failed mapping on this path.
            // #3262 — `class V = T` of a member template of `Out<T>` is the
            // argument of the class the template-id names it through: the
            // appended `T` would mean nothing at the use.
            NodePtr in_class;
            const Declaration* member =
                st.primary_for_template_decl(&template_decl);
            const bool in_a_class = member && member->owning_scope
                && member->owning_scope->kind == ScopeKind::Class;
            if (in_a_class) {
                in_class = tree_in_enclosing_class(
                    *defv, *template_id.children[0], *member, template_decl, st);
                // `Out<T>::M<char>` in a template: each instance fills it.
                if (in_class && has_dependent(*in_class)) return false;
            }
            NodePtr filled =
                fill_default_arg(in_class ? *in_class : *defv, out, &out_packs,
                                 template_id, st.target_info());
            if (!filled) return false;
            // `bool = (sizeof(T) > 1)` as the `true` a written one is by now:
            // the path `Out<int>::M<char, …>` is looked up with values.
            if (in_a_class
                && params.children[i]->kind == NodeKind::TemplateNonTypeParam) {
                if (NodePtr value = semantics::fold_template_arg(
                        *filled, st.target_info())) {
                    filled = std::move(value);
                }
            }
            // Reduce any `typename TID::member` shapes the default
            // spelling carried in. Sibling-referencing defaults like
            // `Compare = less<typename Container::value_type>` only
            // get Container rewritten by `substitute`; the qualified-
            // name `typename vector<int>::value_type` then has to be
            // resolved against vector<int>'s class body so the
            // canonical name lookup against the registered `less<int>`
            // matches. CB-74.
            const long guesses = undecided_alias_pick_count();
            NodePtr written = semantics::calls_in_a_template_argument(*filled) ? deep_copy(*filled) : nullptr;
            reduce_typename_member_aliases(*filled, st);
            if (NodePtr again = try_reduce_qname_member(*filled, st)) {
                filled = std::move(again);
            }
            // `class U = cond<(f(K) > 3), int, char>::type` without a value for `f(4)`: no guess is filed.
            // The argument stays as the default wrote it, and the request waits as one written so does.
            const bool waits = written && undecided_alias_pick_count() != guesses;
            if (waits) filled = std::move(written);
            // `U = Fst<const T>` is the type the alias template names: the
            // class is keyed `S<int, const int>`, and a lookup through an alias
            // of `S<T>` finds it by the arguments written here.
            if (filled->kind == NodeKind::TemplateId) {
                const long undecided = g_undecided_alias_picks;
                NodePtr named = try_reduce_alias_template_id(*filled, st);
                if (named && g_undecided_alias_picks == undecided) filled = std::move(named);
            }
            complete_default_arguments(*filled, st);
            // Mark the appended subtree's TemplateIds as
            // "already-default-filled" so a subsequent
            // `instantiate_all` root scan that re-discovers them
            // through the outer use-site args skips its own
            // build_mapping mutation. Without this skip, W<int>'s
            // recorded args drift from `[int, vector<int>]` to
            // `[int, vector<int, allocator<int>>]` between
            // instantiate passes, breaking the canonical match
            // against the registered `W<int, vector<int>>`
            // instance. CB-120.
            mark_default_filled(*filled);
            // Record the appended arg's ROOT node directly so the
            // strip-defaults canonicaliser (lower_type, CB-167) can
            // recognise it even when the default isn't a TemplateId
            // (mark_default_filled only marks TIDs). The set's existing
            // consumers (the build_mapping skip-guard at lines 479/524)
            // only ever query the PARENT TemplateId, so adding leaf arg
            // nodes here is inert for them.
            if (!waits) default_filled_tids().insert(NodeKey{filled.get()});
            // CB-201 (a) — also set the Node-level flag so the mark
            // survives the deep_copy that substitute() performs when
            // it splices an outer-use-site TID into a substituted body.
            // The pointer-set above keys on Node address and is
            // intentionally NOT propagated through deep_copy (CB-120 —
            // the TID-level skip marker must stay per-Node so each
            // substituted body's TID still goes through build_mapping
            // to fill its OWN defaults). The flag carries the
            // per-arg "this came from a default" signal alongside.
            filled->is_default_filled_arg = !waits;
            mut_args.children.push_back(std::move(filled));
            mut_args.live_ticket_.edited();   // #3296
            // Unnamed param — nothing to bind in the
            // SubstitutionMap, but the synthesised arg still
            // contributes to the canonical TemplateArgList.
            if (name_node && name_node->kind == NodeKind::NameRef) {
                out[name_node->text] =
                    mut_args.children.back().get();
            }
        }
        default_filled_tids().insert(NodeKey{&template_id});
    } else if (tail_count == 0 && bound_head < head_count
               && is_default_filled(template_id)) {
        // Re-visit: defaults were already filled and live in args.
        // Bind the trailing mapping slots from the already-present
        // args so spell_canonical / substitute(body) still get a
        // complete mapping.
        const Node& mut_args = *template_id.children[1];
        for (std::size_t i = bound_head;
             i < head_count
                 && i < mut_args.children.size(); ++i) {
            const Node* name_node = template_param_name_node(*params.children[i]);
            if (name_node && name_node->kind == NodeKind::NameRef
                && mut_args.children[i]) {
                out[name_node->text] = mut_args.children[i].get();
            }
        }
    }
    // Tail positions: last `tail_count` params bind to last
    // `tail_count` args.
    if (tail_count > 0) {
        const std::size_t tail_arg_base =
            args.children.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            const Node* name_node =
                template_param_name_node(*params.children[pack_idx + 1 + k]);
            if (!name_node) continue;
            if (name_node->kind != NodeKind::NameRef) return false;
            if (is_dependent_injected_class_name_arg(
                    *params.children[pack_idx + 1 + k],
                    args.children[tail_arg_base + k].get())) {
                binds_dependent_injected_name = true;
            }
            out[name_node->text] = args.children[tail_arg_base + k].get();
        }
    }
    // Pack absorbs the middle.
    if (pack_idx != SIZE_MAX) {
        const Node* name_node = template_param_name_node(*params.children[pack_idx]);
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        auto& pack_list = out_packs[name_node->text];
        const std::size_t pack_end =
            args.children.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            if (is_dependent_injected_class_name_arg(
                    *params.children[pack_idx], args.children[i].get())) {
                binds_dependent_injected_name = true;
            }
            pack_list.push_back(args.children[i].get());
        }
    }
    return !binds_dependent_injected_name;
}

// Synthesize a `TemplateId(NameRef(template-name), TemplateArgList(deduced-args))`
// node from a successful deduction.  The new node's children own
// deep-copies of the deduced types; the template name is taken from
// the wrapped declaration's NameRef (start_loc inherited so the
// canonical-spelling helper's source-location heuristic stays sane).
// Pretty-print an OperatorName as `operator+`, `operator()` etc.
// Mirrors the table in scope_builder.cpp; kept local so the
// canonical-name builder doesn't pull in scope_builder.
std::string spell_operator_name(const Node& op) {
    if (op.keyword_id == KeywordId::New)   // #2300 T7d-2b review r1 B2
        return op.punct_id == PunctuatorId::LeftBracket ? "operator new[]" : "operator new";
    if (op.keyword_id == KeywordId::Delete)
        return op.punct_id == PunctuatorId::LeftBracket ? "operator delete[]"
                                                        : "operator delete";
    if (op.keyword_id == KeywordId::CoAwait) return "operator co_await";  // #775
    // #1223 r2 — a conversion-function TEMPLATE is named by its target,
    // through THE conversion-name speller: `template<class U> operator
    // U()` and `template<class U> operator U*()` are two templates, and
    // the bare `operator` this used to fall through to (no punct_id)
    // filed both instances for `int` under ONE key `operator<int>`.
    if (const Node* cv = conv_target_of_operator_name(op)) {
        std::string conv = "operator ";
        if (spell_conversion_target(*cv, conv)) return conv;
    }
    std::string out = "operator";
    switch (op.punct_id) {
        case PunctuatorId::LeftParen:   return out + "()";
        case PunctuatorId::LeftBracket: return out + "[]";
        case PunctuatorId::Plus:        return out + "+";
        case PunctuatorId::Minus:       return out + "-";
        case PunctuatorId::Star:        return out + "*";
        case PunctuatorId::Slash:       return out + "/";
        case PunctuatorId::Percent:     return out + "%";
        case PunctuatorId::Amp:         return out + "&";
        case PunctuatorId::Pipe:        return out + "|";
        case PunctuatorId::Caret:       return out + "^";
        case PunctuatorId::Tilde:       return out + "~";
        case PunctuatorId::LogicalNot:  return out + "!";
        case PunctuatorId::Assign:      return out + "=";
        case PunctuatorId::Less:        return out + "<";
        case PunctuatorId::Greater:     return out + ">";
        case PunctuatorId::Equal:       return out + "==";
        case PunctuatorId::NotEqual:    return out + "!=";
        case PunctuatorId::LessEqual:   return out + "<=";
        case PunctuatorId::GreaterEqual:return out + ">=";
        case PunctuatorId::LogicalAnd:  return out + "&&";
        case PunctuatorId::LogicalOr:   return out + "||";
        case PunctuatorId::LeftShift:   return out + "<<";
        case PunctuatorId::RightShift:  return out + ">>";
        case PunctuatorId::Arrow:       return out + "->";
        case PunctuatorId::PlusPlus:    return out + "++";
        case PunctuatorId::MinusMinus:  return out + "--";
        case PunctuatorId::Comma:       return out + ",";
        default: return out;
    }
}

// Fast-path canonical-name spelling: writes `Name<arg, arg, ...>` to
// `out` by walking `template_decl`'s TemplateParamList and looking
// each param up in `mapping` / `pack_mapping`, calling the existing
// `spell` on the mapped value directly. Avoids allocating any Node
// (no `deep_copy` of the args, no synthesised tree) — pays only the
// existing per-arg `spell()` cost.
//
// Returns false on the same shapes that `synth_template_id` would
// return null for (missing mapping for a non-pack param,
// unsubstitutable unnamed default). Callers should fall back to the
// full `synth_template_id` + `spell` path when this returns false.
//
// Used for CB-83 — the dominant cost during heavy-template tests
// (chrono / ratio) is the per-call canonical-key computation. Cache
// hits in the registry don't need the full Node tree, only the
// canonical text; this skips the allocations on those hits.
// #1228: `noid`, when supplied, distinguishes the two ways this can
// return false. A SHAPE bail (missing mapping, unsubstitutable unnamed
// default) leaves `noid->hit` clear and the caller falls back to
// `synth_template_id`; an UNSPELLABLE argument sets it, and there is no
// slow path to fall back to — the key would be the forbidden `<expr>`
// either way, so the caller must refuse the request instead.
bool spell_canonical(const Node& template_decl,
                      const SubstitutionMap& mapping,
                      SymbolTable& st,
                      const SubstitutionPackMap& pack_mapping,
                      std::string& out,
                      NoIdentityArg* noid) {
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return false;
    const Node& wrapped = *wrapped_p;
    const Node* tmpl_name_node = nullptr;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 2) {
            const Node& name_slot = *wrapped.children[1];
            if (name_slot.kind == NodeKind::NameRef
                || name_slot.kind == NodeKind::OperatorName) {
                tmpl_name_node = &name_slot;
            }
        }
    } else if (wrapped.kind == NodeKind::ClassDecl) {
        tmpl_name_node = class_template_name_node(wrapped);
    } else if (wrapped.kind == NodeKind::CtorDef
               || wrapped.kind == NodeKind::CtorDecl) {
        if (!wrapped.children.empty()
            && wrapped.children[0]->kind == NodeKind::NameRef) {
            tmpl_name_node = wrapped.children[0].get();
        }
    }
    if (!tmpl_name_node) return false;
    // #1347 — the KEY's own head carries the primary's declaring
    // NAMESPACE. Without it `namespace a { template <class T> struct
    // Tr; }` and a `b` twin both file `Tr<char>`: one body, one set of
    // statics, and the second namespace's members are those of
    // whichever was requested first (the key half of #1319). The
    // prefix comes out of the SAME helper #989 / #1346 use for
    // arguments, so the inline / unnamed skip and the `$tuN::` TU
    // marker (#1026) are identical for heads and arguments. std is
    // qualified just like every other namespace (#2308/#2161).
    //
    // CLASS templates only, and only at NAMESPACE scope: a member
    // template's enclosing-class chain is prepended by the
    // `outer_class_inst` / `func_decl` block in `materialize_one`
    // (#1175), whose owner walk deliberately differs from
    // `spell_owner_class_prefix`, and a FUNCTION template's key is not
    // a type identity (`spell_owner_class_prefix`'s own #989 walk fires
    // only for a ClassDecl / EnumDecl, so heads and arguments decline
    // the same shapes).
    if (wrapped.kind == NodeKind::ClassDecl) {
        if (const Declaration* prim =
                st.primary_for_template_decl(&template_decl)) {
            canonical::spell_head_ns_prefix(*prim, out);
        }
    }
    if (tmpl_name_node->kind == NodeKind::OperatorName) {
        out += spell_operator_name(*tmpl_name_node);
    } else {
        out.append(tmpl_name_node->text.data(), tmpl_name_node->text.size());
    }
    out += '<';
    const Node& params = *template_decl.children[0];
    bool first = true;
    std::size_t param_index = 0;
    for (const auto& p : params.children) {
        // #3143 r2 — `T V`: the argument `T` is bound to (canonical_name.h
        // `spell_nttp_argument`).
        const Node* type_binding = nullptr;
        if (const std::size_t tj =
                canonical::nttp_param_type_index(p.get(), &params);
            tj != SIZE_MAX) {
            auto bit = mapping.find(
                ast_helpers::template_param_name(*params.children[tj]));
            if (bit != mapping.end()) type_binding = bit->second;
        }
        NodePtr reduced_binding;
        type_binding = reduced_type_binding(type_binding, st, reduced_binding);
        auto spell_argument = [&](const Node& arg) {
            if (canonical::spell_nttp_argument(arg, *p, out, st.target_info(),
                                               type_binding)) {
                return true;
            }
            const std::size_t pre = out.size();
            if (!spell_with_st(arg, out, st, noid)) return false;
            canonical::respell_enumerator_by_value(out, pre, p.get(),
                                                   type_binding,
                                                   st.target_info());
            return true;
        };
        const Node* name_node = ast_helpers::template_param_name_node(*p);
        const Node* unnamed_default =
            name_node ? nullptr : ast_helpers::template_param_default(*p);
        // An UNNAMED parameter's argument, when the use site WROTE one:
        // build_mapping binds every unnamed head position under the
        // synthetic `__cpplet_unnamed_t_<idx>` key (CB-183), defaulted
        // or not, so `X<long, char>` against `template<class, class =
        // void>` carries `char` there. Only an arg the fill loop
        // appended from the default (`is_default_filled_arg`) yields to
        // the default arm below — spelling the explicit arg's position
        // with the DEFAULT keyed `X<long, char>` as `X<long, void>`
        // (#1476 review, other bug 1).
        const Node* unnamed_written = nullptr;
        if (!name_node) {
            std::string syn = "__cpplet_unnamed_t_";
            syn += std::to_string(param_index);
            auto it = mapping.find(syn);
            if (it != mapping.end() && it->second
                && (!unnamed_default
                    || !it->second->is_default_filled_arg)) {
                unnamed_written = it->second;
            }
        }
        // CB-183 — Primary template with a NAMELESS parameter
        // (`template<class> class function;`). build_mapping binds
        // the arg under a synthetic per-position key
        // `__cpplet_unnamed_t_<idx>` so we can recover it here. The
        // canonical name then carries the actual arg ('function<int
        // (int)>') instead of collapsing to `function<>` and
        // colliding across instantiations / shadowing partial-spec
        // matching.
        if (!name_node && (unnamed_written || !unnamed_default)) {
            ++param_index;
            if (!unnamed_written) return false;
            if (!first) out += ", ";
            if (!spell_argument(*unnamed_written)) return false;
            first = false;
            continue;
        }
        ++param_index;
        if (p->is_pack && name_node) {
            auto pit = pack_mapping.find(name_node->text);
            if (pit == pack_mapping.end()) continue;
            for (const Node* elem : pit->second) {
                if (!first) out += ", ";
                if (!spell_argument(*elem)) return false;
                first = false;
            }
            continue;
        }
        if (name_node) {
            auto it = mapping.find(name_node->text);
            if (it == mapping.end()) return false;
            if (!first) out += ", ";
            if (!spell_argument(*it->second)) return false;
            first = false;
        } else {
            // Unnamed-default param: needs substitution. Bail to the
            // slow path so the existing `substitute` machinery
            // handles it.
            return false;
        }
    }
    out += '>';
    (void)st;
    return true;
}

}  // namespace instantiate_internal

const Node* reduced_type_binding(const Node* type_binding, SymbolTable& st,
                                 NodePtr& storage) {
    if (!type_binding) return nullptr;
    if (NodePtr r = alias_reduce_hook(st)(*type_binding)) {
        storage = std::move(r);
        return storage.get();
    }
    return type_binding;
}

bool spell_template_argument_for_key(const Node& arg, const Node* param,
                                     std::string& out, SymbolTable& st,
                                     const Node* type_binding) {
    NodePtr reduced_storage;
    type_binding = reduced_type_binding(type_binding, st, reduced_storage);
    const std::size_t pre = out.size();
    if (param
        && canonical::spell_nttp_argument(arg, *param, out, st.target_info(),
                                          type_binding)) {
        return true;
    }
    out.resize(pre);
    if (!spell_with_st(arg, out, st)) return false;
    canonical::respell_enumerator_by_value(out, pre, param, type_binding,
                                           st.target_info());
    return true;
}

// #854 / #1201 — THE predicate. "Would filing this request produce a
// registry key that still names an unbound template parameter?"
//
// It is deliberately PUBLIC and deliberately the only one: every site
// that RAISES an instantiation request asks it BEFORE asking, and
// `materialize_one` asks it again as an ASSERTION (a `true` there is
// an internal invariant violation, not a user error). Two predicates
// for one question is what let the #854 gate refuse silently, once per
// request, 75 701 times over the unit corpus alone — every one of them
// a call resolved inside an UNINSTANTIATED PRIMARY body, where the
// deduced mapping binds one of the primary's own parameters. Such a
// call has no answer yet: the per-instance resolve picks it again with
// concrete arguments, and materialising it now files a decoy under a
// key naming an unbound parameter, which no use site can ever find.
//
// See the #854 comment on `materialize_one` for the shape that
// motivated the gate and for what SCOPE 2's retirement measured.
bool request_key_is_dependent(const SubstitutionMap& mapping,
                              const SubstitutionPackMap& pack_mapping) {
    for (const auto& kv : mapping) {
        if (kv.second && !args_are_concrete(*kv.second)) return true;
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* elem : kv.second) {
            if (elem && !args_are_concrete(*elem)) return true;
        }
    }
    return false;
}

// #1066 / C-2 — the reduce hook is RE-ENTRANT and had no cycle cut.
// Every reducer below can hand back a tree whose own argument
// positions the canonical speller then spells THROUGH this same hook
// (canonical_name.cpp `spell_arg_via_hook`), so a CIRCULAR alias
// recurses until the stack dies: `using R = typename ct<R>::type;`
// reduces `R` to a shape containing `R`, which reduces again.
//
// Such an alias was not hypothetical. A function-template instance
// keyed on a dependent alias NAME (`lcm<R>` — the #854 SCOPE-2 "bare
// renaming" hatch, written when a dependent NameRef could only be a
// template PARAMETER and later also admitting a dependent alias)
// substituted `M -> R` into the very body that declares `R`, and the
// substituted alias named itself. #1201 retired SCOPE 2, so that
// decoy is no longer filed at all; refusing to loop on a circular
// alias stays this function's job, because the speller reaches the
// same shape from a key that IS fileable.
//
// The cut is `canonical::AliasExpansionGuard` — ONE mechanism shared
// with the speller's own peel, which is re-entrant for exactly the
// same reason. It is keyed on the alias DECLARATION and has no depth
// backstop on purpose (a silent depth cut would spell a bare alias
// name into a key, i.e. mint a decoy); the key is sufficient because
// every leg left below carries its own bound
// (`try_reduce_alias_template_id_impl` depth 8,
// `try_reduce_plain_alias_tid` through `peel_alias_target`'s bound,
// `try_reduce_decltype_arg` no alias chase). C-5a retired the one leg
// that recursed back into spelling, `try_reduce_alias_nameref`; that
// recursion now runs through the ONE engine's instance-member leg and
// is cut by the SAME rule as here — one re-entry key, no depth
// backstop, loud when it cuts — in `canonical::MemberExpansionGuard`,
// held at the top of `try_reduce_qname_member`. See canonical_name.h.
canonical::PreSpellHook alias_reduce_hook(SymbolTable& st) {
    return [&st](const Node& a) -> NodePtr {
        canonical::ReductionInProgress reducing;   // time6
        canonical::AliasExpansionGuard guard(a.resolved_decl);
        if (!guard.entered()) return nullptr;
        // Type intrinsics must reduce before specialization matching and
        // identity spelling, just like aliases and decltype (#2313).
        if (const Node* arg = semantics::underlying_type_intrinsic_arg(a)) {
            if (NodePtr r = semantics::underlying_type_for(*arg, st.target_info(), &st)) return r;
        }
        g_alias_tid_depth_cut = false;
        if (NodePtr r = try_reduce_alias_template_id(a, st)) return r;
        if (g_alias_tid_depth_cut) {
            // C-5 — the alias-template chain was cut by the depth
            // budget. Hand the speller a marker instead of letting it
            // fall back to the verbatim (decoy-minting) spelling.
            // Same per-alias distinctness rule as the peel cut: a
            // shared marker would file every over-budget chain under
            // ONE key (round-2 review). The node carries the alias's
            // own name; the speller adds the marker wrapper.
            canonical::note_spell_event();   // time6: not memoised
            static std::deque<std::string> markers;
            std::string m;
            canonical::spell_alias_depth_marker(a, m);
            markers.push_back(std::move(m));
            auto marker = std::make_unique<Node>();
            marker->kind = NodeKind::NameRef;
            marker->text = markers.back();
            marker->start_loc = a.start_loc;
            marker->end_loc = a.end_loc;
            return marker;
        }
        if (NodePtr r = try_reduce_decltype_arg(a, st)) return r;
        return try_reduce_plain_alias_tid(a, st);
    };
}

NodePtr collapsed_reference_argument(const Node& arg, SymbolTable& st, const Scope* scope) {
    if (arg.kind == NodeKind::PointerType && arg.children.size() == 1 && arg.children[0]
        && arg.children[0]->kind == NodeKind::QualifiedType) {
        NodePtr pointee = collapsed_reference_argument(*arg.children[0], st, scope);
        if (!pointee || pointee->kind != NodeKind::FunctionType) return nullptr;
        NodePtr out = deep_copy(arg);
        out->children[0] = std::move(pointee);
        return out;
    }
    // `G` with `using G = const F;`.
    if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName) {
        const Node* t = &arg;
        const Declaration* d = nullptr;
        for (int hop = 0; t && hop < 16 && (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName); ++hop) {
            d = t->kind == NodeKind::NameRef || t->resolved_decl || t->children.empty() || !t->children.back()
                ? t->resolved_decl : t->children.back()->resolved_decl;
            t = d && d->ast_node && !d->is_template ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        }
        return t && t->kind == NodeKind::QualifiedType ? collapsed_reference_argument(*t, st, d->owning_scope) : nullptr;
    }
    if (arg.kind != NodeKind::ReferenceType && arg.kind != NodeKind::QualifiedType) return nullptr;
    std::vector<NodePtr> held;
    const Node* function = nullptr;   // the function type that a cv in `arg` is written on
    // The reference that `t` names, through cv, which it drops ([dcl.ref]/1).
    const auto named_reference = [&](const Node* t) -> const Node* {
        bool cv = false;
        for (int hop = 0; t && hop < 16; ++hop) {
            cv = cv || t->kind == NodeKind::QualifiedType;
            t = ast_helpers::peel_cv(t);
            if (!t || t->kind == NodeKind::ReferenceType) return t;
            if (cv && t->kind == NodeKind::FunctionType) function = t;
            if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
                && t->kind != NodeKind::TemplateId && t->kind != NodeKind::DecltypeExpr) return nullptr;
            const Node* next = t->kind == NodeKind::DecltypeExpr ? t
                : peel_type_alias_chain(t, st, scope ? scope : &st.root(), st.instance_registry());
            if (!next || next == t) {
                NodePtr reduced = t->kind == NodeKind::QualifiedName && args_are_concrete(*t)
                    ? try_reduce_qname_member(*t, st) : nullptr;
                if (!reduced) reduced = alias_reduce_hook(st)(*t);
                if (!reduced) return nullptr;
                next = reduced.get();
                held.push_back(std::move(reduced));
            }
            t = next;
        }
        return nullptr;
    };
    const Node* to = &arg;
    bool rvalue = true;
    int references = 0;
    while (const Node* ref = named_reference(to)) {
        rvalue = rvalue && ref->punct_id == PunctuatorId::LogicalAnd;
        to = ref->children.empty() ? nullptr : ref->children[0].get();
        ++references;
    }
    const int written = arg.kind == NodeKind::ReferenceType ? 1 : 0;
    if (function) to = function;
    if ((references == written && !function) || !to || !args_are_concrete(*to)) return nullptr;
    if (references == 0) return deep_copy(*to);
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::ReferenceType;
    out->punct_id = rvalue ? PunctuatorId::LogicalAnd : PunctuatorId::Amp;
    out->start_loc = arg.start_loc;
    out->end_loc = arg.end_loc;
    out->children.push_back(deep_copy(*to));
    return out;
}

bool template_arg_is_default_filled(const Node& arg) {
    // The per-argument flag alone (`fill` sets it on every argument it
    // appends, and copies carry it), as `canonical::arg_is_default_filled`
    // reads it since A9. The pointer set of `is_default_filled` answers a
    // different question about a TemplateId: "its OWN list was completed".
    // Read as this one, `ratio<86400>` completed to `ratio<86400, 1>` was
    // taken for a defaulted argument of `duration<long, ratio<86400>>` and
    // stripped with it: the matcher then saw `hours` and `seconds` as one
    // type, `common_type<T, T>` tied with the specialisation for two
    // durations, and the lowering silently read the first argument.
    return arg.is_default_filled_arg;
}
