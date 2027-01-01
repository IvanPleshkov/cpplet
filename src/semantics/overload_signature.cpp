// Overload resolution: template candidates — a signature that substitution makes ill-formed (SFINAE),
// `rank_template_candidate`, and the instance of the one that was picked.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"
#include "semantics/constraint_values.h"

namespace overload_internal {
namespace {

// #847 — "does this explicit template argument unambiguously name a
// TYPE?" Used below to keep a type argument out of a NON-TYPE
// parameter slot (`get<E1>` must not bind `E1` to
// `template<size_t I>`).
//
// Deliberately ONE-SIDED: a name we cannot classify (still dependent,
// not yet resolved, an unresolved qualified path) answers false and
// the candidate stays viable exactly as it did before. Only a pin we
// can prove — a type-only syntactic shape, or a `resolved_decl` that
// really is a class / enum / alias / type template-parameter —
// rejects.
bool decl_is_type_like(const Declaration* d) {
    if (!d) return false;
    if (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias) {
        return true;
    }
    // A template parameter is a type only when its own declaration is
    // a `TemplateTypeParam`; `TemplateParam` covers NTTPs too, and an
    // NTTP name IS a legal non-type argument.
    return d->kind == DeclKind::TemplateParam && d->ast_node
        && d->ast_node->kind == NodeKind::TemplateTypeParam;
}

bool explicit_arg_names_type(const Node& arg) {
    switch (arg.kind) {
        // Type-only syntax: nothing spelled this way is a value.
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::QualifiedType:
        case NodeKind::FunctionType:
        case NodeKind::DecltypeExpr:
        case NodeKind::ConstrainedAutoType:
            return true;
        case NodeKind::NameRef:
            return decl_is_type_like(arg.resolved_decl);
        case NodeKind::QualifiedName: {
            if (arg.resolved_decl) return decl_is_type_like(arg.resolved_decl);
            // The pin often lands on the trailing segment instead of
            // the QualifiedName node itself.
            for (std::size_t i = arg.children.size(); i > 0; --i) {
                const Node* seg = arg.children[i - 1].get();
                if (seg) return decl_is_type_like(seg->resolved_decl);
            }
            return false;
        }
        case NodeKind::TemplateId: {
            // A class / alias template specialisation is a type; a
            // FUNCTION template-id (`&f<int>`) is a value, and its
            // head pins to a Function declaration.
            if (arg.children.empty() || !arg.children[0]) return false;
            return decl_is_type_like(arg.children[0]->resolved_decl);
        }
        default:
            return false;
    }
}

// Rank a template candidate against an arg vector via deduce + synth
// + standard rank ladder.
//
// On success returns a non-incompat rank and populates `out_mapping`
// (with backing storage in `out_storage`). On deduction failure or
// any post-substitution param-incompat returns kRankIncompat and the
// out-params are unspecified.
//
// The synth-and-rank approach: after deduction, for each param we
// substitute(param_type, mapping) → hypothetical concrete param-type,
// then call `conversion_rank` against the inferred arg-type. The
// hypothetical concrete signature lives only on the stack — we never
// register it in the symbol table.
// #742: unfold an alias-template id ONE step — `enable_if_t<X, int>`
// → the alias body `typename enable_if<X, int>::type` with the alias's
// own parameters bound positionally (defaults fill the tail). The
// registry-level reducer (`try_reduce_alias_template_id`) is the
// wrong tool here: it reduces all the way to the member's TYPE and
// returns null whenever the underlying class instance is not yet
// materialised — which at overload-ranking time is always. Null when
// the head is not an alias template or the arguments do not bind.
// The names of the body are looked up where the alias is written, and
// `definition_scope` gets that scope.
NodePtr unfold_alias_template_once(const Node& tid, SymbolTable& st,
                                   const Scope* scope,
                                   const Scope** definition_scope = nullptr) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d) {
        LookupRequest req;
        if (head.kind == NodeKind::NameRef) {
            req.path = {head.text};
        } else if (head.kind == NodeKind::QualifiedName) {
            for (const auto& c : head.children) {
                if (!c || c->kind != NodeKind::NameRef) return nullptr;
                req.path.push_back(c->text);
            }
        } else {
            return nullptr;
        }
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::TypeOnly;
        LookupResult res = lookup(st, req);
        for (const Declaration* c : res.candidates) {
            if (c && c->is_template && c->template_decl_node
                && (c->kind == DeclKind::Type
                    || c->kind == DeclKind::TypeAlias)) {
                const Node* w = template_wrapped_decl(*c->template_decl_node);
                if (w && w->kind == NodeKind::UsingAliasDecl) {
                    d = c;
                    break;
                }
            }
        }
    }
    // An alias template registers as `DeclKind::Type` (scope_builder
    // files typedef / using-alias under Type); the wrapped-node shape
    // below is the real discriminator.
    if (!d || (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias)
        || !d->is_template || !d->template_decl_node) {
        return nullptr;
    }
    const Node& tdecl = *d->template_decl_node;
    const Node* wrapped = template_wrapped_decl(tdecl);
    if (!wrapped || wrapped->kind != NodeKind::UsingAliasDecl
        || wrapped->children.size() < 2 || !wrapped->children[1]
        || tdecl.children.empty() || !tdecl.children[0]
        || tdecl.children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node& params = *tdecl.children[0];
    const Node& args = *tid.children[1];
    SubstitutionMap m;
    SubstitutionPackMap pm;
    std::vector<NodePtr> defaults;   // `class U = T`, of the arguments before it
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        const Node* tp = params.children[i].get();
        if (!tp) return nullptr;
        if (tp->is_pack) {
            // #2150 — a TRAILING type pack (`template<class T, class...
            // Ts> using sel_t = …`) binds every remaining argument, as
            // long as each is a concrete argument (an unexpanded
            // `Us...` would be a pack of unknown length).
            if (i + 1 != params.children.size()
                || tp->kind != NodeKind::TemplateTypeParam
                || tp->children.empty() || !tp->children[0]
                || tp->children[0]->kind != NodeKind::NameRef) {
                return nullptr;
            }
            std::vector<const Node*>& elems = pm[tp->children[0]->text];
            for (std::size_t k = i; k < args.children.size(); ++k) {
                const Node* a = args.children[k].get();
                if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
                elems.push_back(a);
            }
            break;
        }
        const Node* name = nullptr;
        const Node* dflt = nullptr;
        if (tp->kind == NodeKind::TemplateTypeParam) {
            if (!tp->children.empty() && tp->children[0]
                && tp->children[0]->kind == NodeKind::NameRef) {
                name = tp->children[0].get();
                if (tp->children.size() >= 2) dflt = tp->children[1].get();
            }
        } else if (tp->kind == NodeKind::TemplateNonTypeParam) {
            if (tp->children.size() >= 2 && tp->children[1]
                && tp->children[1]->kind == NodeKind::NameRef) {
                name = tp->children[1].get();
                if (tp->children.size() >= 3) dflt = tp->children[2].get();
            }
        }
        if (!name) return nullptr;
        const Node* value = i < args.children.size() ? args.children[i].get()
                                                     : dflt;
        if (!value) return nullptr;
        if (value == dflt) {
            defaults.push_back(std::move(substitute(*dflt, m, pm, st.target_info()).tree));
            if (!(value = defaults.back().get())) return nullptr;
        }
        m[name->text] = value;
    }
    // `int::type` for `typename T::type` is given as it is: the caller judges it.
    SubstitutionResult sub = substitute(*wrapped->children[1], m, pm, st.target_info());
    if (!sub.tree) return nullptr;
    if (d->owning_scope) bind_zero_arg_calls_at_definition(*sub.tree, d->owning_scope, st);
    if (definition_scope) *definition_scope = d->owning_scope;
    return std::move(sub.tree);
}

// #2138 — armed (depth counter) only while `used_template_default_prunes`
// probes a USED default template argument; see leg 1 below.
static thread_local int g_type_trait_default_probe = 0;
// Does `d` (a class template primary or specialisation) derive from
// anything? Read from both the semantic `bases` list and the class's own
// AST, because the former is not filled for every specialisation. A
// declaration whose AST is not a ClassDecl answers yes (unknown = may).
static bool class_has_any_base(const Declaration* d) {
    if (!d) return true;
    if (!d->bases.empty()) return true;
    const Node* n = d->ast_node;
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    if (!n || n->kind != NodeKind::ClassDecl) return true;
    for (const auto& c : n->children) {
        if (c && (c->kind == NodeKind::BaseSpec
                  || c->kind == NodeKind::BaseSpecList)) {
            return true;
        }
    }
    return false;
}

// A specialisation-pattern argument `select_specialization` is known to
// match: names, builtins, template-ids of such, and pointer / reference /
// cv wrappers of such, and (#2641) a bool or integer literal in a
// non-type position, compared by value (`nttp_value`). Function, array
// and member-pointer types and packs are not (the review's
// `Tr<R(*)(A...)>`, `Tr<T[N]>` fell to the primary).
static bool simple_spec_pattern(const Node& n, int depth) {
    if (depth > 8) return false;
    switch (n.kind) {
        case NodeKind::BoolLit:
        case NodeKind::IntegerLit:
            return true;
        case NodeKind::NameRef:
        case NodeKind::BuiltinType:
            return !n.is_pack;
        case NodeKind::QualifiedName:
        case NodeKind::TemplateArgList:
        case NodeKind::TemplateId:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
            for (const auto& c : n.children) {
                if (!c || !simple_spec_pattern(*c, depth + 1)) return false;
            }
            return true;
        default:
            return false;
    }
}

static bool verdict_keep_trait(bool dbg, const Node* leaf) {
    if (dbg) {
        std::fprintf(stderr, "sfinae-probe   type-trait leg: a base or an "
                     "unhandled pattern may supply ::%s: keep\n",
                     std::string(leaf->text).c_str());
    }
    return false;
}

// What argument `k` of the template-id `id` has to be.
MemberWanted wanted_argument(const Node& id, std::size_t k) {
    const Node* head = id.children.empty() ? nullptr : id.children[0].get();
    if (head && !head->resolved_decl && head->kind == NodeKind::QualifiedName && !head->children.empty())
        head = head->children.back().get();
    const Declaration* const d = head ? head->resolved_decl : nullptr;
    return wanted_by_parameter(d ? ast_helpers::template_param_for_argument(d->template_decl_node, k) : nullptr);
}

// Is `d` (a class template primary or specialisation) DEFINED here, with
// a body whose members the scope builder filed? A declaration-only
// `template<> struct Tr<int>;` names an incomplete class, which this
// probe does not judge.
static bool class_is_defined(const Declaration* d) {
    if (!d) return false;
    const Node* n = d->ast_node;
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    if (!n || n->kind != NodeKind::ClassDecl) return false;
    for (const auto& c : n->children) {
        if (c && c->kind == NodeKind::ClassBody) return true;
    }
    return false;
}

// Recursion bound of the default-argument leg below: a default may name
// another class template-id whose own defaults are probed in turn.
static thread_local int g_concrete_tid_probe_depth = 0;
static thread_local long g_concrete_tid_probe_limits = 0;

// #2641 — [temp.deduct]/8: `Tmpl<args…>::leaf` in a signature, its
// arguments CONCRETE once the deduced ones are bound, names nothing when
//   (a) forming the template-id fails: a USED default template argument
//       of `Tmpl` is itself provably ill-formed under the arguments
//       before it (`prom2<S, S>` with `class T2 = typename prom_i<T>::
//       type` and no `prom_i<S>::type`) — the defaults are substituted
//       as part of naming the specialisation, in the immediate context;
//   (b) the class it names provably declares no `leaf`: THE pick (the
//       instantiator's own `select_specialization`) on the arguments,
//       defaults filled and substituted, selects the primary or a
//       specialisation whose body has no `leaf` and no base — whether
//       the member is missing from a specialisation the primary has it
//       in (`promote<T, false>`, `template<> struct promote<float> {}`),
//       or from the primary while only an unselected specialisation
//       supplies it (`traits<long>` with `traits<int>` alone), or the
//       selector is a defaulted non-type parameter (`if_int<T, R, bool
//       = __is_integral(T)>`);
//   (c) an argument as written is itself provably ill-formed.
// One-sided: only a positive proof prunes. Anything this leg cannot see
// completely answers "not proven" and the caller's older legs decide:
// a pack parameter or argument, a still-dependent argument, a
// specialisation declared through a qualified head (not listed), a
// specialisation pattern the pick is not known to match
// (`simple_spec_pattern`: no function / array / member-pointer type), an
// ambiguous or undecided pick, a selected class that is only declared or
// has any base. `*supplied`: the class picked declares `leaf`, which settles it
// the other way.
static bool concrete_template_id_names_nothing(
        const Node& tid, const Declaration& prim, std::string_view leaf,
        const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping,
        SymbolTable& st, const Scope* scope, bool dbg,
        const Node* param_list, bool* supplied, MemberWanted wanted = MemberWanted::Any) {
    if (g_concrete_tid_probe_depth > 8) {
        ++g_concrete_tid_probe_limits;
        return false;
    }
    struct DepthGuard {
        DepthGuard() { ++g_concrete_tid_probe_depth; }
        ~DepthGuard() { --g_concrete_tid_probe_depth; }
    } guard;
    // (c) — an ARGUMENT as written is provably ill-formed under the
    // caller's mapping (`en_if<tr<T>::value, int>::type` with no
    // `tr<char>::value`): the template-id names nothing. The same
    // question the TemplateId leg of `signature_type_prunes` asks of an
    // alias-template-id's arguments (#1763, #2135).
    if (tid.children.size() >= 2 && tid.children[1]
        && tid.children[1]->kind == NodeKind::TemplateArgList) {
        for (std::size_t k = 0; k < tid.children[1]->children.size(); ++k) {
            const auto& a = tid.children[1]->children[k];
            // #3042 — with the signature's own parameter list: an
            // argument `decltype(c.size())` names the function's
            // parameter `c`, which the caller's scope does not see (a
            // caller's local `c` answered instead, and the call lost its
            // only candidate).
            if (a && a->kind != NodeKind::PackExpansion
                && signature_type_prunes(*a, mapping, pack_mapping, st,
                                         scope, param_list, wanted_argument(tid, k))) {
                if (dbg) {
                    std::fprintf(stderr, "sfinae-probe   an argument of %s "
                                 "is ill-formed: the template-id names "
                                 "nothing\n",
                                 std::string(prim.name).c_str());
                }
                return true;
            }
        }
    }
    const Node* tdecl = prim.template_decl_node;
    if (!tdecl || tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.empty() || !tdecl->children[0]
        || tdecl->children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const Node& params = *tdecl->children[0];
    // Does the class that `d` declares, without a base, have what is wanted? Undecided for others.
    const auto declares = [&](const Declaration& d) {
        const Scope* const body = class_is_defined(&d) && !class_has_any_base(&d) ? class_scope_of(d) : nullptr;
        if (!body || body->kind != ScopeKind::Class) return MemberAnswer::Undecided;
        const auto* const hit = body->find_direct(leaf);
        return !hit || hit->empty() ? MemberAnswer::No : members_are_wanted(*hit, wanted, /*with_arguments=*/false);
    };
    const auto usable = [&] { return !g_substitution_scope || !st.may_be_inaccessible(leaf); };
    for (const auto& tp : params.children) {
        if (!tp) return false;
        if (!tp->is_pack) continue;
        // `common_comparison_category<Ts...>::type`: whichever class is chosen, it has the member.
        const auto& specs = st.specializations_of(&prim);
        *supplied = !prim.associated_constraints() && usable() && st.qualified_specializations_named(prim.name).empty()
            && tid.children[1]->children.size() + 1 >= params.children.size()
            && declares(prim) == MemberAnswer::Yes
            && std::all_of(specs.begin(), specs.end(),
                           [&](const Declaration* d) { return d && declares(*d) == MemberAnswer::Yes; });
        return false;
    }
    SubstitutionResult sub = substitute(tid, mapping, pack_mapping, st.target_info());
    if (!sub.ok || !sub.tree || sub.tree->children.size() < 2
        || !sub.tree->children[1]
        || sub.tree->children[1]->kind != NodeKind::TemplateArgList
        || tree_has_dependent_name_ref(*sub.tree)) {
        return false;
    }
    const Node& args = *sub.tree->children[1];
    if (args.children.size() > params.children.size()) return false;
    const Scope* prim_scope = prim.owning_scope ? prim.owning_scope : scope;
    // Bind the primary's parameters to the arguments, left to right,
    // filling each missing one from its default substituted under the
    // bindings before it ([temp.arg]/9 — a default may name an earlier
    // parameter).
    SubstitutionMap prim_mapping;
    std::vector<NodePtr> storage;
    std::vector<const Node*> requested;
    for (std::size_t k = 0; k < params.children.size(); ++k) {
        const Node& tp = *params.children[k];
        const std::string_view name = ast_helpers::template_param_name(tp);
        const Node* value = nullptr;
        if (k < args.children.size()) {
            value = args.children[k].get();
            if (!value || value->kind == NodeKind::PackExpansion) return false;
        } else {
            const Node* dflt = ast_helpers::template_param_default(tp);
            if (!dflt) return false;
            // (a) — the default as WRITTEN under the bindings, the way
            // the signature's own arguments are judged (#2135).
            if (tp.kind == NodeKind::TemplateTypeParam
                && signature_type_prunes(*dflt, prim_mapping,
                                         SubstitutionPackMap{}, st,
                                         prim_scope, nullptr)) {
                if (dbg) {
                    std::fprintf(stderr, "sfinae-probe   default #%zu of %s "
                                 "is ill-formed: the template-id names "
                                 "nothing\n", k,
                                 std::string(prim.name).c_str());
                }
                return true;
            }
            SubstitutionResult sd = substitute(*dflt, prim_mapping,
                                               SubstitutionPackMap{},
                                               st.target_info());
            if (!sd.ok || !sd.tree || tree_has_dependent_name_ref(*sd.tree)) {
                return false;
            }
            value = sd.tree.get();
            storage.push_back(std::move(sd.tree));
        }
        requested.push_back(value);
        if (!name.empty()) prim_mapping[name] = value;
    }
    // (b) — the pick must see every specialisation, and each must be a
    // pattern it is known to match.
    if (!st.qualified_specializations_named(prim.name).empty()) return false;
    // #3139 — a specialisation one of whose arguments PROVABLY cannot
    // match the requested one by its shape alone (a reference pattern
    // against a builtin or pointer type, `X&&` against `int&`) is no
    // candidate whatever its other arguments are — an `enable_if_t<…>`
    // the pattern check below cannot read included.
    auto shape_mismatch = [&](const Node& sa) {
        for (std::size_t k = 0; k < sa.children.size() && k < requested.size(); ++k) {
            const Node* p = sa.children[k].get();
            const Node* r = requested[k];
            if (!p || !r) continue;
            while (r->kind == NodeKind::QualifiedType && !r->children.empty()
                   && r->children[0]) {
                r = r->children[0].get();
            }
            // A class-template pattern (`tuple<T...>`) against a builtin,
            // a pointer, a reference, or a class that is no template
            // specialisation at all.
            if (p->kind == NodeKind::TemplateId) {
                if (r->kind == NodeKind::BuiltinType || r->kind == NodeKind::PointerType
                    || r->kind == NodeKind::ReferenceType) {
                    return true;
                }
                // `tuple<T...>` against `pair<int, long>`.
                const auto class_template = [](const Node& id) {
                    const Node* name = id.children.empty() ? nullptr : id.children[0].get();
                    if (name && name->kind == NodeKind::QualifiedName && !name->children.empty()) name = name->children.back().get();
                    const Declaration* const d = name && name->kind == NodeKind::NameRef ? name->resolved_decl : nullptr;
                    return d && d->kind == DeclKind::Type && d->is_template ? d : nullptr;
                };
                if (r->kind == NodeKind::TemplateId) {
                    const Declaration* const pattern = class_template(*p);
                    const Declaration* const given = class_template(*r);
                    if (pattern && given && pattern != given && pattern->name != given->name) return true;
                }
                const Declaration* rd = r->kind == NodeKind::NameRef ? r->resolved_decl : nullptr;
                if (rd && rd->ast_node && rd->ast_node->kind == NodeKind::ClassDecl
                    && !rd->is_template && !rd->is_specialization
                    && r->text.find('<') == std::string_view::npos) {
                    return true;
                }
                continue;
            }
            if (p->kind != NodeKind::ReferenceType) continue;
            if (r->kind == NodeKind::BuiltinType || r->kind == NodeKind::PointerType)
                return true;
            // A name pinned to a class or an enumeration — never an
            // alias, which could still name a reference.
            const Node* head = r->kind == NodeKind::TemplateId && !r->children.empty()
                ? r->children[0].get() : r;
            if (head && head->kind == NodeKind::NameRef && head->resolved_decl
                && head->resolved_decl->ast_node
                && (head->resolved_decl->ast_node->kind == NodeKind::ClassDecl
                    || head->resolved_decl->ast_node->kind == NodeKind::EnumDecl)) {
                return true;
            }
            if (r->kind == NodeKind::ReferenceType
                && (p->punct_id == PunctuatorId::Amp
                    || p->punct_id == PunctuatorId::LogicalAnd)
                && (r->punct_id == PunctuatorId::Amp
                    || r->punct_id == PunctuatorId::LogicalAnd)
                && p->punct_id != r->punct_id) {
                return true;
            }
        }
        return false;
    };
    for (const Declaration* spec : st.specializations_of(&prim)) {
        const Node* sa = spec ? spec->specialization_args.get() : nullptr;
        if (!sa || sa->kind != NodeKind::TemplateArgList) return false;
        for (const auto& a : sa->children) {
            if (!a || !simple_spec_pattern(*a, 0)) {
                if (shape_mismatch(*sa)) break;
                return false;
            }
        }
    }
    SpecMatch sm = select_specialization(st, prim, requested);
    if (sm.ambiguous || sm.undecided) return false;
    const Declaration* chosen = sm.spec ? sm.spec : &prim;
    const MemberAnswer named = declares(*chosen);
    if (named == MemberAnswer::Undecided) return false;
    const bool missing = named == MemberAnswer::No;
    if (dbg) {
        std::fprintf(stderr, "sfinae-probe   concrete pick %s -> %s: %s\n",
                     std::string(prim.name).c_str(),
                     sm.spec ? "specialisation" : "primary",
                     missing ? "lacks" : "supplies");
    }
    *supplied = named == MemberAnswer::Yes && usable();
    return missing;
}

// #742: [temp.deduct]/8 — a substitution failure in the candidate's
// SIGNATURE (return type, parameter types, template-parameter types)
// REMOVES the candidate from the overload set, silently. The failure
// shape covered here is a qualified name whose member PROVABLY does not
// exist once the deduced arguments are bound:
//   typename enable_if<false, int>::type   (primary declares no `type`)
//   typename Plain::value_type             (concrete class, no member)
//   int::value_type                        (not a class at all)
// One-sided by construction: every shape the probe cannot introspect
// passes, so it can only ever drop a candidate that a conforming
// compiler drops too. The first leg is the former #606 gate, which
// used to run on NTTP types only.
static bool member_missing_in_declared_class(const Node& qn, const SubstitutionMap& mapping,
                                             const SubstitutionPackMap& pack_mapping, SymbolTable& st, const Scope* scope,
                                             const Node* param_list, MemberWanted wanted, bool* supplied) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() != 2) {
        return false;
    }
    const Node* qual = qn.children[0].get();
    const Node* leaf = qn.children[1].get();
    if (!qual || !leaf || leaf->kind != NodeKind::NameRef) return false;
    // CPPLET_DBG_SFINAE=1: one line per probe — what the qualifier is,
    // what the deduction bound it to, and the verdict.
    static const bool dbg = std::getenv("CPPLET_DBG_SFINAE") != nullptr;
    auto verdict = [&](const char* leg, const Node* bound, bool missing) {
        if (dbg) {
            std::fprintf(stderr,
                         "sfinae-probe %s ::%s qual=%d bound=%d -> %s\n", leg,
                         std::string(leaf->text).c_str(),
                         static_cast<int>(qual->kind),
                         bound ? static_cast<int>(bound->kind) : -1,
                         missing ? "PRUNE" : "keep");
        }
        return missing;
    };

    // Leg 1 — `Tmpl<A, …>::leaf` where the PRIMARY of `Tmpl` declares
    // no `leaf`: the member can only come from a specialisation, and
    // the leading argument is the selector (`enable_if<B, T>`).
    // Evaluate it through the constraint evaluator, which fails OPEN
    // on shapes it can't fold, so an unrecognised selector never
    // rejects.
    auto template_id_lacks_member = [&](const Node& tid) -> bool {
        if (tid.kind != NodeKind::TemplateId
            || tid.children.size() < 2 || !tid.children[0]
            || !tid.children[1]) return false;
        const Node& args_list = *tid.children[1];
        if (args_list.kind != NodeKind::TemplateArgList
            || args_list.children.empty()
            || !args_list.children[0]) return false;
        const Node* hn = tid.children[0].get();
        if (hn->kind == NodeKind::QualifiedName
            && !hn->children.empty() && hn->children.back()) {
            hn = hn->children.back().get();
        }
        if (!hn || hn->kind != NodeKind::NameRef) return false;
        const Declaration* prim = hn->resolved_decl;
        if (!prim) {
            // Qualified heads (`std::enable_if<…>`) resolve through the
            // concept-side resolver, which walks the qualifier path.
            prim = resolve_class_decl_for_concept(*tid.children[0], st,
                                                  scope);
        }
        if (!prim) {
            LookupRequest req;
            req.path = {hn->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::TypeOnly;
            LookupResult res = lookup(st, req);
            for (const Declaration* d : res.candidates) {
                if (d && d->kind == DeclKind::Type) { prim = d; break; }
            }
        }
        if (!prim || !prim->is_template || !prim->introduced_scope) {
            return false;
        }
        // The class body of `d` (a primary or a specialisation)
        // provably declares no `leaf`: its own bucket has none and no
        // base can supply one.
        auto class_provably_lacks_leaf = [&](const Declaration* d) -> bool {
            if (!d || !d->introduced_scope) return false;
            const Scope* member_scope = d->introduced_scope;
            if (member_scope->kind == ScopeKind::TemplateParams) {
                for (Scope* c : member_scope->children) {
                    if (c && c->kind == ScopeKind::Class) {
                        member_scope = c;
                        break;
                    }
                }
            }
            if (member_scope->kind != ScopeKind::Class) return false;
            const auto* hit = member_scope->find_direct(leaf->text);
            if (hit && !hit->empty()) return false;
            return !bases_may_hide_member(member_scope);
        };
        if (concrete_template_id_names_nothing(tid, *prim, leaf->text,
                                               mapping, pack_mapping, st,
                                               scope, dbg, param_list, supplied, wanted)) {
            return true;
        }
        // #3276 — the selector alone, `!W<T>::b::value`, is read below by an
        // evaluator that takes what it cannot read for true.
        if (*supplied) return false;
        if (!class_provably_lacks_leaf(prim)) return false;
        // #2150 r3 — `specializations_of` lists only specialisations
        // whose head is a bare TemplateId; one declared through a
        // QUALIFIED head (a member template's out-of-class partial
        // spec `template<class T> struct O::in<false, T> { … };`, a
        // namespace template's `template<> struct N::X<int>`) is not
        // in it. The list is then incomplete — nothing below is a
        // proof, unless every such specialisation of the same leaf
        // name (whichever template it belongs to — an
        // over-approximation) is written on the literal `true` in
        // position 0 and so cannot match the decided `false` below.
        bool unlisted_spec_may_match = false;
        for (const Node* sa : st.qualified_specializations_named(prim->name)) {
            const Node* p0 = (sa && !sa->children.empty())
                                 ? sa->children[0].get() : nullptr;
            while (p0 && p0->kind == NodeKind::ParenExpr
                   && p0->children.size() == 1) {
                p0 = p0->children[0].get();
            }
            if (!(p0 && p0->kind == NodeKind::BoolLit
                  && p0->keyword_id == KeywordId::True)) {
                unlisted_spec_may_match = true;
            }
        }
        if (unlisted_spec_may_match) {
            if (dbg) {
                std::fprintf(stderr, "sfinae-probe   a qualified "
                             "specialisation of %s may supply ::%s\n",
                             std::string(prim->name).c_str(),
                             std::string(leaf->text).c_str());
            }
            return false;
        }
        // No specialisation at all: nothing can supply the member,
        // whatever the arguments are (`Box2<int>::missing`) — not even
        // an unlisted one on `true` (that one waits for the selector).
        if (st.specializations_of(prim).empty()
            && st.qualified_specializations_named(prim->name).empty()) {
            if (dbg) {
                std::fprintf(stderr, "sfinae-probe   no-spec prim=%s is_template=%d\n",
                             std::string(prim->name).c_str(), (int)prim->is_template);
            }
            return true;
        }
        // #2138 — a trait whose arguments are all TYPES (`Tr<T>::type`
        // with `type` only in `template<> struct Tr<int>` or a partial
        // `Tr<T*>`) has no bool selector to decide: the pick below, on
        // the substituted arguments, is the whole proof. A PRUNE must be a
        // positive proof, so this leg is deliberately narrow:
        //   * only for a USED default template argument
        //     (`used_template_default_prunes` arms it) — return and
        //     parameter types keep the old selector-only proof;
        //   * the primary has (non-pack) type parameters only, so the
        //     pick never folds an NTTP expression;
        //   * no class it can select has a base (`bases_may_hide_member`
        //     does not see a specialisation's bases — `template<> struct
        //     Tr<int> : B {}` supplies B's `type`);
        //   * every specialisation pattern is one the matcher is known
        //     to handle (`simple_spec_pattern`): no function / array /
        //     member-pointer type, no pack.
        // Anything else KEEPS the candidate.
        bool all_type_params = g_type_trait_default_probe > 0
            && prim->template_decl_node
            && !prim->template_decl_node->children.empty()
            && prim->template_decl_node->children[0]
            && !class_has_any_base(prim);
        if (all_type_params) {
            for (const auto& tp : prim->template_decl_node->children[0]->children) {
                if (!tp || tp->kind != NodeKind::TemplateTypeParam || tp->is_pack) {
                    all_type_params = false;
                    break;
                }
            }
        }
        if (all_type_params) {
            for (const Declaration* spec : st.specializations_of(prim)) {
                const Node* sa = spec ? spec->specialization_args.get() : nullptr;
                if (!sa || sa->kind != NodeKind::TemplateArgList
                    || class_has_any_base(spec)) {
                    return verdict_keep_trait(dbg, leaf);
                }
                for (const auto& a : sa->children) {
                    if (!a || !simple_spec_pattern(*a, 0)) {
                        return verdict_keep_trait(dbg, leaf);
                    }
                }
            }
        }
        ConstraintResult cr;
        cr.satisfied = true;
        if (!all_type_params) {
            const Node* const heading = prim->template_decl_node && !prim->template_decl_node->children.empty()
                ? prim->template_decl_node->children[0].get() : nullptr;
            const Node* const first = heading && !heading->children.empty() ? heading->children[0].get() : nullptr;
            std::optional<semantics::NotingNoAtoms> no_condition;
            if (!first || first->kind != NodeKind::TemplateNonTypeParam || first->is_pack || first->children.empty() || !first->children[0]
                || first->children[0]->kind != NodeKind::BuiltinType || first->children[0]->keyword_id != KeywordId::Bool)
                no_condition.emplace();
            cr = evaluate_constraint(*args_list.children[0], mapping,
                                     pack_mapping, st, scope);
            if (cr.satisfied) return false;
        }
        // #2150 r2 — a DECIDED `false` leading argument proves the member
        // missing only when no class it can select supplies `leaf`.
        // The primary lacks it (above); a specialisation written on the
        // literal `true` in that position cannot match a `false` there
        // (the enable_if shape); any other specialisation — on `false`,
        // on a parameter (`B`), on a pack — MAY be the one selected, and
        // counts only when its own body provably lacks `leaf` too
        // (`pick<false, T, Ts...>` supplying `type` is no proof). The
        // evaluator's `satisfied` is fail-open, so only its `false` is
        // read, never its `true`.
        bool may_supply = false;
        for (const Declaration* spec : st.specializations_of(prim)) {
            const Node* sa = spec ? spec->specialization_args.get() : nullptr;
            const Node* p0 = (sa && sa->kind == NodeKind::TemplateArgList
                              && !sa->children.empty())
                                 ? sa->children[0].get() : nullptr;
            while (p0 && p0->kind == NodeKind::ParenExpr
                   && p0->children.size() == 1) {
                p0 = p0->children[0].get();
            }
            if (p0 && p0->kind == NodeKind::BoolLit
                && p0->keyword_id == KeywordId::True) {
                continue;                       // cannot match `false`
            }
            if (class_provably_lacks_leaf(spec)) continue;
            may_supply = true;
        }
        if (!may_supply) return true;
        // A specialisation that supplies `leaf` may match: ask THE pick
        // (`select_specialization`, the instantiator's own) on the
        // substituted arguments — every one concrete, none left to a
        // default (a default may name an earlier parameter). The class
        // `Tmpl<args>` names is then the one the instantiation would
        // build: a specialisation supplying `leaf` → present; the
        // primary (or a specialisation lacking it) → missing. Anything
        // the pick cannot be asked → keep.
        SubstitutionResult sub_tid = substitute(tid, mapping, pack_mapping, st.target_info());
        bool askable = sub_tid.ok && sub_tid.tree
            && !tree_has_dependent_name_ref(*sub_tid.tree)
            && sub_tid.tree->children.size() >= 2 && sub_tid.tree->children[1]
            && prim->template_decl_node
            && !prim->template_decl_node->children.empty()
            && prim->template_decl_node->children[0];
        if (askable) {
            std::size_t required = 0;
            for (const auto& tp : prim->template_decl_node->children[0]->children) {
                if (tp && !tp->is_pack) ++required;
            }
            for (const auto& a : sub_tid.tree->children[1]->children) {
                if (!a || a->kind == NodeKind::PackExpansion) askable = false;
            }
            if (sub_tid.tree->children[1]->children.size() < required) {
                askable = false;
            }
        }
        if (!askable) {
            if (dbg) {
                std::fprintf(stderr, "sfinae-probe   a specialisation that may "
                             "match supplies ::%s: selector undecided\n",
                             std::string(leaf->text).c_str());
            }
            return false;
        }
        std::vector<const Node*> requested;
        for (const auto& a : sub_tid.tree->children[1]->children) {
            requested.push_back(a.get());
        }
        // The leading argument is DECIDED false above: hand the pick
        // that value (`nttp_value` compares by value, so a `false`
        // reaches a specialisation written `0` too), not an expression
        // its own evaluation may not fold.
        const Node* tp0 =
            prim->template_decl_node->children[0]->children.empty()
                ? nullptr
                : prim->template_decl_node->children[0]->children[0].get();
        Node decided_false;
        if (tp0 && tp0->kind == NodeKind::TemplateNonTypeParam
            && !requested.empty()) {
            decided_false.kind = NodeKind::BoolLit;
            decided_false.keyword_id = KeywordId::False;
            decided_false.int_value = 0;
            decided_false.start_loc = tid.start_loc;
            decided_false.end_loc = tid.end_loc;
            requested[0] = &decided_false;
        }
        SpecMatch sm = select_specialization(st, *const_cast<Declaration*>(prim),
                                             requested);
        if (sm.ambiguous) return false;
        const bool missing = !sm.spec || class_provably_lacks_leaf(sm.spec);
        if (dbg) {
            std::fprintf(stderr, "sfinae-probe   pick -> %s: %s\n",
                         sm.spec ? "specialisation" : "primary",
                         missing ? "lacks" : "supplies");
        }
        return missing;
    };
    if (qual->kind == NodeKind::TemplateId) {
        return verdict("tid", nullptr, template_id_lacks_member(*qual));
    }

    // Leg 2 — `T::leaf` where `T` is a template parameter: look the
    // member up on what the deduction bound `T` to.
    // H2 (#1573) — or a qualifier ALREADY substituted to a non-class
    // type (`char::nope`: `used_template_default_prunes` and the
    // partial-spec viability check substitute first and probe with an
    // empty mapping) — the same `int::leaf` verdict as a bound one.
    const bool substituted_scalar = (
        qual->kind == NodeKind::BuiltinType
        || qual->kind == NodeKind::PointerType
        || qual->kind == NodeKind::ArrayType
        || qual->kind == NodeKind::MemberPointerType
        || qual->kind == NodeKind::QualifiedType
        || qual->kind == NodeKind::ReferenceType);
    if (qual->kind != NodeKind::NameRef && !substituted_scalar) return false;
    // A head that is not a template parameter of this candidate is
    // already concrete (the caller substituted first, or the source
    // spelled a concrete class): probe it as itself.
    auto it = qual->kind == NodeKind::NameRef ? mapping.find(qual->text)
                                              : mapping.end();
    const Node* bound = (it != mapping.end() && it->second) ? it->second
                                                             : qual;
    while (bound && bound->kind == NodeKind::QualifiedType && !bound->children.empty()) {
        bound = bound->children[0].get();
    }
    if (!bound) return false;
    switch (bound->kind) {
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::FunctionType:
        case NodeKind::MemberPointerType:
            // `int::leaf` — nothing that can hold a member.
            return verdict("scalar", bound, true);
        case NodeKind::TemplateId:
            return verdict("bound-tid", bound, template_id_lacks_member(*bound));
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            break;
        default:
            return verdict("other", bound, false);
    }
    if (const Declaration* const enumeration = enum_decl_of_type_node(bound, true, st, scope)) {
        const auto& in = enumeration->ast_node->children;
        return verdict("enum", bound, std::none_of(in.begin(), in.end(), [&](const NodePtr& c) {
            return c && c->kind == NodeKind::Enumerator && !c->children.empty() && c->children[0]
                && c->children[0]->text == leaf->text; }));
    }
    const Declaration* cls = resolve_class_decl_for_concept(*bound, st, scope);
    if (!cls || (cls->ast_node && ast_helpers::alias_target_of(*cls->ast_node))) {
        // `using A = typename Rb<Al<int>, B>::type;` names `Al<B>`, of which there may be no instance yet.
        const long undecided = undecided_alias_pick_count();
        const Node* const target = peel_type_alias_chain(bound, st, scope, st.instance_registry());
        NodePtr named = deep_copy(target ? *target : *bound);
        reduce_inferred_alias_ids(named, st);
        if (named && named->kind == NodeKind::TemplateId && undecided_alias_pick_count() == undecided)
            return verdict("alias", named.get(), template_id_lacks_member(*named));
    }
    if (!cls || cls->kind != DeclKind::Type || cls->is_template
        || !cls->introduced_scope) {
        return verdict("no-class", bound, false);
    }
    const Scope* member_scope = cls->introduced_scope;
    if (member_scope->kind != ScopeKind::Class) return verdict("no-scope", bound, false);
    const auto* hit = member_scope->find_direct(leaf->text);
    if (hit && !hit->empty()) return verdict("found", bound, false);
    return verdict("class", bound, !bases_may_hide_member(member_scope));
}
// An instance that exists tells; then what the template declares; then an instance made for it.
bool qualified_member_provably_missing(const Node& qn, const SubstitutionMap& mapping,
                                       const SubstitutionPackMap& pack_mapping, SymbolTable& st, const Scope* scope,
                                       const Node* param_list = nullptr, MemberWanted wanted = MemberWanted::Type) {
    SubstitutionResult name;
    if (qn.kind == NodeKind::QualifiedName
        || (qn.kind == NodeKind::TemplateId && !qn.children.empty() && qn.children[0]
            && qn.children[0]->kind == NodeKind::QualifiedName))
        name = substitute(qn, mapping, pack_mapping, st.target_info());
    const auto ask = [&](bool make_classes) {
        return name.ok && name.tree
            ? member_named(*name.tree, wanted, st, scope, g_substitution_scope, make_classes) : MemberAnswer::Undecided;
    };
    const MemberAnswer known = ask(false);
    if (known == MemberAnswer::Yes || known == MemberAnswer::No) return known == MemberAnswer::No;
    bool supplied = false;
    if (member_missing_in_declared_class(qn, mapping, pack_mapping, st, scope, param_list, wanted, &supplied)) return true;
    return !supplied && ask(true) == MemberAnswer::No;
}

// Walk a signature TYPE down through its wrappers (`const`, `*`, `&`,
// `[]`, `C::*`) to the qualified name at its core and ask the probe.
// A `decltype(...)` core is expression SFINAE and goes to
// `expression_well_formed` with the candidate's (substituted)
// parameter list, so an operand naming a parameter (`decltype(t.m)`)
// can be typed — `param_list` is the candidate's ParamList, null when
// the caller has none.
bool compound_type_cannot_be_formed(const Node& t, const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping, SymbolTable& st, const Scope* scope);

// `e`, the operand of a `decltype`, or a `sizeof` or `noexcept` of an expression, is ill-formed with
// the arguments substituted.
bool operand_ill_formed(const Node& e, const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping,
                        SymbolTable& st, const Scope* scope, const Node* param_list) {
    SubstitutionResult sub = substitute(e, mapping, pack_mapping, st.target_info());
    if (!sub.ok || !sub.tree || calls_against_typename(e, mapping, pack_mapping, st, scope)) return true;
    // The operand may name the function's own parameters
    // (`decltype(t.m)`); hand the oracle the substituted
    // parameter list so it can type them — exactly what the
    // trailing-decltype leg (#681) does. Without it the
    // oracle cannot type `t`, judges the access ill-formed,
    // and a VIABLE arm is dropped.
    SubstitutionResult subbed_params;
    if (param_list) subbed_params = substitute(*param_list, mapping, pack_mapping, st.target_info());
    return !expression_well_formed(*sub.tree, st, scope,
                                   param_list && subbed_params.ok ? subbed_params.tree.get() : nullptr,
                                   g_substitution_scope);
}

// #3139 — a template-id's NON-TYPE argument is an expression, and a type
// it names is substituted with it: `enable_if_t<is_convertible_v<T,
// inner_t<T>>>` (whose variable template the fold has already inlined to
// `__is_convertible(T, inner_t<T>)`), `enable_if_t<(sizeof(inner_t<T>) >
// 0)>`. A provably ill-formed type there makes the template-id ill-formed
// ([temp.deduct.general]/8) exactly as a type argument would — the
// signature oracle above never looked inside the expression, so a partial
// specialisation with that pattern was selected for `T = char` although
// `inner_t<char>` names nothing. Every template-id in the expression is
// asked of the same oracle; a requires-expression (its failing
// requirement is the value false, [expr.prim.req.general]/5) and a
// lambda body are not entered. `operands`: that of a `sizeof` or of a
// `noexcept` is judged too. At the top, an argument the oracle
// already reads as a type is left to it — except a qualified name, whose
// member the oracle asks about but not its qualifier's own arguments
// (`EI_t<box<inner_t<T>>::value>`).
bool expression_argument_type_prunes(const Node& e,
                                     const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping,
                                     SymbolTable& st, const Scope* scope,
                                     const Node* param_list, bool top, bool operands = true) {
    switch (e.kind) {
        case NodeKind::TemplateId:
            return !top && signature_type_prunes(e, mapping, pack_mapping, st,
                                                 scope, param_list, MemberWanted::Any);
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        case NodeKind::FunctionType:
            if (!top && compound_type_cannot_be_formed(e, mapping, pack_mapping, st, scope)) return true;
            [[fallthrough]];
        case NodeKind::QualifiedType:
            if (top) return false;
            break;
        case NodeKind::DecltypeExpr:
            return !top && signature_type_prunes(e, mapping, pack_mapping, st, scope, param_list);
        case NodeKind::QualifiedName:   // `__is_same(typename T::type, int)`
            if (!top && qualified_member_provably_missing(e, mapping, pack_mapping, st, scope, param_list,
                                                          stands_after_typename(e) ? MemberWanted::Type
                                                                                   : MemberWanted::Any)) return true;
            break;
        case NodeKind::SizeofExpr:   // `sizeof(T[2])`, read as an expression
            if (e.children.size() == 1 && e.children[0] && e.children[0]->kind == NodeKind::SubscriptExpr) {
                const NodePtr array = deep_copy(*e.children[0]);
                array->kind = NodeKind::ArrayType;
                if (compound_type_cannot_be_formed(*array, mapping, pack_mapping, st, scope)) return true;
            }
            if (operands && e.children.size() == 1 && e.children[0] && is_an_operation(*e.children[0]))
                return operand_ill_formed(*e.children[0], mapping, pack_mapping, st, scope, param_list);
            break;
        case NodeKind::NoexceptExpr:
            if (operands) return operand_ill_formed(e, mapping, pack_mapping, st, scope, param_list);
            break;
        case NodeKind::CallExpr:   // `X<R::size()>` where `size` needs an object
            if (operands && !e.children.empty() && e.children[0] && e.children[0]->kind == NodeKind::QualifiedName
                && operand_ill_formed(e, mapping, pack_mapping, st, scope, param_list)) return true;
            break;
        case NodeKind::RequiresExpr:
        case NodeKind::LambdaExpr:
        case NodeKind::PackExpansion:
            return false;
        default:
            break;
    }
    for (const auto& c : e.children) {
        if (c && expression_argument_type_prunes(*c, mapping, pack_mapping, st,
                                                 scope, param_list, false, operands)) {
            return true;
        }
    }
    return false;
}

// [temp.deduct.general]/11: `int[sizeof(T) == 4 ? 1 : -1]`, an array of a negative or zero
// number of elements, or of more than an object can have.
bool array_bound_not_positive(const Node& array, const SubstitutionMap& mapping,
                              const SubstitutionPackMap& pack_mapping, SymbolTable& st,
                              const Scope* scope) {
    if (array.children.size() < 2 || !array.children[1]) return false;
    SubstitutionResult sub =
        substitute(*array.children[1], mapping, pack_mapping, st.target_info());
    if (!sub.ok || !sub.tree || tree_has_dependent_name_ref(*sub.tree)) return false;
    const NodePtr bound = semantics::try_fold_constant(*sub.tree, st, scope);
    if (!bound) return false;
    if (bound->kind == NodeKind::BoolLit) return bound->keyword_id == KeywordId::False;
    // `sizeof(T) - 5` is an enormous number where it is less than zero.
    const target::TargetInfo& ti = st.target_info();
    const std::int64_t most = ti.int_rep(ti.ptrdiff_type).width_bits < 64 ? 0x7fffffff : INT64_MAX;
    return bound->kind == NodeKind::IntegerLit && (bound->int_value <= 0 || bound->int_value > most);
}

// The compound type `t` cannot be formed from the types its parts are substituted by
// ([temp.deduct.general]/11): a reference to `void`, a pointer to a reference, an array of
// `void`, references, functions or arrays without a bound, a pointer to a member of no class, a function that
// returns an array or a function or has a `void` parameter; a pointer or a reference to `int() const` ([dcl.fct]/8).
bool compound_type_cannot_be_formed(const Node& t, const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping, SymbolTable& st,
                                    const Scope* scope) {
    NodePtr owned;
    const auto part = [&](const Node* n) -> const Node* {
        if (!n) return nullptr;
        SubstitutionResult sub = substitute(*n, mapping, pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree || tree_has_dependent_name_ref(*sub.tree)) return nullptr;
        owned = std::move(sub.tree);
        const Node* v = owned.get();
        for (int hops = 0; v && hops < 16; ++hops) {
            while (v && v->kind == NodeKind::QualifiedType)
                v = v->children.empty() ? nullptr : v->children[0].get();
            if (v && v->kind == NodeKind::DecltypeExpr) {
                NodePtr denoted = infer_decltype_type(*v, st, scope, st.instance_registry());
                if (!denoted || denoted->kind == NodeKind::DecltypeExpr) return nullptr;
                owned = std::move(denoted);
                v = owned.get();
                continue;
            }
            if (!v || (v->kind != NodeKind::NameRef && v->kind != NodeKind::QualifiedName
                       && v->kind != NodeKind::TemplateId)) break;
            const Node* next = peel_type_alias_chain(v, st, scope, st.instance_registry());
            if (next == v && v->kind == NodeKind::TemplateId)   // of an alias template
                if (NodePtr unfolded = unfold_alias_template_once(*v, st, scope)) {
                    owned = std::move(unfolded);
                    next = owned.get();
                }
            if (next == v && v->kind == NodeKind::QualifiedName) {   // `typename H<int() const>::type`
                const long guesses = undecided_alias_pick_count();
                NodePtr type = reduce_member_alias_for_key(*v, st);
                if (undecided_alias_pick_count() != guesses) return nullptr;
                if (type) {
                    owned = std::move(type);
                    next = owned.get();
                }
            }
            if (!next || next == v) return nullptr;
            v = next;
        }
        return v;
    };
    const auto is_void = [](const Node* n) {
        return n && n->kind == NodeKind::BuiltinType && n->keyword_id == KeywordId::Void;
    };
    const auto is_function_of_an_object = [](const Node* n) {
        return n && n->kind == NodeKind::FunctionType
            && (n->keyword_id == KeywordId::Const || n->is_volatile_method || n->punct_id == PunctuatorId::Amp
                || n->punct_id == PunctuatorId::LogicalAnd);
    };
    if (t.children.empty()) return false;
    switch (t.kind) {
    case NodeKind::ReferenceType: {
        const Node* const p = part(t.children[0].get());
        return is_void(p) || is_function_of_an_object(p);
    }
    case NodeKind::PointerType: {
        const Node* const p = part(t.children[0].get());
        return p && (p->kind == NodeKind::ReferenceType || is_function_of_an_object(p));
    }
    case NodeKind::ArrayType: {
        const Node* const p = part(t.children[0].get());
        return p && (is_void(p) || p->kind == NodeKind::ReferenceType || p->kind == NodeKind::FunctionType
                     || (p->kind == NodeKind::ArrayType && (p->children.size() < 2 || !p->children[1])));
    }
    case NodeKind::MemberPointerType: {
        const Node* const p = t.children.size() > 1 ? part(t.children[1].get()) : nullptr;
        return p && (p->kind == NodeKind::BuiltinType || p->kind == NodeKind::PointerType
                     || p->kind == NodeKind::ReferenceType || p->kind == NodeKind::ArrayType
                     || p->kind == NodeKind::FunctionType);
    }
    case NodeKind::FunctionType: {
        const Node* const p = part(t.children[0].get());
        if (p && (p->kind == NodeKind::ArrayType || p->kind == NodeKind::FunctionType)) return true;
        const Node* const params = t.children.size() > 1 ? t.children[1].get() : nullptr;
        if (!params || params->kind != NodeKind::ParamList) return false;
        // `int(void)` has no parameters.
        if (params->children.size() < 2) return false;
        return std::any_of(params->children.begin(), params->children.end(), [&](const NodePtr& c) {
            return c && c->kind == NodeKind::ParamDecl && !c->is_pack && !c->children.empty()
                && is_void(part(c->children[0].get()));
        });
    }
    default:
        return false;
    }
}

// `T::m`, `T::a + T::b`: an operand of the constant expression `e` names no member that has a value.
bool constant_operand_missing(const Node& e, const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping,
                              SymbolTable& st, const Scope* scope, const Node* param_list, MemberWanted wanted) {
    switch (e.kind) {
    case NodeKind::QualifiedName:
        return qualified_member_provably_missing(e, mapping, pack_mapping, st, scope, param_list, wanted);
    case NodeKind::ParenExpr: case NodeKind::UnaryOp: case NodeKind::BinaryOp: case NodeKind::TernaryExpr: {
        // `sizeof(T) == 1 || T::f()`: the call may not be evaluated.
        const bool chooses = e.kind == NodeKind::TernaryExpr || e.punct_id == PunctuatorId::LogicalAnd
            || e.punct_id == PunctuatorId::LogicalOr;
        const std::function<bool(const Node&)> calls = [&](const Node& n) {
            return n.kind == NodeKind::CallExpr
                || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && calls(*c); }); };
        return !(e.kind == NodeKind::UnaryOp && e.punct_id == PunctuatorId::Amp)
            && std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) {
                   return c && !(chooses && calls(*c)) && constant_operand_missing(*c, mapping, pack_mapping, st, scope, param_list, wanted); });
    }
    case NodeKind::CallExpr: {   // `R::size()` of a member that needs an object, or that is not constexpr
        if (e.children.size() != 2 || !e.children[0] || e.children[0]->kind != NodeKind::QualifiedName) return false;
        const SubstitutionResult callee = substitute(*e.children[0], mapping, pack_mapping, st.target_info());
        if (!callee.ok || !callee.tree || callee.tree->children.size() != 2 || !callee.tree->children[0] || !callee.tree->children[1]
            || callee.tree->children[1]->kind != NodeKind::NameRef || tree_has_dependent_name_ref(*callee.tree->children[0])) return false;
        const Declaration* const cls = class_instance_for_type(*callee.tree->children[0], st, scope, st.instance_registry());
        if (!cls || cls->is_template) return false;
        const ClassMembers members = class_member_lookup(*cls, *callee.tree->children[1], st);
        return members.found && !members.unknown && !members.found->empty()
            && std::all_of(members.found->begin(), members.found->end(), [](const Declaration* f) {
                   return f && f->kind == DeclKind::Function && !f->is_template
                       && (!f->is_static_member || semantics::is_not_constexpr(*f)); });
    }
    default:
        return false;
    }
}

// The answers within one question that is asked from outside. A template-id is judged by its arguments
// as they are written, by the member that is looked up in it and by the type that an alias template
// stands for, which has the same arguments: each level of `iter_reference_t<I>` asks everything below
// it again.
struct SignatureAnswers {
    struct Answer {
        bool ill_formed;
        bool waits, guesses;   // for a class; on an alias that is not picked for sure
        SelectionCounts before, after;
    };
    std::unordered_map<std::string, Answer> known;
    bool open = false;
};
static thread_local SignatureAnswers g_signature_answers;

static std::string signature_question(const Node& t, const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping, const SymbolTable& st,
                                      const Scope* scope, const Node* param_list, MemberWanted wanted) {
    // The parts are written one behind the other into a buffer that keeps its size: a key has some kilobytes.
    static thread_local std::string parts;
    parts.clear();
    std::vector<std::pair<std::size_t, std::size_t>> bound;   // where each name with its arguments begins and ends
    for (const auto& [name, arg] : mapping) {
        const std::size_t from = parts.size();
        parts += name;
        parts += '=';
        if (arg) append_exact(*arg, parts);
        bound.push_back({from, parts.size()});
    }
    for (const auto& [name, args] : pack_mapping) {
        const std::size_t from = parts.size();
        parts += name;
        parts += "...";
        for (const Node* arg : args) {
            parts += ',';
            if (arg) append_exact(*arg, parts);
        }
        bound.push_back({from, parts.size()});
    }
    const std::size_t question = parts.size();
    append_exact(t, parts);
    parts += '|';
    if (param_list) append_exact(*param_list, parts);
    const InstanceRegistry* const made = st.instance_registry();
    for (const std::size_t part : {reinterpret_cast<std::size_t>(scope), reinterpret_cast<std::size_t>(g_substitution_scope),
                                   static_cast<std::size_t>(wanted), made ? made->entries().size() : 0,
                                   static_cast<std::size_t>(g_type_trait_default_probe > 0),
                                   static_cast<std::size_t>(g_ranker_proofs_only), static_cast<std::size_t>(g_record_unviable),
                                   static_cast<std::size_t>(selection_counts().proofs_on)}) {
        parts += '|';
        parts.append(reinterpret_cast<const char*>(&part), sizeof part);
    }
    const std::string_view all = parts;
    const auto text = [&](const std::pair<std::size_t, std::size_t>& b) { return all.substr(b.first, b.second - b.first); };
    std::sort(bound.begin(), bound.end(), [&](const auto& x, const auto& y) { return text(x) < text(y); });
    std::string key;
    key.reserve(parts.size() + bound.size());
    key += all.substr(question);
    for (const auto& b : bound) {
        key += '|';
        key += text(b);
    }
    return key;
}

static bool judge_signature_type(const Node& t, const SubstitutionMap& mapping,
                                 const SubstitutionPackMap& pack_mapping, SymbolTable& st,
                                 const Scope* scope, const Node* param_list, MemberWanted wanted);

}  // namespace

bool compound_type_cannot_be_formed(const Node& t, SymbolTable& st, const Scope* scope) {
    return compound_type_cannot_be_formed(t, SubstitutionMap{}, SubstitutionPackMap{}, st, scope);
}

bool signature_type_prunes(const Node& t,
                           const SubstitutionMap& mapping,
                           const SubstitutionPackMap& pack_mapping,
                           SymbolTable& st,
                           const Scope* scope,
                           const Node* param_list, MemberWanted wanted) {
    const auto judge = [&] { return judge_signature_type(t, mapping, pack_mapping, st, scope, param_list, wanted); };
    if (t.children.empty()) return judge();
    SignatureAnswers& answers = g_signature_answers;
    const bool outermost = !answers.open;
    struct Open {
        SignatureAnswers* of;
        ~Open() { if (of) *of = SignatureAnswers{}; }
    } const closes{outermost ? &answers : nullptr};
    answers.open = true;
    const std::string key = signature_question(t, mapping, pack_mapping, st, scope, param_list, wanted);
    if (const auto hit = answers.known.find(key); hit != answers.known.end()) {
        // CPPLET_INFER_MEMO_VERIFY=1 — see deduce.h.
        static const bool verify = [] {
            const char* const e = std::getenv("CPPLET_INFER_MEMO_VERIFY");
            return e && *e == '1';
        }();
        const SignatureAnswers::Answer answer = hit->second;
        if (verify && judge() != answer.ill_formed) {
            std::fprintf(stderr, "internal error: the known answer about a signature differs at %u:%u\n",
                         t.start_loc.line, t.start_loc.column);
            std::abort();
        }
        if (!verify) {
            repeat_selection_counts(answer.before, answer.after);
            if (answer.waits) note_class_request_waited_for();
            if (answer.guesses) note_undecided_alias_pick();
        }
        return answer.ill_formed;
    }
    const auto cut_short = [] {
        return cut_evaluation_count() + g_concrete_tid_probe_limits + selection_counts().limits;
    };
    const long cuts = cut_short(), waits = class_requests_waited_for(), guesses = undecided_alias_pick_count();
    const SelectionCounts before = selection_counts();
    const bool ill_formed = judge();
    if (cut_short() == cuts)
        answers.known.emplace(key, SignatureAnswers::Answer{ill_formed, class_requests_waited_for() != waits,
                                                            undecided_alias_pick_count() != guesses, before, selection_counts()});
    return ill_formed;
}

namespace {

static bool judge_signature_type(const Node& t,
                                 const SubstitutionMap& mapping,
                                 const SubstitutionPackMap& pack_mapping,
                                 SymbolTable& st,
                                 const Scope* scope,
                                 const Node* param_list, MemberWanted wanted) {
    if (compound_type_cannot_be_formed(t, mapping, pack_mapping, st, scope)) return true;
    switch (t.kind) {
        case NodeKind::QualifiedName: {
            // `typename T1<V>::type` where the constraints of `T1` refuse `V`, or an argument is ill-formed.
            // `typename decltype(P(dv<T>(), 1))::type` where nothing is deduced for `P`.
            if (!t.children.empty() && t.children[0]
                && (t.children[0]->kind == NodeKind::TemplateId || t.children[0]->kind == NodeKind::DecltypeExpr)
                && signature_type_prunes(*t.children[0], mapping, pack_mapping, st, scope, param_list)) return true;
            // `typename Hd<T>::type::type2` is of the type `Hd<T>::type`, `typename Al<T>::type2` of what
            // the alias template names.
            if (t.children.size() > 2 || (t.children.size() == 2 && t.children[0]
                                          && t.children[0]->kind == NodeKind::TemplateId
                                          && template_id_names_alias_template(*t.children[0]))) {
                SubstitutionResult name = substitute(t, mapping, pack_mapping, st.target_info());
                if (!name.ok || !name.tree || tree_has_dependent_name_ref(*name.tree)) return false;
                NodePtr leaf = std::move(name.tree->children.back());
                name.tree->children.pop_back();
                name.tree->resolved_decl = nullptr;   // what the whole name denotes
                NodePtr of = name.tree->children.size() == 1 ? std::move(name.tree->children[0]) : std::move(name.tree);
                if (!leaf || !of) return false;
                if (signature_type_prunes(*of, SubstitutionMap{}, SubstitutionPackMap{}, st, scope, nullptr,
                                          MemberWanted::Type)) return true;
                if (of->kind == NodeKind::TemplateId) {
                    of = unfold_alias_template_once(*of, st, scope);
                    if (!of) return false;
                }
                const Node* const cls = peel_type_alias_chain(of.get(), st, scope, st.instance_registry());
                if (!cls) return false;
                if (cls == of.get() && t.children.size() > 2) {
                    // Of a class that is not made yet, or a class itself: the whole name tells.
                    const SubstitutionResult whole = substitute(t, mapping, pack_mapping, st.target_info());
                    return whole.ok && whole.tree
                        && member_named(*whole.tree, wanted, st, scope, g_substitution_scope, /*make_classes=*/true)
                               == MemberAnswer::No;
                }
                Node member;
                member.kind = NodeKind::QualifiedName;
                member.children.push_back(deep_copy(*cls));
                member.children.push_back(std::move(leaf));
                return signature_type_prunes(member, SubstitutionMap{}, SubstitutionPackMap{}, st, scope, nullptr, wanted);
            }
            if (qualified_member_provably_missing(t, mapping, pack_mapping,
                                                  st, scope, param_list, wanted)) return true;
            if (!g_substitution_scope || names_a_public_member(t, st)) return false;
            const SubstitutionResult name = substitute(t, mapping, pack_mapping, st.target_info());
            return name.ok && name.tree
                && qualified_name_provably_inaccessible(*name.tree, st, scope, g_substitution_scope);
        }
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
            if (t.kind == NodeKind::ArrayType
                && (array_bound_not_positive(t, mapping, pack_mapping, st, scope)
                    || (t.children.size() > 1 && t.children[1]
                        && (constant_operand_missing(*t.children[1], mapping, pack_mapping, st, scope, param_list, MemberWanted::Constant)
                            || expression_argument_type_prunes(*t.children[1], mapping, pack_mapping, st, scope,
                                                               param_list, /*top=*/true)))))
                return true;
            return !t.children.empty() && t.children[0]
                && signature_type_prunes(*t.children[0], mapping, pack_mapping,
                                         st, scope, param_list);
        case NodeKind::FunctionType:   // `typename T::type(*)(typename T::other)`
            if (!t.children.empty() && t.children[0]
                && signature_type_prunes(*t.children[0], mapping, pack_mapping, st, scope, param_list)) return true;
            if (t.children.size() < 2 || !t.children[1] || t.children[1]->kind != NodeKind::ParamList) return false;
            return std::any_of(t.children[1]->children.begin(), t.children[1]->children.end(), [&](const NodePtr& p) {
                return p && p->kind == NodeKind::ParamDecl && !p->children.empty() && p->children[0]
                    && signature_type_prunes(*p->children[0], mapping, pack_mapping, st, scope, param_list);
            });
        case NodeKind::DecltypeExpr: {
            // #747 — expression SFINAE in a PARAMETER type:
            // `decltype(&T::foo)* = nullptr`, the detection idiom's
            // probe parameter. Substitute the deduced arguments into
            // the operand and ask the same one-sided oracle the
            // trailing-decltype leg (#681) uses; it passes every shape
            // it cannot introspect.
            if (t.children.size() != 1 || !t.children[0]) return false;
            return operand_ill_formed(*t.children[0], mapping, pack_mapping, st, scope, param_list);
        }
        case NodeKind::TemplateId: {
            // The alias-template spelling: `std::enable_if_t<P, int>`
            // is `typename enable_if<P, int>::type` behind an alias.
            // Substitute the deduced arguments in, unfold the alias
            // one step, and probe what it names. Everything already
            // substituted: the recursive probe gets an empty mapping.
            if (qualified_member_provably_missing(t, mapping, pack_mapping, st, scope, param_list, wanted)) return true;
            SubstitutionResult sub = substitute(t, mapping, pack_mapping, st.target_info());
            if (!sub.tree) return false;
            // H2 (#1763) — a template-id whose ARGUMENT is a provably
            // ill-formed type names nothing: [temp.alias]/2 + CWG1558,
            // an alias template's arguments are substituted even when
            // its body does not use them (`void_t<typename T::type>`
            // is the detection idiom's whole point), and a class
            // template-id with an ill-formed argument is ill-formed
            // outright. Asked BEFORE the unfold, which discards them.
            // #2135 — the arguments AS WRITTEN, under the caller's mapping:
            // what a binding brings in is the use site's own (valid)
            // argument and is never re-judged (`same<decltype(fo(1)),
            // int>` matched `same<A, A>` and the bound `decltype` was
            // probed — and refused — as if the pattern had written it).
            if (t.children.size() >= 2 && t.children[1]
                && t.children[1]->kind == NodeKind::TemplateArgList) {
                for (std::size_t k = 0; k < t.children[1]->children.size(); ++k) {
                    const auto& a = t.children[1]->children[k];
                    const MemberWanted argument = wanted_argument(t, k);
                    if (a && a->kind != NodeKind::PackExpansion
                        && (signature_type_prunes(*a, mapping, pack_mapping,
                                                  st, scope, param_list, argument)
                            || ((argument == MemberWanted::Constant || argument == MemberWanted::Value)
                                && a->kind != NodeKind::QualifiedName
                                && constant_operand_missing(*a, mapping, pack_mapping, st, scope, param_list, argument))
                            || expression_argument_type_prunes(
                                   *a, mapping, pack_mapping, st, scope,
                                   param_list, /*top=*/true))) {
                        return true;
                    }
                }
            }
            // `typename int::template re<int>`.
            if (!sub.tree->children.empty() && sub.tree->children[0] && qualified_member_provably_missing(
                    *sub.tree->children[0], {}, {}, st, scope, nullptr, MemberWanted::Any)) return true;
            if (!sub.ok) return false;
            if (qualified_name_provably_inaccessible(*sub.tree, st, scope, g_substitution_scope)) return true;
            if (class_constraints_fail(*sub.tree, st, scope)   // of a class or an alias
                || unconverted_template_argument(*sub.tree, st, scope)) return true;
            const Scope* alias_scope = nullptr;
            NodePtr unfolded = unfold_alias_template_once(*sub.tree, st, scope, &alias_scope);
            if (!unfolded) return false;
            // The alias body may itself be a wrapped type or another
            // alias; recurse with an empty mapping (all substituted).
            const SubstitutionContext written_in(alias_scope);
            return signature_type_prunes(*unfolded, SubstitutionMap{}, SubstitutionPackMap{}, st,
                                         scope, param_list);
        }
        default:
            return false;
    }
}

}  // namespace
}  // namespace overload_internal

// #2150 — the signature oracle on an already-substituted TYPE, for a
// requires-expression's type requirement (`typename sel_t<T, Ts...>;`,
// [expr.prim.req.type]): an alias-template-id whose expansion is
// provably ill-formed names no type.
bool type_provably_ill_formed(const Node& type, SymbolTable& st, const Scope* scope, MemberWanted wanted) {
    return signature_type_prunes(type, SubstitutionMap{},
                                 SubstitutionPackMap{}, st, scope, nullptr, wanted);
}

bool is_an_operation(const Node& e) {
    const Node& bare = *ast_helpers::peel_parens(&e);
    switch (bare.kind) {
        case NodeKind::CallExpr: case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp:
        case NodeKind::MemberAccess: case NodeKind::CommaExpr: case NodeKind::TernaryExpr: case NodeKind::NamedCast:
        case NodeKind::CastExpr: case NodeKind::NewExpr:
            return true;
        case NodeKind::SubscriptExpr:   // `T[2]` is one too
            return !bare.children.empty() && bare.children[0]
                && (is_an_operation(*bare.children[0]) || semantics::names_a_variable(*bare.children[0]));
        default:
            return false;
    }
}

bool names_no_member(const Node& name, MemberWanted wanted, SymbolTable& st, const Scope* scope) {
    return qualified_member_provably_missing(name, {}, {}, st, scope, nullptr, wanted);
}

bool type_provably_ill_formed_under(const Node& pattern,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st, const Scope* scope, MemberWanted wanted, bool* waits) {
    const long before = class_requests_waited_for();
    const bool ill_formed = signature_type_prunes(pattern, mapping, pack_mapping, st, scope, nullptr, wanted);
    if (waits && class_requests_waited_for() != before) *waits = true;
    return ill_formed;
}

bool expression_names_ill_formed_type(const Node& e, const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope) {
    return expression_argument_type_prunes(e, mapping, pack_mapping, st, scope,
                                           /*param_list=*/nullptr, /*top=*/false, /*operands=*/false);
}

// #2150 — [temp.deduct]/5: a default template argument that is USED
// (an UNNAMED type parameter — nothing can deduce it; given explicitly,
// the argument in its slot) is substituted into the declaration, and a provably
// ill-formed result — `class = decltype(Q::f(x))`, or an alias template
// naming one, with no viable `f` — is a substitution failure that
// removes the template from the candidate set (SFINAE). The verdict is
// the signature's one oracle (`signature_type_prunes`), one-sided: a
// default still naming a parameter, or any shape it cannot prove,
// keeps the candidate.
// Does any NameRef in `n`'s subtree spell `name`? Over-approximates a
// "may deduce" test (a shadowing inner name also counts), which is the
// safe direction for the caller below.
static bool subtree_mentions_name(const Node& n, std::string_view name) {
    if (n.kind == NodeKind::NameRef && n.text == name) return true;
    for (const auto& c : n.children) {
        if (c && subtree_mentions_name(*c, name)) return true;
    }
    return false;
}

// #3085 — does the SUBSTITUTED default still depend on a template
// parameter? `tree_has_dependent_name_ref`, except for the unqualified
// callee of a call: `pc` in `pc(T())` is a dependent name only because
// an argument is ([temp.dep.general]/2 — it is looked up again, by ADL,
// once the arguments are known), and the parser's mark stays on the
// unpinned name after substitution has made every argument concrete.
// Read as dependent, it made every such default "still naming a
// parameter", so `class = decltype(pc(T()))` with no viable `pc` never
// pruned. The arguments are judged as before; a callee spelled like one
// of the template's own parameters (`T()`, `F(x)`) is not skipped.
static bool names_template_param(const Node& tparams, std::string_view name) {
    for (const auto& p : tparams.children) {
        if (!p) continue;
        for (const auto& c : p->children) {
            if (c && c->kind == NodeKind::NameRef && c->text == name) return true;
        }
    }
    return false;
}
static bool default_still_dependent(const Node& n, const Node& tparams) {
    if (n.kind == NodeKind::CallExpr && n.children.size() >= 2
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !n.children[0]->resolved_decl
        && !names_template_param(tparams, n.children[0]->text)) {
        for (std::size_t i = 1; i < n.children.size(); ++i) {
            if (n.children[i] && default_still_dependent(*n.children[i], tparams))
                return true;
        }
        return false;
    }
    if (n.kind == NodeKind::NameRef) return tree_has_dependent_name_ref(n);
    for (const auto& c : n.children) {
        if (c && default_still_dependent(*c, tparams)) return true;
    }
    return false;
}

static bool judge_used_template_default(const Node& template_decl,
                                         const SubstitutionMap& mapping,
                                         const SubstitutionPackMap& pack_mapping,
                                         SymbolTable& st, const Scope* scope,
                                         const Node* explicit_template_args);

bool used_template_default_prunes(const Node& template_decl,
                                  const SubstitutionMap& mapping,
                                  const SubstitutionPackMap& pack_mapping,
                                  SymbolTable& st, const Scope* scope,
                                  const Node* explicit_template_args) {
    const auto judge = [&] {
        return judge_used_template_default(template_decl, mapping, pack_mapping, st, scope, explicit_template_args);
    };
    if (explicit_template_args || template_decl.kind != NodeKind::TemplateDecl || template_decl.children.empty()
        || !template_decl.children[0]
        || std::none_of(template_decl.children[0]->children.begin(), template_decl.children[0]->children.end(),
                        [](const NodePtr& p) { return p && ast_helpers::template_param_default(*p); })) return judge();
    return kept_refusal(template_decl, mapping, pack_mapping, st, scope, judge);
}

static bool judge_used_template_default(const Node& template_decl,
                                         const SubstitutionMap& mapping,
                                         const SubstitutionPackMap& pack_mapping,
                                         SymbolTable& st, const Scope* scope,
                                         const Node* explicit_template_args) {
    if (template_decl.kind != NodeKind::TemplateDecl
        || template_decl.children.empty() || !template_decl.children[0]) {
        return false;
    }
    const Node* wrapped = template_wrapped_decl(template_decl);
    const Node* pl = nullptr;
    if (wrapped) {
        const std::size_t pl_idx =
            (wrapped->kind == NodeKind::CtorDef
             || wrapped->kind == NodeKind::CtorDecl) ? 1 : 2;
        if (wrapped->children.size() > pl_idx && wrapped->children[pl_idx]
            && wrapped->children[pl_idx]->kind == NodeKind::ParamList) {
            pl = wrapped->children[pl_idx].get();
        }
    }
    const std::size_t explicit_count =
        (explicit_template_args
         && explicit_template_args->kind == NodeKind::TemplateArgList)
            ? explicit_template_args->children.size() : 0;
    std::size_t index = 0;
    for (const auto& tp : template_decl.children[0]->children) {
        const std::size_t this_index = index++;
        // `pk<0.5>` with `int... N`
        if (tp && tp->kind == NodeKind::TemplateNonTypeParam && tp->is_pack && this_index < explicit_count
            && !tp->children.empty() && tp->children[0]) {
            const SubstitutionResult type = substitute(*tp->children[0], mapping, pack_mapping, st.target_info());
            const Scope* const written = st.scope_for(&template_decl);
            for (std::size_t k = this_index; type.ok && type.tree && k < explicit_count; ++k) {
                const Node* const value = explicit_template_args->children[k].get();
                if (!value || value->kind == NodeKind::PackExpansion) break;
                if (constant_does_not_convert(*value, *type.tree, st, scope, written ? written : scope)) return true;
            }
            continue;
        }
        if (tp && tp->kind == NodeKind::TemplateNonTypeParam && !tp->is_pack) {
            // `int = vt<T>`: a template-id there names something for `T`.
            const bool given = this_index < explicit_count;
            const Node* const value = given ? explicit_template_args->children[this_index].get()
                                            : ast_helpers::template_param_default(*tp);
            const std::string_view name = ast_helpers::template_param_name(*tp);
            if (!value || value->kind == NodeKind::PackExpansion
                || (!given && !name.empty() && (!pl || subtree_mentions_name(*pl, name)))) continue;
            const SubstitutionResult sub = substitute(*value, mapping, pack_mapping, st.target_info());
            if (!sub.tree || default_still_dependent(*sub.tree, *template_decl.children[0])) continue;
            if (!given) semantics::deduce_classes_in(st, *sub.tree, st.scope_for(&template_decl));
            if (!given && expression_argument_type_prunes(*sub.tree, SubstitutionMap{}, SubstitutionPackMap{}, st, scope,
                                                          pl, /*top=*/false)) return true;
            const SubstitutionResult type = substitute(*tp->children[0], mapping, pack_mapping, st.target_info());
            const Scope* const written = st.scope_for(&template_decl);
            if (type.ok && type.tree && !default_still_dependent(*type.tree, *template_decl.children[0])
                && constant_does_not_convert(*sub.tree, *type.tree, st, given || !written ? scope : written,
                                             written ? written : scope)) return true;
            continue;
        }
        if (!tp || tp->kind != NodeKind::TemplateTypeParam) continue;
        // Unnamed with a default: `[default]` (see the CB-42 loop in
        // `rank_template_candidate` for the shapes). #2138 — or NAMED
        // with a default, `[name, default]`, when no function parameter
        // mentions the name: nothing can deduce it, so the default is
        // used exactly as for the unnamed spelling (`class Q = typename
        // Tr<T>::type`). A mention anywhere in the parameter list keeps
        // the old skip — one-sided.
        if (tp->is_pack || tp->children.empty() || !tp->children[0]) continue;
        const Node* dflt = nullptr;
        if (tp->children.size() == 1
            && tp->children[0]->kind != NodeKind::NameRef) {
            dflt = tp->children[0].get();
        } else if (tp->children.size() == 2
                   && tp->children[0]->kind == NodeKind::NameRef
                   && tp->children[1] && pl
                   && !subtree_mentions_name(*pl, tp->children[0]->text)) {
            dflt = tp->children[1].get();
        }
        if (!dflt) continue;
        // Given explicitly, the ARGUMENT is what is substituted (and an
        // ill-formed one fails deduction the same way); a call's list
        // may also carry the default padded in by an earlier
        // instantiation (substitute.h: the input AST is mutated).
        const Node* used = dflt;
        if (this_index < explicit_count) {
            used = explicit_template_args->children[this_index].get();
            if (!used || used->kind == NodeKind::PackExpansion) continue;
        }
        SubstitutionResult sd = substitute(*used, mapping, pack_mapping, st.target_info());
        // H2 (#1573) — `ok == false` is substitute()'s own "a qualifier
        // slot holds a non-name" mark (`char::nope`); it still returns
        // the tree, and the probe below decides what that shape means
        // (a scalar qualifier is ill-formed, `const C::x` is not), so a
        // marked tree is PROBED rather than skipped.
        if (!sd.tree
            || default_still_dependent(*sd.tree, *template_decl.children[0])) {
            continue;
        }
        if (used == dflt) semantics::deduce_classes_in(st, *sd.tree, st.scope_for(&template_decl));   // `sizeof(Box(T(1)))`
        if (used == dflt && dflt->kind == NodeKind::DecltypeExpr
            && calls_against_typename(*dflt, mapping, pack_mapping, st, scope)) return true;
        ++g_type_trait_default_probe;
        const SubstitutionContext written_in(st.scope_for(&template_decl));
        const bool prunes = signature_type_prunes(
            *sd.tree, SubstitutionMap{}, SubstitutionPackMap{}, st, scope, pl);
        --g_type_trait_default_probe;
        if (prunes) return true;
    }
    return false;
}

namespace overload_internal {

// The type or template `name` of the class `cls` or of one base of it; `owner` is the class that has it.
static const Declaration* member_type_named(const Declaration& cls, std::string_view name, SymbolTable& st,
                                            const Declaration*& owner, int depth = 0) {
    const Scope* const members = class_scope_of(cls);
    // (The specializations of a member template come after it.)
    if (const auto* const own = members ? members->find_direct(name) : nullptr; own && !own->empty()) {
        owner = &cls;
        return own->front() && own->front()->kind == DeclKind::Type ? own->front() : nullptr;
    }
    const Declaration* found = nullptr;
    for (const Declaration* const base : concrete_member_bases(&cls, st, st.instance_registry())) {
        const Declaration* in = nullptr;
        const Declaration* const of_base = base && depth < 64 ? member_type_named(*base, name, st, in, depth + 1) : nullptr;
        if (of_base && found && found != of_base) return nullptr;
        if (of_base) found = of_base, owner = in;
    }
    return found;
}

void name_member_templates(Node& type, SymbolTable& st) {
    Node* const core = const_cast<Node*>(ast_helpers::peel_cv(&type));
    if (!core) return;
    if ((core->kind == NodeKind::ReferenceType || core->kind == NodeKind::PointerType) && !core->children.empty() && core->children[0])
        return name_member_templates(*core->children[0], st);
    if (core->kind == NodeKind::QualifiedName) {
        for (const NodePtr& part : core->children)
            if (part && part->kind == NodeKind::TemplateId) name_member_templates(*part, st);
    }
    Node* const head = core->kind == NodeKind::TemplateId && !core->children.empty() ? core->children[0].get() : nullptr;
    if (!head || head->kind != NodeKind::QualifiedName || head->resolved_decl || head->is_dependent || head->children.size() < 2
        || !head->children[0] || !head->children.back() || head->children.back()->resolved_decl) return;
    const Declaration* cls = class_decl_for_type(*head->children[0], st, nullptr, st.instance_registry());
    for (std::size_t i = 1; cls && i < head->children.size(); ++i) {
        Node* const name = head->children[i].get();
        const Declaration* owner = nullptr;
        const Declaration* const member = name && name->kind == NodeKind::NameRef
            ? member_type_named(*cls, name->text, st, owner) : nullptr;
        if (!member) return;
        if (i + 1 < head->children.size()) {
            if (member->is_template) return;
            if (!name->resolved_decl) name->resolved_decl = member;
            cls = class_decl_for_type(*name, st, nullptr, st.instance_registry());
        } else if (member->is_template) {
            if (owner != cls) {   // `Derived::in<int>` is `Base::in<int>`
                NodePtr leaf = std::move(head->children.back());
                NodePtr base = named_class(*owner, *head->children[0]);
                head->children.clear();
                head->children.push_back(std::move(base));
                head->children.push_back(std::move(leaf));
            }
            head->resolved_decl = member;
            const Declaration* named = nullptr;   // `in<int>` of a `template <class U, class V = U> struct in;`
            if (NodePtr whole = complete_member_template_id(*core, st, &named)) core->children[1] = std::move(whole->children[1]);
        }
    }
}

// The class template `name` of the class `cls` or of a base of it. `waits`: not all of these classes are made.
static const Declaration* member_template_named(const Declaration& cls, std::string_view name, SymbolTable& st, bool& waits,
                                                int depth = 0) {
    if (cls.template_decl_node) {
        waits = true;
        return nullptr;
    }
    const Scope* const members = class_scope_of(cls);
    if (const auto* const own = members ? members->find_direct(name) : nullptr; own && !own->empty())
        return own->front() && own->front()->is_template && own->front()->kind == DeclKind::Type ? own->front() : nullptr;
    const Declaration* found = nullptr;
    for (const Declaration* const base : concrete_member_bases(&cls, st, st.instance_registry())) {
        const Declaration* const of_base = base && depth < 64 ? member_template_named(*base, name, st, waits, depth + 1) : nullptr;
        if (of_base && found && found != of_base) return nullptr;
        if (of_base) found = of_base;
    }
    return found;
}

InheritedTemplate name_inherited_member_template(Node& id, SymbolTable& st, InstanceRegistry& registry) {
    Node* const head = id.kind == NodeKind::TemplateId && id.children.size() > 1 ? id.children[0].get() : nullptr;
    if (!head || head->kind != NodeKind::QualifiedName || head->children.size() < 2 || !head->children.back()
        || head->children.back()->kind != NodeKind::NameRef || head->is_dependent) return InheritedTemplate::None;
    NodePtr path = deep_copy(*head);
    path->children.pop_back();
    path->resolved_decl = nullptr;
    const Node& before = path->children.size() == 1 ? *path->children[0] : *path;
    const Declaration* const cls = class_decl_for_type(before, st, nullptr, st.instance_registry());
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl)
        return InheritedTemplate::None;
    bool waits = false;
    const Declaration* const member = member_template_named(*cls, head->children.back()->text, st, waits);
    if (waits) return InheritedTemplate::Waits;
    const Scope* const home = member ? member->owning_scope : nullptr;
    const Declaration* const owner = home && home->kind == ScopeKind::Class ? home->owning_decl : nullptr;
    if (!owner || owner == cls || owner->template_decl_node) return InheritedTemplate::None;
    NodePtr named = std::make_unique<Node>();
    named->kind = NodeKind::QualifiedName;
    named->start_loc = head->start_loc;
    named->end_loc = head->end_loc;
    named->resolved_decl = const_cast<Declaration*>(member);
    named->children.push_back(named_class(*owner, id));
    named->children.push_back(deep_copy(*head->children.back()));
    named->children.back()->resolved_decl = nullptr;
    std::swap(id.children[0], named);
    registry.retire(std::move(named));   // other requests point into it
    return InheritedTemplate::Named;
}

namespace {

// #2845 — the constraint's NORMAL FORM ([temp.constr.normal]),
// walked left to right with [temp.constr.op]/3–4's short-circuit: a
// conjunction's right operand is checked only after its left one is
// DECIDED true, a disjunction's only after its left one is decided
// false. Each atom the walk reaches asks
// `request_constraint_decltype_classes` first (substituted); the FIRST
// atom with a pending request stops the walk (`Pending`). An atom the
// evaluator cannot decide stops it too (`Undecided`): what follows it
// may never be reached, so nothing after it is requested.
enum class NormalFormWalk { True, False, Undecided, Pending };

}  // namespace

// Does `n` hold a requires-expression or a fold expression anywhere?
bool holds_requires_or_fold(const Node& n) {
    if (n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::FoldExpr)
        return true;
    for (const auto& c : n.children)
        if (c && holds_requires_or_fold(*c)) return true;
    return false;
}

namespace {

NormalFormWalk walk_normal_form_requests(const Node& e,
                                         const SubstitutionMap& mapping,
                                         const SubstitutionPackMap& packs,
                                         SymbolTable& st, const Scope* scope) {
    // A parenthesised operand and the `ExprStmt` the parser wraps a
    // nested requirement's operand in are the operand itself.
    if ((e.kind == NodeKind::ParenExpr || e.kind == NodeKind::ExprStmt)
        && e.children.size() == 1 && e.children[0]) {
        return walk_normal_form_requests(*e.children[0], mapping, packs, st,
                                         scope);
    }
    if (e.kind == NodeKind::BinaryOp && e.children.size() == 2
        && e.children[0] && e.children[1]
        && (e.punct_id == PunctuatorId::LogicalAnd
            || e.punct_id == PunctuatorId::LogicalOr)) {
        const bool is_and = e.punct_id == PunctuatorId::LogicalAnd;
        const NormalFormWalk l = walk_normal_form_requests(
            *e.children[0], mapping, packs, st, scope);
        if (l == NormalFormWalk::Pending || l == NormalFormWalk::Undecided)
            return l;
        if (is_and && l == NormalFormWalk::False) return l;
        if (!is_and && l == NormalFormWalk::True) return l;
        return walk_normal_form_requests(*e.children[1], mapping, packs, st,
                                         scope);
    }
    const bool reaches = constraint_reaches_decltype(e);
    // A fold over `&&` / `||` is that conjunction / disjunction once
    // expanded ([temp.constr.fold]); walk the expansion (the same
    // substitution `evaluate_constraint` expands it with). Unexpandable:
    // a stop point.
    if (e.kind == NodeKind::FoldExpr && reaches) {
        SubstitutionResult sub = substitute(e, mapping, packs, st.target_info());
        if (!sub.ok || !sub.tree || sub.tree->kind == NodeKind::FoldExpr)
            return NormalFormWalk::Undecided;
        return walk_normal_form_requests(*sub.tree, {}, {}, st, scope);
    }
    // A requires-expression is ONE atom, but its requirements are checked
    // in lexical order and the check stops at the first one that is not
    // satisfied ([expr.prim.req.general]/5). So its requirements — as
    // `requirement_extent` (constraint.h) groups the body's siblings —
    // are walked in order. A nested `requires B;` is walked as a
    // constraint of its own. Any other requirement first asks for the
    // classes its operand needs, then is checked ALONE (the same
    // requires-expression holding only it); a requirement that is not
    // decided satisfied ends the walk before any later one is asked.
    if (e.kind == NodeKind::RequiresExpr && reaches) {
        if (e.children.empty() || !e.children.back()
            || e.children.back()->kind != NodeKind::Block) {
            return NormalFormWalk::Undecided;
        }
        const Node& body = *e.children.back();
        for (std::size_t i = 0; i < body.children.size();) {
            const std::size_t n = requirement_extent(body, i);
            const Node* r = body.children[i].get();
            if (r && r->kind == NodeKind::TokenKw
                && r->keyword_id == KeywordId::Requires && n == 2) {
                const NormalFormWalk w = walk_normal_form_requests(
                    *body.children[i + 1], mapping, packs, st, scope);
                if (w != NormalFormWalk::True) return w;
                i += n;
                continue;
            }
            bool group_reaches = false;
            bool group_nests = false;
            for (std::size_t k = i; k < i + n; ++k) {
                if (!body.children[k]) continue;
                group_reaches |= constraint_reaches_decltype(*body.children[k]);
                group_nests |= holds_requires_or_fold(*body.children[k]);
            }
            // A requires-expression / fold inside a simple, type or
            // compound requirement has its own order: not walked here,
            // so a stop point.
            if (group_reaches && group_nests) return NormalFormWalk::Undecided;
            if (group_reaches) {
                for (std::size_t k = i; k < i + n; ++k) {
                    if (!body.children[k]
                        || !constraint_reaches_decltype(*body.children[k]))
                        continue;
                    SubstitutionResult sub = substitute(*body.children[k], mapping,
                                                        packs, st.target_info());
                    if (sub.ok && sub.tree
                        && request_constraint_decltype_classes(*sub.tree, st,
                                                               scope)) {
                        return NormalFormWalk::Pending;
                    }
                }
            }
            NodePtr alone = deep_copy(e);
            Node& alone_body = *alone->children.back();
            alone_body.children.clear();
            for (std::size_t k = i; k < i + n; ++k)
                alone_body.children.push_back(deep_copy(*body.children[k]));
            const ConstraintResult cr =
                evaluate_constraint(*alone, mapping, packs, st, scope);
            if (cr.undecided) return NormalFormWalk::Undecided;
            if (!cr.satisfied) return NormalFormWalk::False;
            i += n;
        }
    } else if (reaches) {
        // Any other atom: one unit. One that holds a requires-expression
        // or a fold the walk cannot enter (`!requires { … }`, an operand
        // of a concept-id) is a stop point instead.
        if (holds_requires_or_fold(e)) return NormalFormWalk::Undecided;
        SubstitutionResult sub = substitute(e, mapping, packs, st.target_info());
        if (sub.ok && sub.tree
            && request_constraint_decltype_classes(*sub.tree, st, scope)) {
            return NormalFormWalk::Pending;
        }
    }
    const ConstraintResult cr = evaluate_constraint(e, mapping, packs, st, scope);
    if (cr.undecided) return NormalFormWalk::Undecided;
    return cr.satisfied ? NormalFormWalk::True : NormalFormWalk::False;
}

// True when the walk above stops at a pending request. The walk runs
// only for a constraint that reaches a `decltype` at all, so every
// other constrained candidate pays one tree scan and no substitution.
bool constraint_requests_pending(const AssociatedConstraints& ac,
                                 const SubstitutionMap& mapping,
                                 const SubstitutionPackMap& packs,
                                 SymbolTable& st, const Scope* scope) {
    if (!ac) return false;
    if (!(ac.head && constraint_reaches_decltype(*ac.head))
        && !(ac.trailing && constraint_reaches_decltype(*ac.trailing))) {
        return false;
    }
    NormalFormWalk w = NormalFormWalk::True;
    if (ac.head) w = walk_normal_form_requests(*ac.head, mapping, packs, st, scope);
    if (w == NormalFormWalk::True && ac.trailing)
        w = walk_normal_form_requests(*ac.trailing, mapping, packs, st, scope);
    return w == NormalFormWalk::Pending;
}

// #3145 r3 — whether an explicit template argument names a TEMPLATE: a
// name pinned to a class / alias template or a template template
// parameter. A name whose kind is not pinned down (unpinned, a pack
// expansion of one) is Unknown.
enum class TemplArg { Template, NotTemplate, Unknown };
TemplArg template_arg_kind(const Node* a) {
    if (!a) return TemplArg::Unknown;
    // `f<TTs...>()`: the expansion's pattern decides.
    if (a->kind == NodeKind::PackExpansion) {
        a = a->children.empty() ? nullptr : a->children[0].get();
        if (!a || a->kind == NodeKind::PackExpansion) {
            return TemplArg::Unknown;
        }
    }
    if (a->kind != NodeKind::NameRef
        && a->kind != NodeKind::QualifiedName) {
        return TemplArg::NotTemplate;
    }
    const Declaration* d = a->resolved_decl;
    if (!d && a->kind == NodeKind::QualifiedName
        && !a->children.empty() && a->children.back()) {
        d = a->children.back()->resolved_decl;
    }
    if (!d) return TemplArg::Unknown;
    if (d->kind == DeclKind::TemplateParam) {
        if (!d->ast_node) return TemplArg::Unknown;
        return d->ast_node->kind == NodeKind::TemplateTemplateParam
                   ? TemplArg::Template : TemplArg::NotTemplate;
    }
    if (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias) {
        return d->is_template ? TemplArg::Template
                              : TemplArg::NotTemplate;
    }
    return TemplArg::NotTemplate;
}

}  // namespace
}  // namespace overload_internal

// #3163 — see overload.h.
InjectedName injected_name_at(const Scope* scope) {
    if (!scope) return InjectedName::Maybe;
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind == ScopeKind::Class) return InjectedName::Maybe;
    }
    return InjectedName::No;
}

// May `cls` bring the injected-class-name of a template called `name` with it: as a specialization of
// it, or through a base, one that is not known included ([temp.local]/1, [class.member.lookup])?
static bool may_inject(const Declaration& cls, std::string_view name, int depth = 0) {
    const Declaration& primary = cls.specialization_of ? *cls.specialization_of : cls;
    return depth > 16 || primary.name == name
        || std::any_of(cls.bases.begin(), cls.bases.end(),
                       [&](const Declaration* b) { return !b || may_inject(*b, name, depth + 1); });
}

// The same for the name `arg` alone: no class around `scope` injects another template's name.
static InjectedName injected_name_at(const Scope* scope, const Node& arg) {
    const Declaration* d = arg.resolved_decl;
    if (!d && arg.kind == NodeKind::QualifiedName && !arg.children.empty() && arg.children.back())
        d = arg.children.back()->resolved_decl;
    if (!scope || !d || !d->is_template || d->kind != DeclKind::Type) return injected_name_at(scope);
    for (const Scope* s = scope; s; s = s->parent)
        if (s->kind == ScopeKind::Class && (!s->owning_decl || may_inject(*s->owning_decl, d->name))) return InjectedName::Maybe;
    return InjectedName::No;
}

// A value whatever its names turn out to be: `(int)X<T>::value`, `v<T> * 2`, `!v<T>`, `int(v<T> + 1)`,
// `int{v<T>}`, `X<T>::enumerator`. Not `A(B)`, a function type where `A` and `B` are types ([temp.arg]/2).
static bool is_never_a_type(const Node& arg) {
    const Node& e = *ast_helpers::peel_parens(&arg);
    switch (e.kind) {
        case NodeKind::IntegerLit: case NodeKind::BoolLit: case NodeKind::FloatLit: case NodeKind::CharLit:
        case NodeKind::CastExpr: case NodeKind::NamedCast: case NodeKind::TernaryExpr:
            return true;
        case NodeKind::BinaryOp:   // `A<B>` of a name nothing declares may have been read as one
            return e.punct_id != PunctuatorId::Less && e.punct_id != PunctuatorId::Greater;
        case NodeKind::UnaryOp:
            return e.punct_id == PunctuatorId::Minus || e.punct_id == PunctuatorId::Plus
                || e.punct_id == PunctuatorId::LogicalNot || e.punct_id == PunctuatorId::Tilde;
        case NodeKind::CallExpr:
            if (e.children.size() != 2 || !e.children[0] || !e.children[1]) return false;
            return e.children[1]->kind == NodeKind::InitList
                || (e.children[0]->kind == NodeKind::BuiltinType && e.children[1]->children.size() == 1
                    && e.children[1]->children[0] && is_never_a_type(*e.children[1]->children[0]));
        default: {
            const Declaration* d = e.resolved_decl;
            if (!d && e.kind == NodeKind::QualifiedName && !e.children.empty() && e.children.back())
                d = e.children.back()->resolved_decl;
            return semantics::names_a_variable(e) || (d && d->kind == DeclKind::Enumerator);
        }
    }
}

ExplicitArgFit explicit_template_arg_fit(const Node& tp, const Node& arg,
                                         InjectedName injected,
                                         const target::TargetInfo& ti) {
    // #3145 r3 — a template template parameter takes only a TEMPLATE
    // name ([temp.arg.template]/1): `k<int>(1)` beside `template<template
    // <class> class TT> int k(int)` makes that candidate non-viable. A
    // name whose kind is not pinned down is Unknown (the caller leaves
    // the parameter unbound, as before).
    if (tp.kind == NodeKind::TemplateTemplateParam) {
        switch (template_arg_kind(&arg)) {
            case TemplArg::NotTemplate: return ExplicitArgFit::Misfits;
            case TemplArg::Unknown: return ExplicitArgFit::Unknown;
            case TemplArg::Template: return ExplicitArgFit::Fits;
        }
    }
    const bool tp_is_type = tp.kind == NodeKind::TemplateTypeParam;
    const bool tp_is_value = tp.kind == NodeKind::TemplateNonTypeParam;
    if (!tp_is_type && !tp_is_value) return ExplicitArgFit::Fits;
    // ... and symmetrically a template's name is no VALUE, and an alias
    // template's or a template template parameter's name no TYPE. A
    // class template's name is a type only as the injected-class-name
    // (#3163, [temp.local]/1), found inside the class template or a
    // class derived from one; outside every class it is a template and
    // no type ([temp.arg.type]/1), so `m<Box>()` beside `template<class
    // T> int m()` and `template<template<class> class> int m()` is the
    // template template overload alone — the tie between the two left
    // the call unpinned, and the by-name rescue bound it to whichever
    // `m<Box>` instance the scanner had filed (the `template<int N>`
    // arm's). Inside a class the old answer stays: the scope chain does
    // not say which class names are injected there.
    if (template_arg_kind(&arg) == TemplArg::Template) {
        const Declaration* d = arg.resolved_decl;
        if (!d && arg.kind == NodeKind::QualifiedName
            && !arg.children.empty() && arg.children.back()) {
            d = arg.children.back()->resolved_decl;
        }
        const bool class_template = d && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl;
        if (tp_is_value || !class_template
            || injected == InjectedName::No) {
            return ExplicitArgFit::Misfits;
        }
    }
    // Kind check: type slot wants a type-shaped node;
    // value slot wants an integer-literal-shaped node.
    if (tp_is_type) {
        return is_never_a_type(arg) ? ExplicitArgFit::Misfits : ExplicitArgFit::Fits;
    }
    // [temp.arg.nontype]/3 — a reference parameter binds an object, never
    // the temporary a literal would need (#2698).
    if ((arg.kind == NodeKind::IntegerLit || arg.kind == NodeKind::BoolLit
         || arg.kind == NodeKind::FloatLit || arg.kind == NodeKind::CharLit
         || semantics::names_an_automatic_variable(arg))
        && semantics::nttp_param_is_reference(tp))
        return ExplicitArgFit::Misfits;
    // #847 — the mirror rule. Rejecting only `BuiltinType` let every
    // USER-DEFINED type name (a class, an enum, an alias, `S*`) bind to a
    // `size_t` NTTP slot, so `std::get<E1>(v)` / `emplace<S1>()` crowned
    // the BY-INDEX overload with `I = E1` and an EMPTY deduced pack — the
    // instance's body then folded to Placeholders ("call target
    // unresolved", or a `variant_alternative_t<E1, …>` that never
    // resolves). Every non-scalar variant alternative died this way.
    if (explicit_arg_names_type(arg)) return ExplicitArgFit::Misfits;
    // #2605 r3 — [temp.arg.nontype]/1, [expr.const]/10: a floating
    // argument (`f<0.5>`, `f<2.5 * 2>`) is never a converted constant
    // expression of an INTEGRAL type, so this candidate is not viable
    // ([temp.deduct]/2: an invalid explicitly-specified argument), and
    // another one (a `template<double D>` overload, found by ordinary
    // lookup or ADL) may be. None viable stays loud: the call has no
    // target. Before, the int candidate took the argument truncated
    // (`h<0.5>()` picked `h<0>`).
    if (semantics::nttp_parameter_int_kind(tp)
        && (arg.kind == NodeKind::FloatLit
            || semantics::fold_floating_constant(arg, ti))) {
        return ExplicitArgFit::Misfits;
    }
    return ExplicitArgFit::Fits;
}

// `const T*` with a function type for `T`, which has no `const` form to deduce
// from ([temp.deduct.call]/3, [dcl.fct]/7).
bool cv_parameter_is_function(const Node& pattern, const SubstitutionMap& mapping, SymbolTable& st,
                              const Scope* scope) {
    const Node* const pointee = pattern.children.empty() ? nullptr : pattern.children[0].get();
    const Node* const t = ast_helpers::peel_cv(pointee);
    if (!t || t == pointee || t->kind != NodeKind::NameRef) return false;
    const auto it = mapping.find(t->text);
    if (it == mapping.end() || !it->second) return false;
    const Node* const bound = peel_type_alias_chain(it->second, st, scope, st.instance_registry());
    return bound && bound->kind == NodeKind::FunctionType;
}

// A string literal, an lvalue array, at a `const T&&`: `T` is its array type.
bool literal_at_bare_parameter(const Node& arg, const Node& pattern,
                               const SubstitutionMap& mapping) {
    if (!string_literal_operand(arg) || pattern.kind != NodeKind::ReferenceType
        || pattern.children.empty()) return false;
    const Node* const t = ast_helpers::peel_cv(pattern.children[0].get());
    return t && t->kind == NodeKind::NameRef && mapping.count(t->text) != 0;
}

// How often the value of an operator expression waited for the instance of an operand's class.
thread_local long g_operator_classes_waited_for = 0;

namespace overload_internal {
namespace {

// `un<R>::type::value_type` in the parameter type `type`: `Str::value_type`, where `un<R>::type` is `Str`. As written, the
// name has no type before there is an instance of `un`, and a call with any argument stayed viable.
static void reduce_leading_member_type(NodePtr& type, SymbolTable& st) {
    NodePtr* core = &type;
    while (((*core)->kind == NodeKind::QualifiedType || (*core)->kind == NodeKind::ReferenceType
            || (*core)->kind == NodeKind::PointerType) && !(*core)->children.empty() && (*core)->children[0])
        core = &(*core)->children[0];
    if ((*core)->kind != NodeKind::QualifiedName || (*core)->children.size() < 3 || !(*core)->children[0]
        || (*core)->children[0]->kind != NodeKind::TemplateId) return;
    NodePtr name = deep_copy(**core);
    name->resolved_decl = nullptr;
    auto& path = name->children;
    while (path.size() > 2) {
        NodePtr first = std::make_unique<Node>();
        first->kind = NodeKind::QualifiedName;
        first->start_loc = path[0]->start_loc;
        first->end_loc = path[1]->end_loc;
        first->children.push_back(std::move(path[0]));
        first->children.push_back(std::move(path[1]));
        if (first->children[0]->kind == NodeKind::TemplateId) {
            reduce_inferred_alias_ids(first, st);
        } else if (const Declaration* const member = qualified_member_type_decl(*first, st, nullptr);
                   member && member->kind == DeclKind::Type && !member->is_template) {   // `Str::in`
            first = named_class(*member, *first);
        }
        const Node* const made = ast_helpers::peel_cv(first.get());
        if (!made || (made->kind != NodeKind::NameRef && made->kind != NodeKind::TemplateId)) return;
        path.erase(path.begin());
        path[0] = deep_copy(*made);
    }
    *core = std::move(name);
}

// `decltype(x)`, `decltype(x)*` with a function parameter `x`.
bool names_parameter_in_decltype(const Node& n, bool operand = false) {
    if (operand && n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->ast_node
        && n.resolved_decl->ast_node->kind == NodeKind::ParamDecl) return true;
    operand = operand || n.kind == NodeKind::DecltypeExpr;
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && names_parameter_in_decltype(*c, operand); });
}

}  // namespace

// Contract in overload_internal.h.
bool makes_a_constructor_by_value(const Declaration& cand, const Node& fn, const Node& params,
                                  const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                  SymbolTable& st, const Scope* scope) {
    if (!semantics::is_ctor_node(fn) || params.children.empty() || !params.children[0]
        || params.children[0]->children.empty() || !params.children[0]->children[0]
        || !cand.owning_scope || !callable_with_one_arg(cand)) return false;
    const Node& first = *params.children[0];
    const Node* t = ast_helpers::peel_cv(first.children[0].get());
    if (t && t->kind == NodeKind::PackExpansion && !t->children.empty()) t = ast_helpers::peel_cv(t->children[0].get());
    if (!t || t->kind != NodeKind::NameRef) return false;
    const Node* made = nullptr;
    if (const auto one = mapping.find(std::string(t->text)); one != mapping.end()) made = one->second;
    else if (const auto many = packs.find(std::string(t->text)); many != packs.end() && many->second.size() == 1)
        made = many->second[0];
    made = made ? ast_helpers::peel_cv(made) : nullptr;
    if (!made || (made->kind != NodeKind::NameRef && made->kind != NodeKind::QualifiedName
                  && made->kind != NodeKind::TemplateId)) return false;
    const Scope* owner = cand.owning_scope;
    while (owner && owner->kind != ScopeKind::Class) owner = owner->parent;
    return owner && owner->owning_decl
        && class_decl_for_type(*made, st, scope, st.instance_registry()) == owner->owning_decl;
}

int rank_template_candidate(const Declaration& cand,
                             const std::vector<const Node*>& args,
                             SymbolTable& st,
                             const Scope* scope,
                             const Node* explicit_template_args,
                             SubstitutionMap& out_mapping,
                             SubstitutionPackMap& out_pack_mapping,
                             std::vector<NodePtr>& out_storage,
                             std::vector<int>* out_ranks,
                             const InstanceRegistry* registry,
                             bool* undecided,
                             bool* braced_non_deduced_failure,
                             bool* constraint_undecided,
                             bool* constraint_failure,
                             bool* substitution_fails) {
    if (!cand.template_decl_node) return kRankIncompat;
    const Node& template_decl = *cand.template_decl_node;
    if (template_decl.kind != NodeKind::TemplateDecl) return kRankIncompat;
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return kRankIncompat;
    const Node& wrapped = *wrapped_p;
    // #1821 — a member-template CONSTRUCTOR is ranked by the same
    // code as a function template (`pick_ctor_template` below): its
    // shape is `(NameRef, ParamList, …)` — no return type, the
    // ParamList in slot 1.
    const bool is_ctor = wrapped.kind == NodeKind::CtorDef
                         || wrapped.kind == NodeKind::CtorDecl;
    if (!is_ctor
        && wrapped.kind != NodeKind::FuncDef
        && wrapped.kind != NodeKind::FuncDecl) return kRankIncompat;
    const std::size_t pl_idx = is_ctor ? 1 : 2;
    if (wrapped.children.size() <= pl_idx) return kRankIncompat;
    const Node& param_list = *wrapped.children[pl_idx];
    if (param_list.kind != NodeKind::ParamList) return kRankIncompat;
    const Node* ret_type = is_ctor ? nullptr : wrapped.children[0].get();

    // Pre-seed the mapping from the user's explicit template args
    // (`f<A, B>(x)`). Args bind to the template's params in declared
    // order; any positions left unfilled are subsequently deduced
    // from the call args. Non-deducible NTTPs (`f<0>(x)` where `I`
    // is a `template<int I>` param) MUST be supplied this way —
    // deduction can't recover them from the call args.
    // Reject the candidate up front when the explicit-arg kind
    // doesn't match the template-param kind (`f<0>` against a
    // `template<class T>` overload, or `f<int>` against
    // `template<int N>`). Without this, by-type overloads of a
    // function template stay viable for an explicit non-type arg,
    // tie the rank with the by-index overloads, and the picker
    // gives up on ambiguity.
    std::size_t given_elements = 0;   // of the pack, by explicit arguments
    if (explicit_template_args
        && explicit_template_args->kind == NodeKind::TemplateArgList
        && template_decl.children.size() >= 1
        && template_decl.children[0]->kind == NodeKind::TemplateParamList) {
        const Node& tps = *template_decl.children[0];
        std::size_t filled = 0;
        for (const auto& tp : tps.children) {
            if (filled >= explicit_template_args->children.size()) break;
            const Node* name_node = nullptr;
            const bool tp_is_type = (tp->kind == NodeKind::TemplateTypeParam);
            const bool tp_is_value =
                (tp->kind == NodeKind::TemplateNonTypeParam);
            if (tp_is_type && !tp->children.empty()) {
                name_node = tp->children[0].get();
            } else if ((tp_is_value
                        || tp->kind == NodeKind::TemplateTemplateParam)
                       && tp->children.size() >= 2) {
                // #3145 r2 — a template template parameter names itself
                // in its second slot too (after its own parameter
                // list). Unnamed here, a PACK of them swallowed every
                // explicit argument unbound below (`cnt<Box, Bag>()`
                // ran `cnt<>`), and a single one was left to deduction.
                name_node = tp->children[1].get();
            }
            const Node& arg =
                *explicit_template_args->children[filled];
            // #3145 r3 — a template template parameter takes only a
            // TEMPLATE name ([temp.arg.template]/1): `k<int>(1)` beside
            // `template<template<class> class TT> int k(int)` makes that
            // candidate non-viable, and a pack takes every remaining
            // argument only when each one is a template. A name whose
            // kind is not pinned down (unpinned, a pack expansion)
            // leaves the parameter unbound, as before.
            if (tp->kind == NodeKind::TemplateTemplateParam) {
                bool unknown = false;
                const std::size_t last = tp->is_pack
                    ? explicit_template_args->children.size() : filled + 1;
                for (std::size_t k = filled; k < last; ++k) {
                    const Node* a = explicit_template_args->children[k].get();
                    if (!a) { unknown = true; continue; }
                    switch (explicit_template_arg_fit(*tp, *a, injected_name_at(scope, *a),
                                                      st.target_info())) {
                        case ExplicitArgFit::Misfits: return kRankIncompat;
                        case ExplicitArgFit::Unknown: unknown = true; break;
                        case ExplicitArgFit::Fits: break;
                    }
                }
                if (unknown) {
                    // The pre-#3145 handling: consumed, not bound.
                    if (tp->is_pack) {
                        filled = explicit_template_args->children.size();
                        break;
                    }
                    ++filled;
                    continue;
                }
            }
            // The kind rules for a type or a value parameter — the same
            // predicate the request scanner asks (#3163).
            if ((tp_is_value || tp_is_type)
                && explicit_template_arg_fit(*tp, arg, injected_name_at(scope, arg),
                                             st.target_info())
                       == ExplicitArgFit::Misfits) {
                return kRankIncompat;
            }
            if (!name_node || name_node->kind != NodeKind::NameRef) {
                // #2235 — an UNNAMED pack (`template<class...>`) has no
                // substitution-map key, but it still consumes every
                // remaining explicit arg ([temp.arg.explicit]/3).
                if (tp->is_pack) {
                    filled = explicit_template_args->children.size();
                    break;
                }
                // The argument is part of the specialization's identity:
                // `template<class> int s()` is one function per argument.
                // The key reads it under `build_mapping`'s name for it.
                const std::size_t position = static_cast<std::size_t>(&tp - &tps.children[0]);
                out_mapping[st.intern("__cpplet_unnamed_t_" + std::to_string(position))] = &arg;
                ++filled;
                continue;
            }
            // A template parameter PACK takes every remaining explicit
            // arg ([temp.arg.explicit]/3), and it binds through
            // `out_pack_mapping` — the scalar map is keyed for one
            // node per name and `materialize_one` spells the instance
            // from the pack map for a pack param. Dropping the args in
            // the scalar map left the pack empty, so `f<N5>()` on a
            // `template<class... T>` materialised (and pinned to) an
            // `f<>` instance whose body still held the unexpanded
            // fold/`sizeof...` — a Placeholder at run time.
            if (tp->is_pack) {
                std::vector<const Node*>& pack =
                    out_pack_mapping[name_node->text];
                for (std::size_t k = filled;
                     k < explicit_template_args->children.size(); ++k) {
                    pack.push_back(
                        explicit_template_args->children[k].get());
                }
                given_elements = pack.size();
                filled = explicit_template_args->children.size();
                break;
            }
            // An explicit `decltype(expr)` argument is bound as the
            // type it DENOTES — the type the key and the instance body
            // already use (`reduce_decltype_template_arg`). Ranked
            // as the raw DecltypeExpr, `fw<decltype(x)>(x)` against
            // `template<class T> T&& fw(T&)` saw the parameter
            // `decltype(x)&`, which no argument type matches, so the
            // candidate was dropped: the call stayed unpinned, its
            // type unknown, and an enclosing `f(fw<decltype(x)>(x))`
            // picked `f(int&&)` for an lvalue — silently.
            const Node* bound = &arg;
            if (arg.kind == NodeKind::DecltypeExpr) {
                if (NodePtr r = reduce_decltype_template_arg(arg, st)) {
                    out_storage.push_back(std::move(r));
                    bound = out_storage.back().get();
                }
            }
            out_mapping[name_node->text] = bound;
            ++filled;
        }
        // #2235 — explicit args left over once every parameter is
        // filled make the candidate non-viable ([temp.deduct]/2: more
        // explicit arguments than parameters fails deduction). An
        // explicit PackExpansion (`f<Ts...>`) has no fixed length, so
        // a list carrying one is never judged here.
        if (filled < explicit_template_args->children.size()) {
            bool has_expansion = false;
            for (const auto& a : explicit_template_args->children) {
                if (a && a->kind == NodeKind::PackExpansion) {
                    has_expansion = true;
                    break;
                }
            }
            if (!has_expansion) return kRankIncompat;
        }
    }

    Node synth_args;
    synth_args.kind = NodeKind::ArgList;
    synth_args.children.reserve(args.size());
    OperandCopies copies;
    for (const Node* a : args) {
        synth_args.children.push_back(deep_copy(*a));
        copies.add(*synth_args.children.back(), *a);
    }

    // #549-review: remember how many pack slots the EXPLICIT template
    // args pre-seeded. Deduction below walks every pack-position call
    // arg and appends one entry each, but per [temp.arg.explicit]/9
    // the first K call args land in the already-fixed explicit slots —
    // only the spill extends the pack. Without the trim,
    // `cnt<int>(1, 2.0)` deduced {int, int, double}.
    std::vector<std::pair<std::string, std::size_t>> preseeded_packs;
    for (const auto& [pname, pvec] : out_pack_mapping) {
        if (!pvec.empty()) preseeded_packs.emplace_back(pname, pvec.size());
    }

    // `ignore_non_deduced_params`: [temp.deduct.call]/4 keeps a
    // parameter that mentions no deducible template parameter out of
    // deduction entirely — it is matched by ordinary implicit
    // conversion, user-defined converting constructors included. Safe
    // to enable here because `rank_pos` below ranks EVERY position
    // through `conversion_rank` and rejects the candidate on the
    // first incompat, so nothing viability-related is lost. #516.
    if (!deduce_template_args(template_decl, synth_args, st, scope,
                               out_mapping, out_pack_mapping, out_storage,
                               /*ignore_non_deduced_params=*/true,
                               braced_non_deduced_failure)) {
        return kRankIncompat;
    }

    for (const auto& [pname, k] : preseeded_packs) {
        auto it = out_pack_mapping.find(pname);
        if (it == out_pack_mapping.end()) continue;
        auto& pack = it->second;
        if (pack.size() <= k) continue;
        const std::size_t appended = pack.size() - k;
        const std::size_t drop = std::min(k, appended);
        pack.erase(pack.begin() + static_cast<std::ptrdiff_t>(k),
                   pack.begin() + static_cast<std::ptrdiff_t>(k + drop));
    }

    for (const Scope* owner = cand.owning_scope; owner; owner = owner->parent) {
        if (owner->kind != ScopeKind::Class) continue;
        augment_class_template_bindings(owner->owning_decl, out_mapping, out_pack_mapping,
            out_storage, st, registry ? registry : st.instance_registry());
        break;
    }
    if (makes_a_constructor_by_value(cand, wrapped, param_list, out_mapping, out_pack_mapping, st, scope))
        return kRankIncompat;

    const SubstitutionContext written_in(written_scope(cand, st));
    // The packs with the function's own `a...`, which the trailing requires-clause and the return type may name.
    SubstitutionPackMap with_own_packs;
    const SubstitutionPackMap& named_packs =
        name_own_parameter_packs(wrapped, {cand.associated_constraints().trailing,
                                           ret_type && ret_type->kind == NodeKind::DecltypeExpr ? ret_type : nullptr},
                                 out_mapping, out_pack_mapping, with_own_packs, out_storage, st)
            ? with_own_packs : out_pack_mapping;
    // C++20 concepts: if the candidate has a constraint expression,
    // evaluate it against the deduced mapping. The evaluator
    // substitutes per-atom, so a failing sub-expression inside a
    // disjunction or negation doesn't kill the whole constraint
    // unnecessarily. SFINAE-style: unsatisfied → drop the candidate
    // (kRankIncompat), no hard error.
    // #2845 — [temp.constr.atomic]/3: the atoms are checked after
    // substitution, and a class their `decltype` operands need complete
    // (`fun_set<Ts...>` behind `is_same_v<fun_t<T, Ts...>, Box>`) is
    // implicitly instantiated. Nothing else may have requested it — the
    // constraint is reached by no request scan — and a trait folded over
    // the still-unanswered operand commits a verdict read from no class
    // (`__is_same(fun_t<Box>, Box)` was `false`, the candidate dropped,
    // and `v = Box{}` bound the move assignment through the converting
    // constructor). The request follows the NORMAL FORM
    // (`constraint_requests_pending`): only an atom the short-circuit
    // reaches asks, and only for a class its operand needs complete.
    // While a request is pending the pick is UNDECIDED (no pin this
    // round), and the round after the drain the constraint decides from
    // the instance. A caller that cannot wait (no `undecided`
    // out-parameter) keeps the old path.
    // `C<T>` for the `T` of the template that the call stands in has no value: the call is resolved in an instance.
    const bool dependent = cand.associated_constraints() && request_key_is_dependent(out_mapping, out_pack_mapping);
    if (dependent && constraint_undecided) *constraint_undecided = true;
    if (undecided && !dependent && constraint_requests_pending(cand.associated_constraints(),
                                                 out_mapping, named_packs,
                                                 st, scope)) {
        *undecided = true;
        return kRankIncompat;
    }
    if (cand.associated_constraints() && !dependent) {
        const long waited_before = class_requests_waited_for();
        ConstraintResult cr = evaluate_associated_constraints(cand.associated_constraints(),
                                                    out_mapping,
                                                    named_packs,
                                                    st, scope);
        // A class the constraint names a member of has no instance yet.
        if (cr.undecided && undecided && class_requests_waited_for() != waited_before) {
            *undecided = true;
            return kRankIncompat;
        }
        if (cr.undecided && std::getenv("CPPLET_DBG_CONSTRAINT")) {
            std::fprintf(stderr, "[constraint] undecided template clause at %u:%u sat=%d\n",
                         cand.associated_constraints().first()->start_loc.line,
                         cand.associated_constraints().first()->start_loc.column, (int)cr.satisfied);
        }
        if (cr.undecided && constraint_undecided) *constraint_undecided = true;
        if (!cr.satisfied) {
            if (!cr.undecided && substitution_fails) *substitution_fails = true;
            if (!cr.undecided && constraint_failure) *constraint_failure = true;
            return kRankIncompat;
        }
    }
    const auto signature_fails = [&] {
        if (substitution_fails) *substitution_fails = true;
        return kRankIncompat;
    };
    const long signature_waited_before = class_requests_waited_for();
    // `f<B>(1)` with `using B = decltype(Box(h.t))`: `enable_if<same<B, Box<int>>>` needs the type.
    if (undecided && !dependent) {
        bool waits = false;
        (void)name_types_of_expression_arguments(out_mapping, out_pack_mapping, out_storage, st, scope, waits);
        if (waits) {
            note_class_request_waited_for();
            *undecided = true;
            return kRankIncompat;
        }
    }
    // #2150 — a USED default template argument that is provably
    // ill-formed after substitution removes the candidate.
    if (used_template_default_prunes(template_decl, out_mapping,
                                     out_pack_mapping, st, scope,
                                     explicit_template_args)) {
        return signature_fails();
    }
    // C++17 SFINAE via default template arg: `template<class T,
    // class = enable_if_t<P<T>>> f(T)`. After binding T, evaluate
    // each `enable_if_t<X>` default — if X folds to false the
    // candidate must be dropped (substitution into the default
    // would yield `typename enable_if<false, T>::type` which has
    // no `type` member, the canonical SFINAE failure shape). CB-42.
    {
        const Node& tps = *template_decl.children[0];
        for (const auto& tp : tps.children) {
            if (!tp || tp->kind != NodeKind::TemplateTypeParam) continue;
            const Node* default_n = nullptr;
            const Node* nm = nullptr;
            // TemplateTypeParam shape:
            //   [name, default]                      named, with default
            //   [name]                               named, no default
            //   [default]                            unnamed, with default
            //                                        — name slot omitted
            if (tp->children.size() >= 2
                && tp->children[0]
                && tp->children[0]->kind == NodeKind::NameRef) {
                nm = tp->children[0].get();
                default_n = tp->children[1].get();
            } else if (tp->children.size() == 1
                       && tp->children[0]
                       && tp->children[0]->kind != NodeKind::NameRef) {
                default_n = tp->children[0].get();
            }
            if (!default_n) continue;
            // Recognise `enable_if_t<X>` shape (alias template,
            // TemplateId with single arg). Both qualified (`std::
            // enable_if_t`) and unqualified are accepted.
            if (default_n->kind != NodeKind::TemplateId) continue;
            if (default_n->children.size() != 2) continue;
            const Node& head = *default_n->children[0];
            std::string_view alias_name;
            if (head.kind == NodeKind::NameRef) {
                alias_name = head.text;
            } else if (head.kind == NodeKind::QualifiedName
                       && !head.children.empty()
                       && head.children.back()
                       && head.children.back()->kind == NodeKind::NameRef) {
                alias_name = head.children.back()->text;
            }
            if (alias_name != "enable_if_t") continue;
            const Node& args_list = *default_n->children[1];
            if (args_list.kind != NodeKind::TemplateArgList) continue;
            if (args_list.children.empty() || !args_list.children[0]) continue;
            // Evaluate the bool predicate via the constraint
            // evaluator. It already handles concept-ids, logical
            // ops, var-templates folding to literal bools, and
            // intrinsic atoms via the same `substitute` path.
            ConstraintResult cr = evaluate_constraint(*args_list.children[0],
                                                      out_mapping,
                                                      out_pack_mapping,
                                                      st, scope);
            if (!cr.satisfied) return cr.undecided ? kRankIncompat : signature_fails();
            (void)nm;
        }
    }
    const long operator_classes_waited_for = g_operator_classes_waited_for;
    // Same idiom, the other spelling: the gate rides the TYPE of a
    // NON-type parameter rather than a defaulted type parameter —
    // `template<class T, typename enable_if<P<T>, int>::type = 0>`.
    // Substituting the bound `T` yields `enable_if<false, int>::type`,
    // which selects the EMPTY primary; [temp.deduct] makes that missing
    // member a substitution failure that REMOVES the candidate, not a
    // hard error (#606). The probe is `qualified_member_provably_missing`
    // above; #742 made it the one oracle for the whole signature.
    {
        const Node& tps = *template_decl.children[0];
        for (const auto& tp : tps.children) {
            if (!tp || tp->kind != NodeKind::TemplateNonTypeParam) continue;
            if (tp->children.empty() || !tp->children[0]) continue;
            if (signature_type_prunes(*tp->children[0], out_mapping,
                                      out_pack_mapping, st, scope,
                                      &param_list)) {
                return signature_fails();
            }
        }
    }
    // #742: the same failure in the RETURN TYPE and the PARAMETER
    // TYPES — `typename enable_if<P<T>, int>::type f(T)`,
    // `int f(T, typename T::value_type* = nullptr)`,
    // `typename T::value_type f(T)`. Before this, only the NTTP
    // spelling above and the trailing-decltype spelling below were
    // inspected, so the disabled arm won on declaration order and a
    // call whose ONLY candidate is disabled was accepted and run.
    if (ret_type
        && signature_type_prunes(*ret_type, out_mapping,
                                 out_pack_mapping, st, scope, &param_list)) {
        return signature_fails();
    }
    for (const auto& c : param_list.children) {
        if (!c || c->kind != NodeKind::ParamDecl
            || c->children.empty() || !c->children[0]) continue;
        if (signature_type_prunes(*c->children[0], out_mapping,
                                  out_pack_mapping, st, scope, &param_list)) {
            return signature_fails();
        }
    }
    // `enable_if_t<C<T>() + 1, int>` with an operator of `C<T>`, which has no instance yet.
    if (undecided && g_operator_classes_waited_for != operator_classes_waited_for) {
        *undecided = true;
        return kRankIncompat;
    }

    // Expression SFINAE in the RETURN TYPE. A trailing
    // `-> decltype(expr)` is part of the signature, so [temp.deduct]/8
    // makes a substitution failure inside it REMOVE the candidate from
    // the overload set — silently, not as a hard error. The classic
    // detection idiom `-> decltype(T().mem(), int())` relies on
    // exactly this: for a `T` with no `mem`, the substituted
    // expression is ill-formed and only the `(...)` fallback stays
    // viable. Nothing downstream noticed before — the decltype is
    // never evaluated for a call that already picked its callee — so
    // the disabled arm won on declaration order. #681.
    //
    // The oracle is `expression_well_formed`, the same one-sided
    // member-existence walker that decides a requires-expression's
    // simple requirements: it rejects only provably-ill-formed member
    // access and passes every shape it can't introspect, so an
    // unrecognised decltype never drops a viable candidate.
    if (ret_type
        && ret_type->kind == NodeKind::DecltypeExpr
        && ret_type->children.size() == 1
        && ret_type->children[0]) {
        SubstitutionResult sub = substitute(*ret_type->children[0],
                                             out_mapping, named_packs, st.target_info());
        if (!sub.ok || !sub.tree) return kRankIncompat;
        // The decltype may name the function's own parameters
        // (`-> decltype(t.mem(), int())`); substitute the parameter
        // list too so the oracle can type them.
        SubstitutionResult subbed_params =
            substitute(param_list, out_mapping, out_pack_mapping, st.target_info());
        // #2240 — judged from the template's own scope: access in a
        // trailing `decltype` is part of substitution, a SFINAE failure.
        if (!expression_well_formed(*sub.tree, st, scope,
                                     subbed_params.ok
                                         ? subbed_params.tree.get()
                                         : nullptr,
                                     g_substitution_scope)) {
            return signature_fails();
        }
    }
    // The signature names a member of a class that has no instance yet.
    if (undecided && class_requests_waited_for() != signature_waited_before) {
        *undecided = true;
        return kRankIncompat;
    }

    std::vector<const Node*> param_decls;
    bool c_ellipsis = false;
    for (const auto& c : param_list.children) {
        if (c->kind == NodeKind::ParamDecl) param_decls.push_back(c.get());
        else if (c->kind == NodeKind::VariadicEllipsis) c_ellipsis = true;
    }
    // Find pack position (if any) — supports mid-list.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < param_decls.size(); ++i) {
        if (param_decls[i]->is_pack) { pack_idx = i; break; }
    }
    const std::size_t head_count =
        (pack_idx == SIZE_MAX) ? param_decls.size() : pack_idx;
    const std::size_t tail_count =
        (pack_idx == SIZE_MAX) ? 0 : (param_decls.size() - pack_idx - 1);
    if (pack_idx == SIZE_MAX) {
        // Trailing defaulted params let the caller pass fewer args than
        // the template declares — same rule as for concrete candidates
        // in `pick_best`. Count contiguous trailing ParamDecls that
        // carry an `Init` slot (3-child shape) and accept any arg count
        // in `[size - trailing_defaults, size]`.
        std::size_t trailing_defaults = 0;
        for (auto it = param_decls.rbegin(); it != param_decls.rend(); ++it) {
            if ((*it)->children.size() >= 3) ++trailing_defaults;
            else break;
        }
        const std::size_t min_args = param_decls.size() - trailing_defaults;
        // A trailing `...` lifts the upper bound: every arg past the
        // fixed params is matched by the ellipsis.
        if (args.size() < min_args
            || (!c_ellipsis && args.size() > param_decls.size())) {
            return kRankIncompat;
        }
    } else {
        if (args.size() < head_count + tail_count) return kRankIncompat;
    }

    const Scope* param_scope = cand.owning_scope;
    int total = 0;
    auto rank_type_at = [&](const Node& declared, std::size_t arg_i) -> int {
        // #3160 — the parameter's ADJUSTED type ([dcl.fct]/5), as
        // deduction used: `T a[3]` ranks as `T*`, so `int loc[10]` and
        // an `int*` both reach it by the array-to-pointer / identity
        // conversion instead of failing against `int[3]`.
        const NodePtr adjusted_pattern = adjusted_parameter_pattern(declared);
        const Node& pattern = adjusted_pattern ? *adjusted_pattern : declared;
        // #1943 / #1515 — [dcl.init.ref]/5.4.4: an rvalue reference
        // never binds an lvalue, so a parameter declared `X&&` whose
        // `X` is not a bare template parameter (not a forwarding
        // reference, [temp.deduct.call]/3) makes the candidate NOT
        // VIABLE for an lvalue argument. `conversion_rank` only
        // charges the pair a penalty, which let the [ostream.rvalue]
        // inserter `operator<<(basic_ostream<C, T>&&, const U&)` win
        // `os << x` for an lvalue `os`, materialising a copy of the
        // stream. A forwarding reference keeps the old path (the
        // deduction already collapsed it for an lvalue); the test is
        // deduction's own `reference_param_kind` (w59-r3/r4), which
        // sees through aliases and reference collapsing (`Id<T>&&` is
        // forwarding, `LRef<T>&&` with `using LRef = X&` is `T&` and
        // binds the lvalue) and refuses `const T&&` and an enclosing
        // class's `T&&`.
        if (pattern.kind == NodeKind::PointerType && cv_parameter_is_function(pattern, out_mapping, st,
                                                                              scope))
            return kRankIncompat;
        const bool rvalue_reference = reference_param_kind(&template_decl, pattern)
                                      == ReferenceParamKind::RValue;
        const bool lvalue_at_rvalue_reference =
            rvalue_reference && value_category::is_lvalue_expr_shape(*args[arg_i]);
        if (rvalue_reference && literal_at_bare_parameter(*args[arg_i], pattern, out_mapping))
            return kRankIncompat;

        SubstitutionResult sub = substitute(pattern, out_mapping, out_pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree) return kRankIncompat;
        // `decltype(x)` with an earlier parameter `x`: of its substituted type.
        if (names_parameter_in_decltype(pattern)) {
            const Scope* const params = parameter_scope_of_atom(pattern, out_mapping, out_pack_mapping, st,
                                                                param_scope, nullptr);
            if (params != param_scope) {
                pin_parameters(*sub.tree, *params);
                name_decltypes(sub.tree, st, params);
            }
        }
        if (const int of_set = rank_function_set_argument(*args[arg_i], *sub.tree, st, param_scope, scope);
            of_set == kRankExact || of_set == kRankIncompat) return of_set;
        // #1846 — the substituted parameter type is the type the
        // instance will have ([temp.deduct]/7): `typename tr<int*>::type`
        // is read through whichever specialisation `tr<int*>` selects.
        // As written, `conversion_rank` could read it only through a
        // MATERIALISED instance (`resolve_qname_member`) — none exists
        // before the pick — so the position ranked incompatible and the
        // CB-55 fallback below made it a user-defined conversion:
        // `f(T, tr_t<T>)` lost an exact match to `f(T, long)`. When the
        // parameter's core (below cv / reference / pointer) IS such a
        // member of a class-template id, or an alias-template id, reduce
        // it through the one instance-free walker
        // (`reduce_inferred_alias_ids`), whose member leg selects the
        // specialisation with `select_specialization` over the
        // default-COMPLETED argument list — the list and the selector
        // the materialising path uses, so the answer is the instance's
        // (void_t detection partials and explicit specialisations
        // included). It commits only a fully reduced shape; anything
        // else stays as written and ranks as before. Other parameters
        // are not touched — reducing every parameter re-spelled
        // `storage<…, std::string, …>&` and lost std::visit's `vrun`.
        name_member_templates(*sub.tree, st);
        reduce_leading_member_type(sub.tree, st);
        {
            const Node* core = sub.tree.get();
            while (core
                   && (core->kind == NodeKind::QualifiedType
                       || core->kind == NodeKind::ReferenceType
                       || core->kind == NodeKind::PointerType)
                   && !core->children.empty()) {
                core = core->children[0].get();
            }
            const bool member_of_tid =
                core && core->kind == NodeKind::QualifiedName
                && core->children.size() >= 2
                && core->children[core->children.size() - 2]
                && core->children[core->children.size() - 2]->kind
                       == NodeKind::TemplateId;
            if (member_of_tid
                || (core && template_id_names_alias_template(*core))) {
                reduce_inferred_alias_ids(sub.tree, st);
            }
        }
        adjust_parameter_type(sub.tree, st, param_scope);   // `f(const Q&, typename Q::fn)` for `using fn = int(int);`
        // /5.4.1: an lvalue of another type is converted, and the reference binds the temporary.
        if (lvalue_at_rvalue_reference) {
            const NodePtr type = infer_operand_type(*args[arg_i], st, scope);
            if (!type || sub.tree->kind != NodeKind::ReferenceType
                || refbind::ref_binding(*type, top_cv_quals(*type), refbind::Category::LValue, *sub.tree, st,
                                        scope, param_scope, /*allow_udc=*/true).verdict
                       != refbind::Verdict::ViaTemporary) return kRankIncompat;
        }

        if (args[arg_i]->kind == NodeKind::InitList) {
            const ListConversion seq = list_conversion(*args[arg_i], *sub.tree,
                st, scope, param_scope, registry);
            if (!seq.known && undecided) *undecided = true;
            if (!seq.known || seq.rank == kRankIncompat) return kRankIncompat;
            const bool il = initializer_list_element(*sub.tree, st, param_scope, registry);
            return list_argument_rank(seq.rank, il);
        }
        NodePtr inferred = infer_operand_type(*args[arg_i], st, scope);
        // [temp.deduct.call]/2 — an array-reference parameter
        // suppresses the string literal's array-to-pointer decay.
        // Deduction already binds `N` from the literal's length; rank
        // against the same un-decayed `const char[N]` or the
        // substituted `const char (&)[N]` param looks incompatible and
        // the candidate is dropped, leaving the call with no instance
        // at all. #353.
        if (NodePtr undecayed =
                undecayed_string_literal_arg(*args[arg_i], *sub.tree)) {
            inferred = std::move(undecayed);
        }
        int r = 0;
        if (inferred) {
            const refbind::Category cat =
                arg_category(*args[arg_i], inferred.get(), st, scope);
            const Node* rank_arg = inferred.get();
            const Node* rank_param = sub.tree.get();
            by_value_param_views(rank_arg, rank_param, st, scope, param_scope);   // #1818
            if (null_pointer_constant_for(*args[arg_i], *rank_param, st, param_scope, registry))
                rank_arg = nullptr_t_builtin_node();
            r = conversion_rank(*rank_arg, *rank_param, st, scope, param_scope,
                                 /*allow_udc=*/true, cat);
            r = decided_standard_rank(r, *args[arg_i], *rank_arg, cat, *sub.tree, st, scope,
                                     param_scope);
            // `std::nullptr_t`, or a class made from a pointer, as for a function.
            if (r == kRankIncompat && ast_helpers::is_zero_literal(*args[arg_i])) {
                r = conversion_rank(*nullptr_t_builtin_node(), *rank_param, st, scope, param_scope,
                                     /*allow_udc=*/true, cat);
                if (r != kRankIncompat && r < kRankConversion) r = kRankConversion;
            }
            // Trait-member-typed param fallback: substituting
            // `typename C<T>::member` doesn't reduce the
            // QualifiedName to its underlying type, so the
            // `conversion_rank` may bail on a perfectly viable
            // call (e.g. `std::next(it, 3)` — second param is
            // `typename iterator_traits<InputIt>::difference_type`,
            // which is `ptrdiff_t` post-spec but stays as a
            // QualifiedName here). Accept the arg with a
            // user-conversion rank so the candidate stays viable;
            // a more-specialised concrete overload, if any,
            // outranks it on tiebreak. CB-55.
            if (r == kRankIncompat) {
                const Node* probe = sub.tree.get();
                // Peel `const` / reference wrappers; the
                // problematic shape is the inner QualifiedName.
                while (probe
                       && (probe->kind == NodeKind::QualifiedType
                            || probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::PointerType)) {
                    if (probe->children.empty()) { probe = nullptr; break; }
                    probe = probe->children[0].get();
                }
                if (probe && probe->kind == NodeKind::QualifiedName
                    && !probe->children.empty()
                    && probe->children[0]
                    && probe->children[0]->kind == NodeKind::TemplateId) {
                    r = kRankUserConversion;
                }
                // CB-105 — same trait-member shape, but reached
                // through a class-scope `using const_iterator =
                // typename allocator_traits<A>::const_pointer;`
                // alias. After substitute the param-type slot is a
                // bare NameRef pointing at the instance's alias
                // decl, not the QualifiedName itself; peel through
                // the alias and re-check for the same wildcard
                // shape so e.g. `vector::insert(const_iterator,
                // InputIt, InputIt)` stays viable against a
                // `(const int*, int*, int*)` call.
                if (r == kRankIncompat) {
                    auto local_unwrap_step = [](const Node* n) -> const Node* {
                        if (!n) return n;
                        if (n->kind != NodeKind::NameRef
                            && n->kind != NodeKind::QualifiedName) return n;
                        const Declaration* d = n->resolved_decl;
                        if (!d || !d->ast_node) return n;
                        const Node& decl = *d->ast_node;
                        if (decl.kind == NodeKind::UsingAliasDecl
                            && decl.children.size() >= 2) {
                            return decl.children[1].get();
                        }
                        if (decl.kind == NodeKind::TypedefDecl
                            && !decl.children.empty()) {
                            return decl.children[0].get();
                        }
                        return n;
                    };
                    const Node* peeled = sub.tree.get();
                    for (int depth = 0; depth < 8 && peeled; ++depth) {
                        const Node* next = local_unwrap_step(peeled);
                        if (!next || next == peeled) break;
                        peeled = next;
                    }
                    if (peeled && peeled != sub.tree.get()) {
                        const Node* inner = peeled;
                        while (inner
                               && (inner->kind == NodeKind::QualifiedType
                                    || inner->kind == NodeKind::ReferenceType
                                    || inner->kind == NodeKind::PointerType)) {
                            if (inner->children.empty()) { inner = nullptr; break; }
                            inner = inner->children[0].get();
                        }
                        if (inner && inner->kind == NodeKind::QualifiedName
                            && !inner->children.empty()
                            && inner->children[0]
                            && inner->children[0]->kind == NodeKind::TemplateId) {
                            r = kRankUserConversion;
                        } else {
                            // The alias may peel all the way to a
                            // concrete structural type (`const int*`
                            // after `const_iterator → const_pointer
                            // → pointer → int*`). Re-rank against
                            // that.
                            int r2 = conversion_rank(*inferred, *peeled,
                                                      st, scope, param_scope,
                                                      /*allow_udc=*/true, cat);
                            if (r2 != kRankIncompat) r = r2;
                        }
                    }
                }
            }
        }
        // `f<int>(1)` for `f(E<T>)`: whether `E<int>` takes the argument is known when the class
        // is made ([temp.inst]/2).
        if (r == kRankIncompat && undecided && !semantics::in_final_fold()
            && request_parameter_class(*sub.tree, param_scope, st)) *undecided = true;
        out_storage.push_back(std::move(sub.tree));
        return r;
    };
    auto rank_pos = [&](std::size_t param_i, std::size_t arg_i) -> int {
        const Node& pd = *param_decls[param_i];
        return pd.children.empty() ? kRankIncompat : rank_type_at(*pd.children[0], arg_i);
    };

    // For shorter-than-declared (defaulted-tail) calls, only rank the
    // supplied positions; the trailing defaults add zero cost.
    const std::size_t ranked_count = (pack_idx == SIZE_MAX)
        ? std::min(head_count, args.size())
        : head_count;
    for (std::size_t i = 0; i < ranked_count; ++i) {
        int r = rank_pos(i, i);
        if (r == kRankIncompat) return kRankIncompat;
        if (out_ranks) out_ranks->push_back(r);
        total += r;
    }
    // #2206 — an explicitly bound pack can accept a braced argument,
    // which must receive the same list-conversion rank as a fixed
    // parameter. Pointer-pattern packs also need concrete per-element
    // conversion checks: deduction alone does not validate T*& binding.
    if (pack_idx != SIZE_MAX) {
        const std::size_t pack_end = args.size() - tail_count;
        bool has_braced_pack_arg = false;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            if (args[i] && args[i]->kind == NodeKind::InitList)
                has_braced_pack_arg = true;
        }
        const Node* pack_pattern = param_decls[pack_idx]->children.empty()
            ? nullptr : param_decls[pack_idx]->children[0].get();
        while (pack_pattern && (pack_pattern->kind == NodeKind::ReferenceType
                               || pack_pattern->kind == NodeKind::QualifiedType)
               && !pack_pattern->children.empty())
            pack_pattern = pack_pattern->children[0].get();
        // #2813 — a COMPOUND pattern (`const S<T>&...`, `P<T, U>&...`),
        // whose core below the wrappers is not the pack's bare name, is
        // ranked per element too: its elements were deduced through the
        // whole pattern, derived-to-base included, which no exact rank
        // stands for.
        const Node* pack_core = pack_pattern;
        while (pack_core && (pack_core->kind == NodeKind::ReferenceType
                             || pack_core->kind == NodeKind::QualifiedType
                             || pack_core->kind == NodeKind::PointerType)
               && !pack_core->children.empty())
            pack_core = pack_core->children[0].get();
        const bool per_element_pack = pack_pattern
            && (pack_pattern->kind == NodeKind::PointerType
                || (pack_core && pack_core->kind != NodeKind::NameRef));
        if (has_braced_pack_arg || per_element_pack) {
            // The shared FunctionType substitution arm expands each
            // ParamDecl pack into concrete parameter slots. A bare
            // ParamList substitution does not perform that expansion.
            Node signature;
            signature.kind = NodeKind::FunctionType;
            signature.children.push_back(deep_copy(param_list));
            SubstitutionResult expanded = substitute(signature, out_mapping,
                                                      out_pack_mapping, st.target_info());
            std::vector<const Node*> params;
            if (expanded.ok && expanded.tree
                && !expanded.tree->children.empty()
                && expanded.tree->children[0]) {
                for (const auto& pd : expanded.tree->children[0]->children) {
                    if (pd && pd->kind == NodeKind::ParamDecl)
                        params.push_back(pd.get());
                }
            }
            if (params.size() != args.size()) {
                if (undecided) *undecided = true;
                return kRankIncompat;
            }
            for (std::size_t i = head_count; i < pack_end; ++i) {
                int r = kRankExact;
                if (args[i] && args[i]->kind == NodeKind::InitList) {
                    if (params[i]->children.empty() || !params[i]->children[0]) {
                        if (undecided) *undecided = true;
                        return kRankIncompat;
                    }
                    const Node& pt = *params[i]->children[0];
                    const ListConversion seq = list_conversion(*args[i], pt,
                        st, scope, param_scope, registry);
                    if (!seq.known && undecided) *undecided = true;
                    if (!seq.known || seq.rank == kRankIncompat)
                        return kRankIncompat;
                    r = list_argument_rank(seq.rank,
                        initializer_list_element(pt, st, param_scope, registry));
                } else if (per_element_pack) {
                    if (params[i]->children.empty() || !params[i]->children[0])
                        return kRankIncompat;
                    auto inferred = infer_operand_type(*args[i], st, scope);
                    if (!inferred) return kRankIncompat;
                    const refbind::Category cat = arg_category(*args[i], inferred.get(), st, scope);
                    const Node* at = inferred.get();
                    const Node* pt = params[i]->children[0].get();
                    by_value_param_views(at, pt, st, scope, param_scope);
                    r = conversion_rank(*at, *pt, st, scope, param_scope, true, cat);
                    if (r == kRankIncompat) return kRankIncompat;
                }
                if (out_ranks) out_ranks->push_back(r);
                total += r;
            }
            out_storage.push_back(std::move(expanded.tree));
        } else {
            // [dcl.init.ref]/5: `T&...` takes no rvalue, unless `T` is const, and `const T&&...`
            // no lvalue. `T&&...` and `const T&...` take each argument they deduce `T` from. An
            // element that is given, not deduced, ranks as the parameter of that type.
            const Node* const written = param_decls[pack_idx]->children.empty()
                ? nullptr : param_decls[pack_idx]->children[0].get();
            const Node* const referent = written && written->kind == NodeKind::ReferenceType
                && !written->children.empty() ? written->children[0].get() : nullptr;
            const bool rvalue_ref = written && written->punct_id == PunctuatorId::LogicalAnd;
            const bool is_const = referent && referent->kind == NodeKind::QualifiedType;
            const bool checked = referent && rvalue_ref == is_const;
            const auto elements = pack_core && written && (checked || given_elements)
                ? out_pack_mapping.find(pack_core->text) : out_pack_mapping.end();
            std::vector<int> ranks(pack_end - head_count, kRankExact);
            for (std::size_t i = head_count; elements != out_pack_mapping.end() && i < pack_end; ++i) {
                const std::size_t e = i - head_count;
                if (e >= elements->second.size() || !elements->second[e] || !args[i]
                    || (!checked && e >= given_elements)) break;
                const SubstitutionMap element{{elements->first, elements->second[e]}};
                const SubstitutionResult param = substitute(*written, element, {}, st.target_info());
                if (e < given_elements && param.ok && param.tree) {
                    ranks[e] = rank_type_at(*param.tree, i);
                    if (ranks[e] == kRankIncompat) return kRankIncompat;
                    total += ranks[e];
                    continue;
                }
                const NodePtr inferred = infer_operand_type(*args[i], st, scope);
                if (inferred && param.ok && param.tree
                    && standard_sequence(*args[i], *inferred,
                                         arg_category(*args[i], inferred.get(), st, scope),
                                         *param.tree, st, scope, scope).state
                        == StandardSequence::State::NotViable) return kRankIncompat;
            }
            // Ordinary deduced pack positions carry the same historical
            // exact rank as their scalar total, but must occupy a slot
            // in the per-argument vector used for pairwise comparison.
            if (out_ranks) out_ranks->insert(out_ranks->end(), ranks.begin(), ranks.end());
        }
    }
    if (tail_count > 0) {
        const std::size_t tail_arg_base = args.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            int r = rank_pos(pack_idx + 1 + k, tail_arg_base + k);
            if (r == kRankIncompat) return kRankIncompat;
            if (out_ranks) out_ranks->push_back(r);
            total += r;
        }
    }
    // Args past the fixed params of a `...` candidate cost
    // `kRankEllipsis` each — the worst conversion sequence, so any
    // other viable overload outranks this one.
    if (c_ellipsis && pack_idx == SIZE_MAX && args.size() > head_count) {
        for (std::size_t i = head_count; i < args.size(); ++i) {
            if (args[i]->kind == NodeKind::InitList) return kRankIncompat;
            if (out_ranks) out_ranks->push_back(kRankEllipsis);
            total += kRankEllipsis;
        }
    }
    // Other pack-position args retain the historical zero cost once
    // deduction has bound them.
    return total;
}

namespace {

// Whether a member template is that of the pattern of a class template: it is
// called through an object whose class is not known before the caller is
// instantiated, which then picks again, from the class. An instance made of
// the pattern has no arguments for the parameters of the class.
bool member_of_class_pattern(const Declaration& tmpl) {
    const Scope* s = tmpl.owning_scope;
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    const Declaration* const cls = s && s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
    return cls && (cls->is_template || cls->template_decl_node)
        && std::find(cls->hidden_friends.begin(), cls->hidden_friends.end(), &tmpl) == cls->hidden_friends.end();
}

}  // namespace

// The function of `pick`, which is a template. What a template without an answer about its constraints gives is asked again.
static const Declaration* make_instance(const PickResult& pick, const Declaration* outer_class_inst, SymbolTable& st,
                                        InstanceRegistry& registry, Diagnostics& diagnostics) {
    const std::size_t before = registry.entries().size();
    const Declaration* const made = instantiate_on_demand(*pick.template_decl->template_decl_node, pick.template_mapping,
                                                          pick.template_pack_mapping, outer_class_inst, st, registry, diagnostics);
    if (pick.on_trust) registry.note_made_on_trust(made, before);
    return made;
}

// Materialise a PickResult into a concrete Declaration. If the pick
// is already concrete, returns it as-is. If it's a template win,
// triggers on-demand instantiation and returns the resulting
// specialization's Declaration. Returns nullptr on materialisation
// failure (depth limit, malformed) or when the pick is empty.
const Declaration* materialise_pick(PickResult& pick,
                                     SymbolTable& st,
                                     InstanceRegistry& registry,
                                     Diagnostics& diagnostics,
                                     const Scope* scope) {
    if (pick.concrete) return pick.concrete;
    // time7 — an instantiation is no operator site's business.
    OperandTypeMemoSuspend operand_memo_off;
    if (pick.template_decl && pick.template_decl->template_decl_node) {
        // #1201 — the picker is the request root that raised 75 701 of
        // the 75 701 refused requests on the unit corpus: this call is
        // being resolved inside an UNINSTANTIATED PRIMARY body, so the
        // deduced mapping binds the primary's own parameters
        // (`declval<U>`, `swap<T1>`, `__swap_fn::operator()<U>`). There
        // is no answer to materialise yet — the per-instance resolve
        // picks the same call again with concrete arguments. Ask the
        // gate's own predicate here rather than letting the gate refuse
        // us, so a dependent key reaching `materialize_one` can be the
        // internal-invariant assertion it now is.
        if (request_key_is_dependent(pick.template_mapping,
                                     pick.template_pack_mapping)
            || member_of_class_pattern(*pick.template_decl)
            || semantics::type_argument_is_class_pattern(*pick.template_decl->template_decl_node, pick.template_mapping, scope)) {
            return nullptr;
        }
        complete_deduced_arguments(pick.template_mapping, pick.template_pack_mapping,
                                   pick.mapping_storage, st.target_info());
        return make_instance(pick, /*outer_class_inst=*/nullptr, st, registry, diagnostics);
    }
    return nullptr;
}

namespace {

// #2127 — the class-template INSTANCE that declares the member template
// `tmpl` a pick materialises, when that class is a BASE of the
// RECEIVER's instance `outer` (`Base<int, long>` reached from
// `D<int, long>`). `tmpl` picked out of an instance's own class scope
// (the `Base<int, long>` clone a derived object inherits) belongs to
// that instance; `tmpl` picked out of a PRIMARY's class scope (a base
// walk that met the primary CB-211 records in `bases`, a
// using-declaration resolved in the primary) belongs to an instance of
// that primary among the receiver's bases — and WHICH one is a
// member-name-lookup question ([class.member.lookup]) with ONE answer
// or NONE: walking from the receiver, a class whose using-declaration
// names the member through an instance of the template
// (`using B<long>::operator+=;`) answers with the instance its
// qualifier NAMES and hides its own bases; otherwise every instance
// of the template among the bases (`class_template_base_instance_
// scopes` — all BaseSpecs, never the first) is a declaring class.
// Exactly one distinct instance is the answer; two (`DT<long> :
// B<char>, B<long>` with no using-declaration — ill-formed, the
// lookup is ambiguous — or a using-declaration this layer cannot
// spell next to a second instance), an instance not filed yet, or a
// clone of an instance the lookup does not reach, answer NULL: the
// caller keeps its outer, as before #2127 — a first match or a
// base-order preference would bind the body to the wrong subobject's
// class silently. Null too when `tmpl` belongs to the receiver's OWN
// class — in whatever guise: a user-written specialisation PATTERN
// (`template<> struct S<void>`) whose filed instance is the receiver
// is not a base, and its methods must stay with the instance the IR
// binds them to —, or to a non-template class.
static const Declaration* declaring_class_instance(
        SymbolTable& st, const Declaration* tmpl, const Declaration* outer) {
    const Scope* s = tmpl ? tmpl->owning_scope : nullptr;
    if (!s || s->kind != ScopeKind::Class) return nullptr;
    const Declaration* o = s->owning_decl;
    if (!o || !outer || !outer->is_specialization || o == outer) {
        return nullptr;
    }
    // `tmpl` is a member of the class `o` names: a filed instance (its
    // clone's scope) or a primary class template.
    const bool from_instance = o->is_specialization;
    if (from_instance && !(o->specialization_of && o->introduced_scope)) {
        return nullptr;
    }
    // The class template whose instances can declare `tmpl`, and the
    // TemplateParams wrapper its `introduced_scope` is re-pointed at.
    const Declaration* primary = from_instance ? o->specialization_of : o;
    const Scope* primary_params =
        from_instance ? primary->introduced_scope : s->parent;
    auto names_primary = [&](const Declaration* d) {
        return d && (d == primary
                     || (d->introduced_scope && primary_params
                         && d->introduced_scope == primary_params));
    };
    if (!from_instance && names_primary(outer->specialization_of)) {
        return nullptr;
    }
    std::vector<const Declaration*> found;
    bool unknown = false;
    auto note = [&](const Declaration* inst) {
        if (!inst || !inst->is_specialization || !inst->introduced_scope) {
            unknown = true;
            return;
        }
        if (std::find(found.begin(), found.end(), inst) == found.end()) {
            found.push_back(inst);
        }
    };
    std::vector<const Declaration*> level{outer};
    std::unordered_set<const Declaration*> visited{outer};
    for (int depth = 0; depth < 16 && !level.empty(); ++depth) {
        std::vector<const Declaration*> next;
        for (const Declaration* cur : level) {
            std::vector<Scope*> named;
            using_declared_instance_scopes(st, cur, tmpl->name, primary,
                                           named);
            if (!named.empty()) {
                for (const Scope* ns : named) note(ns->owning_decl);
                continue;
            }
            for (const Declaration* b : cur->bases) {
                if (!b) continue;
                if (b->is_specialization && names_primary(b->specialization_of)) {
                    note(b);
                    continue;
                }
                std::vector<Scope*> insts;
                class_template_base_instance_scopes(cur, b, insts);
                if (names_primary(b)) {
                    // An instance of the template declares the member
                    // itself; its own bases are hidden behind it.
                    if (insts.empty()) unknown = true;
                    for (const Scope* is : insts) note(is->owning_decl);
                    continue;
                }
                if (insts.empty()) {
                    if (visited.insert(b).second) next.push_back(b);
                }
                for (const Scope* is : insts) {
                    const Declaration* step = is->owning_decl;
                    if (step && visited.insert(step).second) {
                        next.push_back(step);
                    }
                }
            }
        }
        level = std::move(next);
    }
    if (unknown || found.size() != 1) return nullptr;
    if (from_instance && found.front() != o) return nullptr;
    return found.front();
}

// Whether `tmpl` is a member template of a class that is no template, at namespace scope or inside of such a
// class or of an instance (`O<char>::Base`): its outer instance is never the receiver's class, and the instance
// around it is written into the body and the key already.
static bool member_of_plain_class(const Declaration& tmpl) {
    const Scope* s = tmpl.owning_scope;
    if (!s || s->kind != ScopeKind::Class) return false;
    for (const Scope* const own = s; s; s = s->parent) {
        if (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) continue;
        const Declaration* const cls = s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
        if (cls && cls->is_specialization && s != own) return true;
        if (!cls || cls->is_template || cls->template_decl_node || cls->is_specialization) return false;
    }
    return true;
}

}  // namespace

const Declaration* materialise_pick_with_outer(
    PickResult& pick,
    const Declaration* outer_class_inst,
    SymbolTable& st,
    InstanceRegistry& registry,
    Diagnostics& diagnostics,
    const Scope* scope) {
    if (pick.concrete) return pick.concrete;
    if (pick.template_decl && pick.template_decl->template_decl_node) {
        // #2127 — the outer of a member template is the instance that
        // DECLARES it. Every caller names the RECEIVER's instance, which
        // for a member inherited from a class-template base (`D<int,
        // long>` reaching `Base<int, long>::operator=<T>`, directly or
        // through `using Base<Types...>::operator=;`) is the derived
        // class: the body's members (`v`) and the base's own
        // parameters were then looked up in the wrong class.
        if (const Declaration* own =
                declaring_class_instance(st, pick.template_decl,
                                         outer_class_inst)) {
            outer_class_inst = own;
        } else if (member_of_plain_class(*pick.template_decl)) {
            // Filed in the receiver's instance, `DD<int>::size<int>` would
            // hide `base::size` from the next call on a `DD<int>`.
            outer_class_inst = nullptr;
        }
        // #1201 — same root, same question (see `materialise_pick`).
        // The outer instance binds the ENCLOSING class's parameters;
        // it does not make the picked member template's own deduced
        // arguments concrete.
        if (request_key_is_dependent(pick.template_mapping,
                                     pick.template_pack_mapping)
            || (!outer_class_inst && member_of_class_pattern(*pick.template_decl))
            || semantics::type_argument_is_class_pattern(*pick.template_decl->template_decl_node, pick.template_mapping, scope)) {
            return nullptr;
        }
        complete_deduced_arguments(pick.template_mapping, pick.template_pack_mapping,
                                   pick.mapping_storage, st.target_info());
        return make_instance(pick, outer_class_inst, st, registry, diagnostics);
    }
    return nullptr;
}

}  // namespace overload_internal
