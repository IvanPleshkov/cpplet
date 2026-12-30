// Types of expressions and deduction: which type is it — aliases, the class behind a type (`resolve_class_decl_for_type`),
// arrays and cv, and whether two types are equal (`types_equal`).
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"

namespace deduce_internal {

// Forwarding-reference deduction needs each argument's value category
// ([temp.deduct.call]/3: an lvalue argument makes `T&&` deduce `T = U&`).
// It reads `value_category::is_lvalue_expr_shape` DIRECTLY, as does
// overload_conversions.cpp's reference-binding tie-break — the two used to keep
// copies that drifted (#347), then kept identical one-line `is_lvalue_arg`
// wrappers over the shared predicate until #1052 D1 deleted both. See
// value_category.h for the rules and for why resolve_auto.cpp's
// narrower `decltype(auto)` classifier stays separate.

NodePtr make_builtin(KeywordId kw, const Node& loc_src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BuiltinType;
    n->keyword_id = kw;
    n->start_loc = loc_src.start_loc;
    n->end_loc = loc_src.end_loc;
    return n;
}

// `decltype(sizeof(...))` — the canonical underlying type of
// `std::size_t` (`<cstddef>` defines `using size_t =
// decltype(sizeof(0));`), the target's `size_type` (T2).
bool is_sizeof_decltype(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        && !n.children.empty() && n.children[0]
        && (n.children[0]->kind == NodeKind::SizeofExpr
            || n.children[0]->kind == NodeKind::SizeofType);
}

// The target's `size_t` spelled as a BuiltinType (T2, #2300: the
// `size_type` kind, `unsigned long` on LP64, `unsigned int` on ILP32) —
// the ONE node `size_t_type_node` builds, which overload_types.cpp's
// `size_t_builtin_node` builds too, so the two layers agree on what a
// `size_t`-typed expression converts like.
NodePtr make_size_t_builtin(const Node& loc_src, const target::TargetInfo& ti) {
    return semantics::size_t_type_node(loc_src,
                                       ti);
}

bool spell_instance_key(const Node& n, KeyPath path, bool strip_defaults,
                        std::string& out, const target::TargetInfo& ti) {
    return canonical::spell(n, canonical::as_registered(ti, path, strip_defaults),
                            out, canonical::Pos::Head);
}

}  // namespace deduce_internal

// Substitute written alias arguments into the target. Defaults use the
// shared filler, concrete packs use substitute(), and a deduction
// pattern's single pack passthrough retains its expansion shape.
NodePtr expand_over_template_params(const Node& pattern,
                                    const Declaration& alias_decl,
                                    const Node& written) {
    if (pattern.kind != NodeKind::TemplateId
        || pattern.children.size() < 2 || !pattern.children[1]) {
        return nullptr;
    }
    const Node* tdn = alias_decl.template_decl_node;
    if (!tdn || tdn->kind != NodeKind::TemplateDecl
        || tdn->children.empty() || !tdn->children[0]
        || tdn->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node& params = *tdn->children[0];
    const Node& args = *pattern.children[1];
    // name → replacement (whole pattern-arg node). Pack params map
    // the PackExpansion arg wholesale.
    SubstitutionMap repl;
    SubstitutionPackMap packs;
    std::string_view pattern_pack;   // the pack given an expansion, and its arguments
    std::vector<const Node*> pattern_elements;
    std::vector<NodePtr> owned_defaults;
    std::size_t ai = 0;
    for (const auto& pp : params.children) {
        if (!pp) continue;
        const Node* name_node = nullptr;
        if (pp->kind == NodeKind::TemplateTypeParam
            && !pp->children.empty()) {
            name_node = pp->children[0].get();
        } else if ((pp->kind == NodeKind::TemplateNonTypeParam
                    || pp->kind == NodeKind::TemplateTemplateParam)
                   && pp->children.size() >= 2) {
            name_node = pp->children[1].get();
        }
        if (!name_node || name_node->kind != NodeKind::NameRef) {
            return nullptr;
        }
        if (pp->is_pack) {
            bool dependent_pack = false;
            for (std::size_t k = ai; k < args.children.size(); ++k) {
                if (args.children[k] && args.children[k]->kind == NodeKind::PackExpansion)
                    dependent_pack = true;
            }
            if (dependent_pack) {
                // `is<H, I...>`: an expansion among the arguments stays
                // one. Concrete arguments use the shared pack
                // substitution engine, including an empty pack.
                pattern_pack = name_node->text;
                for (std::size_t k = ai; k < args.children.size(); ++k)
                    if (args.children[k]) pattern_elements.push_back(args.children[k].get());
            } else {
                auto& bound = packs[name_node->text];
                for (std::size_t k = ai; k < args.children.size(); ++k)
                    bound.push_back(args.children[k].get());
            }
            ai = args.children.size();
            break;
        }
        if (ai < args.children.size()) {
            repl[name_node->text] = args.children[ai].get();
            ++ai;
        } else {
            const Node* dflt = ast_helpers::template_param_default(*pp);
            if (!dflt || !alias_decl.owning_scope) return nullptr;
            NodePtr filled = fill_default_arg(*dflt, repl, nullptr, pattern,
                                              target_of(*alias_decl.owning_scope));
            if (!filled) return nullptr;
            repl[name_node->text] = filled.get();
            owned_defaults.push_back(std::move(filled));
        }
    }
    if (ai < args.children.size()) return nullptr;
    if (!packs.empty()) {
        if (!alias_decl.owning_scope) return nullptr;
        NodePtr target = deep_copy(written);
        std::function<void(Node&)> mark = [&](Node& n) {
            if (n.kind == NodeKind::NameRef && (repl.count(n.text) || packs.count(n.text)))
                n.is_dependent = true;
            for (auto& c : n.children) if (c) mark(*c);
        };
        mark(*target);
        SubstitutionResult sub = substitute(*target, repl, packs,
                                            target_of(*alias_decl.owning_scope));
        return sub.ok ? std::move(sub.tree) : nullptr;
    }
    if (repl.empty() && pattern_pack.empty()) return nullptr;
    // Copy the alias target replacing referenced param names. `P...` over the
    // pack is `P` with each argument, and an argument that is an expansion
    // gives an expansion again. The pack named otherwise has to be another pack.
    const auto is_expansion = [](const Node& n) {   // `P...`, the parameter `P...` of a function type
        return (n.kind == NodeKind::PackExpansion || (n.kind == NodeKind::ParamDecl && n.is_pack))
            && !n.children.empty() && n.children[0];
    };
    const std::function<bool(const Node&)> names_pack = [&](const Node& n) {
        if (n.kind == NodeKind::NameRef) return n.text == pattern_pack;
        return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && !is_expansion(*c) && names_pack(*c);
        });
    };
    bool readable = true;
    const Node* element = nullptr;   // what the pack stands for inside `P`
    std::function<NodePtr(const Node&)> copy_subst =
        [&](const Node& n) -> NodePtr {
        if (n.kind == NodeKind::NameRef) {
            auto it = repl.find(n.text);
            if (it != repl.end() && it->second) {
                return deep_copy(*it->second);
            }
            if (!pattern_pack.empty() && n.text == pattern_pack) {
                const Node* const only = pattern_elements.size() == 1 && !pattern_elements[0]->children.empty()
                    ? pattern_elements[0]->children[0].get() : nullptr;
                if (element) return deep_copy(*element);
                if (only && only->kind == NodeKind::NameRef) return deep_copy(*only);
                readable = false;
            }
        }
        auto out = std::make_unique<Node>();
        out->kind = n.kind;
        out->start_loc = n.start_loc;
        out->end_loc = n.end_loc;
        out->keyword_id = n.keyword_id;
        out->punct_id = n.punct_id;
        out->text = n.text;
        out->int_value = n.int_value;
        out->type_modifiers = n.type_modifiers;
        out->is_pack = n.is_pack;
        out->resolved_decl = n.resolved_decl;
        for (const auto& c : n.children) {
            if (!c) { out->children.push_back(nullptr); continue; }
            if (!pattern_pack.empty() && is_expansion(*c) && names_pack(*c->children[0])) {
                const Node* const outer = element;
                for (const Node* given : pattern_elements) {
                    const bool again = is_expansion(*given);
                    element = again ? given->children[0].get() : given;
                    NodePtr one = copy_subst(*c->children[0]);
                    if (again || c->kind == NodeKind::ParamDecl) {
                        NodePtr whole = deep_copy(*c);
                        whole->is_pack = again && c->is_pack;
                        whole->children[0] = std::move(one);
                        one = std::move(whole);
                    }
                    out->children.push_back(std::move(one));
                }
                element = outer;
                continue;
            }
            out->children.push_back(copy_subst(*c));
        }
        return out;
    };
    NodePtr target = copy_subst(written);
    return readable ? std::move(target) : nullptr;
}

NodePtr expand_alias_template_pattern(const Node& pattern,
                                      const Declaration& alias_decl) {
    const Node* ad = alias_decl.ast_node;
    if (!ad || ad->kind != NodeKind::UsingAliasDecl
        || ad->children.size() < 2 || !ad->children[1]) {
        return nullptr;
    }
    NodePtr target = expand_over_template_params(pattern, alias_decl, *ad->children[1]);
    // `using front_t = List<U, T...>;` of `List` for `M_t<L>::front_t<int>`: nothing here says what `T` of `List` is.
    const Scope* in = alias_decl.owning_scope;
    while (in && in->kind == ScopeKind::TemplateParams) in = in->parent;
    if (target && in && in->kind == ScopeKind::Class && tree_has_dependent_name_ref(*target) && !tree_has_dependent_name_ref(pattern)) return nullptr;
    return target;
}

// Declared in deduce.h.
const Declaration* alias_template_head_decl(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0]) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName && !head.children.empty()
               && head.children.back()) {
        d = head.resolved_decl ? head.resolved_decl
                               : head.children.back()->resolved_decl;
    }
    if (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl
        && d->template_decl_node) {
        return d;
    }
    return nullptr;
}

namespace deduce_internal {

// Bounded to a small step count to defend against malformed AST
// cycles. Template-aliases (`template<T> using foo = bar<T>;`) are
// expanded elsewhere via `scan_for_requests`; they're skipped here.
const Node* unwrap_alias_step(const Node* n) {
    if (!n) return n;
    if (n->kind != NodeKind::NameRef
        && n->kind != NodeKind::QualifiedName) return n;
    const Declaration* d = n->resolved_decl;
    if (!d || !d->ast_node) return n;
    const Node& decl = *d->ast_node;
    // `using X = Y;` — target type is children[1] (after the name).
    if (decl.kind == NodeKind::UsingAliasDecl) {
        if (decl.children.size() < 2) return n;
        const Node* target = decl.children[1].get();
        // `List<>::back<int>::type` pinned to the `using type = List<T..., U>;` of the template: `U` is no type here.
        if (target && n->kind == NodeKind::QualifiedName && !d->is_template && tree_has_dependent_name_ref(*target)
            && !tree_has_dependent_name_ref(*n)) return n;
        return target ? target : n;
    }
    // `typedef Y X;` — target type is children[0] (before the name).
    // Peeling classic typedefs (not just C++11 `using` aliases) lets a
    // typedef'd concrete param resolve to its underlying type during
    // deduction — needed so a `size_t`-typedef parameter matches an
    // `unsigned long` argument (CB-143).
    if (decl.kind == NodeKind::TypedefDecl) {
        if (decl.children.empty()) return n;
        const Node* target = decl.children[0].get();
        return target ? target : n;
    }
    return n;
}

const Node* unwrap_alias(const Node* n) {
    for (int i = 0; i < 16 && n; ++i) {
        const Node* next = unwrap_alias_step(n);
        if (next == n) return n;
        n = next;
    }
    return n;
}

// ---- #731 part 2: structural receiver -> instance matching ---------
//
// String-key reconstruction (spell_instance_key above, and
// overload_types.cpp's fill-defaults retry) fundamentally cannot reach an
// instance whose key contains SUBSTITUTED defaults: `vector<
// unique_ptr<Leaf>>` registers as `vector<unique_ptr<Leaf,
// default_delete<Leaf>>, allocator<unique_ptr<Leaf,
// default_delete<Leaf>>>>` — the defaults are dependent
// (`allocator<T>`), so completing them requires the instantiator's
// build_mapping, not a spelling table. These helpers instead compare
// the receiver's WRITTEN TemplateId against each registry entry's
// pinned `specialization_args` tree, arg by arg, treating trailing
// registered args the written form omitted as defaults.

// Single-name Ordinary lookup used to re-resolve NameRefs inside
// resolved_decl-less copies (deep_copy drops `resolved_decl` by the
// #472 payload contract).
// `name_node`, when given, is the very node the name was read off, and
// the request asks #1242's helper about it: a `::A` must be looked up
// in the GLOBAL namespace, not from `scope` (#1279). Every caller here
// has that node in hand, so the parameter is passed, not defaulted, at
// the sites that resolve a written type name.
const Declaration* lookup_single_decl(std::string_view name,
                                      SymbolTable& st,
                                      const Scope* scope,
                                      const Node* name_node) {
    LookupRequest r;
    r.path = {name};
    r.from_scope = const_cast<Scope*>(scope);
    r.kind = LookupKind::Ordinary;
    if (name_node) apply_global_qualifier(st, *name_node, r);   // #1279
    LookupResult res = lookup_declared_before(
        st, r, name_node ? name_node->tu_order : 0);   // #2612
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d) return d;
    }
    return nullptr;
}

namespace {

const Node* tid_head_leaf(const Node& head);

// The target of the alias `name` of the class `cls`, or of its bases.
const Node* member_alias_in_class(const Declaration& cls, const Node& name, SymbolTable& st) {
    if (!cls.introduced_scope || scope_inside_template(cls.introduced_scope)) return nullptr;
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = cls.introduced_scope;
    req.kind = LookupKind::Ordinary;
    req.tu = name.tu_index;
    const LookupResult found = lookup(st, req);
    if (found.candidates.size() != 1 || found.is_ambiguous) return nullptr;
    const Declaration* d = found.candidates[0];
    return d && !d->is_template && d->ast_node && d->owning_scope
            && d->owning_scope->kind == ScopeKind::Class
        ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
}

}  // namespace

// The class that `name`, bound to `pin` or found from `from`, stands for, one a `decltype` computes too
// (`using R = decltype(f());`).
const Declaration* class_of_named_type(const Node& name, const Declaration& pin, SymbolTable& st, const Scope* from,
                                       const InstanceRegistry* registry) {
    if (const Declaration* const cls = resolve_class_decl_for_type(&name, st, from, registry)) return cls;
    const Node* const named = peel_type_alias_chain(&name, st, from, registry);
    const NodePtr denoted = named && named->kind == NodeKind::DecltypeExpr
        ? infer_decltype_type(*named, st, pin.owning_scope, registry) : nullptr;
    return denoted && denoted->kind != NodeKind::ReferenceType
        ? resolve_class_decl_for_type(denoted.get(), st, pin.owning_scope, registry) : nullptr;
}

namespace {

// `V::t` where a class `A` has taken the place of `V`: what the alias `t` of
// `A`, or of a base, stands for. Null when `t` is bound already or no alias.
// `home`: the scope `t` is written in, where a `V` nothing has bound yet is looked up
// (`using const_iterator = typename List::const_iterator;` in a class with `using List = …;`).
const Node* member_alias_of_named_class(const Node& t, SymbolTable& st,
                                        const InstanceRegistry* registry, const Scope* home) {
    if (t.kind != NodeKind::QualifiedName || t.children.size() != 2 || t.resolved_decl
        || !t.children[0] || t.children[0]->kind != NodeKind::NameRef
        || !t.children[1] || t.children[1]->kind != NodeKind::NameRef
        || t.children[1]->resolved_decl) return nullptr;
    const Declaration* pin = t.children[0]->resolved_decl;
    const Scope* from = &st.root();
    if (!pin && home && !scope_inside_template(home)) {
        pin = lookup_single_decl(t.children[0]->text, st, home, t.children[0].get());
        from = home;
    }
    if (!pin || (pin->kind != DeclKind::Type && pin->kind != DeclKind::TypeAlias)
        || pin->is_template) return nullptr;
    const Declaration* const cls = class_of_named_type(*t.children[0], *pin, st, from, registry);
    return cls ? member_alias_in_class(*cls, *t.children[1], st) : nullptr;
}

}  // namespace

// Alias peel that survives copies: prefer the node's own
// resolved_decl (via unwrap_alias), fall back to name lookup, and
// resolve MEMBER-TYPE paths (`allocator_traits<X>::const_pointer`)
// through the named class's (instance) scope — chasing until the
// name bottoms out in a concrete shape. Never peels pointers or
// wrappers; that stays the caller's decision.
const Node* peel_alias_by_name(const Node* t, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry) {
    static const bool dbg = std::getenv("CPPLET_DBG_PEEL") != nullptr;
    const Scope* home = nullptr;   // where the alias `t` was the target of is declared
    for (int i = 0; t && i < 10; ++i) {
        if (dbg) {
            std::fprintf(stderr, "[peel] hop %d kind=%d text='%.*s'\n", i,
                         static_cast<int>(t->kind),
                         static_cast<int>(t->text.size()), t->text.data());
        }
        if (const Node* u = unwrap_alias(t); u && u != t) {
            home = t->resolved_decl ? t->resolved_decl->owning_scope : nullptr;
            t = u;
            continue;
        }
        if (t->kind == NodeKind::NameRef) {
            if (scope_pred::is_class_or_enum(t->resolved_decl)) return t;
            const Declaration* d = lookup_single_decl(t->text, st, scope, t);
            if (!d || !d->ast_node) return t;
            // The parameter `C` of `begin(C& c)` is no `using C = char;` that `scope` finds.
            if (t->is_dependent && !t->resolved_decl && d->owning_scope
                && d->owning_scope->kind != ScopeKind::Class) return t;
            const Node& decl = *d->ast_node;
            const Node* target = nullptr;
            if (decl.kind == NodeKind::UsingAliasDecl
                && decl.children.size() >= 2) {
                target = decl.children[1].get();
            } else if (decl.kind == NodeKind::TypedefDecl
                       && !decl.children.empty()) {
                target = decl.children[0].get();
            }
            if (!target || target == t) return t;
            home = d->owning_scope;
            t = target;
            continue;
        }
        if (const Node* u = member_alias_of_named_class(*t, st, registry, home)) {
            home = nullptr;
            t = u;
            continue;
        }
        // `Class<...>::member_type` — resolve the class component,
        // then chase the leaf alias inside its scope.
        if (t->kind == NodeKind::QualifiedName
            && t->children.size() >= 2
            && t->children.back()
            && t->children.back()->kind == NodeKind::NameRef
            && t->children[t->children.size() - 2]
            && t->children[t->children.size() - 2]->kind
                   == NodeKind::TemplateId) {
            const Node* tid = t->children[t->children.size() - 2].get();
            if (dbg) {
                const Node* hl = tid->children.empty()
                                     ? nullptr
                                     : tid_head_leaf(*tid->children[0]);
                std::fprintf(stderr, "[peel] qn: class='%.*s' leaf='%.*s'\n",
                             hl ? static_cast<int>(hl->text.size()) : 0,
                             hl ? hl->text.data() : "",
                             static_cast<int>(t->children.back()->text.size()),
                             t->children.back()->text.data());
            }
            const Declaration* cd = resolve_class_decl_for_type(
                tid, st, scope, registry);
            if (!cd) {
                if (dbg) std::fprintf(stderr, "[peel] stop: no class decl\n");
                return t;
            }
            const Scope* cs = class_scope_of(*cd);
            if (!cs) {
                if (dbg) std::fprintf(stderr, "[peel] stop: no class scope\n");
                return t;
            }
            const auto* hit =
                cs->find_direct(t->children.back()->text);
            if (!hit || hit->empty()) {
                if (dbg) std::fprintf(stderr, "[peel] stop: no member '%.*s'\n",
                                      static_cast<int>(t->children.back()->text.size()),
                                      t->children.back()->text.data());
                const Node* inherited = member_alias_in_class(*cd, *t->children.back(), st);
                if (!inherited) return t;
                t = inherited;
                continue;
            }
            const Node* target = nullptr;
            for (const Declaration* ad : *hit) {
                if (!ad || !ad->ast_node) continue;
                if (ad->ast_node->kind == NodeKind::UsingAliasDecl
                    && ad->ast_node->children.size() >= 2) {
                    target = ad->ast_node->children[1].get();
                    break;
                }
                if (ad->ast_node->kind == NodeKind::TypedefDecl
                    && !ad->ast_node->children.empty()) {
                    target = ad->ast_node->children[0].get();
                    break;
                }
            }
            if (!target || target == t) return t;
            t = target;
            continue;
        }
        // `Id<X>`; a `decltype` that is written stays: not each reader of this looks through it.
        if (const Node* const meant = t->kind == NodeKind::DecltypeExpr ? nullptr : type_behind_alias_template(*t, st)) {
            t = meant;
            continue;
        }
        return t;
    }
    return t;
}

namespace {

const Node* tid_head_leaf(const Node& head) {
    const Node* h = &head;
    if (h->kind == NodeKind::QualifiedName && !h->children.empty()
        && h->children.back()) {
        h = h->children.back().get();
    }
    return h;
}

bool written_matches_registered(const Node& w0, const Node& r0,
                                SymbolTable& st, const Scope* scope,
                                int depth = 0);

// A type that says which one it is: nothing in it is left to look up or to compute.
bool is_type_read_to_the_end(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::QualifiedName || n.kind == NodeKind::CallExpr) return false;
    if (n.kind == NodeKind::NameRef)
        return n.resolved_decl && n.resolved_decl->ast_node
            && (n.resolved_decl->ast_node->kind == NodeKind::ClassDecl || n.resolved_decl->ast_node->kind == NodeKind::EnumDecl);
    return std::all_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return !c || is_type_read_to_the_end(*c); });
}

// Are the arguments of an instance, `registered` from the index `from` on, the defaults of what the id `written` leaves
// out? `List<int>` is no `List<int, int>`, and `Vec<int>` is no `Vec<int, Other>`. Where the default is not known yet it
// is taken for the argument.
bool rest_are_the_defaults(const Node& written, const ChildList& registered, std::size_t from,
                           SymbolTable& st, const Scope* scope, int depth) {
    if (from >= registered.size()) return true;
    const Declaration* const primary = class_template_primary(*written.children[0]);
    const Node* const params = primary && primary->template_decl_node && !primary->template_decl_node->children.empty()
        ? primary->template_decl_node->children[0].get() : nullptr;
    if (!params || params->children.empty()) return true;
    for (std::size_t i = from; i < registered.size(); ++i) {
        const Node* const param = params->children[std::min(i, params->children.size() - 1)].get();
        if (param && param->is_pack) return false;
    }
    const NodePtr full = complete_defaulted_template_args(written, st.target_info());
    if (!full || full->children.size() < 2 || !full->children[1]) return true;
    ChildList& all = full->children[1]->children;
    for (std::size_t i = from; i < registered.size() && i < all.size(); ++i) {
        if (!all[i] || !registered[i] || binds_non_type_parameter(primary->template_decl_node, i)
            || written_matches_registered(*all[i], *registered[i], st, scope, depth + 1)) continue;
        reduce_inferred_alias_ids(all[i], st);
        if (all[i] && is_type_read_to_the_end(*all[i])
            && !written_matches_registered(*all[i], *registered[i], st, scope, depth + 1)) return false;
    }
    return true;
}

bool written_matches_registered(const Node& w0, const Node& r0,
                                SymbolTable& st, const Scope* scope,
                                int depth) {
    if (depth > 8) return false;
    const Node* w = peel_alias_by_name(&w0, st, scope);
    const Node* r = unwrap_alias(&r0);
    if (!w || !r) return false;
    if (w->kind == NodeKind::TemplateId
        && r->kind == NodeKind::TemplateId) {
        if (w->children.size() < 2 || r->children.size() < 2
            || !w->children[0] || !r->children[0]
            || !w->children[1] || !r->children[1]) {
            return false;
        }
        const Node* wh = tid_head_leaf(*w->children[0]);
        const Node* rh = tid_head_leaf(*r->children[0]);
        if (wh->kind != NodeKind::NameRef || rh->kind != NodeKind::NameRef
            || wh->text != rh->text) {
            return false;
        }
        const auto& wa = w->children[1]->children;
        const auto& ra = r->children[1]->children;
        // Either side may carry trailing args the other omitted:
        // registered keys hold substituted defaults the written form
        // never spelled, while the written node may have been
        // default-filled IN PLACE by build_mapping (instantiation
        // mutates the input AST) after the registry keyed the shorter
        // as-written spelling. Written extras must carry the
        // default-filled mark, registered extras be the defaults.
        const std::size_t common = wa.size() < ra.size() ? wa.size()
                                                         : ra.size();
        for (std::size_t i = 0; i < common; ++i) {
            if (!wa[i] || !ra[i]) return false;
            if (!written_matches_registered(*wa[i], *ra[i], st, scope,
                                            depth + 1)) {
                return false;
            }
        }
        for (std::size_t i = common; i < wa.size(); ++i) {
            if (!wa[i] || !wa[i]->is_default_filled_arg) return false;
        }
        return rest_are_the_defaults(*w, ra, common, st, scope, depth);
    }
    // Leaf name forms: compare by (leaf) text so `Node` matches both
    // a bare NameRef and the trailing component of a QualifiedName.
    const bool w_name = w->kind == NodeKind::NameRef
                     || w->kind == NodeKind::QualifiedName;
    const bool r_name = r->kind == NodeKind::NameRef
                     || r->kind == NodeKind::QualifiedName;
    if (w_name && r_name) {
        const Node* wl = w->kind == NodeKind::QualifiedName
                             ? tid_head_leaf(*w) : w;
        const Node* rl = r->kind == NodeKind::QualifiedName
                             ? tid_head_leaf(*r) : r;
        return wl->kind == NodeKind::NameRef
            && rl->kind == NodeKind::NameRef
            && wl->text == rl->text;
    }
    return types_equal(*w, *r);
}

}  // namespace

// Walk the registry for the unique instance whose head template name
// and (modulo trailing defaults) argument list match the receiver's
// written TemplateId. Returns the instance's registered class
// Declaration, or null when nothing (or more than one distinct
// candidate) matches. `owned_by`: the member template of a class that the id names.
const Declaration* find_instance_structural(const Node& receiver_tid,
                                            const InstanceRegistry& registry,
                                            SymbolTable& st,
                                            const Scope* scope,
                                            const Declaration* owned_by) {
    if (receiver_tid.kind != NodeKind::TemplateId
        || receiver_tid.children.size() < 2
        || !receiver_tid.children[0]) {
        return nullptr;
    }
    const Node* head = tid_head_leaf(*receiver_tid.children[0]);
    if (head->kind != NodeKind::NameRef) return nullptr;
    const std::string_view head_name = head->text;
    const Declaration* match = nullptr;
    for (const Instance* inst : registry.entries_of(head_name)) {
        if (inst->pruned || !inst->decl) continue;
        // `In<int>` of `A<char>` is no `In<int>` of `A<long>`.
        if (owned_by ? inst->decl->specialization_of != owned_by
                     : receiver_tid.children[0]->kind == NodeKind::QualifiedName && inst->decl->owning_scope
                           && inst->decl->owning_scope->kind == ScopeKind::Class) continue;
        if (inst->decl->kind != DeclKind::Type
            || !inst->decl->introduced_scope) {
            continue;
        }
        // `Outer<short int>::Box<char, short int>` is filed under `Outer` too, and is no `Outer<char>`.
        if (inst->decl->specialization_of && inst->decl->specialization_of->name != head_name) continue;
        const Node* spec = inst->decl->specialization_args;
        if (!spec || spec->kind != NodeKind::TemplateArgList) continue;
        // Compare via a synthetic pairing: receiver args against the
        // pinned specialization args.
        if (receiver_tid.children[1]
            && receiver_tid.children[1]->kind == NodeKind::TemplateArgList) {
            const auto& wa = receiver_tid.children[1]->children;
            const auto& ra = spec->children;
            if (wa.size() > ra.size()) continue;
            bool ok = true;
            for (std::size_t i = 0; i < wa.size() && ok; ++i) {
                ok = wa[i] && ra[i]
                  && written_matches_registered(*wa[i], *ra[i], st, scope);
            }
            if (!ok || !rest_are_the_defaults(receiver_tid, ra, wa.size(), st, scope, 0)) continue;
        } else {
            continue;
        }
        if (match && match != inst->decl) return nullptr;  // ambiguous
        match = inst->decl;
    }
    return match;
}

// #729 — resolve a type node (possibly an unannotated copy, alias
// chain, or wrapper chain) to the class Declaration it names, trying
// the lexical lookup first and the structural registry match last.
// A slimmer sibling of the MemberAccess branch's full key cascade,
// for call sites (unary `*` on an iterator) that only need the class
// scope, not the whole receiver protocol.
const Scope* class_scope_of(const Declaration& d) {
    const Scope* s = d.introduced_scope;
    if (s && s->kind != ScopeKind::Class) {
        for (const Scope* c : s->children) {
            if (c && c->kind == ScopeKind::Class) return c;
        }
    }
    return s;
}

// Reduce a written type node to the shape that actually NAMES a class:
// strip reference / cv wrappers and chase `using` / `typedef` chains
// until the node is a NameRef, QualifiedName or TemplateId that no
// longer aliases anything. Pointers are deliberately NOT peeled — a
// caller that wants the pointee has to say so, because `T*` and `T`
// mean different things to every one of them.
//
// Shared so that the class-resolving sites stay one implementation:
// `resolve_class_decl_for_type` below, and the #731 arrow chain in
// `infer_type`, whose own resolution cascade (#934) is the better one
// for a TemplateId but which could not REACH it while an alias sat in
// the way (#938).
const Node* strip_wrappers_and_aliases(const Node* t, SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry,
                                       StrippedCv* cv_out) {
    for (int i = 0; t && i < 8; ++i) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType) {
            if (cv_out) {
                // A cv applied to a reference is ignored ([dcl.ref]/1):
                // only what lies below the last reference counts.
                if (t->kind == NodeKind::ReferenceType) {
                    *cv_out = StrippedCv{};
                } else if (t->keyword_id == KeywordId::Const) {
                    cv_out->is_const = true;
                } else if (t->keyword_id == KeywordId::Volatile) {
                    cv_out->is_volatile = true;
                }
            }
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::NameRef
            || t->kind == NodeKind::QualifiedName) {
            const Node* next = unwrap_alias(t);
            if (next == t && t->kind == NodeKind::NameRef) {
                next = peel_alias_by_name(t, st, scope, registry);
            }
            if (next && next != t) {
                t = next;
                continue;
            }
        }
        break;
    }
    return t;
}

// A class NESTED in a class-template SPECIALIZATION, written through
// it: `W<int>::Ctx`, `ns::W<int>::In::Deep` ([temp.mem.class]: each
// specialization has its own member class, whose members are spelled
// in its own arguments). The QualifiedName's pin, when there is one,
// lands on the PRIMARY's nested class — a member of the pattern, not of
// `W<int>` — so the class the name denotes is found by resolving the
// LAST TemplateId component to its instance (the one
// `resolve_class_decl_for_type` ladder) and walking the remaining
// NameRef components through the instance's own member scopes. Every
// component before the TemplateId must be a plain NameRef (a namespace
// or class path, looked up from `scope`); a dependent, missing or
// non-class step answers null — the caller keeps whatever it had.
const Declaration* instance_nested_class_decl(
        const Node& qn, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry, bool allow_template_leaf) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) {
        return nullptr;
    }
    std::size_t tid = qn.children.size();
    for (std::size_t i = 0; i < qn.children.size(); ++i) {
        const Node* c = qn.children[i].get();
        if (!c) return nullptr;
        if (c->kind == NodeKind::TemplateId) {
            tid = i;
        } else if (c->kind != NodeKind::NameRef) {
            return nullptr;
        }
    }
    if (tid == qn.children.size() || tid + 1 == qn.children.size()) {
        return nullptr;
    }
    // The scope the specialization is named from: the path written
    // before the TemplateId (`ns::W<int>::Ctx` as three components) or
    // the qualifier of its head (`ns::W<int>` as one TemplateId whose
    // head is `ns::W`) — the instance is filed where its primary is.
    std::vector<std::string_view> prefix;
    for (std::size_t i = 0; i < tid; ++i) {
        prefix.push_back(qn.children[i]->text);
    }
    const Node& tid_node = *qn.children[tid];
    if (!tid_node.children.empty() && tid_node.children[0]
        && tid_node.children[0]->kind == NodeKind::QualifiedName) {
        const Node& head = *tid_node.children[0];
        // `View<int>::Pair<char>::In`: the head leads through an instance, which the ladder below enters itself.
        const bool through_instance = tid == 0
            && std::any_of(head.children.begin(), head.children.end() - 1,
                           [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; });
        for (std::size_t i = 0; !through_instance && i + 1 < head.children.size(); ++i) {
            if (!head.children[i]
                || head.children[i]->kind != NodeKind::NameRef) {
                return nullptr;
            }
            prefix.push_back(head.children[i]->text);
        }
    }
    const Scope* from = scope;
    if (!prefix.empty()) {
        LookupRequest r;
        r.path = prefix;
        r.from_scope = const_cast<Scope*>(scope);
        r.kind = LookupKind::Ordinary;
        apply_global_qualifier(st, tid > 0 ? qn : tid_node, r);
        LookupResult res = lookup(st, r);
        if (!res.found_any() || res.is_ambiguous) return nullptr;
        from = nullptr;
        for (const Declaration* d : res.candidates) {
            if (d && d->introduced_scope) {
                from = d->introduced_scope;
                break;
            }
        }
        if (!from) return nullptr;
    }
    const Declaration* cls = resolve_class_decl_for_type(
        qn.children[tid].get(), st, from, registry);
    if (!cls || cls->is_template || !cls->introduced_scope) return nullptr;
    for (std::size_t i = tid + 1; i < qn.children.size(); ++i) {
        const auto* hit =
            cls->introduced_scope->find_direct(qn.children[i]->text);
        if (!hit) return nullptr;
        const Declaration* next = nullptr;
        for (const Declaration* d : *hit) {
            if (d && d->kind == DeclKind::Type
                && (!d->is_template || (allow_template_leaf && i + 1 == qn.children.size()))
                && d->introduced_scope) {
                next = d;
                break;
            }
        }
        if (!next) return nullptr;
        cls = next;
    }
    return cls;
}

const Declaration* resolve_class_decl_for_type(
        const Node* t, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry) {
    t = strip_wrappers_and_aliases(t, st, scope, registry);
    if (!t) return nullptr;
    if (t->kind == NodeKind::QualifiedName) {
        if (const Declaration* d =
                instance_nested_class_decl(*t, st, scope, registry)) {
            return d;
        }
        // `N::It` with `using N = Range<int>;`: its pin, where it has one, is the member of the template.
        const Declaration* const own = member_in_instance(*t, st, scope);
        if (own && own->kind == DeclKind::Type && own->introduced_scope && !own->is_template) return own;
        // `View<int>::It<false>::value_type`, the alias of an alias template's class.
        if (own && !own->introduced_scope && !own->is_template)
            if (const Declaration* const cls = peel_alias_decl_to_class(own, st, registry)) return cls;
    }
    if (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName) {
        if (t->resolved_decl && t->resolved_decl->kind == DeclKind::Type
            && t->resolved_decl->introduced_scope) {
            return t->resolved_decl;
        }
        // `typename T::It` with a class for `T`: the argument is bound, `It` is not.
        if (t->kind == NodeKind::QualifiedName && !t->resolved_decl) {
            const Declaration* cls = t->children.size() == 2 && t->children[0] && t->children[1]
                && t->children[1]->kind == NodeKind::NameRef && !t->children[1]->resolved_decl
                ? t->children[0]->resolved_decl : nullptr;
            const Scope* const body = cls && cls->kind == DeclKind::Type && !cls->is_template ? class_scope_of(*cls) : nullptr;
            // `W::type` with `using W = decltype(f());`: a member of the class that the `decltype` names.
            if (!body)
                if (const NodePtr path = path_behind_alias(*t, st)) return resolve_class_decl_for_type(path.get(), st, scope, registry);
            const auto* const found = body ? body->find_direct(t->children[1]->text) : nullptr;
            return found && found->size() == 1 && !found->front()->is_template
                ? peel_alias_decl_to_class(found->front(), st, registry) : nullptr;
        }
        if (t->kind == NodeKind::NameRef) {
            const Declaration* d = lookup_single_decl(t->text, st, scope, t);
            if (d && d->kind == DeclKind::Type && d->introduced_scope) {
                return d;
            }
        }
        return nullptr;
    }
    // `template <class R> using iter = decltype(declval<R&>().begin());`: the class of the iterator.
    if (t->kind == NodeKind::DecltypeExpr && !t->is_dependent) {
        const NodePtr type = infer_decltype_type(*t, st, scope, registry);
        return type && type->kind != NodeKind::DecltypeExpr ? resolve_class_decl_for_type(type.get(), st, scope, registry) : nullptr;
    }
    if (t->kind != NodeKind::TemplateId) return nullptr;
    // An alias-template-id names the type its alias denotes
    // ([temp.alias]/2): `AD<long>` with `template<class R> using AD =
    // D<R>;`, reached through `using DL = AD<long>;` (the alias peel
    // above stops at the target as written). Its key spells the alias,
    // which no class is filed under; the reduced id is the class.
    // So does `rest::template front_t<int>` with a member `front_t` of the class that `rest` names, which no pin says.
    if (template_id_names_alias_template(*t) || member_alias_template_of_class_template(*t, st)) {
        if (NodePtr reduced = try_reduce_alias_template_id(*t, st)) {
            return resolve_class_decl_for_type(reduced.get(), st, scope,
                                               registry);
        }
    }
    auto pick_concrete = [](const LookupResult& r) -> const Declaration* {
        if (!r.found_any() || r.is_ambiguous) return nullptr;
        for (const Declaration* d : r.candidates) {
            if (d && d->kind == DeclKind::Type && !d->is_template
                && d->introduced_scope) {
                return d;
            }
        }
        return nullptr;
    };
    // #1008 — same rule as the MemberAccess cascade in `infer_type`:
    // an `auto`-deduced type node spells its TemplateId head as a BARE
    // NameRef pinned at the primary template, so ordinary lookup from
    // the USE site cannot see an instance filed in the template's own
    // namespace. The pin carries that namespace; retry from it, never
    // in preference to a use-site hit.
    const Scope* head_pin_scope = nullptr;
    const Declaration* primary =
        (!t->children.empty() && t->children[0])
            ? class_template_primary(*t->children[0]) : nullptr;
    // A nested template head names the member template of its concrete
    // enclosing specialization, not the member of the outer primary.
    const Declaration* nested = nullptr;
    if (!t->children.empty() && t->children[0]
        && t->children[0]->kind == NodeKind::QualifiedName) {
        nested = instance_nested_class_decl(*t->children[0], st, scope, registry, true);
        // `R::In<T>` with `using R = Out<int>;`. The name of the member has no pin where `R` is an alias of an alias.
        if (!nested && (!primary || (primary->owning_scope && primary->owning_scope->kind == ScopeKind::Class)))
            if (const NodePtr path = path_behind_alias(*t->children[0], st))
                nested = instance_nested_class_decl(*path, st, scope, registry, true);
        if (nested) primary = nested;
    }
    if (primary && primary->owning_scope
        && primary->owning_scope->kind == ScopeKind::Class) {
        if (const Declaration* instance = class_template_instance_decl(*t, primary))
            return instance;
    }
    if (primary && primary->owning_scope
        && primary->owning_scope->kind == ScopeKind::Namespace
        && primary->owning_scope != scope) {
        head_pin_scope = primary->owning_scope;
    }
    // `R::in<int>` is no `in<int>` of the namespace.
    const bool member_id = primary && primary->owning_scope && primary->owning_scope->kind == ScopeKind::Class
        && t->children[0]->kind == NodeKind::QualifiedName;
    auto by_key = [&](const std::string& key) -> const Declaration* {
        if (member_id) return nullptr;
        LookupRequest req;
        req.path = {st.intern(key)};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        // #1279 — `::ns::Tmpl<int>` as the resolved type: the instance
        // is filed in the GLOBAL namespace's tree, so the walk starts
        // there. `is_global_qualified_name` reads a TemplateId's HEAD.
        apply_global_qualifier(st, *t, req);
        if (const Declaration* d = pick_concrete(lookup(st, req))) return d;
        if (!head_pin_scope) return nullptr;
        LookupRequest alt;
        alt.path = {st.intern(key)};
        alt.from_scope = const_cast<Scope*>(head_pin_scope);
        alt.kind = LookupKind::Ordinary;
        return pick_concrete(lookup(st, alt));
    };
    static const bool dbg = std::getenv("CPPLET_DBG_PEEL") != nullptr;
    std::string key;
    if (spell_instance_key(*t, KeyPath::Leaf, /*strip_defaults=*/false, key, st.target_info())) {
        if (const Declaration* d = by_key(key)) {
            if (dbg) std::fprintf(stderr, "[rcd] key1 hit '%s'\n", key.c_str());
            return d;
        }
        if (dbg) std::fprintf(stderr, "[rcd] key1 miss '%s'\n", key.c_str());
    }
    std::string key2;
    if (spell_receiver_key_fill_defaults(*t, key2, st.target_info())) {
        if (const Declaration* d = by_key(key2)) {
            if (dbg) std::fprintf(stderr, "[rcd] key2 hit '%s'\n", key2.c_str());
            return d;
        }
        if (dbg) std::fprintf(stderr, "[rcd] key2 miss '%s'\n", key2.c_str());
    }
    // A default argument that reads an earlier parameter (`class A = Al<T>`), its value put in.
    // The arguments of an instance stand as they were written, `Box<id_t<double>>`: only the key tells.
    if (primary && primary->owning_scope
        && (primary->owning_scope->kind == ScopeKind::Namespace || primary->owning_scope->kind == ScopeKind::Global)) {
        if (const Declaration* d = class_template_instance_decl(*t, primary)) return d;
    }
    if (registry) {
        if (const Declaration* d = class_instance_with_default_values(*t, st, *registry)) return d;
        const Declaration* d = find_instance_structural(*t, *registry, st, scope, nested ? nested : member_id ? primary : nullptr);
        if (dbg) std::fprintf(stderr, "[rcd] structural %s\n", d ? "hit" : "miss");
        return d;
    }
    if (dbg) std::fprintf(stderr, "[rcd] no registry\n");
    return nullptr;
}

// #997 — a name whose `resolved_decl` is a class-scope ALIAS
// (`using iter = iterator;`, `using It = typename Base<T>::iterator;`)
// is a Type declaration with NO `introduced_scope`, so every consumer
// that asks "which class is this?" answers null. Neither can its target
// be reached by name from the USE site: it is filed under its bare name
// inside a class-template INSTANCE's own scope, and no ordinary lookup
// from the call site walks that scope. The alias declaration itself
// knows where to look — `owning_scope` IS that scope — so resolve the
// alias's target node THERE. Aliases chain (`iter` -> `iterator`), hence
// the loop and its bound; a peel that does not land on a class returns
// null, so the caller keeps a NULL pin, never a wrong one.
const Declaration* peel_alias_decl_to_class(
        const Declaration* d, SymbolTable& st,
        const InstanceRegistry* registry) {
    for (int i = 0; d && i < 8; ++i) {
        if (d->kind != DeclKind::Type) return nullptr;
        if (d->introduced_scope) return d;
        if (!d->ast_node || !d->owning_scope) return nullptr;
        const Node& decl = *d->ast_node;
        const Node* target = nullptr;
        if (decl.kind == NodeKind::UsingAliasDecl
            && decl.children.size() >= 2) {
            target = decl.children[1].get();
        } else if (decl.kind == NodeKind::TypedefDecl
                   && !decl.children.empty()) {
            target = decl.children[0].get();
        }
        if (!target) return nullptr;
        // `struct Y { using t = typename X<T>::Y::t; };`: the target of the alias is the alias itself. The speller tells that
        // error (`canonical::member_alias_cycles`).
        static thread_local std::vector<const Declaration*> peeled;
        if (std::find(peeled.begin(), peeled.end(), d) != peeled.end()) return nullptr;
        peeled.push_back(d);
        const Declaration* next = resolve_class_decl_for_type(
            target, st, d->owning_scope, registry);
        peeled.pop_back();
        if (!next || next == d) return nullptr;
        d = next;
    }
    return nullptr;
}

}  // namespace deduce_internal

// c6f4 — see deduce.h.
const Node* peel_type_alias_chain(const Node* t, SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry) {
    return peel_alias_by_name(t, st, scope, registry);
}

// Writes `quals` (outermost first) on the innermost element of `element`.
void qualify_array_element(NodePtr& element, const std::vector<KeywordId>& quals) {
    NodePtr* slot = &element;
    while ((*slot)->kind == NodeKind::ArrayType && !(*slot)->children.empty()
           && (*slot)->children[0]) {
        slot = &(*slot)->children[0];
    }
    for (auto q = quals.rbegin(); q != quals.rend(); ++q) {
        auto w = std::make_unique<Node>();
        w->kind = NodeKind::QualifiedType;
        w->keyword_id = *q;
        w->start_loc = (*slot)->start_loc;
        w->end_loc = (*slot)->end_loc;
        w->children.push_back(std::move(*slot));
        *slot = std::move(w);
    }
}

// See deduce.h.
NodePtr array_with_element_cv(const Node& type, SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (type.kind != NodeKind::QualifiedType) return nullptr;
    std::vector<KeywordId> quals;
    const Node* t = &type;
    for (int hop = 0; t && hop < 32; ++hop) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()
            && (t->keyword_id == KeywordId::Const || t->keyword_id == KeywordId::Volatile)) {
            if (std::find(quals.begin(), quals.end(), t->keyword_id) == quals.end())
                quals.push_back(t->keyword_id);
            t = t->children[0].get();
            continue;
        }
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) break;
        const Node* next = peel_type_alias_chain(t, st, scope, registry);
        if (next == t) return nullptr;
        t = next;
    }
    if (!t || t->kind != NodeKind::ArrayType) return nullptr;
    NodePtr out = deep_copy(*t);
    qualify_array_element(out, quals);
    return out;
}

// [dcl.fct]/5 — see deduce.h. A parameter of type "array of T" is
// adjusted to "pointer to T" and one of function type to "pointer to"
// it. The declared type node keeps the written spelling, so the type of
// the id-expression is adjusted here, read through cv and aliases
// (`using A10 = int[10]; A10 a` is `int*`, `const A10 a` is `const
// int*` — the cv of an array type is its element's,
// [basic.type.qualifier]/3; `int a[3][4]` is `int (*)[4]`; a written
// `T a[N]` in a template is `T*`). A REFERENCE to an array (`int
// (&a)[10]`, or through `using RA = int(&)[10]`), a pack, or anything
// not provably an array or function type — a dependent name, an alias
// template — is left as written.
bool adjust_array_parameter_type(NodePtr& ty, const Declaration& d,
                                 SymbolTable& st, const Scope* scope,
                                 const InstanceRegistry* registry) {
    if (!ty || d.kind != DeclKind::Variable || d.synthesized_type
        || !d.ast_node || d.ast_node->kind != NodeKind::ParamDecl
        || d.ast_node->is_pack) {
        return false;
    }
    std::vector<KeywordId> quals;
    const Node* t = ty.get();
    for (int hop = 0; t && hop < 8; ++hop) {
        while (t && t->kind == NodeKind::QualifiedType
               && (t->keyword_id == KeywordId::Const
                   || t->keyword_id == KeywordId::Volatile)
               && !t->children.empty()) {
            quals.push_back(t->keyword_id);
            t = t->children[0].get();
        }
        if (!t || t->kind == NodeKind::ArrayType
            || t->kind == NodeKind::FunctionType) {
            break;
        }
        if (t->kind != NodeKind::NameRef
            && t->kind != NodeKind::QualifiedName) {
            return false;
        }
        const Node* next = peel_type_alias_chain(t, st, scope, registry);
        if (!next || next == t) return false;
        t = next;
    }
    if (!t) return false;
    NodePtr target;
    if (t->kind == NodeKind::FunctionType) {
        // A cv on a function type is ignored ([dcl.fct]/9).
        target = deep_copy(*t);
    } else if (t->kind == NodeKind::ArrayType && !t->children.empty()
               && t->children[0]) {
        target = deep_copy(*t->children[0]);
        qualify_array_element(target, quals);
    } else {
        return false;
    }
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = ty->start_loc;
    ptr->end_loc = ty->end_loc;
    ptr->children.push_back(std::move(target));
    ty = std::move(ptr);
    return true;
}

// #1529 — [dcl.ref]/1: a cv-qualifier applied to a reference type
// (which can only arrive through a typedef-name or a template type
// argument) is IGNORED. `const GR rb = b;` with `using GR = G&;`
// declares `rb` as `G&`, so the type of the expression `rb` is `G`, an
// lvalue, never `const G`: deduction against `T&` / `const T&` gets
// `T = G` from both and the less cv-qualified binding wins
// ([over.ics.rank]/3.2.6), and `std::move(rb)` is a `G&&`. The declared
// slot is `QualifiedType(const, NameRef GR)`; drop the cv layers when
// what they wrap names a reference through its aliases.
void drop_cv_over_reference_in(NodePtr& ty, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry) {
    if (ty && (ty->kind == NodeKind::NameRef || ty->kind == NodeKind::QualifiedName)) {
        // `using CGR = const GR;` (#3250)
        if (NodePtr collapsed = collapsed_reference_argument(*ty, st, scope);
            collapsed && collapsed->kind == NodeKind::ReferenceType) ty = std::move(collapsed);
        return;
    }
    if (!ty || ty->kind != NodeKind::QualifiedType) return;
    const Node* inner = ast_helpers::peel_cv(ty.get());
    if (!inner || inner == ty.get()) return;
    // Only a NAME can stand for a reference type here; a written
    // `const T*` / `const int` is never one.
    if (inner->kind != NodeKind::NameRef
        && inner->kind != NodeKind::QualifiedName
        && inner->kind != NodeKind::TemplateId) return;
    const Node* bare = ast_helpers::peel_cv(peel_type_alias_chain(
        inner, st, scope, registry));
    if (bare && bare->kind == NodeKind::ReferenceType) {
        ty = deep_copy(*inner);
    } else if (inner->kind != NodeKind::NameRef && !tree_has_dependent_name_ref(*ty)) {
        // An alias template or a member type of an instance.
        if (NodePtr collapsed = collapsed_reference_argument(*ty, st, scope)) ty = std::move(collapsed);
    }
}

void drop_cv_over_reference(NodePtr& ty, const Declaration& d,
                            SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry) {
    drop_cv_over_reference_in(ty, st, d.owning_scope ? d.owning_scope : scope,
                              registry);
}

// wave d20 F13 — see deduce.h.
const Declaration* class_declaration_of_type(const Node& t, SymbolTable& st,
                                             const Scope* scope,
                                             const InstanceRegistry* registry) {
    return resolve_class_decl_for_type(&t, st, scope, registry);
}

const Declaration* class_decl_for_type(const Node& type_node,
                                        SymbolTable& st,
                                        const Scope* scope,
                                        const InstanceRegistry* registry) {
    return resolve_class_decl_for_type(&type_node, st, scope, registry);
}

bool alias_decls_equivalent(const Node& a, const Node& b) {
    const Node* ta = ast_helpers::alias_target_of(a);
    const Node* tb = ast_helpers::alias_target_of(b);
    if (!ta || !tb) return false;
    return types_equal(*ta, *tb);
}

// The `const` and `volatile` of a parameter are no part of the function's type
// ([dcl.fct]/5). `adjust_function_type_parameters` removes them where the type
// is spelled out. Not those of a name that stands for an array type, whose
// elements they qualify.
static const Node* parameter_type_in_function_type(const Node* t) {
    const Node* of = t;
    while (of->kind == NodeKind::QualifiedType && of->children.size() == 1 && of->children[0])
        of = of->children[0].get();
    const Node* name = of;
    for (int hops = 0; hops < 16; ++hops) {
        while ((name->kind == NodeKind::QualifiedName || name->kind == NodeKind::TemplateId)
               && !name->resolved_decl && !name->children.empty() && name->children[0])
            name = (name->kind == NodeKind::TemplateId ? name->children.front() : name->children.back()).get();
        const Declaration* d = name->resolved_decl;
        if (!d) return name->kind == NodeKind::ArrayType ? t : of;
        if (d->kind != DeclKind::TypeAlias) return of;
        name = d->is_template || !d->ast_node ? nullptr : ast_helpers::alias_target_of(*d->ast_node);
        if (!name) return t;
    }
    return t;
}

// The pointer that a parameter of type `t` is, where `t` is a name for an array or a function: `int(F)` for
// `using F = int(int);` is the type `int(F*)`. Null for any other.
static NodePtr pointer_named_as_parameter(const Node& t) {
    std::vector<KeywordId> cv;   // of the array's elements
    const Node* named = &t;
    bool aliased = false;
    for (int hop = 0; hop < 32; ++hop) {
        if (named->kind == NodeKind::QualifiedType && named->children.size() == 1 && named->children[0]) {
            cv.push_back(named->keyword_id);
            named = named->children[0].get();
        } else if (const Node* const target = value_category::alias_hop_through_pin(named)) {
            named = target;
            aliased = true;
        } else {
            break;
        }
    }
    const bool array = named->kind == NodeKind::ArrayType && !named->children.empty() && named->children[0];
    if (!aliased || (!array && named->kind != NodeKind::FunctionType)) return nullptr;
    const auto wrap = [&](NodeKind kind, KeywordId keyword, NodePtr inner) {
        NodePtr out = std::make_unique<Node>();
        out->kind = kind;
        out->keyword_id = keyword;
        out->start_loc = t.start_loc;
        out->end_loc = t.end_loc;
        out->children.push_back(std::move(inner));
        return out;
    };
    NodePtr pointee = deep_copy(array ? *named->children[0] : *named);
    for (auto q = cv.rbegin(); array && q != cv.rend(); ++q) pointee = wrap(NodeKind::QualifiedType, *q, std::move(pointee));
    return wrap(NodeKind::PointerType, KeywordId::Invalid, std::move(pointee));
}

// [dcl.fct]/5 — do `a` and `b`, two parameters of function types, give one
// type? Top-level cv is no part of it, an array and a function are pointers.
static bool parameter_types_equal(const Node& a, const Node& b) {
    const auto slot = [](const Node& p) -> const Node* {
        const Node* t = p.kind == NodeKind::ParamDecl && !p.children.empty()
            ? p.children[0].get() : &p;
        return t ? parameter_type_in_function_type(t) : nullptr;
    };
    if (a.is_pack != b.is_pack || (a.kind == NodeKind::ParamDecl) != (b.kind == NodeKind::ParamDecl))
        return false;
    const Node* x = slot(a);
    const Node* y = slot(b);
    if (!x || !y) return x == y;
    // The type a pointer parameter points to, null for any other.
    const auto pointee = [](const Node& t) -> const Node* {
        return (t.kind == NodeKind::PointerType || t.kind == NodeKind::ArrayType)
                && !t.children.empty() ? t.children[0].get()
            : t.kind == NodeKind::FunctionType ? &t : nullptr;
    };
    const auto same = [&](const Node& l, const Node& r) {
        if (l.kind == r.kind && l.kind != NodeKind::ArrayType) return types_equal(l, r);
        const Node* const pl = pointee(l);
        const Node* const pr = pointee(r);
        return pl && pr && types_equal(*pl, *pr);
    };
    if (same(*x, *y)) return true;
    const auto written = [](const Node& p) -> const Node& { return p.kind == NodeKind::ParamDecl ? *p.children[0] : p; };
    const NodePtr l = pointer_named_as_parameter(written(a));
    const NodePtr r = pointer_named_as_parameter(written(b));
    if (!l && !r) return false;
    // `F*` points to what `F` names.
    const auto referent = [&](const Node& t) {
        const Node* p = pointee(t);
        for (int hop = 0; p && hop < 32; ++hop) {
            const Node* const target = value_category::alias_hop_through_pin(p);
            if (!target) break;
            p = target;
        }
        return p;
    };
    const Node* const pl = referent(l ? *l : *x);
    const Node* const pr = referent(r ? *r : *y);
    return pl && pr && types_equal(*pl, *pr);
}

bool types_equal(const Node& a, const Node& b) {
    if (a.kind != b.kind) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.text != b.text) return false;
    if (a.kind == NodeKind::BuiltinType
            ? builtin_identity_modifiers(a.keyword_id, a.type_modifiers)
                  != builtin_identity_modifiers(b.keyword_id, b.type_modifiers)
            : a.type_modifiers != b.type_modifiers) {
        return false;
    }
    // Literal NTTPs inside a type carry their value in `int_value` /
    // `float_value` rather than in `text` (the lexer leaves text
    // empty for synthesised lits and substitution copies the payload
    // straight from the bound arg). Without comparing the value,
    // `is_same_v<X<2>, X<4>>` would collapse to true.
    if (a.kind == NodeKind::IntegerLit
        && a.int_value != b.int_value) return false;
    if (a.kind == NodeKind::FloatLit
        && !semantics::same_float_literal_value(a, b)) return false;   // #2300 T5
    // `noexcept` is part of the function type per [dcl.fct]/13.
    // Without this, an overload picker can't distinguish a fn-ptr to
    // a noexcept function from one to a non-noexcept function with
    // the same signature.
    if (a.kind == NodeKind::FunctionType
        && a.is_noexcept != b.is_noexcept) return false;
    // #1983 — so is a member function type's `volatile` ([dcl.fct]/1;
    // `const` and the ref-qualifier ride `keyword_id` / `punct_id`,
    // compared above).
    if (a.kind == NodeKind::FunctionType
        && a.is_volatile_method != b.is_volatile_method) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node& x = *a.children[i];
        const Node& y = *b.children[i];
        if (a.kind == NodeKind::FunctionType && x.kind == NodeKind::ParamList
            && y.kind == NodeKind::ParamList) {
            if (x.children.size() != y.children.size()) return false;
            for (std::size_t k = 0; k < x.children.size(); ++k)
                if (!parameter_types_equal(*x.children[k], *y.children[k])) return false;
            continue;
        }
        if (!types_equal(x, y)) return false;
    }
    return true;
}

namespace keydbg {

// #1049 A7 — the AS-REGISTERED contract (#405: never peel an alias,
// the key must match the filed string verbatim), exported for the
// CPPLET_DBG_KEYS miss explainer and nothing else. The speller itself
// stays private to this TU.
bool spell_as_registered(const Node& n, bool strip_defaults,
                         std::string& out, const target::TargetInfo& ti) {
    return spell_instance_key(n, KeyPath::Leaf, strip_defaults, out, ti);
}

}  // namespace keydbg
