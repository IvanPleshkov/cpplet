// Overload resolution: how an argument initializes a parameter — reference binding (`refbind`),
// user-defined conversions, list- and copy-initialization.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"

namespace overload_internal {

RefBinding classify_reference_binding(const Node& arg_type,
                                      const Node& referent,
                                      SymbolTable& st,
                                      const Scope* scope,
                                      const Scope* param_scope) {
    auto peel_cv = [](const Node* x, unsigned& q) {
        q = 0;
        while (x && x->kind == NodeKind::QualifiedType
               && !x->children.empty()) {
            if (x->keyword_id == KeywordId::Const) q |= kCvConst;
            if (x->keyword_id == KeywordId::Volatile) q |= kCvVolatile;
            x = x->children[0].get();
        }
        return x;
    };
    const Node* x = &arg_type;
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    unsigned cv2 = 0, cv1 = 0;
    x = peel_cv(x, cv2);
    const Node* y = peel_cv(&referent, cv1);
    if (!x || !y) return RefBinding::Unknown;
    // `using A = char[3];`: an array named by an alias is that array.
    const auto named_array = [&](const Node*& t, unsigned& q, const Scope* at) {
        const Node* const named = peel_type_alias_chain(t, st, at, st.instance_registry());
        unsigned own = 0;
        const Node* const bare = named ? peel_cv(named, own) : nullptr;
        if (bare && bare->kind == NodeKind::ArrayType) { t = bare; q |= own; }
    };
    if (x->kind == NodeKind::ArrayType && y->kind != NodeKind::ArrayType)
        named_array(y, cv1, param_scope ? param_scope : scope);
    else if (y->kind == NodeKind::ArrayType && x->kind != NodeKind::ArrayType)
        named_array(x, cv2, scope);
    // [conv.qual]/3 over `T2*` → `T1*`: level 0 is the pointer the
    // binding adds, level 1 the referent itself. At every level j ≥ 1
    // cv1_j ⊇ cv2_j, and where they differ (j ≥ 2) every cv1_k,
    // 0 < k < j, has const.
    bool compatible = true;
    bool const_so_far = true;
    int level = 1;
    for (;;) {
        if ((cv2 & ~cv1) != 0) compatible = false;
        if (level >= 2 && cv1 != cv2 && !const_so_far) compatible = false;
        const_so_far = const_so_far && (cv1 & kCvConst) != 0;
        if (x->kind == NodeKind::PointerType && y->kind == NodeKind::PointerType
            && !x->children.empty() && !y->children.empty()
            && x->children[0] && y->children[0]) {
            x = peel_cv(x->children[0].get(), cv2);
            y = peel_cv(y->children[0].get(), cv1);
            if (!x || !y) return RefBinding::Unknown;
            ++level;
            continue;
        }
        if (x->kind == NodeKind::MemberPointerType && y->kind == NodeKind::MemberPointerType
            && x->children.size() == 2 && y->children.size() == 2) {
            const Declaration* const xc =
                class_instance_for_type(*x->children[1], st, scope, st.instance_registry());
            const Declaration* const yc =
                class_instance_for_type(*y->children[1], st, param_scope ? param_scope : scope,
                                        st.instance_registry());
            if (!xc || !yc) return RefBinding::Unknown;
            if (xc != yc) {
                // [conv.qual]/2: members of two classes are never similar;
                // `int B::*` from an `int A::*` is a new value.
                if (level > 1) break;
                return conversion_rank(*x, *y, st, scope, param_scope, /*allow_udc=*/false,
                                       refbind::Category::Unknown) == kRankConversion
                           ? RefBinding::Unrelated : RefBinding::Unknown;
            }
            x = peel_cv(x->children[0].get(), cv2);
            y = peel_cv(y->children[0].get(), cv1);
            if (!x || !y) return RefBinding::Unknown;
            ++level;
            continue;
        }
        break;
    }
    // A pointer to a `noexcept` function becomes another pointer, a new value ([conv.fctptr]).
    if (level >= 2 && x->kind == NodeKind::FunctionType && y->kind == NodeKind::FunctionType
        && x->is_noexcept != y->is_noexcept) return RefBinding::Unrelated;
    const bool x_builtin = x->kind == NodeKind::BuiltinType;
    const bool y_builtin = y->kind == NodeKind::BuiltinType;
    // The `bool` made of a pointer, or of an array or a function through one, is a new value.
    if (level == 1 && is_bool_builtin(*y)
        && (x->kind == NodeKind::PointerType || x->kind == NodeKind::MemberPointerType
            || x->kind == NodeKind::ArrayType || x->kind == NodeKind::FunctionType)) return RefBinding::Unrelated;
    // So is the pointer made of a `std::nullptr_t`.
    if (level == 1 && (y->kind == NodeKind::PointerType || y->kind == NodeKind::MemberPointerType)
        && names_nullptr_type(*x, st, scope)) return RefBinding::Unrelated;
    if (x->kind == NodeKind::PointerType || y->kind == NodeKind::PointerType) {
        // An array or a function is no pointer; the pointer it decays to is a new value.
        if (level == 1 && (x->kind == NodeKind::ArrayType || x->kind == NodeKind::FunctionType))
            return RefBinding::Unrelated;
        // Pointer depth differs: not similar — provable only when the
        // other side is a fundamental type (an alias NameRef may name
        // a pointer), and only below the referent's own level.
        if (level >= 2 && (x_builtin || y_builtin)) {
            return RefBinding::Unrelated;
        }
        return RefBinding::Unknown;
    }
    if (level == 1) {
        // H6 — an ENUMERATION and a fundamental type are never
        // reference-related ([dcl.init.ref]/4: neither is the same as,
        // nor a base of, the other): `int&`
        // cannot bind an enumerator or an enum lvalue — only a
        // `const int&` binds the promoted temporary (/5.4). Read now
        // that an unscoped enum ranks through its promotion
        // (`conversion_rank`'s enum arm), which would otherwise make
        // the referent conversion look viable for any reference.
        const Declaration* ex =
            enum_decl_of_type_node(x, false, st, scope);
        const Declaration* ey =
            enum_decl_of_type_node(y, false, st,
                                   param_scope ? param_scope : scope);
        // (Two enumerations are not compared: a primary's EnumDecl and
        // its instance copy are two nodes for one type.)
        if ((ex && y_builtin) || (ey && x_builtin)) {
            return RefBinding::Unrelated;
        }
        // One array type, whose cv is written on the elements.
        if (x->kind == NodeKind::ArrayType && y->kind == NodeKind::ArrayType) {
            unsigned from = 0, to = 0;
            const NodePtr xa = array_without_cv(*x, from, st, scope);
            const NodePtr ya = array_without_cv(*y, to, st, param_scope ? param_scope : scope);
            if (!xa || !ya || !types_equal_with_identity(*xa, *ya, st.target_info())) return RefBinding::Unknown;
            return ((from | cv2) & ~(to | cv1)) == 0 ? RefBinding::Compatible : RefBinding::RelatedNotCompatible;
        }
        // No pointer at all: only two fundamental types are read; a
        // class referent binds by derived → base / conversion function.
        if (!x_builtin || !y_builtin) return RefBinding::Unknown;
    } else if (!is_concrete_referent(*x) || !is_concrete_referent(*y)) {
        return RefBinding::Unknown;
    }
    // Identity of the two bottoms through the ranker's own identity
    // arms (alias peels included: `I*&` from `int*`).
    const int r = conversion_rank(*x, *y, st, scope, param_scope,
                                    /*allow_udc=*/false,
                                    refbind::Category::Unknown);   // types
    if (r != kRankExact) return RefBinding::Unrelated;
    return compatible ? RefBinding::Compatible
                      : RefBinding::RelatedNotCompatible;
}

ProbeRefShape probe_ref_shape(const Node& t) {
    ProbeRefShape s;
    const Node* cur = &t;
    int alias_hops = 0;
    // The cv seen since the last reference, and whether an alias was
    // read through since: a cv applied to a reference type through an
    // alias is ignored ([dcl.ref]/1 — `const BR` with `using BR = B&` is
    // `B&`), while a written `B const&` (QualifiedType over the
    // ReferenceType) qualifies the referent.
    bool pend_const = false, pend_volatile = false, hopped = false;
    while (cur) {
        if (alias_hops < 16) {
            const Node* alias = value_category::alias_hop_through_pin(cur);
            // `std::string`: the pin may sit on the last component.
            if (!alias && cur->kind == NodeKind::QualifiedName
                && !cur->resolved_decl && !cur->children.empty()
                && cur->children.back()) {
                alias = value_category::alias_hop_through_pin(
                    cur->children.back().get());
            }
            if (alias) {
                ++alias_hops;
                hopped = true;
                cur = alias;
                continue;
            }
        }
        if (cur->kind == NodeKind::ReferenceType) {
            // Rvalue-ref shape encodes punct_id == LogicalAnd (`&&`); an
            // alias may stack two, which collapse ([dcl.ref]/6): `&&`
            // only when every one is.
            const bool rv = cur->punct_id == PunctuatorId::LogicalAnd;
            s.is_rvalue_ref = s.is_ref ? (s.is_rvalue_ref && rv) : rv;
            s.is_ref = true;
            if (!hopped) {
                s.is_const |= pend_const;
                s.is_volatile |= pend_volatile;
            }
            pend_const = pend_volatile = hopped = false;
        } else if (cur->kind == NodeKind::QualifiedType) {
            if (cur->keyword_id == KeywordId::Const) pend_const = true;
            if (cur->keyword_id == KeywordId::Volatile) pend_volatile = true;
        } else {
            break;
        }
        cur = cur->children.empty() ? nullptr : cur->children[0].get();
    }
    s.is_const |= pend_const;
    s.is_volatile |= pend_volatile;
    // What the walk stopped at must name its type outright.
    if (!cur || cur->is_dependent) {
        s.unread = true;
        return s;
    }
    switch (cur->kind) {
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
        case NodeKind::ArrayType:
        case NodeKind::FunctionType:
            break;
        case NodeKind::TemplateId:
            s.unread = template_id_names_alias_template(*cur);
            break;
        case NodeKind::DecltypeExpr:
            s.unread = cur->children.empty() || !cur->children[0]
                || cur->children[0]->kind != NodeKind::NullPtrLit;
            break;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            const Declaration* d = cur->resolved_decl;
            if (!d && cur->kind == NodeKind::QualifiedName
                && !cur->children.empty() && cur->children.back()) {
                d = cur->children.back()->resolved_decl;
            }
            // A class or an enum; an alias left here is one the hop
            // above could not read.
            s.unread = !d || d->kind != DeclKind::Type || !d->ast_node
                || (d->ast_node->kind != NodeKind::ClassDecl
                    && d->ast_node->kind != NodeKind::EnumDecl);
            break;
        }
        default:
            s.unread = true;
            break;
    }
    return s;
}

// How well an argument of shape `a` binds to a parameter spelled `p`,
// both naming the SAME class. Lower is better; -1 = cannot bind. This
// is the copy-vs-move tiebreak — the only distinction that matters for
// `is_copy_constructible` (`T, const T&`) vs `is_move_constructible`
// (`T, T&&`) once the class is fixed, and the one conversion_rank
// cannot make on unwrapped types.
int probe_bind_score(const ProbeRefShape& p, const ProbeRefShape& a) {
    const bool arg_is_lvalue = a.is_ref && !a.is_rvalue_ref;
    if (p.is_ref && a.is_volatile && !p.is_volatile) return -1;   // [dcl.init.ref]/4
    if (p.is_ref && p.is_rvalue_ref) {
        // `T&&` takes rvalues, and not a const one unless it says so.
        if (arg_is_lvalue) return -1;
        if (a.is_const && !p.is_const) return -1;
        return 0;
    }
    if (p.is_ref) {
        // `const T&` binds anything, but always loses to an exact
        // `T&&` / `T&` match; plain `T&` needs a modifiable lvalue.
        if (p.is_const && !p.is_volatile) return 1;
        if (!arg_is_lvalue || (a.is_const && !p.is_const)) return -1;
        return p.is_const ? 2 : p.is_volatile ? 1 : 0;
    }
    // By-value parameter — one copy away from any argument.
    return 1;
}

// The base class that `ctor` is a constructor of, where a using-declaration makes it one of `cls`; else null.
const Declaration* constructor_inherited_from(const Declaration& ctor, const Declaration& cls) {
    const Scope* home = ctor.owning_scope;
    while (home && home->kind == ScopeKind::TemplateParams) home = home->parent;
    const Declaration* const of = home && home->kind == ScopeKind::Class ? home->owning_decl : nullptr;
    return of && of != &cls && of != cls.specialization_of && !of->template_decl_node ? of : nullptr;
}

bool all_constructors_inherited(const std::vector<const Declaration*>& ctors, const Declaration& cls) {
    return !ctors.empty() && std::all_of(ctors.begin(), ctors.end(), [&](const Declaration* c) {
        return c && constructor_inherited_from(*c, cls); });
}

bool converting_ctor_accepts(const Declaration& target_cls_ref,
                             const Node& arg_type,
                             SymbolTable& st,
                             const Scope* scope,
                             const ProbeRefShape* source,
                             bool ranking,
                             const Declaration** selected,
                             bool* undecided,
                             const Declaration** refused) {
    if (selected) *selected = nullptr;
    // An expression of a function type is an lvalue, `std::declval<int(int)>()` too.
    ProbeRefShape function;
    const Node* const given = source ? peel_type_alias_chain(&arg_type, st, scope, st.instance_registry()) : nullptr;
    const bool of_function = given && refbind::peel_ref_and_cv(given)->kind == NodeKind::FunctionType;
    if (of_function) {
        function.is_ref = true;
        source = &function;
    }
    // A constructor that takes the argument: the rank of the conversion, and which reference binds it better.
    struct Taker { const Declaration* decl; int rank; int bind; bool by_reference; };
    std::vector<Taker> takers;
    const Declaration* target_cls = &target_cls_ref;
    const Declaration* src_cls =
        source ? resolve_class_decl(arg_type, st, scope) : nullptr;
    const bool src_is_class = src_cls && src_cls->kind == DeclKind::Type
        && src_cls->ast_node
        && src_cls->ast_node->kind == NodeKind::ClassDecl;
    {
        std::vector<const Declaration*> constructors = class_constructor_candidates(*target_cls, &st);
        drop_inherited_ctors_hidden_by_own(constructors, *target_cls, st, 1, src_cls);
        for (const Declaration* d : constructors) {
            if (d->is_explicit && (!d->is_template || is_always_explicit(*d))) continue;
            if (!d->ast_node) continue;
            const Node& cd = *d->ast_node;
            if (cd.kind != NodeKind::CtorDecl
                && cd.kind != NodeKind::CtorDef) continue;
            // Children layout: (NameRef, ParamList, [MemInitList?, Block?]).
            if (cd.children.size() < 2) continue;
            const Node& pl = *cd.children[1];
            if (pl.kind != NodeKind::ParamList) continue;

            // Collect ParamDecls and validate "single-effective-
            // arg" requirement: the first ParamDecl is what
            // arg binds to; any later ParamDecls must carry
            // default arguments.
            std::vector<const Node*> params;
            for (const auto& c : pl.children) {
                if (c->kind == NodeKind::ParamDecl) {
                    params.push_back(c.get());
                }
            }
            // `C(...)` takes any argument, worse than every constructor that converts it.
            const bool to_ellipsis = params.empty() && !d->is_template && decl_has_c_ellipsis(*d);
            if (to_ellipsis && (!source || ranking)) return true;
            if (!to_ellipsis && (params.empty() || !callable_with_one_arg(*d))) continue;

            // Compare arg_type against the first ctor param's
            // type. Allow standard conversions (numeric promote,
            // etc.) but NOT further user-defined conversions
            // — recursion is suppressed via `allow_udc=false`.
            if (!to_ellipsis && params[0]->children.empty()) continue;
            NodePtr substituted_param;
            const Node* param = to_ellipsis ? &arg_type : params[0]->children[0].get();
            if (d->is_template && d->template_decl_node) {
                // Deduction observes the same cv/category as the eventual
                // constructor call. The cast is an unevaluated typed probe.
                Node arguments;
                arguments.kind = NodeKind::ArgList;
                auto expr = std::make_unique<Node>();
                expr->kind = NodeKind::CastExpr;
                NodePtr type = deep_copy(arg_type);
                if (source && source->is_const) {
                    auto cv = std::make_unique<Node>();
                    cv->kind = NodeKind::QualifiedType;
                    cv->keyword_id = KeywordId::Const;
                    cv->children.push_back(std::move(type));
                    type = std::move(cv);
                }
                auto ref = std::make_unique<Node>();
                ref->kind = NodeKind::ReferenceType;
                ref->punct_id = source && source->is_ref && !source->is_rvalue_ref
                    ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
                ref->children.push_back(std::move(type));
                expr->children.push_back(std::move(ref));
                auto zero = std::make_unique<Node>();
                zero->kind = NodeKind::IntegerLit;
                expr->children.push_back(std::move(zero));
                arguments.children.push_back(std::move(expr));
                SubstitutionMap mapping;
                SubstitutionPackMap packs;
                std::vector<NodePtr> storage;
                if (!deduce_template_args(*d->template_decl_node, arguments,
                        st, scope, mapping, packs, storage, true)) continue;
                augment_class_template_bindings(target_cls, mapping, packs, storage, st, st.instance_registry());
                if (used_template_default_prunes(*d->template_decl_node, mapping,
                        packs, st, scope)
                    || function_template_signature_prunes(*d->template_decl_node,
                        mapping, packs, st, scope)) continue;
                if (d->associated_constraints()) {
                    const SubstitutionContext written_in(written_scope(*d, st));
                    const auto cr = evaluate_associated_constraints(d->associated_constraints(), mapping, packs, st, scope);
                    if (cr.undecided && undecided) *undecided = true;
                    if (!cr.satisfied) continue;
                }
                // (After the constraints: `explicit(c)` of a template that they refuse is not asked.)
                if (template_specialization_is_explicit(*d->template_decl_node,
                        d->is_explicit, mapping, packs, st, scope, undecided)) continue;
                // Expand the whole parameter-type list using the shared
                // pack substituter. The supplied argument may bind the
                // first pack element or a fixed parameter after an empty
                // pack; substituting a bare pack name cannot tell which.
                Node types;
                types.kind = NodeKind::ArgList;
                for (const Node* pd : params) {
                    if (pd->children.empty() || !pd->children[0]) continue;
                    NodePtr type = deep_copy(*pd->children[0]);
                    if (pd->is_pack) {
                        auto expansion = std::make_unique<Node>();
                        expansion->kind = NodeKind::PackExpansion;
                        expansion->children.push_back(std::move(type));
                        type = std::move(expansion);
                    }
                    types.children.push_back(std::move(type));
                }
                auto sub = substitute(types, mapping, packs, st.target_info());
                if (!sub.ok || !sub.tree || sub.tree->children.empty()) continue;
                substituted_param = std::move(sub.tree->children[0]);
                if (!substituted_param) continue;
                param = substituted_param.get();
            }
            const Node& ctor_param_type = *param;
            // The ctor's param-type is spelled in the class's
            // enclosing scope; same scope as the class decl
            // itself lives in.
            const Scope* ctor_param_scope = d->owning_scope;
            // The source EXPRESSION's category, when there is one: the
            // `is_convertible` reader's `declval<From>()` is an lvalue
            // for `From = T&` and an xvalue otherwise — the reading
            // `probe_bind_score` below already applies (a non-lvalue
            // source binds `T&&`). The ranking reader (`source ==
            // nullptr`) asks only "is ANY constructor viable" and has no
            // expression: Unknown.
            const refbind::Category src_cat = !source
                ? refbind::Category::Unknown
                : (source->is_ref && !source->is_rvalue_ref
                       ? refbind::Category::LValue
                       : refbind::Category::XValue);
            // [over.best.ics.general]/6: a parameter that is no reference is made of a `const` object as of any other.
            const ProbeRefShape ps = probe_ref_shape(ctor_param_type);
            int inner = conversion_rank(ps.is_ref ? arg_type : strip_cv_ref(arg_type), ctor_param_type,
                                          st, scope,
                                          ctor_param_scope,
                                          /*allow_udc=*/false, src_cat);
            // A converting constructor permits only a standard conversion
            // for its argument; the ranker's unknown/fallback band is not
            // proof that a second class conversion can initialize it.
            if (inner == kRankIncompat || inner >= kRankUserConversion) continue;
            if (!source) return true;
            // The binding of the source EXPRESSION to the parameter.
            int bind = 0;
            if (ps.is_ref && !to_ellipsis) {
                // Reference-related ([dcl.init.ref]/4): the same type up
                // to cv (a rank no worse than a cv adjustment), or a
                // class source reaching the referent by derived → base
                // (no other STANDARD conversion leaves a class).
                // #2172 — asked of the one test, not of the rank band
                // (a qualification adjustment ranks Exact and still
                // does not make `const int*` reference-compatible with
                // `int*`); `Unknown` keeps the band reading.
                const Node& referent =
                    ctor_param_type.kind == NodeKind::ReferenceType
                        && !ctor_param_type.children.empty()
                        && ctor_param_type.children[0]
                    ? *ctor_param_type.children[0] : ctor_param_type;
                const RefBinding rb = classify_reference_binding(
                    arg_type, referent, st, scope, ctor_param_scope);
                const bool related = rb == RefBinding::Compatible
                    || (rb == RefBinding::Unknown
                        && (inner <= kRankCvAdjust || src_is_class));
                const Node* const to = of_function
                    ? peel_type_alias_chain(&referent, st, ctor_param_scope, st.instance_registry()) : nullptr;
                if (to && to->kind == NodeKind::FunctionType) {
                    bind = ps.is_rvalue_ref ? 1 : 0;   // [over.ics.rank]/3.2.4
                } else if (related) {
                    bind = probe_bind_score(ps, *source);
                } else {
                    // A temporary of the referent type: an rvalue.
                    bind = ps.is_rvalue_ref ? 0 : ps.is_const ? 1 : -1;
                }
                if (bind < 0) continue;
            }
            // [over.ics.rank]/4: two standard conversions of one RANK
            // are indistinguishable (`int` -> `long` vs `int` ->
            // `double`) -- `conversion_rank`'s finer sub-bands are not
            // the standard's, so only the rank band counts here; the
            // reference-binding tiebreak ([over.ics.rank]/3.2.3) is
            // the bind score.
            if (ranking) return true;
            takers.push_back({d, to_ellipsis ? kRankUserConversion : inner / 10, bind, ps.is_ref && !to_ellipsis});
        }
    }
    if (!source) return false;
    // [over.match.best.general]/2: the conversion of the argument, then no template before a template, then
    // the more specialized template, then of two with the same parameters the more constrained one.
    const auto better = [&](const Taker& a, const Taker& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.by_reference && b.by_reference && a.bind != b.bind) return a.bind < b.bind;
        if (a.decl->is_template != b.decl->is_template) return b.decl->is_template;
        const Node* const ta = a.decl->is_template ? a.decl->template_decl_node.get() : nullptr;
        const Node* const tb = ta ? b.decl->template_decl_node.get() : nullptr;
        if (!tb) return false;
        if (is_more_specialized(*ta, *tb, st.target_info(), 1)) return true;
        return a.decl->associated_constraints() && !is_more_specialized(*tb, *ta, st.target_info(), 1)
            && constraints_may_order(*ta, *tb) && !templates_have_other_parameters(*a.decl, *b.decl, st.target_info())
            && is_more_constrained(a.decl->associated_constraints(), {}, {}, b.decl->associated_constraints(), {}, {},
                                   st, a.decl->owning_scope, ta->children[0].get(), tb->children[0].get());
    };
    const Declaration* winner = nullptr;
    for (const Taker& t : takers) {
        bool best = true;
        for (const Taker& other : takers) best = best && (&t == &other || better(t, other));
        if (best) winner = t.decl;
    }
    const bool usable = winner && !winner->is_deleted;
    // Constructor access belongs to the primary too; callers which compare
    // specializations must also retain their deduced arguments.
    if (usable && selected) *selected = winner;
    if (refused && winner && winner->is_deleted) *refused = winner;
    return usable;
}

// The type that an alias names, a step nearer to its class; null where there is none. `pmr::string` is
// `basic_string<char>` of an alias TEMPLATE of its namespace, and goes on from there.
static const Node* alias_step(const Node& t, SymbolTable& st, const Scope* scope) {
    const Node* const next = t.kind == NodeKind::TemplateId ? type_behind_alias_template(t, st, /*of_decltype=*/false)
        : t.kind == NodeKind::NameRef || t.kind == NodeKind::QualifiedName ? alias_target_type(t, st, scope) : nullptr;
    return next == &t ? nullptr : next;
}

int user_defined_conversion(const Node& arg_type,
                             const Node& param_type,
                             SymbolTable& st,
                             const Scope* scope) {
    if (!scope) return kRankIncompat;

    // Path (a): source-side `operator <param_type>()`.
    if (arg_type.kind == NodeKind::NameRef) {
        LookupRequest req;
        req.path = {arg_type.text};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous
            && res.candidates.size() == 1) {
            const Declaration* cls = res.candidates.front();
            if (cls->kind == DeclKind::Type && cls->introduced_scope) {
                if (class_converts_to_by_name(*cls->introduced_scope,
                                              strip_const(param_type), st)) {
                    return kRankUserConversion;
                }
            }
        }
    } else {
        // w85 — the same question for a class-template INSTANCE source
        // (`std::string` = `basic_string<char, …>` → `basic_string_view
        // <char, …>` through `operator basic_string_view()`), resolved
        // the way path (b) resolves an instance TARGET, after peeling
        // the source's alias spelling (`std::string`, `string`) — the
        // arm above looks a NameRef up and needs a class, not an alias.
        // Before, such a source never reached its conversion functions,
        // and `sv != str` ([string.view.comparison]'s
        // `type_identity_t<basic_string_view>` operand) was viable only
        // because a materialised `basic_string_view(R&&)`
        // specialisation had lost its `explicit` (instantiate.cpp, w85).
        const Node* src = &strip_const(arg_type);
        for (int hop = 0; const Node* next = hop < 8 ? alias_step(*src, st, scope) : nullptr; ++hop)
            src = &strip_const(*next);
        const Declaration* cls = src->kind == NodeKind::TemplateId
            ? resolve_templateid_instance(*src, st.target_info())
            : nullptr;
        if (cls && cls->kind == DeclKind::Type && cls->introduced_scope
            && class_converts_to_by_name(*cls->introduced_scope,
                                         strip_const(param_type), st)) {
            return kRankUserConversion;
        }
    }

    // Path (b): target-side constructor accepting `arg_type`.
    //
    // A `Cls<Args…>` TemplateId param type takes the instance route:
    // `rank_template_candidate` hands us the SUBSTITUTED param
    // pattern, which for a class-template-typed parameter is still a
    // TemplateId (`__deque_const_iterator<int, allocator<int>>`).
    // Only concrete candidates reach here with the name already
    // reduced to a NameRef, which is why the converting-ctor step
    // used to work for a plain function and silently not for a
    // function template — the function-template half of #516.
    //
    // #3107 — through an alias spelling of the TARGET too (`const str&`
    // with `using str = P;` from a string literal, whose category the
    // ranker does not know), the way path (a) peels the source and
    // `refbind::class_of` peels both for a known category: the alias
    // names no class scope, so its converting constructors were never
    // seen.
    const Node* target_peeled = &strip_const(param_type);
    for (int hop = 0; const Node* next = hop < 8 ? alias_step(*target_peeled, st, scope) : nullptr; ++hop)
        target_peeled = &strip_const(*next);
    const Node& target_node = *target_peeled;
    if (target_node.kind == NodeKind::NameRef
        || target_node.kind == NodeKind::QualifiedName
        || target_node.kind == NodeKind::TemplateId) {
        const Declaration* target_cls =
            target_node.kind == NodeKind::TemplateId
                ? resolve_templateid_instance(target_node, st.target_info())
                : resolve_class_decl(target_node, st, scope);
        if (target_cls && target_cls->introduced_scope
            && target_cls->kind == DeclKind::Type
            && converting_ctor_accepts(*target_cls, arg_type,
                                       st, scope,
                                       /*source=*/nullptr)) {
            return kRankUserConversion;
        }
    }

    return kRankIncompat;
}

}  // namespace overload_internal

namespace refbind {
namespace {

// `CPPLET_DBG_REFBIND` census: one counter per (verdict, reason),
// printed (or appended to a file) once at teardown.
struct RefBindCensus {
    long n[4][static_cast<int>(Reason::Count_)] = {};
    long hard = 0;
    // `Unknown` verdicts whose historical rank is kRankIncompat anyway
    // (no referent conversion and no penalty to add): rejected today.
    long unknown_incompat = 0;
    ~RefBindCensus() {
        const char* env = std::getenv("CPPLET_DBG_REFBIND");
        if (!env || !*env) return;
        long total = 0;
        long per[4] = {0, 0, 0, 0};
        for (int v = 0; v < 4; ++v) {
            for (int r = 0; r < static_cast<int>(Reason::Count_); ++r) {
                per[v] += n[v][r];
            }
            total += per[v];
        }
        if (!total) return;
        std::string line = "[refbind-stat] queries=" + std::to_string(total);
        for (int v = 0; v < 4; ++v) {
            line += " ";
            line += verdict_name(static_cast<Verdict>(v));
            line += "=" + std::to_string(per[v]);
        }
        line += " hard=" + std::to_string(hard);
        line += " Unknown-incompat=" + std::to_string(unknown_incompat);
        for (int v = 0; v < 4; ++v) {
            for (int r = 0; r < static_cast<int>(Reason::Count_); ++r) {
                if (!n[v][r]) continue;
                line += " ";
                line += verdict_name(static_cast<Verdict>(v));
                line += "/";
                line += reason_name(static_cast<Reason>(r));
                line += "=" + std::to_string(n[v][r]);
            }
        }
        line += "\n";
        if (env[0] == '1' && env[1] == '\0') {
            std::fputs(line.c_str(), stderr);
            return;
        }
        if (std::FILE* f = std::fopen(env, "a")) {
            std::fputs(line.c_str(), f);
            std::fclose(f);
        }
    }
};
RefBindCensus g_refbind_census;
const bool kRefBindCensusOn = [] {
    const char* env = std::getenv("CPPLET_DBG_REFBIND");
    return env && *env;
}();

Result tally(Result r) {
    if (kRefBindCensusOn) {
        ++g_refbind_census.n[static_cast<int>(r.verdict)]
                            [static_cast<int>(r.reason)];
        if (r.hard) ++g_refbind_census.hard;
        if (r.verdict == Verdict::Unknown && r.rank == kRankIncompat) {
            ++g_refbind_census.unknown_incompat;
        }
    }
    return r;
}

Result direct(int rank) {
    return tally({Verdict::Direct, Reason::Compatible, rank, false});
}
Result via_temporary(Reason why, int rank) {
    return tally({Verdict::ViaTemporary, why, rank, false});
}
Result refused(Reason why) {
    return tally({Verdict::NotViable, why, kRankIncompat, true});
}
Result unknown(Reason why, int historical_rank) {
    return tally({Verdict::Unknown, why, historical_rank, false});
}

// The relation [dcl.init.ref]/4 asks about, as far as it can be read.
enum class Rel { Compatible, RelatedNotCompatible, Unrelated, Unknown };

}  // namespace

// S6 review — every base of `d`, transitively, resolved: scope_builder
// leaves a NULL entry in `Declaration::bases` for a base it could not
// resolve (a dependent or forward-referenced one), and a class whose
// base set is not fully read cannot be proven unrelated to anything.
bool class_bases_fully_read(const Declaration* d) {
    std::unordered_set<const Declaration*> seen;
    std::vector<const Declaration*> work{d};
    while (!work.empty()) {
        const Declaration* c = work.back();
        work.pop_back();
        if (!c) return false;
        if (!seen.insert(c).second) continue;
        for (const Declaration* b : c->bases) {
            if (!b) return false;
            work.push_back(b);
        }
    }
    return true;
}

namespace {

// Is every base of `d`, transitively, a class written as one? A base named
// through a typedef, or an instance of a template, may be the referent's own
// class under another Declaration.
bool class_bases_are_plain(const Declaration* d) {
    std::unordered_set<const Declaration*> seen;
    std::vector<const Declaration*> work(d->bases.begin(), d->bases.end());
    while (!work.empty()) {
        const Declaration* c = work.back();
        work.pop_back();
        if (!c || c->is_template || c->is_specialization || c->kind != DeclKind::Type
            || !c->ast_node || c->ast_node->kind != NodeKind::ClassDecl) return false;
        if (!seen.insert(c).second) continue;
        work.insert(work.end(), c->bases.begin(), c->bases.end());
    }
    return true;
}

}  // namespace

const Node* peel_ref_and_cv(const Node* x) {
    if (x && x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        x = x->children[0].get();
    }
    return x;
}

namespace {

// Why a relation stayed unread, from the shape of the two referents.
Reason unknown_reason(const Node& arg_type, const Node& referent) {
    const Node* sides[2] = {peel_ref_and_cv(&arg_type),
                            peel_ref_and_cv(&referent)};
    for (const Node* x : sides) {
        if (!x || x->is_dependent || tree_has_dependent_name_ref(*x)) {
            return Reason::DependentReferent;
        }
    }
    for (const Node* x : sides) {
        if (x->kind != NodeKind::TemplateId || x->children.empty()) continue;
        const Node* h = x->children[0].get();
        if (h && h->kind == NodeKind::QualifiedName && !h->children.empty()) {
            h = h->children.back().get();
        }
        const Declaration* hd = h ? h->resolved_decl : nullptr;
        const Node* dn = hd ? hd->ast_node.get() : nullptr;
        if (dn && dn->kind == NodeKind::TemplateDecl) {
            dn = template_wrapped_decl(*dn);
        }
        if (dn && (dn->kind == NodeKind::UsingAliasDecl
                   || dn->kind == NodeKind::TypedefDecl)) {
            return Reason::AliasTemplate;
        }
    }
    for (const Node* x : sides) {
        if (x->kind == NodeKind::NameRef && !x->resolved_decl) {
            return Reason::DependentReferent;
        }
    }
    return Reason::ClassConversionNotModelled;
}

}  // namespace

// The class a type node names (through cv / one reference), or null.
const Declaration* class_of(const Node& t, SymbolTable& st,
                            const Scope* scope) {
    const Node* x = peel_ref_and_cv(&t);
    if (!x) return nullptr;
    // Through an alias spelling (`std::string`), the way
    // `user_defined_conversion` reaches a class-template instance.
    for (int hop = 0; const Node* next = hop < 8 ? alias_step(*x, st, scope) : nullptr; ++hop) {
        x = peel_ref_and_cv(next);
        if (!x) return nullptr;
    }
    const Declaration* d = x->kind == NodeKind::TemplateId
        ? resolve_templateid_instance(*x, st.target_info())
        : resolve_class_decl(*x, st, scope);
    if (!d || d->kind != DeclKind::Type || !d->introduced_scope) {
        return nullptr;
    }
    return d;
}

// Is a user-defined conversion from an argument EXPRESSION of type
// `arg_type` (cv `arg_cv`, category `src_lvalue`) to `referent`
// PROVABLE — a non-explicit conversion function whose implicit object
// parameter takes the argument, or a converting constructor whose
// parameter binds it? `user_conversion_exists` (#1939) is that
// question, one-sided: false means "not provable", never "absent".
//
// Asked for an RVALUE-reference target only, so a class source with a
// conversion function returning an LVALUE reference (`operator int&()`)
// is refused as not provable: [dcl.init.ref]/5.4.1 direct-initialises
// the `int&&` from that lvalue, which /5.4.4 refuses, yet
// `user_conversion_exists` would count it.
// For a NON-class source (`const char*` to `std::string&&`) the target's
// converting constructors decide; `user_conversion_exists` does not read
// constructor TEMPLATES, so when it says no, the pair is still provable
// when no non-template converting constructor of the target takes its
// parameter by `&&` or by non-const `&` — every constructor the
// category-blind rank could have found then takes an lvalue.
bool class_has_lvalue_ref_conversion(const Declaration& cls) {
    for (const auto& kv : cls.introduced_scope->by_name) {
        if (kv.first.size() <= 9 || kv.first.substr(0, 9) != "operator ") {
            continue;
        }
        for (const Declaration* d : kv.second) {
            if (!d || d->kind != DeclKind::Function || !d->ast_node) continue;
            const Node& fn = *d->ast_node;
            if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) {
                continue;
            }
            if (fn.children.empty() || !fn.children[0]) return true;
            const ProbeRefShape rs = probe_ref_shape(*fn.children[0]);
            if (rs.is_ref && !rs.is_rvalue_ref) return true;
        }
    }
    return false;
}

namespace {

bool ctor_takes_non_lvalue_param(const Declaration& cls, const Node& to) {
    const auto* hit = cls.introduced_scope->find_direct(cls.name);
    if (!hit && to.kind == NodeKind::TemplateId && !to.children.empty()
        && to.children[0]) {
        const Node& h = *to.children[0];
        const std::string_view bare =
            h.kind == NodeKind::QualifiedName && !h.children.empty()
                && h.children.back()
            ? h.children.back()->text
            : h.text;
        if (!bare.empty()) hit = cls.introduced_scope->find_direct(bare);
    }
    if (!hit) return false;
    for (const Declaration* d : *hit) {
        if (!d || d->is_explicit || d->is_template || !d->ast_node) continue;
        const Node& cd = *d->ast_node;
        if (cd.kind != NodeKind::CtorDecl && cd.kind != NodeKind::CtorDef) {
            continue;
        }
        if (cd.children.size() < 2 || !cd.children[1]
            || cd.children[1]->kind != NodeKind::ParamList) {
            continue;
        }
        if (!callable_with_one_arg(*d)) continue;
        for (const auto& c : cd.children[1]->children) {
            if (!c || c->kind != NodeKind::ParamDecl) continue;
            if (c->children.empty() || !c->children[0]) return true;
            const ProbeRefShape ps = probe_ref_shape(*c->children[0]);
            if (ps.is_ref && (ps.is_rvalue_ref || !ps.is_const)) return true;
            break;   // the first parameter is the one the argument binds
        }
    }
    return false;
}

// refbind S3 — may a hard refusal read the referent's spelling at face
// value? Two facts the written shape can hide behind an alias:
//   * that the referent is not itself a reference — `LRef<T>&&` with
//     `using LRef = X&` collapses to `T&` ([dcl.ref]/6) and binds an
//     lvalue (`type_provably_non_reference`: pinned non-template aliases
//     followed, an alias TEMPLATE refused);
//   * for the `RvalueToNonConstLref` refusal also its top-level cv —
//     `CI&` with `using CI = const int` is `const int&`, which binds an
//     rvalue, while `top_cv_quals` reads only written `QualifiedType`s.
//     So that refusal needs the referent spelled WITHOUT any alias: a
//     fundamental type, a pointer / pointer-to-member (its own cv is the
//     written wrapper), an array of such (its cv is the element's), or a
//     name / class-template-id pinned straight to a class or enumeration.
bool referent_cv_is_written(const Node& referent) {
    const Node* t = &referent;
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->is_dependent) return false;
    switch (t->kind) {
    case NodeKind::BuiltinType:
        return t->keyword_id != KeywordId::Auto
            && t->keyword_id != KeywordId::Decltype;
    case NodeKind::PointerType:
    case NodeKind::MemberPointerType:
        return true;
    case NodeKind::ArrayType:
        return !t->children.empty() && t->children[0] && referent_cv_is_written(*t->children[0]);
    case NodeKind::NameRef:
    case NodeKind::QualifiedName: {
        if (value_category::alias_hop_through_pin(t)) return false;
        const Node* leaf = t;
        if (t->kind == NodeKind::QualifiedName && !t->resolved_decl
            && !t->children.empty() && t->children.back()) {
            leaf = t->children.back().get();
        }
        const Declaration* d = leaf->resolved_decl;
        return d && d->kind == DeclKind::Type && !d->is_dependent
            && d->ast_node
            && (d->ast_node->kind == NodeKind::ClassDecl
                || d->ast_node->kind == NodeKind::EnumDecl);
    }
    case NodeKind::TemplateId:
        return value_category::type_provably_non_reference(t);
    default:
        return false;
    }
}

bool udc_takes_source(const Node& arg_type, unsigned arg_cv,
                      const Node& referent, bool src_lvalue,
                      SymbolTable& st, const Scope* scope,
                      const Scope* param_scope) {
    const Node* from = peel_ref_and_cv(&arg_type);
    const Node* to = peel_ref_and_cv(&referent);
    if (!from || !to) return false;
    const Declaration* from_cls = class_of(*from, st, scope);
    const Declaration* to_cls =
        class_of(*to, st, param_scope ? param_scope : scope);
    if (!from_cls && !to_cls) return false;
    if (from_cls && class_has_lvalue_ref_conversion(*from_cls)) return false;
    if (user_conversion_exists(*from, from_cls, *to, to_cls, st, scope,
                               src_lvalue, (arg_cv & kCvConst) != 0,
                               /*to_lvalue_ref=*/false)) {
        return true;
    }
    return !from_cls && to_cls && !ctor_takes_non_lvalue_param(*to_cls, *to);
}

}  // namespace

static Result ref_binding_unguarded(const Node& arg_type, unsigned arg_cv,
                             Category category, const Node& p,
                             SymbolTable& st, const Scope* scope,
                             const Scope* param_scope, bool allow_udc);

// Neither names a class: a type that is one through aliases, read whole.
static bool names_pointer_or_array(const Node& t, SymbolTable& st, const Scope* scope) {
    if (tree_has_dependent_name_ref(t)) return false;
    const Node* const core = ast_helpers::peel_cv(
        peel_type_alias_chain(ast_helpers::peel_cv(&t), st, scope, st.instance_registry()));
    return core && (core->kind == NodeKind::PointerType || core->kind == NodeKind::ArrayType);
}

// `const X&` for `const Id<X>&` and for `Cr<X>&&` with `template <class T> using Cr = const T&;`, `const int&` for
// `const N&` with `using N = int;` ([temp.alias]/2, [dcl.typedef]/2, [dcl.ref]/6). Null where the reference `p` names
// no alias, or one of a class.
NodePtr reference_behind_alias(const Node& p, SymbolTable& st) {
    const Node* const written = ast_helpers::peel_cv(p.children[0].get());
    const Node* named = written;
    for (int hop = 0; named && named->kind == NodeKind::NameRef && hop < 16; ++hop) {
        const Node* const target = canonical::peel_alias_target(*named);
        if (!target || target == named) break;
        named = target;
    }
    const Node* meant = named ? type_behind_alias_template(*named, st) : nullptr;
    if (!meant && named != written && named->kind == NodeKind::BuiltinType) meant = named;
    if (!meant) return nullptr;
    NodePtr out;
    if (meant->kind == NodeKind::ReferenceType) {
        out = deep_copy(*meant);
        if (p.punct_id != PunctuatorId::LogicalAnd) out->punct_id = PunctuatorId::Amp;
        return out;
    }
    out = deep_copy(p);
    NodePtr* slot = &out->children[0];
    while ((*slot)->kind == NodeKind::QualifiedType && !(*slot)->children.empty()) slot = &(*slot)->children[0];
    *slot = deep_copy(*meant);
    return out;
}

// S6 review — a verdict that asserts a reference-RELATED binding (Direct,
// or a temporary of a related-but-not-compatible type) is only as sound
// as the cv guard behind it. When the argument is more cv-qualified than
// the referent and the guard could not compare them (a referent shape
// `is_concrete_referent` does not read), the verdict is downgraded to
// Unknown with its rank kept: the ranking is unchanged, and no consumer
// (S3's rejection, S4's proofs, the S5 / S6 IR vetoes) may rest on it.
Result ref_binding(const Node& arg_type, unsigned arg_cv, Category category,
                   const Node& p, SymbolTable& st, const Scope* scope,
                   const Scope* param_scope, bool allow_udc) {
    if (const NodePtr meant = reference_behind_alias(p, st))
        return ref_binding(arg_type, arg_cv, category, *meant, st, scope, param_scope, allow_udc);
    Result r = ref_binding_unguarded(arg_type, arg_cv, category, p, st, scope,
                                     param_scope, allow_udc);
    if (r.verdict != Verdict::Direct
        && !(r.verdict == Verdict::ViaTemporary
             && r.reason == Reason::TempRelatedNotCompat)) {
        return r;
    }
    const Node& pointee = *p.children[0];
    if ((arg_cv & ~top_cv_quals(pointee)) == 0) return r;
    if (is_concrete_referent(arg_type) && is_concrete_referent(pointee)) {
        return r;
    }
    return unknown(Reason::CvNotCompared, r.rank);
}

static Result ref_binding_unguarded(const Node& arg_type, unsigned arg_cv,
                             Category category, const Node& p,
                             SymbolTable& st, const Scope* scope,
                             const Scope* param_scope, bool allow_udc) {
    const Node& pointee = *p.children[0];
    // Every historical rule below reads `!lv` ("not proven an lvalue")
    // as an rvalue; `known_rvalue` — a PROVEN xvalue or prvalue — is
    // what a VERDICT may rely on.
    const bool lv = category == Category::LValue;
    const bool known_rvalue =
        category == Category::XValue || category == Category::PRValue;
    // An unstamped ReferenceType reads as `&` (lower_type.cpp's reading).
    const bool rref = p.punct_id == PunctuatorId::LogicalAnd;
    const unsigned rq = top_cv_quals(pointee);
    // [dcl.init.ref]/5.4: a temporary is bound only by an rvalue
    // reference or an lvalue reference to const non-volatile (/5.2).
    const bool can_temp =
        rref || ((rq & kCvConst) != 0 && (rq & kCvVolatile) == 0);

    // #3021 — an argument that provably reaches the referent only
    // through a converting constructor's temporary (/5.4.1), never as
    // the lvalue a conversion function returns (/5.1.2): a fundamental
    // type, an array or a pointer (no conversion function, no base), or
    // a class with no base and no conversion function bound to ANOTHER
    // class. A reference that cannot bind a temporary (an lvalue
    // reference to a non-const or volatile type, /5.2) is then not
    // initialised at all, whatever the argument's category. The
    // relation reader's `Unrelated` alone is not trusted for a class
    // argument: a base spelled through a typedef of a specialisation
    // (`struct Ds : os_t {}`) reads as unrelated there.
    auto source_has_no_conversion_function = [&]() {
        const Node* x = peel_ref_and_cv(&arg_type);
        if (!x || !is_concrete_referent(pointee)) return false;
        if (x->kind == NodeKind::BuiltinType) {
            return x->keyword_id != KeywordId::Auto
                && x->keyword_id != KeywordId::Decltype;
        }
        if (x->kind == NodeKind::ArrayType || x->kind == NodeKind::PointerType
            || x->kind == NodeKind::MemberPointerType) {
            return true;
        }
        if (!is_concrete_referent(*x)) return false;
        const Declaration* xc = class_of(*x, st, scope);
        const Declaration* yc = class_of(*peel_ref_and_cv(&pointee), st,
                                         param_scope ? param_scope : scope);
        return xc && (!yc || yc != xc) && class_reaches_no_other_type(*xc, st);
    };
    // `classify_reference_binding(arg_type, pointee)`, asked once.
    bool rb_done = false;
    RefBinding rb_cached = RefBinding::Unknown;
    auto rb = [&]() {
        if (!rb_done) {
            rb_cached = classify_reference_binding(arg_type, pointee, st,
                                                   scope, param_scope);
            rb_done = true;
        }
        return rb_cached;
    };
    // The relation, read one step further than `classify_reference_
    // binding` does: the same class on both sides (cv aside) is
    // reference-related, and a pair only a USER-DEFINED conversion joins
    // is not ([dcl.init.ref]/4: same type or a base — Exact or
    // derived-to-base ranks, never kRankUserConversion).
    auto relation = [&](int inner) {
        switch (rb()) {
        case RefBinding::Compatible: return Rel::Compatible;
        case RefBinding::RelatedNotCompatible:
            return Rel::RelatedNotCompatible;
        case RefBinding::Unrelated: return Rel::Unrelated;
        case RefBinding::Unknown: break;
        }
        const Node* x = peel_ref_and_cv(&arg_type);
        const Node* y = peel_ref_and_cv(&pointee);
        if (x && y
            && (types_equal_with_identity(*x, *y, st.target_info()) || same_pinned_type(*x, *y)
                || same_canonical_type(*x, *y, st.target_info()))) {
            return Rel::Compatible;   // the cv direction is the guard's
        }
        // refbind S3 — a class referent that is a BASE of the
        // argument's class: reference-related, and reference-compatible
        // up to cv ([dcl.init.ref]/4 — `B*` from `D*` is a standard
        // pointer conversion; the cv direction is again the guard's).
        // Read through the same two derivation readers the ranker's
        // derived-to-base arms use (`is_derived_from`, and
        // `derives_from_spelled_base` for a class-template base);
        // concrete classes only.
        if (x && y && is_concrete_referent(*x) && is_concrete_referent(*y)) {
            const Declaration* xc = class_of(*x, st, scope);
            const Declaration* yc =
                class_of(*y, st, param_scope ? param_scope : scope);
            if (xc && yc && xc != yc) {
                if (is_derived_from(xc, yc)) return Rel::Compatible;
                std::unordered_set<const Declaration*> seen;
                if (y->kind == NodeKind::TemplateId
                    && derives_from_spelled_base(xc, *y, st, 0, seen)) {
                    return Rel::Compatible;
                }
                // An enumeration is no base and has none.
                const auto is_enum = [](const Declaration* d) {
                    return d->ast_node && d->ast_node->kind == NodeKind::EnumDecl; };
                if (is_enum(xc) != is_enum(yc)) return Rel::Unrelated;
                // S6 review (#2276 item 2) — two DIFFERENT classes, the
                // referent not a base of the argument's class: NOT
                // reference-related ([dcl.init.ref]/4), whatever
                // conversion function or converting constructor joins
                // them. The cv guard compares cv only between related
                // types, so `const C` with `operator X() const` binds
                // `X&&` through a temporary (the UDC path, /5.4.1) —
                // before, the guard read the pair as Unknown and the
                // ranker fell back to `const X&`. Only where the
                // argument's whole base graph is READ (no unresolved
                // base anywhere) and each side is a plain class name or
                // an instance that is made, `W<int>`.
                const auto is_read = [&](const Node& t, const Declaration* d, const Scope* at) {
                    return t.kind == NodeKind::TemplateId
                        ? !d->is_template && class_instance_for_type(t, st, at, st.instance_registry()) == d
                        : !d->is_template && !d->template_decl_node   // not `W` for `W<int>` within `W`
                            && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl;
                };
                if (is_read(*x, xc, scope) && is_read(*y, yc, param_scope ? param_scope : scope)
                    && class_bases_fully_read(xc)) return Rel::Unrelated;
            }
            // Nor is `W<int>` related to a class that is no `W` and has no base that is one.
            if (xc && xc != yc && y->kind == NodeKind::TemplateId && xc->ast_node
                && xc->ast_node->kind == NodeKind::ClassDecl && !y->children.empty() && y->children[0]) {
                const Node* head = y->children[0].get();
                if (!head->resolved_decl && head->kind == NodeKind::QualifiedName && !head->children.empty()
                    && head->children.back()) head = head->children.back().get();
                const Declaration* const primary = head->resolved_decl;
                if (primary && primary->is_template && primary->ast_node
                    && primary->ast_node->kind == NodeKind::ClassDecl
                    && class_provably_no_specialization_of(*xc, primary->name, st)) return Rel::Unrelated;
            }
            // refbind S4 — a fundamental type and a class are never
            // reference-related ([dcl.init.ref]/4: neither is the other
            // nor a base of it). Only the referent conversion — a
            // user-defined one, into a temporary — can join them. Nor
            // are a pointer or an enumeration and a class.
            auto fundamental = [](const Node* n) {
                return n->kind == NodeKind::BuiltinType
                    && n->keyword_id != KeywordId::Auto
                    && n->keyword_id != KeywordId::Decltype;
            };
            const bool to_class = yc && yc->ast_node && yc->ast_node->kind == NodeKind::ClassDecl;
            if (fundamental(x) && yc) return Rel::Unrelated;
            if (to_class
                && (x->kind == NodeKind::PointerType || x->kind == NodeKind::MemberPointerType
                    || enum_decl_of_type_node(x, false, st, scope)))
                return Rel::Unrelated;
            if (fundamental(y) && xc) return Rel::Unrelated;
        }
        if (inner >= kRankUserConversion) return Rel::Unrelated;
        if (x && y && is_concrete_referent(*x) && class_of(*x, st, scope)
            && names_pointer_or_array(*y, st, param_scope ? param_scope : scope))
            return Rel::Unrelated;
        return Rel::Unknown;
    };

    // An lvalue reference that binds no temporary, from an object of an
    // unrelated class: only the lvalue a conversion function returns binds
    // (/5.1.2). The object's own cv selects among those functions; it is
    // not the cv of what the reference names. Two functions that tie are
    // an ambiguous conversion, viable still ([over.best.ics]/10).
    const bool pointer_referent = allow_udc && !rref && !can_temp
        && names_pointer_or_array(pointee, st, param_scope ? param_scope : scope);
    if (allow_udc && !rref && !can_temp && (pointer_referent || is_concrete_referent(pointee))) {
        const Node* x = peel_ref_and_cv(&arg_type);
        const Declaration* xc =
            x && is_concrete_referent(*x) ? class_of(*x, st, scope) : nullptr;
        const Declaration* yc = xc ? class_of(*peel_ref_and_cv(&pointee), st,
                                              param_scope ? param_scope : scope) : nullptr;
        if (xc && !xc->is_template && class_bases_fully_read(xc)
            && (!yc || class_bases_are_plain(xc))
            && !class_has_unfolded_operator_member(xc)
            && (pointer_referent || relation(kRankIncompat) == Rel::Unrelated)) {
            auto returned_lvalue = [&](bool src_lvalue) {
                return user_conversion_exists(
                    *x, xc, pointee, nullptr, st, scope, src_lvalue,
                    (arg_cv & kCvConst) != 0, /*to_lvalue_ref=*/true,
                    /*allow_explicit=*/false, nullptr, /*ranking=*/true);
            };
            const bool binds = category == Category::Unknown
                ? returned_lvalue(true) || returned_lvalue(false)
                : returned_lvalue(lv);
            if (!binds) {
                const bool converts = conversion_rank(arg_type, pointee, st, scope, param_scope,
                                                      true, category) != kRankIncompat;
                return refused(converts ? Reason::NonConstLrefNeedsTemp
                                        : Reason::IncompatibleReferent);
            }
            return unknown(Reason::ClassConversionNotModelled, kRankUserConversion);
        }
    }

    // [dcl.init.ref]/5: the referent must be at least as cv-qualified
    // as a reference-RELATED initialiser (/5.1 for a direct binding,
    // /5.4.4 for a temporary) — `int&` binding a `const int` lvalue is
    // ill-formed, yet the referent comparison scores it `kRankCvAdjust`
    // because `strip_const` ignores the direction (#337). Concrete
    // referents only: `T&` / `T&&` deduce the const away legitimately.
    // An UNRELATED initialiser's cv constrains nothing: a temporary of
    // the referent type is copy-initialised from it (/5.4.1-2), which
    // an rvalue reference or a `const` non-volatile lvalue reference
    // binds — `const int` to `long&&` or to `const long&` is viable.
    if ((arg_cv & ~rq) != 0 && is_concrete_referent(arg_type)
        && is_concrete_referent(pointee)) {
        switch (relation(kRankIncompat)) {
        case Rel::Compatible:
        case Rel::RelatedNotCompatible:
            return refused(Reason::CvDrop);
        case Rel::Unrelated:
            if (!can_temp) return refused(Reason::NonConstLrefNeedsTemp);
            break;   // binds a temporary: ranked below
        case Rel::Unknown:
            return unknown(unknown_reason(arg_type, pointee),
                           kRankIncompat);
        }
    }
    // [basic.type.qualifier]/2 — cv on an array applies to the ELEMENT
    // type, so `const char (&)[N]` carries its const under the
    // ArrayType rather than on top. Without looking through the array
    // the binding read as a plain `T&` and every non-lvalue-classified
    // argument (a string literal, a materialised temporary array) took
    // the invalid-bind penalty below. #353.
    const Node* const_probe = &pointee;
    if (const_probe->kind == NodeKind::ArrayType
        && !const_probe->children.empty() && const_probe->children[0]) {
        const_probe = const_probe->children[0].get();
    }
    const bool param_const_lvalue_ref =
        !rref && const_probe->kind == NodeKind::QualifiedType
        && const_probe->keyword_id == KeywordId::Const;
    // #1443 — [dcl.init.ref]/5.3-5.4: an rvalue (and a temporary a
    // conversion makes) binds an lvalue reference only to a const
    // NON-volatile type. `f(const volatile int&)` is not viable for `3`.
    // Not-an-lvalue is the ranker's one category input here; a VOLATILE
    // argument keeps the historical penalty path (it is the shape the
    // old comparison let through), so nothing the prefix accepted is
    // refused on an undecided category.
    if (!rref && !lv && (top_cv_quals(*const_probe) & kCvVolatile) != 0
        && (arg_cv & kCvVolatile) == 0) {
        if (known_rvalue) return refused(Reason::VolatileLrefFromRvalue);
        const Rel r = relation(kRankIncompat);
        if (r == Rel::Unrelated || r == Rel::RelatedNotCompatible) {
            return refused(Reason::NonConstLrefNeedsTemp);
        }
        return unknown(Reason::UnknownCategory, kRankIncompat);
    }
    // The historical finite penalties: `T&&` from an lvalue, and a
    // non-const `T&` from an argument not known to be an lvalue.
    int penalty = 0;
    if (rref && lv) {
        penalty = kSubRefBindInvalid;
    } else if (!rref && !lv) {
        penalty = param_const_lvalue_ref ? 0 : kSubRefBindInvalid;
    }
    // The REFERENT conversion: a type-to-type question, no binding.
    const int inner = conversion_rank(arg_type, pointee, st, scope,
                                      param_scope, allow_udc,
                                      category);
    // A function is an lvalue whatever refers to it: `F&&` binds it, only
    // worse than `F&` does ([over.ics.rank]/3.2.4).
    if (rref && lv && inner == kRankExact
        && names_function_type(pointee, st, param_scope ? param_scope : scope)) {
        return direct(kRankExact + 1);
    }
    if (inner == kRankIncompat) {
        // An incompatible CONCRETE referent rejects the candidate —
        // `inner + penalty` would turn the -1 sentinel into a small,
        // viable-looking rank (#327); so does an array referent of a
        // different KNOWN extent (`const char (&)[6]` from a `const
        // char[4]`, #353). DEPENDENT referents (a template's `R&&` /
        // `const T&` ranked pre-substitution) keep the historical
        // penalty-not-reject answer: conversion_rank cannot compare
        // them and deduction / constraints decide later — rejecting
        // here broke the ranges transform-closure `operator()<R>(R&&)`.
        auto literal_extent = [](const Node& t) -> const Node* {
            if (t.kind != NodeKind::ArrayType || t.children.size() < 2) {
                return nullptr;
            }
            const Node* sz = t.children[1].get();
            return (sz && sz->kind == NodeKind::IntegerLit) ? sz : nullptr;
        };
        const Node* a = &arg_type;
        while (a->kind == NodeKind::QualifiedType && !a->children.empty()
               && a->children[0]
               && (a->keyword_id == KeywordId::Const
                   || a->keyword_id == KeywordId::Volatile)) {
            a = a->children[0].get();
        }
        const Node* a_ext = literal_extent(*a);
        const Node* p_ext = literal_extent(pointee);
        if (a_ext && p_ext && a_ext->int_value != p_ext->int_value) {
            return refused(Reason::ArrayExtent);
        }
        const Node* pr = &pointee;
        while (pr && pr->kind == NodeKind::QualifiedType
               && !pr->children.empty()) {
            pr = pr->children[0].get();
        }
        const bool concrete_pointee =
            pr && (pr->kind == NodeKind::BuiltinType
                   || (pr->kind == NodeKind::NameRef && !pr->is_dependent
                       && pr->resolved_decl
                       && pr->resolved_decl->kind == DeclKind::Type));
        if (concrete_pointee) return refused(Reason::IncompatibleReferent);
        // #3271 — the same refusal for a CLASS referent spelled
        // qualified or as a template-id (`s::OS&`, `BOS<char>&`,
        // `std::ostream&`), when the reference cannot bind a temporary
        // and the argument is a fundamental type, a pointer or an
        // array: no class is reference-related to such a type and it
        // has no conversion function, so neither /5.1 nor /5.2 binds
        // ([dcl.init.ref]/5), whatever the class's constructors are.
        // The `!can_temp` arm below says the same for a referent whose
        // conversion it could rank. Without this `1 << Bit2` picked
        // `s::OS& operator<<(s::OS&, Flag)` over the built-in shift.
        if (!can_temp) {
            const Node* x = peel_ref_and_cv(&arg_type);
            const bool no_conversion_source = x
                && ((x->kind == NodeKind::BuiltinType
                     && x->keyword_id != KeywordId::Auto
                     && x->keyword_id != KeywordId::Decltype)
                    || x->kind == NodeKind::PointerType
                    || x->kind == NodeKind::ArrayType);
            if (no_conversion_source && is_concrete_referent(pointee)
                && class_of(pointee, st, param_scope ? param_scope : scope)) {
                return refused(Reason::NonConstLrefNeedsTemp);
            }
            // What refuses an lvalue refuses an rvalue: `Bx<int>&` and a `P`.
            if (known_rvalue && is_concrete_referent(arg_type) && is_concrete_referent(pointee))
                return refused(Reason::IncompatibleReferent);
        }
        // And what refuses an rvalue an lvalue: `Bx<int>&&` and a `P` or an array.
        const Node* const source = peel_ref_and_cv(&arg_type);
        const bool composite = source && (source->kind == NodeKind::ArrayType
                                          || source->kind == NodeKind::FunctionType);
        if (rref && lv && is_concrete_referent(pointee)
            && (composite ? !tree_has_dependent_name_ref(arg_type) : is_concrete_referent(arg_type)))
            return refused(Reason::IncompatibleReferent);
        // Not dependent and not an alias template: a concrete referent
        // shape the reject above does not read (a pointer, a class-
        // template specialisation, a function type).
        const Reason why = unknown_reason(arg_type, pointee);
        return unknown(why == Reason::ClassConversionNotModelled
                           ? Reason::OpaqueReferent
                           : why,
                       inner + penalty);
    }
    // #2172 — a viable REFERENT conversion is not a viable BINDING.
    // When the referent is not reference-compatible with the argument
    // ([dcl.init.ref]/4: `volatile int*` / `const int*` with `int*`,
    // `B*` with `D*`, `long` with `int`), the reference binds a
    // temporary (/5.4) — refused by an lvalue reference to a non-const
    // or volatile type (/5.2), and by an rvalue reference when the two
    // types are reference-RELATED and the argument is an lvalue
    // (/5.4.4). The rank of the referent conversion — Exact for a
    // qualification adjustment — says nothing about this.
    if (rb() == RefBinding::RelatedNotCompatible
        || rb() == RefBinding::Unrelated) {
        if (!rref && ((rq & kCvConst) == 0 || (rq & kCvVolatile) != 0)) {
            return refused(Reason::NonConstLrefNeedsTemp);
        }
        if (rref && lv && rb() == RefBinding::RelatedNotCompatible) {
            return refused(Reason::RelatedLvalueToRref);
        }
    }
    // CB-11 tiebreaker: when the referent comparison fell back to
    // `kRankConversion` (the alias-template-TemplateId fallback — the
    // opaque-type case where we can't tell if `arg` and `pointee` would
    // actually match), charge a 1-tick extra on `const T&` binding a
    // non-lvalue, so `f(T&&)` wins an alias-wrapped xvalue
    // (`f(my_move(x))`) per [over.ics.rank]/3.3 instead of source order
    // picking `f(const T&)`. Confined to the fallback case: a wider
    // const-lref penalty broke the iostream / std-array tests by
    // promoting body-less synth operators over `const T&` overloads.
    int rank = inner;
    if (inner == kRankConversion && param_const_lvalue_ref && !lv) {
        rank += 1;
    }
    const Rel rel = relation(inner);
    const Reason temp_why = rb() == RefBinding::Unknown
        ? Reason::TempUserConversion
        : (rel == Rel::RelatedNotCompatible ? Reason::TempRelatedNotCompat
                                            : Reason::TempUnrelated);
    if (rref && allow_udc && rel == Rel::Unrelated && (lv || known_rvalue)) {
        if (const std::optional<bool> binds = converted_object_binds(
                arg_type, arg_cv, lv, p, st, scope, param_scope ? param_scope : scope)) {
            return *binds ? via_temporary(temp_why, rank) : refused(Reason::ConvertedLvalueToRref);
        }
    }
    if (rref && lv) {
        // [dcl.init.ref]/5.4.4 forbids an lvalue initialiser of `T&&`
        // only when the two types are reference-RELATED — refused, so
        // the candidate leaves the set (a referent an alias spelling
        // could collapse to `T&`, [dcl.ref]/6, stays undecided with the
        // historical penalty). An UNRELATED lvalue (`int` to `long&&`, a
        // class to `Other&&` through a converting constructor) is
        // converted into a temporary the reference binds (/5.4.1-2), so
        // `f(long&&)` is viable — and beats the non-viable `f(int&&)`.
        switch (rel) {
        case Rel::Compatible:
            if (!value_category::type_provably_non_reference(&pointee)) {
                const Node* const named = peel_type_alias_chain(&pointee, st, param_scope ? param_scope : scope,
                                                                st.instance_registry());
                if (!named || named->kind != NodeKind::ArrayType)
                    return unknown(Reason::AliasedReferent, rank + penalty);
            }
            return refused(Reason::LvalueToRref);
        case Rel::Unrelated:
            // A pair only a USER-DEFINED conversion joins: the referent
            // rank (`user_defined_conversion`) is category-blind, so it
            // also counts a converting ctor taking `P&&` or an
            // `operator long() &&` — neither callable on an lvalue
            // ([over.match.funcs]/4, [dcl.init.ref]/5.4.4 on the ctor's
            // own parameter). Viable only when a conversion that TAKES
            // this lvalue (and its cv) is provable; otherwise the
            // historical answer stands. It stands too for the argument of a
            // constructor that converts already ([over.best.ics.general]/4):
            // asked there, `P(P&&)` would ask itself.
            if (rb() == RefBinding::Unknown
                && (!allow_udc || !udc_takes_source(arg_type, arg_cv, pointee,
                                                    /*src_lvalue=*/true, st, scope,
                                                    param_scope))) {
                break;
            }
            return via_temporary(temp_why, rank);
        case Rel::RelatedNotCompatible:   // refused above
        case Rel::Unknown:
            break;
        }
        return unknown(unknown_reason(arg_type, pointee), rank + penalty);
    }
    if (penalty) {
        // A non-const `T&` from an argument not known to be an lvalue.
        // #3021 — an unrelated one with no conversion function needs a
        // temporary: `k(Q{})` for `k(P&)` with `P(Q)`.
        if (rel == Rel::Unrelated && source_has_no_conversion_function()) {
            return refused(Reason::NonConstLrefNeedsTemp);
        }
        if (rel != Rel::Compatible) {
            return unknown(rel == Rel::Unknown
                               ? unknown_reason(arg_type, pointee)
                               : Reason::ClassConversionNotModelled,
                           rank + penalty);
        }
        if (known_rvalue) {
            // An array has no cv but that of its elements: `using A = int[2]`.
            const Node* const named = peel_type_alias_chain(&pointee, st, param_scope ? param_scope : scope,
                                                            st.instance_registry());
            // `N::It` with `using N = Range<int>;`: the instance tells what it names.
            const Declaration* const member = pointee.kind == NodeKind::QualifiedName
                ? member_in_instance(pointee, st, param_scope ? param_scope : scope) : nullptr;
            const bool class_member = member && member->kind == DeclKind::Type && member->ast_node
                && (member->ast_node->kind == NodeKind::ClassDecl || member->ast_node->kind == NodeKind::EnumDecl);
            if (!referent_cv_is_written(pointee) && !class_member
                && !(named && named->kind == NodeKind::PointerType)
                && !(named && named->kind == NodeKind::ArrayType && top_cv_quals(*named->children[0]) == 0
                     && referent_cv_is_written(*named))) {
                return unknown(Reason::AliasedReferent, rank + penalty);
            }
            return refused(Reason::RvalueToNonConstLref);
        }
        return unknown(Reason::UnknownCategory, rank + penalty);
    }
    if (rel == Rel::Unknown) {
        return unknown(unknown_reason(arg_type, pointee), rank);
    }
    if (rref) {
        // Not known to be an lvalue: an rvalue binds a compatible
        // referent directly and anything else through a temporary; an
        // lvalue binds only an unrelated one (through a temporary).
        if (rel == Rel::Unrelated) return via_temporary(temp_why, rank);
        if (!known_rvalue) return unknown(Reason::UnknownCategory, rank);
        if (rel == Rel::Compatible) return direct(rank);
        return via_temporary(temp_why, rank);
    }
    if (!can_temp) {
        // A non-const / volatile `T&` from an lvalue binds only a
        // compatible referent, directly. A user-defined conversion here
        // is a conversion FUNCTION returning an lvalue (/5.1.2) or
        // nothing at all — not read.
        if (rel == Rel::Compatible) return direct(rank);
        // refbind S4 — a FUNDAMENTAL argument has no conversion function,
        // so an unrelated class referent is reachable only through a
        // converting constructor's temporary, which this reference
        // cannot bind (/5.2): `P&` from an `int` with `P(int)`.
        // #3021 — and so does an array (a string literal through
        // `S(const char*)`) or a class without a conversion function.
        if (rel == Rel::Unrelated) {
            const Node* x = peel_ref_and_cv(&arg_type);
            const bool fundamental = x && x->kind == NodeKind::BuiltinType
                && x->keyword_id != KeywordId::Auto
                && x->keyword_id != KeywordId::Decltype;
            if (fundamental && is_concrete_referent(pointee)
                && class_of(pointee, st, param_scope ? param_scope : scope)) {
                return refused(Reason::NonConstLrefNeedsTemp);
            }
            if (!fundamental && source_has_no_conversion_function()) {
                return refused(Reason::NonConstLrefNeedsTemp);
            }
        }
        return unknown(Reason::ClassConversionNotModelled, rank);
    }
    // `const T&`, any category: direct when compatible, else through a
    // temporary.
    if (rel == Rel::Compatible) return direct(rank);
    return via_temporary(temp_why, rank);
}

const char* verdict_name(Verdict v) {
    switch (v) {
    case Verdict::Direct: return "Direct";
    case Verdict::ViaTemporary: return "ViaTemporary";
    case Verdict::NotViable: return "NotViable";
    case Verdict::Unknown: return "Unknown";
    }
    return "?";
}

const char* reason_name(Reason r) {
    switch (r) {
    case Reason::None: return "None";
    case Reason::Compatible: return "Compatible";
    case Reason::TempUnrelated: return "TempUnrelated";
    case Reason::TempRelatedNotCompat: return "TempRelatedNotCompat";
    case Reason::TempUserConversion: return "TempUserConversion";
    case Reason::CvDrop: return "CvDrop";
    case Reason::NonConstLrefNeedsTemp: return "NonConstLrefNeedsTemp";
    case Reason::VolatileLrefFromRvalue: return "VolatileLrefFromRvalue";
    case Reason::RelatedLvalueToRref: return "RelatedLvalueToRref";
    case Reason::LvalueToRref: return "LvalueToRref";
    case Reason::ConvertedLvalueToRref: return "ConvertedLvalueToRref";
    case Reason::RvalueToNonConstLref: return "RvalueToNonConstLref";
    case Reason::ArrayExtent: return "ArrayExtent";
    case Reason::IncompatibleReferent: return "IncompatibleReferent";
    case Reason::DependentReferent: return "DependentReferent";
    case Reason::AliasTemplate: return "AliasTemplate";
    case Reason::AliasedReferent: return "AliasedReferent";
    case Reason::OpaqueReferent: return "OpaqueReferent";
    case Reason::UnknownCategory: return "UnknownCategory";
    case Reason::ClassConversionNotModelled:
        return "ClassConversionNotModelled";
    case Reason::CvNotCompared:
        return "CvNotCompared";
    case Reason::Count_: break;
    }
    return "?";
}

}  // namespace refbind

namespace overload_internal {
namespace {

ListConversion copy_class_conversion(const Node& arg, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry);

// `ListConversion::error` of a copy-list-initialization that chooses an explicit
// constructor ([over.match.list]/1).
const char kExplicitListCtor[] = "explicit constructor in a copy-list-initialized argument";
const char kAmbiguousListCtor[] = "ambiguous constructor in a braced argument";

}  // namespace

const Node* list_type_core(const Node* t, SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry) {
    for (unsigned depth = 0; t && depth < 32; ++depth) {
        const Node* reduced = peel_type_alias_chain(t, st, scope, registry);
        if (reduced != t) { t = reduced; continue; }
        if ((t->kind == NodeKind::QualifiedType
             || t->kind == NodeKind::ReferenceType) && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::DecltypeExpr && !t->children.empty() && t->children[0]
            && t->children[0]->kind == NodeKind::NullPtrLit) return nullptr_t_builtin_node();
        return t;
    }
    return nullptr;
}

namespace {

// Narrowing is a property of the denoted types, including aliases in
// aggregate fields and constructor parameters. Keep each type's lookup scope.
bool list_element_narrows(const Node& arg, const Node& source,
                         const Node& target, SymbolTable& st,
                         const Scope* scope, const Scope* target_scope,
                         const InstanceRegistry* registry, bool never_constant = false) {
    if (tree_has_dependent_name_ref(source)
        || tree_has_dependent_name_ref(target)) return false;
    const Node* from = list_type_core(&source, st, scope, registry);
    const Node* to = list_type_core(&target, st, target_scope, registry);
    // A closure becomes `bool` through its pointer to function (/7.5).
    if (from && to && to->kind == NodeKind::BuiltinType && to->keyword_id == KeywordId::Bool
        && verdict_is_closure_class(class_decl_for_type(*from, st, scope, registry))) return true;
    Node number;
    const Declaration* const enumeration = from && to && to->kind == NodeKind::BuiltinType
        ? enum_decl_of_type_node(from, true, st, scope) : nullptr;
    if (enumeration && semantics::is_floating_type_keyword(to->keyword_id)) {
        // An enumeration without a scope to a floating-point type (/7.3); any value of it fits an `int` here,
        // where the constants are read.
        number.kind = NodeKind::BuiltinType;
        number.keyword_id = KeywordId::Int;
        from = &number;
    } else if (const Node* const base = enumeration && enumeration->ast_node
                   ? ast_helpers::enum_decl_parts(*enumeration->ast_node).base : nullptr) {
        from = list_type_core(base, st, enumeration->owning_scope, registry);   // its values are those of the fixed type
    }
    return from && to
        && list_conversion_provably_narrows(arg, *from, *to, st, scope, never_constant);
}

}  // namespace

const Node* initializer_list_element(const Node& type, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry) {
    const Node* t = list_type_core(&type, st, scope, registry);
    if (!t) return nullptr;
    const Node* tid = t;
    if (tid->kind == NodeKind::QualifiedName && !tid->children.empty())
        tid = tid->children.back().get();
    if (!tid || tid->kind != NodeKind::TemplateId || tid->children.size() != 2
        || !tid->children[0] || !tid->children[1]
        || tid->children[1]->children.size() != 1) return nullptr;
    const Declaration* primary = resolve_class_decl(*tid->children[0], st, scope);
    if (!primary) primary = tid->children[0]->resolved_decl;
    return is_std_initializer_list_template(primary, st)
        ? tid->children[1]->children[0].get() : nullptr;
}

// The type of parameter `i` of the chosen function, or null: a template's with its
// arguments, where each element of a pack is a parameter of its own. `signature`
// keeps them between calls.
const Node* chosen_param_type(const PickResult& pick, std::size_t i, const SymbolTable& st,
                              NodePtr& signature) {
    if (!pick.template_decl) return pick.concrete ? param_type_at(*pick.concrete, static_cast<int>(i))
                                                  : nullptr;
    if (!signature) {
        const Node* const fn = pick.template_decl->ast_node;
        if (!fn) return nullptr;
        const std::size_t at = fn->kind == NodeKind::CtorDef || fn->kind == NodeKind::CtorDecl ? 1 : 2;
        if (fn->children.size() <= at || !fn->children[at]) return nullptr;
        // Only within a function type are packs expanded.
        Node pattern;
        pattern.kind = NodeKind::FunctionType;
        pattern.children.push_back(deep_copy(*fn->children[at]));
        SubstitutionResult sub = substitute(pattern, pick.template_mapping,
                                            pick.template_pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree) return nullptr;
        signature = std::move(sub.tree);
    }
    if (signature->children.empty() || !signature->children[0]) return nullptr;
    for (const NodePtr& p : signature->children[0]->children)
        if (p && p->kind == NodeKind::ParamDecl && i-- == 0)
            return p->children.empty() ? nullptr : p->children[0].get();
    return nullptr;
}

namespace {

// [dcl.fct.spec]/4 — `explicit(c)` on a constructor that is not a template
// but a member of a class template instance (`explicit(!is_convertible_v<
// const T1&, T1>) pair(const T1&, const T2&)`): `c` is written over the
// instance's types. The bit on the declaration was stamped when the
// instance's scopes were built, before any trait folded, so only a
// literal condition had cleared it.
bool member_constructor_is_explicit(const Node& body, const Declaration& ctor,
                                    SymbolTable& st, bool* undecided) {
    for (const auto& member : body.children) {
        if (!member || member->kind != NodeKind::DeclModifierList) continue;
        const Node* condition = nullptr;
        const Node* inner = member.get();
        while (inner && inner->kind == NodeKind::DeclModifierList && !inner->children.empty()) {
            for (std::size_t k = 0; k + 2 < inner->children.size(); ++k) {
                const Node* kw = inner->children[k].get();
                if (kw && kw->kind == NodeKind::TokenKw
                    && kw->keyword_id == KeywordId::Explicit) {
                    condition = inner->children[k + 1].get();
                }
            }
            inner = inner->children.back().get();
        }
        if (inner != ctor.ast_node) continue;
        while (condition && condition->children.size() == 1 && condition->children[0]
               && (condition->kind == NodeKind::ParenExpr
                   || condition->kind == NodeKind::ParenGroup)) {
            condition = condition->children[0].get();
        }
        if (!condition) return true;
        const ConstraintResult v = evaluate_constraint(*condition, {}, {}, st,
                                                       ctor.owning_scope);
        if (v.undecided) *undecided = true;
        return v.undecided || v.satisfied;
    }
    return true;
}

// The types of the scalars that an element of an aggregate takes from a list, one or those of an
// anonymous class ([dcl.init.aggr]/2, /19).
using AggregateElement = std::vector<const Node*>;

// Is the member `m` of a class no data member of an object: a function, a type, a static one?
bool declares_no_element(const Node& m) {
    switch (m.kind) {
    case NodeKind::AccessSpec: case NodeKind::FuncDecl: case NodeKind::FuncDef: case NodeKind::DtorDecl:
    case NodeKind::DtorDef: case NodeKind::TypedefDecl: case NodeKind::UsingAliasDecl: case NodeKind::EnumDecl:
    case NodeKind::StaticAssertDecl: return true;
    case NodeKind::ClassDecl: return !ast_helpers::is_anonymous_member(m);
    case NodeKind::DeclModifierList: {
        const bool is_static = std::any_of(m.children.begin(), m.children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Static; });
        return !m.children.empty() && m.children.back() && (is_static || declares_no_element(*m.children.back()));
    }
    default: return false;
    }
}

// The elements of the class with the body `body` up to one that is neither; `complete` where there is none.
std::vector<AggregateElement> scalar_elements(const Node& body, SymbolTable& st, const Scope* scope, bool& complete) {
    std::vector<AggregateElement> out;
    complete = false;
    for (const NodePtr& member : body.children) {
        if (!member) return out;
        if (declares_no_element(*member)) continue;
        const Node* const m = semantics::peel_member(member.get());   // `mutable int a;`
        if (ast_helpers::is_anonymous_member(*m)) {
            const auto inner = std::find_if(m->children.begin(), m->children.end(), [](const NodePtr& c) {
                return c && c->kind == NodeKind::ClassBody;
            });
            bool all = false;
            const auto nested = scalar_elements(**inner, st, scope, all);
            if (!all) return out;
            out.emplace_back();
            for (const AggregateElement& e : nested) out.back().insert(out.back().end(), e.begin(), e.end());
        } else if (m->kind == NodeKind::VarDecl && m->children.size() >= 2 && m->children[0] && m->children[1]
                   && names_scalar_type(m->children[0].get(), st, scope, /*enums=*/true)) {
            out.push_back({m->children[0].get()});
        } else {
            return out;
        }
        // Only the first member of a union is initialized.
        if (body.keyword_id == KeywordId::Union) break;
    }
    complete = true;
    return out;
}

// Does the list hold more clauses than the class with the body `body` takes, or one that does
// not convert to its element (`refuses`)?
bool list_exceeds_elements(const Node& list, const Node& body, SymbolTable& st, const Scope* scope,
                           const std::function<bool(const Node& clause, const Node& type)>& refuses) {
    bool complete = false;
    const std::vector<AggregateElement> elements = scalar_elements(body, st, scope, complete);
    std::size_t at = 0, used = 0;
    for (const NodePtr& c : list.children) {
        if (!c || c->kind == NodeKind::DesignatedInit || c->kind == NodeKind::PackExpansion
            || (c->kind == NodeKind::InitList && used != 0)) return false;
        // No scalar initializes an empty class.
        if (at == elements.size()) return complete;
        const AggregateElement& e = elements[at];
        if (c->kind != NodeKind::InitList && (e.empty() || refuses(*c, *e[used]))) return true;
        if (c->kind == NodeKind::InitList || ++used == e.size()) { ++at; used = 0; }
    }
    return false;
}

// The constructor of a class that arguments of these types select ([over.match.ctor]), the implicit
// copy and move constructors among the candidates. `Unknown`: the ranker does not model them all.
// An array and not a `const char*`, because it is compared by its address: each file may have its own copy of a literal.
constexpr char kNarrowsInBraces[] = "narrowing conversion in a braced argument";
constexpr char kDeletedElementCopy[] = "the constructor that copies a braced argument is deleted";

// [dcl.init.string]: an array of characters from a literal of their kind, which is not longer. A literal without a prefix
// initializes one of `char`, `signed char` or `unsigned char`, and `u8"a"` one of `char8_t` too.
ListConversion string_initializes(const Node& literal, const Node& array, SymbolTable& st, const Scope* scope,
                                  const InstanceRegistry* registry) {
    ListConversion result;
    result.known = false;
    const Node* const of = array.children.empty() || !array.children[0]
        ? nullptr : list_type_core(array.children[0].get(), st, scope, registry);
    if (!of || !literal.ud_suffix.empty() || of->kind == NodeKind::ArrayType) return result;   // `char a[2][3]` may elide braces
    std::int64_t extent = -1;
    if (array.children.size() > 1 && array.children[1]) {
        const auto bound = semantics::nttp_value(*array.children[1], st.target_info());
        if (!bound || *bound < 0) return result;
        extent = *bound;
    }
    const NodePtr type = string_literal_array_type(literal);
    const Node& unit = *type->children[0]->children[0];
    const auto from = semantics::int_kind_of(unit), to = semantics::int_kind_of(*of);
    const bool matches = from == to
        || (from == target::IntKind::Char && (to == target::IntKind::SChar || to == target::IntKind::UChar))
        || (from == target::IntKind::Char8 && (to == target::IntKind::Char || to == target::IntKind::UChar));
    if (of->kind != NodeKind::BuiltinType) return result;
    result.known = true;
    if (matches && (extent < 0 || type->children[1]->int_value <= extent)) result.rank = kRankExact;
    return result;
}

}  // namespace

ListConversion list_conversion(const Node& list, const Node& target,
                               SymbolTable& st, const Scope* scope,
                               const Scope* target_scope,
                               const InstanceRegistry* registry, bool direct) {
    if (!registry) registry = st.instance_registry();
    static thread_local unsigned depth = 0;
    ListConversion unknown;
    unknown.known = false;
    if (depth >= 24 || tree_has_dependent_name_ref(target)) return unknown;
    if (std::any_of(list.children.begin(), list.children.end(),
                    [&](const NodePtr& e) { return e && is_of_a_copied_body(*e, st, scope); })) return unknown;
    struct DepthGuard {
        unsigned& value;
        explicit DepthGuard(unsigned& v) : value(v) { ++value; }
        ~DepthGuard() { --value; }
    } guard(depth);
    const Node* t = &target;
    for (unsigned peel = 0; t && peel < 32; ++peel) {
        const Node* alias = peel_type_alias_chain(t, st, target_scope, registry);
        if (alias != t) { t = alias; continue; }
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        break;
    }
    if (!t) return unknown;
    // `template <class T> using V = std::initializer_list<T>;`: `V<int>` has no
    // declaration that the walk above could read its type from.
    if (operand_type_spells_alias_template(*t)) {
        NodePtr meant = deep_copy(*t);
        reduce_inferred_operand_type(meant, st);
        if (meant && !operand_type_spells_alias_template(*meant))
            return list_conversion(list, *meant, st, scope, target_scope, registry, direct);
        return unknown;
    }
    // The class a type names; an enumeration is none.
    const auto class_of = [&](const Node& type, const Scope* at) -> const Declaration* {
        const Declaration* d = class_decl_for_type(type, st, at, registry);
        return d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl ? nullptr : d;
    };
    if (t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        // A single expression can bind directly; otherwise list-initialize
        // a temporary, which cannot bind a non-const lvalue reference.
        if (list.children.size() == 1 && list.children[0]
            && list.children[0]->kind != NodeKind::InitList) {
            NodePtr source = infer_operand_type(*list.children[0], st, scope, registry);
            const bool to_array = list_type_core(t, st, target_scope, registry)->kind == NodeKind::ArrayType;
            if (source && (!to_array || list_type_core(source.get(), st, scope, registry)->kind == NodeKind::ArrayType)) {
                const refbind::Category category = arg_category(*list.children[0], source.get(), st, scope);
                const int rank = conversion_rank(*source, *t, st, scope,
                    target_scope, false, category);
                bool related = false;
                const bool other_array = to_array
                    && array_reference_binds(*t, *source, category, st, scope, target_scope, &related) == false;
                if (other_array && related) return ListConversion{};
                if (!other_array && rank != kRankIncompat && rank < kRankUserConversion) {
                    ListConversion result;
                    result.rank = rank;
                    if (list_element_narrows(*list.children[0], *source, *t, st,
                            scope, target_scope, registry))
                        result.error = kNarrowsInBraces;
                    return result;
                }
                // [dcl.init.list]/3.9 — an element of a reference-related type
                // is what the reference binds, never a temporary made of it:
                // `f({x})` does not take `f(T&&)`, nor `f({p})` with an `int* p` `f(const int*&&)` ([dcl.init.ref]/4).
                const auto similar = [&](const Node& a, const Node& b) {
                    const std::optional<TypeShape> x = type_shape(a, st, scope), y = type_shape(b, st, target_scope);
                    return x && y && similar_shapes(*x, *y, st);
                };
                const Node* from = list_type_core(source.get(), st, scope, registry);
                const Node* to = list_type_core(t, st, target_scope, registry);
                const Declaration* from_class = class_of(*from, scope);
                const Declaration* to_class = class_of(*to, target_scope);
                if (rank == kRankIncompat && from->kind != NodeKind::ArrayType
                    && (from_class || to_class ? from_class && to_class
                            && (from_class == to_class || is_derived_from(from_class, to_class))
                                              : types_equal(*from, *to) || similar(*from, *to)))
                    return ListConversion{};
            }
        }
        const Node* referred = t->children[0].get();
        bool is_const = false, is_volatile = false;
        const Node* cv = peel_type_alias_chain(referred, st, target_scope, registry);
        while (cv && (cv->kind == NodeKind::QualifiedType || cv->kind == NodeKind::ArrayType) && !cv->children.empty()) {
            is_const |= cv->keyword_id == KeywordId::Const;
            is_volatile |= cv->keyword_id == KeywordId::Volatile;
            cv = cv->children[0].get();
        }
        if (t->punct_id != PunctuatorId::LogicalAnd && (!is_const || is_volatile))
            return ListConversion{};
        return list_conversion(list, *referred, st, scope, target_scope, registry);
    }
    const Node* core = list_type_core(t, st, target_scope, registry);
    if (!core) return unknown;
    t = core;
    // `T x{("ab")}` is string initialization as `T x{"ab"}` is.
    const auto literal_or_self = [](const Node* clause) {
        const Node* const bare = clause ? ast_helpers::peel_parens(clause) : nullptr;
        return bare && bare->kind == NodeKind::StringLit ? bare : clause;
    };
    auto element = [&](const Node& clause, const Node& declared_type,
                       const Scope* ps) -> ListConversion {
        const Node& arg = *literal_or_self(&clause);
        // A `const` alias of a decltype may stand for a reference, so nothing
        // below looks through it.
        const Node* spelled = peel_type_alias_chain(&declared_type, st, ps, registry);
        bool qualified = false;
        while (spelled && spelled->kind == NodeKind::QualifiedType && !spelled->children.empty()) {
            qualified = true;
            spelled = peel_type_alias_chain(spelled->children[0].get(), st, ps, registry);
        }
        const NodePtr denoted = spelled ? type_a_decltype_denotes(*spelled, st, ps) : nullptr;
        // `const` on an alias of a reference is ignored ([dcl.ref]/1).
        const Node& param = denoted ? *denoted
            : qualified && spelled && spelled->kind == NodeKind::ReferenceType ? *spelled : declared_type;
        if (arg.kind == NodeKind::InitList)
            return list_conversion(arg, param, st, scope, ps, registry);
        const Node* parameter_core = list_type_core(&param, st, ps, registry);
        // `char a[3] = "ab"` is string initialization; a reference to an
        // array binds the literal ([dcl.init.ref]/5).
        const Node* declared = peel_type_alias_chain(&param, st, ps, registry);
        if (arg.kind == NodeKind::StringLit && parameter_core && parameter_core->kind == NodeKind::ArrayType
            && !(declared && declared->kind == NodeKind::ReferenceType))
            return string_initializes(arg, *parameter_core, st, ps, registry);
        // A function template-id or an overloaded name converts to a pointer
        // to function by [over.over], as at a parameter: `{a1, a3<int>}`.
        // Only a match decides here; a mismatch keeps the reading below.
        if (rank_function_set_argument(arg, param, st, ps, scope) == kRankExact) {
            ListConversion matched;
            matched.rank = kRankExact;
            return matched;
        }
        // There it keeps its array type: `infer_operand_type` decays it.
        const bool literal_to_array = arg.kind == NodeKind::StringLit && parameter_core
            && parameter_core->kind == NodeKind::ArrayType;
        NodePtr source = literal_to_array ? string_literal_array_type(arg)
                                          : infer_operand_type(arg, st, scope, registry);
        // `[&] { return a; }()` with a parameter `auto a` has a type in an instance.
        if (!source || type_awaits_arguments(*source, st, scope) || tree_has_dependent_name_ref(*source))
            return unknown;
        // `typename Bad<T>::type& r` of a class without that member: the error is there.
        if (const Node* const named = list_type_core(source.get(), st, scope, registry);
            named && (named->kind == NodeKind::NameRef || named->kind == NodeKind::QualifiedName)
            && !class_of(*named, scope) && !enum_decl_of_type_node(named, false, st, scope)) return unknown;
        const Node* a = source.get();
        const Node* p = &param;
        by_value_param_views(a, p, st, scope, ps);
        // #2300 T7d-2a review r3/r4 — a closure element converts to a
        // POINTER TO FUNCTION through its conversion function
        // ([expr.prim.lambda.closure]/8), which `conversion_rank` does not
        // model: `Fn arr[2] = {[](int x) { … }, sq};` was refused as
        // "array element cannot be initialized". Not judged at such a
        // parameter where the type of that pointer cannot be said (an unknown
        // verdict, never a rejection); the lowering
        // converts it. Any OTHER parameter keeps the verdict: a closure in
        // an `int` / `bool` array stays diagnosed, as on the base (r4).
        if (const Declaration* sc = class_of(*a, scope);
            sc && verdict_is_closure_class(sc) && parameter_core
            && parameter_core->kind == NodeKind::PointerType
            && !parameter_core->children.empty() && parameter_core->children[0]) {
            const Node* pointee = list_type_core(parameter_core->children[0].get(),
                                                 st, ps, registry);
            if (pointee && pointee->kind == NodeKind::FunctionType) {
                NodePtr fp = closure_pointer_type(*a, arg, st, scope, registry);
                if (!fp) fp = closure_function_pointer(*a, *sc, *p, st, ps);
                if (!fp && sc->ast_node->lambda_pointer_conversion == LambdaPointerConversion::Unavailable)
                    return ListConversion{};   // it has captures
                if (!fp) return unknown;
                ListConversion converted;
                if (conversion_rank(*fp, *p, st, scope, ps, false, refbind::Category::PRValue) != kRankIncompat)
                    converted.rank = kRankUserConversion;
                return converted;
            }
        }
        // The ranker does not read whose object a conversion function is for.
        if (const Declaration* from = class_of(*a, scope);
            from && parameter_core && (parameter_core->kind == NodeKind::BuiltinType
                                       || parameter_core->kind == NodeKind::PointerType
                                       || parameter_core->kind == NodeKind::MemberPointerType)
            && (top_cv_quals(*source) & kCvConst) != 0
            && object_has_no_conversion_function(*from, true, st, parameter_core, ps))
            return ListConversion{};
        ListConversion result;
        // What a reference to a function binds does not depend on the value category.
        const refbind::Category category = parameter_core && parameter_core->kind == NodeKind::FunctionType
            ? refbind::Category::LValue : arg_category(arg, source.get(), st, scope);
        const std::optional<bool> array = declared ? array_reference_binds(*declared, *source, category, st, scope, ps) : std::nullopt;
        if (array == false) return result;
        result.rank = conversion_rank(*a, *p, st, scope, ps, true, category);
        if (array && result.rank == kRankIncompat) result.rank = kRankExact;
        // Only a zero integer literal (possibly parenthesized) is a null
        // pointer constant in C++11 and later; an int variable is not.
        if (parameter_core && (parameter_core->kind == NodeKind::PointerType
                || parameter_core->kind == NodeKind::MemberPointerType
                || (parameter_core->kind == NodeKind::BuiltinType
                    && parameter_core->keyword_id == KeywordId::Nullptr))
            && ast_helpers::is_zero_literal(arg))
            result.rank = kRankConversion;
        // No temporary binds to `C&` ([dcl.init.ref]/5.4).
        if (declared && declared->kind == NodeKind::ReferenceType && declared->punct_id == PunctuatorId::Amp
            && !declared->children.empty() && (top_cv_quals(*declared->children[0]) & kCvConst) == 0
            && class_of(*p, ps) && names_scalar_type(a, st, scope, /*enums=*/true)) return ListConversion{};
        if (class_of(*p, ps)
            && (result.rank == kRankIncompat
                || !class_of(*a, scope)))
            return copy_class_conversion(arg, *p, st, scope, ps, registry);
        if (result.rank != kRankIncompat
            && list_element_narrows(arg, *a, *p, st, scope, ps, registry))
            result.error = kNarrowsInBraces;
        const Declaration* const from = class_of(*a, scope);
        const Declaration* const made = class_of(*p, ps);
        const bool reference = declared && declared->kind == NodeKind::ReferenceType;
        if (from && made && from != made && result.rank != kRankIncompat && !result.error
            && base_conversion_refused(from, made, st, scope) && (reference || !constructor_may_take_derived(*made, *from, st))) {
            result.error = "a braced value converts to a base class that is inaccessible here or ambiguous";
            return result;
        }
        // The copy of an object is made by a constructor, which may be deleted ([dcl.init.general]/16.6.2);
        // a prvalue of the class is the object itself.
        if (from && made && !reference && result.rank != kRankIncompat && !made->is_template
            && (from == made || is_derived_from(from, made))) {
            bool prvalue = false;
            const NodePtr object = probed_operand_type(arg, st, scope, &prvalue);
            if (object && !(prvalue && from == made)) {
                std::vector<const Declaration*> constructors = class_constructor_candidates(*made, &st);
                drop_inherited_ctors_hidden_by_own(constructors, *made, st, 1, from);
                const ConstructorChoice copy = choose_constructor(*parameter_core, *made, constructors, {object.get()}, st,
                                                                  scope, /*copy_init=*/true, nullptr);
                if (copy.result == ConstructorChoice::Result::None) return ListConversion{};
                if (copy.result == ConstructorChoice::Result::Refused)
                    result.error = copy.deleted ? kDeletedElementCopy
                        : "the constructor that copies a braced argument is private or ambiguous";
            }
        }
        if (from && result.rank != kRankIncompat && !made && !verdict_is_closure_class(from)) {
            // A conversion function that is deleted or private is chosen all the same, and then the
            // list is ill-formed ([over.best.ics.general]/2). What it returns may narrow.
            NodePtr gives;
            bool none = false;
            if (const char* const error = implicit_conversion_access_error(arg, *p, st, scope, ps, nullptr, &gives, &none))
                result.error = error;
            else if (none)
                return ListConversion{};
            else if (gives && !probe_ref_shape(*p).is_ref   // clang++ binds a reference to the number made
                     && list_element_narrows(arg, *gives, *p, st, scope, ps, registry, /*never_constant=*/true))
                result.error = kNarrowsInBraces;
        }
        return result;
    };
    if (const Node* elem = initializer_list_element(*t, st, target_scope, registry)) {
        ListConversion result;
        result.rank = kRankExact;
        for (const auto& a : list.children) {
            if (!a) return unknown;
            const ListConversion next = element(*a, *elem, target_scope);
            if (!next.known || next.rank == kRankIncompat) return next;
            result.rank = std::max(result.rank, next.rank);
            if (next.error) result.error = next.error;
        }
        return result;
    }
    const auto has_anonymous = [](const Node& of) {
        return std::any_of(of.children.begin(), of.children.end(),
                           [](const NodePtr& m) { return m && ast_helpers::is_anonymous_member(*m); });
    };
    std::function<ListConversion(const Declaration&, std::size_t&)> parts_of;   // set below
    // [dcl.init.aggr]: consume clauses at each array dimension. Explicit
    // braces end that subarray; unbraced clauses continue through it.
    auto consume = [&](auto&& self, const Node& array, const Scope* array_scope, const Node& clauses,
                       std::size_t& pos) -> ListConversion {
        if (array.children.empty() || !array.children[0]) return unknown;
        const Node* elem = list_type_core(array.children[0].get(), st, array_scope, registry);
        if (!elem) return unknown;
        std::optional<std::int64_t> extent;
        if (array.children.size() > 1 && array.children[1]) {
            extent = semantics::nttp_value(*array.children[1], st.target_info());
            if (!extent || *extent < 0) return unknown;
        }
        ListConversion result;
        result.rank = kRankExact;
        std::size_t count = 0;
        while (pos < clauses.children.size() && (!extent || count < static_cast<std::size_t>(*extent))) {
            const Node* arg = literal_or_self(clauses.children[pos].get());
            if (!arg || arg->kind == NodeKind::PackExpansion || arg->kind == NodeKind::DesignatedInit)
                return unknown;
            // `char a[2] = {"a"}`; an unmodelled clause never proves excess.
            const bool string = arg->kind == NodeKind::StringLit;
            if (string && elem->kind != NodeKind::ArrayType) return unknown;
            ListConversion next;
            if (elem->kind == NodeKind::ArrayType && arg->kind != NodeKind::InitList && !string) {
                const std::size_t before = pos;
                next = self(self, *elem, array_scope, clauses, pos);
                if (pos == before) return unknown;
            } else {
                const Declaration* ec = class_of(*elem, array_scope);
                next = element(*arg, *array.children[0], array_scope);
                if (ec && semantics::is_aggregate_class(ec) && arg->kind != NodeKind::InitList) {
                    if (!next.known) return unknown;
                    if (next.rank == kRankIncompat) {   // It begins the parts of the element.
                        const Node* const inner = semantics::class_body_of(ec);
                        if (!inner || has_anonymous(*inner)) return unknown;
                        const std::size_t before = pos;
                        next = parts_of(*ec, pos);
                        if (next.known && pos == before) return ListConversion{};
                        --pos;
                    }
                }
                ++pos;
            }
            if (!next.known || next.rank == kRankIncompat || next.error) return next;
            result.rank = std::max(result.rank, next.rank);
            ++count;
        }
        if (extent && count < static_cast<std::size_t>(*extent)) {
            Node empty;
            empty.kind = NodeKind::InitList;
            const ListConversion tail = element(empty, *array.children[0], array_scope);
            if (!tail.known || tail.rank == kRankIncompat || tail.error) return tail;
        }
        return result;
    };
    // [dcl.init.aggr]/14: a clause that cannot initialise a part that
    // is an aggregate begins the parts of that one:
    // `struct A1 { A0 a; }; A1{1}`.
    struct Part {
        const Node* type;
        const Scope* scope;
        bool has_initializer;
    };
    const auto parts = [&](auto&& self, const Declaration& of, std::size_t& pos) -> ListConversion {
        // The direct bases are the first elements (/2).
        const std::vector<const Declaration*> bases = concrete_member_bases(&of, st, registry);
        if (!verdict_bases_known(of, &bases)) return unknown;
        std::vector<NodePtr> names;
        std::vector<Part> elements;
        for (const Declaration* b : bases) {
            names.push_back(std::make_unique<Node>());
            names.back()->kind = NodeKind::NameRef;
            names.back()->text = b->name;
            names.back()->resolved_decl = b;
            elements.push_back({names.back().get(), b->owning_scope, false});
        }
        for (const Declaration* f : semantics::own_data_members(&of, st)) {
            const Node* member = f->ast_node;
            if (!member || member->children.empty() || !member->children[0]) return unknown;
            elements.push_back({member->children[0].get(), f->owning_scope, member->children.size() >= 3});
            // Only the first member of a union is initialized.
            if (of.ast_node->keyword_id == KeywordId::Union) break;
        }
        ListConversion result;
        result.rank = kRankUserConversion;
        for (const Part& part : elements) {
            const Node* arg = pos < list.children.size() ? literal_or_self(list.children[pos].get()) : nullptr;
            if (pos < list.children.size() && (!arg || arg->kind == NodeKind::DesignatedInit || arg->kind == NodeKind::PackExpansion))
                return unknown;
            if (!arg && part.has_initializer) continue;
            // Nothing binds a reference without a clause ([dcl.init.aggr]/5).
            if (const Node* r = arg ? nullptr : peel_type_alias_chain(part.type, st, part.scope, registry);
                r && r->kind == NodeKind::ReferenceType) return ListConversion{};
            Node empty;
            empty.kind = NodeKind::InitList;
            const Node* core = arg && arg->kind != NodeKind::InitList
                ? list_type_core(part.type, st, part.scope, registry) : nullptr;
            const Node* const written = core ? peel_type_alias_chain(part.type, st, part.scope, registry) : nullptr;
            const bool reference = written && written->kind == NodeKind::ReferenceType;   // takes one clause
            ListConversion next;
            if (core && core->kind == NodeKind::ArrayType && !reference && arg->kind != NodeKind::StringLit) {
                next = consume(consume, *core, part.scope, list, pos);
            } else {
                next = element(arg ? *arg : empty, *part.type, part.scope);
                const Declaration* mc = core && next.known && next.rank == kRankIncompat && !reference
                    ? class_decl_for_type(*core, st, part.scope, registry) : nullptr;
                if (mc && semantics::is_aggregate_class(mc)) {
                    const Node* inner = semantics::class_body_of(mc);
                    if (!inner || has_anonymous(*inner)) return unknown;
                    const std::size_t before = pos;
                    next = self(self, *mc, pos);
                    // It has no element that the clause could initialize.
                    if (next.known && pos == before) return ListConversion{};
                } else if (arg) {
                    ++pos;
                }
            }
            if (!next.known || next.rank == kRankIncompat) return next;
            if (next.error) result.error = next.error;
        }
        return result;
    };
    parts_of = [&](const Declaration& of, std::size_t& pos) { return parts(parts, of, pos); };
    // `char s[4]{"abc"}`, `char s[]("abc")`: the literal gives all characters, and it must fit ([dcl.init.string]/2).
    if (t->kind == NodeKind::ArrayType && list.children.size() == 1) {
        const Node* const only = literal_or_self(list.children[0].get());
        const Node* const of = only && only->kind == NodeKind::StringLit && !t->children.empty() && t->children[0]
            ? list_type_core(t->children[0].get(), st, target_scope, registry) : nullptr;
        const auto unit = of ? semantics::int_kind_of(*of) : std::nullopt;
        using target::IntKind;
        if (unit == IntKind::Char || unit == IntKind::SChar || unit == IntKind::UChar || unit == IntKind::WChar
            || unit == IntKind::Char8 || unit == IntKind::Char16 || unit == IntKind::Char32)
            if (const ListConversion whole = string_initializes(*only, *t, st, target_scope, registry); whole.known) return whole;
    }
    // `T a[3](x, y);`: each element is copy-initialized from one expression, which may narrow and never stands for the
    // parts of an element, and the rest is value-initialized ([dcl.init.general]/16.5).
    if (t->kind == NodeKind::ArrayType && list.call_arguments) {
        if (t->children.empty() || !t->children[0]) return unknown;
        std::optional<std::int64_t> extent;
        if (t->children.size() > 1 && t->children[1]) {
            extent = semantics::nttp_value(*t->children[1], st.target_info());
            if (!extent || *extent < 0) return unknown;
        }
        const Node* const elem = list_type_core(t->children[0].get(), st, target_scope, registry);
        ListConversion result;
        result.rank = kRankExact;
        for (const NodePtr& c : list.children) {
            const Node* const arg = literal_or_self(c.get());
            if (!elem || !arg || arg->kind == NodeKind::PackExpansion) return unknown;
            if (arg->kind == NodeKind::StringLit && elem->kind != NodeKind::ArrayType
                && elem->kind != NodeKind::PointerType) return unknown;   // `char s[]("abc")`
            if (elem->kind == NodeKind::ArrayType && arg->kind != NodeKind::InitList && arg->kind != NodeKind::StringLit)
                return ListConversion{};
            const ListConversion next = element(*arg, *t->children[0], target_scope);
            if (!next.known || next.rank == kRankIncompat) return next;
            if (next.error && (next.error != kNarrowsInBraces || arg->kind == NodeKind::InitList)) return next;
            result.rank = std::max(result.rank, next.rank);
        }
        if (extent && list.children.size() > static_cast<std::size_t>(*extent)) {
            result.rank = kRankIncompat;
            result.error = "too many initializers for array";
        }
        return result;
    }
    if (t->kind == NodeKind::ArrayType) {
        std::size_t consumed = 0;
        ListConversion result = consume(consume, *t, target_scope, list, consumed);
        if (result.known && result.rank != kRankIncompat && !result.error && consumed < list.children.size()) {
            result.rank = kRankIncompat;
            result.error = "too many initializers for array";
        }
        return result;
    }
    const Declaration* cls = class_of(*t, target_scope);
    if (!cls) {
        // `f({1, 2}, 1)` for `f(B<T>, T)`: the constructors of `B<int>` are asked for
        // ([temp.inst]/2).
        if (request_class_instance(*t, st)) return unknown;
        if (t->kind != NodeKind::BuiltinType && t->kind != NodeKind::PointerType
            && t->kind != NodeKind::MemberPointerType
            && !enum_decl_of_type_node(t, false, st, target_scope)) return unknown;
        if (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Auto)
            return unknown;
        if (list.children.empty()) {
            ListConversion result;
            result.rank = kRankExact;
            return result;
        }
        if (list.children.size() != 1 || !list.children[0]) return ListConversion{};
        if (list.children[0]->kind == NodeKind::InitList) {
            // A unique declaration may already be bound before ranking.
            // Retain the invalid conversion's diagnostic for that call's
            // lowering, while keeping it out of viable overload candidates.
            ListConversion result;
            result.error = "nested braced initializer cannot initialize a scalar";
            return result;
        }
        return element(*list.children[0], *t, target_scope);
    }
    const Node* body = semantics::class_body_of(cls);
    if (!body || !cls->introduced_scope) return unknown;
    const bool designated = std::any_of(list.children.begin(), list.children.end(), [](const NodePtr& c) {
        return c && c->kind == NodeKind::DesignatedInit;
    });
    if (verdict_is_closure_class(cls)) {
        // No aggregate, and with a capture without a default constructor ([expr.prim.lambda.closure]/1, /14).
        if (list.children.empty()) {
            bool waits = false;
            const bool deleted = semantics::class_lacks_default_init(*t, st, target_scope, waits);
            ListConversion made;
            if (!deleted) made.rank = kRankUserConversion;
            return waits ? unknown : made;
        }
        const Node* const only = list.children.size() == 1 ? list.children[0].get() : nullptr;
        if (!only || only->kind == NodeKind::InitList || only->kind == NodeKind::PackExpansion) return only ? unknown : ListConversion{};
        const NodePtr source = infer_operand_type(*only, st, scope, registry);
        if (!source) return unknown;
        if (closure_not_made_from(*cls, {source.get()}, st, scope)) return ListConversion{};
        return class_of(*source, scope) == cls ? element(*only, *t, target_scope) : unknown;
    }
    if (semantics::is_aggregate_class(cls)) {
        // (An anonymous union is an element `own_data_members` does not list.)
        const char* ill_formed = nullptr;
        const auto refuses = [&](const Node& clause, const Node& type) {
            const ListConversion c = element(clause, type, cls->introduced_scope);
            if (c.known && c.error) ill_formed = c.error;
            return c.known && c.rank == kRankIncompat;
        };
        const bool exceeds = cls->bases.empty()
            && list_exceeds_elements(list, *body, st, cls->introduced_scope, refuses);
        if (exceeds || ill_formed) {
            // One clause may be an object of the class ([dcl.init.list]/3.2).
            const Node* const only = list.children.size() == 1 ? list.children[0].get() : nullptr;
            const NodePtr source = only && only->kind != NodeKind::InitList
                ? infer_operand_type(*only, st, scope, registry) : nullptr;
            const Declaration* const whole = source ? class_of(*source, scope) : nullptr;
            if (!only || only->kind == NodeKind::InitList
                || (source && names_scalar_type(source.get(), st, scope, /*enums=*/true))
                || (whole && whole != cls && !verdict_is_closure_class(whole) && !is_derived_from(whole, cls))) {
                ListConversion refused;
                if (!exceeds) refused.rank = kRankUserConversion;
                refused.error = exceeds ? nullptr : ill_formed;
                return refused;
            }
        }
        if ((designated && !cls->bases.empty())
            || (body->keyword_id == KeywordId::Union && (designated ? list.children.size() != 1 : list.children.empty()))
            || has_anonymous(*body))
            return unknown;
        if (list.children.size() == 1 && list.children[0]
            && list.children[0]->kind != NodeKind::InitList) {
            NodePtr source = infer_operand_type(*list.children[0], st, scope, registry);
            const Declaration* from = source ? class_of(*source, scope) : nullptr;
            // The class itself or one derived from it ([dcl.init.list]/3.2).
            if (from && (from == cls || is_derived_from(from, cls))) {
                const NodePtr object = probed_operand_type(*list.children[0], st, scope, nullptr);
                const ConstructorChoice made = object
                    ? choose_constructor(*t, *cls, {}, {object.get()}, st, scope, !direct, nullptr) : ConstructorChoice{};
                if (made.result == ConstructorChoice::Result::None) return ListConversion{};
                return element(*list.children[0], *t, target_scope);
            }
        }
        if (!designated) {
            std::size_t consumed = 0;
            const ListConversion result = parts(parts, *cls, consumed);
            return result.known && consumed < list.children.size() ? ListConversion{} : result;
        }
        const auto fields = semantics::own_data_members(cls, st);
        if (list.children.size() > fields.size()) return ListConversion{};
        // The clause of each member: a designator names it ([over.ics.list]/2).
        std::vector<const Node*> clause(fields.size());
        for (std::size_t i = 0; i < list.children.size(); ++i) {
            const Node* c = list.children[i].get();
            if (!c || c->kind != NodeKind::DesignatedInit) return unknown;
            if (c->children.size() != 2 || c->children[0]->kind != NodeKind::NameRef) return unknown;
            const auto at = std::find_if(fields.begin(), fields.end(), [&](const Declaration* f) {
                return f->name == c->children[0]->text;
            });
            if (at == fields.end()) return ListConversion{};
            clause[static_cast<std::size_t>(at - fields.begin())] = c->children[1].get();
        }
        ListConversion result;
        result.rank = kRankUserConversion;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const Node* member = fields[i]->ast_node;
            if (!member || member->children.empty() || !member->children[0])
                return unknown;
            if (!clause[i] && (member->children.size() >= 3 || body->keyword_id == KeywordId::Union))
                continue; // default member initializer, or another member of the union
            if (const Node* const r = clause[i] ? nullptr
                    : peel_type_alias_chain(member->children[0].get(), st, fields[i]->owning_scope, registry);
                r && r->kind == NodeKind::ReferenceType) return ListConversion{};   // as in `parts`
            Node empty;
            empty.kind = NodeKind::InitList;
            const Node* arg = clause[i] ? clause[i] : &empty;
            ListConversion next = element(*arg, *member->children[0],
                                          fields[i]->owning_scope);
            if (next.known && next.rank == kRankIncompat && clause[i] && arg->kind != NodeKind::InitList) {
                // The clause begins the parts of an aggregate here too: `.a = 1` is `.a = {1}`.
                const Node* const core = list_type_core(member->children[0].get(), st, fields[i]->owning_scope, registry);
                const Declaration* const part = core ? class_decl_for_type(*core, st, fields[i]->owning_scope, registry) : nullptr;
                if (part && semantics::is_aggregate_class(part)) {
                    empty.children.push_back(deep_copy(*arg));
                    next = element(empty, *member->children[0], fields[i]->owning_scope);
                }
            }
            if (!next.known || next.rank == kRankIncompat) return next;
            if (next.error) result.error = next.error;
        }
        return result;
    }
    // A designated list converts to an aggregate alone ([over.ics.list]/2).
    if (designated) return ListConversion{};
    const NodePtr sole = list.children.size() == 1 && list.children[0] && list.children[0]->kind != NodeKind::InitList
        ? infer_operand_type(*list.children[0], st, scope, registry) : nullptr;
    bool complete = true;
    std::vector<const Declaration*> ctors =
        class_constructor_candidates(*cls, &st, 0, &complete);
    if (!complete) return unknown;
    drop_inherited_ctors_hidden_by_own(ctors, *cls, st, list.children.size(), sole ? class_of(*sole, scope) : nullptr);
    const bool inherits = std::any_of(ctors.begin(), ctors.end(), [&](const Declaration* d) {
        return d->owning_scope != cls->introduced_scope;
    });
    // Is the list `{x}` or `{{x}}` with an `x` that the implicit copy or move constructor takes?
    const auto holds_object_of_class = [&] {
        const Node* only = list.children.size() == 1 ? list.children[0].get() : nullptr;
        if (only && only->kind == NodeKind::InitList)
            only = only->children.size() == 1 ? only->children[0].get() : nullptr;
        if (!only || only->kind == NodeKind::InitList) return false;
        const NodePtr source = infer_operand_type(*only, st, scope, registry);
        const Declaration* const from = source ? class_of(*source, scope) : nullptr;
        return !source || (from && (from == cls || is_derived_from(from, cls)
                                    || concrete_base_relation(from, cls, st) != BaseRelation::None));
    };
    // The copy that `{x}` makes of an object of the class, where it is known to be ill-formed.
    std::optional<ListConversion> copy_refused;
    if (sole && !direct && holds_object_of_class()) {
        const ListConversion copied = element(*list.children[0], *t, target_scope);
        if (copied.known && (copied.error || copied.rank == kRankIncompat)) copy_refused = copied;
    }
    // `ctors` has no implicit constructor of a class that declares none: `{}` and `{x}` with
    // an `x` of the class run one of these ([over.match.funcs.general]/9: not an inherited one).
    if (inherits && list.children.size() <= 1
        && std::none_of(ctors.begin(), ctors.end(), [&](const Declaration* d) {
               return d->owning_scope == cls->introduced_scope;
           })) {
        if (list.children.empty()) ctors.clear();
        else if (holds_object_of_class()) return copy_refused.value_or(unknown);
    }
    std::vector<const Declaration*> list_ctors;
    bool has_default = false;
    for (const Declaration* ctor : ctors) {
        // (An empty pack leaves none out.)
        const Node* const params = ctor->ast_node && ctor->ast_node->children.size() > 1
            ? ctor->ast_node->children[1].get() : nullptr;
        has_default |= param_count_min(*ctor) == 0
            || (params && params->kind == NodeKind::ParamList
                && std::all_of(params->children.begin(), params->children.end(), [](const NodePtr& p) {
                       return p && p->kind == NodeKind::ParamDecl && (p->is_pack || p->children.size() >= 3);
                   }));
        const Node* p0 = param_type_at(*ctor, 0);
        if (p0 && param_count_min(*ctor) <= 1
            && initializer_list_element(*p0, st, ctor->owning_scope, registry))
            list_ctors.push_back(ctor);
    }
    const InheritedDefaultConstructor inherited = list.children.empty()
        ? inherited_default_constructor(*cls, st) : InheritedDefaultConstructor{};
    if (ctors.empty() || (inherited.base && !inherited.constructor)) {
        // `{}` calls the implicit default constructor ([class.default.ctor]/1, [over.ics.list]/7), its own or a base's.
        bool waits = false;
        const bool deleted = list.children.empty() && semantics::class_lacks_default_init(*t, st, target_scope, waits);
        if (!list.children.empty() || waits) return unknown;
        ListConversion made;
        made.rank = kRankUserConversion;
        if (deleted) made.error = "deleted constructor in a braced argument";
        return made;
    }
    std::vector<const Node*> args;
    PickProbe probe;
    PickResult pick;
    if ((!list.children.empty() || !has_default) && !list_ctors.empty()) {
        args.push_back(&list);
        pick = pick_best(list_ctors, args, st, scope, nullptr, registry, &probe);
        if (probe.undecided) return unknown;
    }
    if (!pick.concrete && !pick.template_decl && !probe.ambiguous
        && probe.viable == 0) {
        args.clear();
        for (const auto& a : list.children) args.push_back(a.get());
        // The list in `X{{…}}` makes no object of `X` for a constructor to copy
        // ([over.best.ics.general]/4); `{x}` with an `x` of the class is that object.
        if (args.size() == 1 && args[0] && args[0]->kind == NodeKind::InitList && !holds_object_of_class())
            ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* c) {
                const Node* p = param_type_at(*c, 0);
                if (p && p->kind == NodeKind::ReferenceType && !p->children.empty()) p = p->children[0].get();
                return p && !c->is_template && class_of(*p, c->owning_scope) == cls;
            }), ctors.end());
        if (ctors.empty()) return ListConversion{};
        // An object of the class, or what converts to one.
        if (const NodePtr source = (direct || holds_object_of_class()) && args.size() == 1 && args[0]
                ? probed_operand_type(*args[0], st, scope, nullptr) : nullptr) {
            const ConstructorChoice made = choose_constructor(*t, *cls, ctors, {source.get()}, st, scope,
                                                              /*copy_init=*/false, nullptr);
            if (made.result == ConstructorChoice::Result::Found && (!made.constructor || (direct && made.converted))) {
                if (copy_refused) return *copy_refused;
                ListConversion copied;
                copied.rank = kRankUserConversion;
                return copied;
            }
        }
        probe = PickProbe{};
        pick = pick_best(ctors, args, st, scope, nullptr, registry, &probe);
        if (probe.undecided) return unknown;
    }
    ListConversion result;
    if (probe.ambiguous || ((!pick.concrete && !pick.template_decl)
                            && probe.viable > 0)) {
        // [over.match.best.general]/2.7 is the constructor picker's.
        if (inherits) return unknown;
        result.rank = kRankUserConversion;
        result.error = kAmbiguousListCtor;
        return result;
    }
    const Declaration* ctor = pick.concrete ? pick.concrete : pick.template_decl;
    if (!ctor) {
        if (holds_object_of_class()) return copy_refused.value_or(unknown);
        // The implicit copy or move constructor takes what a conversion function makes of the element.
        const Node* const only = list.children.size() == 1 ? list.children[0].get() : nullptr;
        const NodePtr source = only && only->kind != NodeKind::InitList
            ? infer_operand_type(*only, st, scope, registry) : nullptr;
        const Declaration* const from = source ? class_of(*source, scope) : nullptr;
        if (!from || verdict_is_closure_class(from) || object_has_no_conversion_function(*from, false, st))
            return result;
        const ListConversion copied = element(*only, *t, target_scope);
        if (!direct || !copied.known || copied.rank != kRankIncompat) return copied;
        // `T{x}` reads explicit conversion functions too ([over.match.copy]/1.2).
        const bool lvalue = arg_category(*only, source.get(), st, scope) == refbind::Category::LValue;
        return user_conversion_exists(*source, from, *t, cls, st, scope, lvalue,
                                      (top_cv_quals(*source) & kCvConst) != 0, /*to_lvalue_ref=*/false,
                                      /*allow_explicit=*/true, nullptr, /*ranking=*/true) ? unknown : copied;
    }
    result.rank = kRankUserConversion;
    // `explicit(c)` is `c`'s value for the selected specialisation, or for
    // the instance the constructor is a member of ([dcl.fct.spec]/4), not
    // the pattern's bit.
    bool is_explicit = ctor->is_explicit;
    bool undecided = false;
    if (is_explicit && pick.template_decl && pick.template_decl->template_decl_node) {
        is_explicit = template_specialization_is_explicit(
            *pick.template_decl->template_decl_node, /*written_explicit=*/true,
            pick.template_mapping, pick.template_pack_mapping, st,
            pick.template_decl->owning_scope, &undecided);
    } else if (is_explicit && pick.concrete) {
        is_explicit = member_constructor_is_explicit(*body, *pick.concrete, st, &undecided);
    }
    if (undecided) return unknown;
    if (is_explicit && !direct)
        result.error = kExplicitListCtor;
    if (ctor->is_deleted) result.error = "deleted constructor in a braced argument";
    else if (scope && selected_conversion_provably_inaccessible(*ctor, scope))
        result.error = "inaccessible constructor in a braced argument";
    NodePtr signature;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* const pt = chosen_param_type(pick, i, st, signature);
        if (!pt || !args[i]) return unknown;
        const ListConversion next = element(*args[i], *pt, ctor->owning_scope);
        if (!next.known) return unknown;
        if (next.rank == kRankIncompat) return next;
        if (next.error) result.error = next.error;
    }
    return result;
}

namespace {

// Is the constructor template `td` declared `explicit(c)`?
static bool has_explicit_condition(const Node& td) {
    for (const NodePtr& child : td.children)
        for (const Node* mods = child.get(); mods && mods->kind == NodeKind::DeclModifierList;
             mods = mods->children.empty() ? nullptr : mods->children.back().get())
            for (std::size_t k = 0; k + 2 < mods->children.size(); ++k)
                if (const Node* const kw = mods->children[k].get();
                    kw && kw->kind == NodeKind::TokenKw && kw->keyword_id == KeywordId::Explicit) return true;
    return false;
}

}  // namespace

// Takes the explicit constructors of `cls` out of the candidates `ctors` for `args`;
// `explicit(c)` counts where `c` is true for them ([dcl.fct.spec]/4). Is a `c` not known?
bool drop_explicit_constructors(std::vector<const Declaration*>& ctors, const Declaration& cls,
                                const std::vector<const Node*>& args, SymbolTable& st,
                                const Scope* scope, const InstanceRegistry* registry) {
    bool unread = false;
    const Node* const body = semantics::class_body_of(&cls);
    ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* d) {
        if (!d->is_explicit) return false;
        bool undecided = false, is_explicit = true;
        if (d->is_template && d->template_decl_node) {
            if (!has_explicit_condition(*d->template_decl_node)) return true;
            PickProbe one;
            const PickResult alone = pick_best({d}, args, st, scope, nullptr, registry, &one);
            if (!alone.template_decl) { unread |= one.undecided; return true; }
            is_explicit = template_specialization_is_explicit(
                *d->template_decl_node, /*written_explicit=*/true, alone.template_mapping,
                alone.template_pack_mapping, st, d->owning_scope, &undecided);
        } else if (body) {
            is_explicit = member_constructor_is_explicit(*body, *d, st, &undecided);
        }
        unread |= undecided;
        return undecided || is_explicit;
    }), ctors.end());
    return unread;
}

namespace {

ListConversion copy_class_conversion(const Node& arg, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry) {
    ListConversion result;
    const Declaration* cls = class_decl_for_type(target, st, target_scope, registry);
    if (!cls || !cls->introduced_scope) { result.known = false; return result; }
    bool complete = true;
    std::vector<const Declaration*> ctors =
        class_constructor_candidates(*cls, &st, 0, &complete);
    if (!complete) { result.known = false; return result; }
    const NodePtr source_type = arg.kind == NodeKind::InitList ? nullptr : infer_operand_type(arg, st, scope, registry);
    drop_inherited_ctors_hidden_by_own(ctors, *cls, st, 1, source_type
        ? class_decl_for_type(*refbind::peel_ref_and_cv(source_type.get()), st, scope, registry) : nullptr);
    // What is no object of a class becomes none for a constructor to copy ([over.best.ics.general]/4).
    if (source_type && names_scalar_type(source_type.get(), st, scope, /*enums=*/true))
        ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* c) {
            const Node* p = c->is_template ? nullptr : param_type_at(*c, 0);
            p = p ? list_type_core(p, st, c->owning_scope, registry) : nullptr;
            return p && class_decl_for_type(*p, st, c->owning_scope, registry) == cls;
        }), ctors.end());
    std::vector<const Node*> args{&arg};
    const bool unread_explicit = drop_explicit_constructors(ctors, *cls, args, st, scope, registry);
    const bool inherits = std::any_of(ctors.begin(), ctors.end(), [&](const Declaration* d) {
        return d->owning_scope != cls->introduced_scope;
    });
    PickProbe probe;
    const PickResult pick = pick_best(ctors, args, st, scope, nullptr, registry, &probe);
    if (probe.undecided) { result.known = false; return result; }
    // Only a standard conversion sequence precedes a converting constructor
    // ([over.best.ics.general]/4). No value: it is not known.
    const auto takes = [&](const PickResult& chosen) -> std::optional<bool> {
        const Declaration* const ctor = chosen.concrete ? chosen.concrete : chosen.template_decl;
        NodePtr signature;
        const Node* param = chosen_param_type(chosen, 0, st, signature);
        if (!param) return std::nullopt;
        NodePtr reduced;
        if (chosen.template_decl) {
            reduced = deep_copy(*param);
            reduce_inferred_alias_ids(reduced, st);
            param = reduced.get();
        }
        const NodePtr source = infer_operand_type(arg, st, scope, registry);
        if (!source) return std::nullopt;
        // `0` where the constructor takes a `std::nullptr_t`, a temporary for a reference.
        if (ast_helpers::is_zero_literal(arg)) {
            const bool binds = param->kind != NodeKind::ReferenceType || param->punct_id == PunctuatorId::LogicalAnd
                || (!param->children.empty() && (top_cv_quals(*param->children[0]) & kCvConst) != 0);
            const Node* const value = param->kind == NodeKind::ReferenceType && !param->children.empty()
                ? param->children[0].get() : param;
            const Node* const core = list_type_core(value, st, ctor->owning_scope, registry);
            if (core && core->kind == NodeKind::BuiltinType && core->keyword_id == KeywordId::Nullptr) return binds;
        }
        // `0` where the constructor takes a pointer.
        const Node* const null = null_pointer_constant_for(arg, *param, st, ctor->owning_scope, registry)
            ? nullptr_t_builtin_node() : nullptr;
        const auto category = arg_category(arg, source.get(), st, scope);
        const StandardSequence sequence =
            standard_sequence(arg, *source, category, *param, st, scope, ctor->owning_scope);
        if (sequence.state == StandardSequence::State::NotViable) return false;
        const Node* a = null ? null : source.get();
        const Node* p = param;
        by_value_param_views(a, p, st, scope, ctor->owning_scope);
        const int copy_rank = sequence.state == StandardSequence::State::Viable ? sequence.rank
            : conversion_rank(*a, *p, st, scope, ctor->owning_scope, false, category);
        // The legacy reference ranker can return an invalid-binding penalty
        // (99 for an incompatible lvalue bound to a class-template T&&),
        // which is not proof that the constructor accepts the expression.
        return copy_rank >= kRankExact && copy_rank < kRankUserConversion;
    };
    const Declaration* const winner = pick.concrete ? pick.concrete : pick.template_decl;
    if (!winner) {
        // A tie of constructors that take the argument by its own conversion function is none.
        const bool any = probe.viable > 0
            && std::any_of(ctors.begin(), ctors.end(), [&](const Declaration* d) {
                   PickProbe one;
                   const PickResult alone = pick_best({d}, args, st, scope, nullptr, registry, &one);
                   return one.undecided
                       || ((alone.concrete || alone.template_decl) && takes(alone).value_or(true));
               });
        if (any) {
            if (inherits) { result.known = false; return result; }
            result.rank = kRankUserConversion;
            result.error = "ambiguous conversion in a braced argument";
        } else if (unread_explicit) {
            result.known = false;
        }
        return result;
    }
    const std::optional<bool> taken = takes(pick);
    if (!taken || (!*taken && unread_explicit)) { result.known = false; return result; }
    if (!*taken) return result;
    result.rank = kRankUserConversion;
    if (winner->is_deleted) result.error = "deleted constructor in a braced argument";
    return result;
}

}  // namespace
}  // namespace overload_internal

// The type that `t` stands for, with the cv written around and inside each alias;
// a reference stays one, `decltype(nullptr)` is `nullptr_t`. Null: `t` itself.
static NodePtr type_behind_aliases(const Node& t, SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    unsigned cv = 0;
    bool alias = false;
    NodePtr made;
    std::optional<PunctuatorId> reference;
    const Node* cur = &t;
    for (int hop = 0; cur && hop < 32; ++hop) {
        if (cur->kind == NodeKind::ReferenceType && !cur->children.empty()) {
            if (reference) return nullptr;
            reference = cur->punct_id;
            cv = 0;
            cur = cur->children[0].get();
        } else if (cur->kind == NodeKind::QualifiedType && !cur->children.empty()) {
            if (cur->keyword_id != KeywordId::Const && cur->keyword_id != KeywordId::Volatile) return nullptr;
            cv |= cur->keyword_id == KeywordId::Const ? kCvConst : kCvVolatile;
            cur = cur->children[0].get();
        } else if (cur->kind == NodeKind::TemplateId && operand_type_spells_alias_template(*cur)) {
            NodePtr reduced = deep_copy(*cur);
            reduce_inferred_operand_type(reduced, st);
            if (reduced->kind == NodeKind::TemplateId) return nullptr;
            made = std::move(reduced);
            cur = made.get();
            alias = true;
        } else if (cur->kind == NodeKind::DecltypeExpr && names_nullptr_type(*cur, st, scope)) {
            cur = nullptr_t_builtin_node();
            alias = true;
        } else {
            const Node* const next = peel_type_alias_chain(cur, st, scope, registry);
            if (next == cur) break;
            cur = next;
            alias = true;
        }
    }
    if (!cur || !alias) return nullptr;
    NodePtr out = add_cv_wrappers(deep_copy(*cur), cv);
    return reference ? reference_to(std::move(out), *reference, t) : std::move(out);
}

// refbind S5 (#2275) — see overload.h.
NodePtr argument_binding_type(const Node& arg, IrOperandShape operand,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (operand.kind == IrOperandShape::Kind::Unknown) return nullptr;
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    // A braced list initialises the parameter by [over.ics.list], not
    // by [dcl.init.ref]/5 on an expression.
    if (e->kind == NodeKind::InitList) return nullptr;
    // `infer_operand_type` decays a string literal.
    if (e->kind == NodeKind::StringLit)
        return e->ud_suffix.empty() && operand.kind != IrOperandShape::Kind::Class
            ? string_literal_array_type(*e) : nullptr;
    if (tree_has_dependent_name_ref(arg)) return nullptr;
    NodePtr at = infer_operand_type(arg, st, scope, registry);
    if (!at || tree_has_dependent_name_ref(*at)) return nullptr;
    // `const size_t n = 1; T t(n);` — an alias may stand for any of the types below.
    // The class of an operand is compared by its declaration.
    if (operand.kind != IrOperandShape::Kind::Class) {
        if (NodePtr spelled = type_behind_aliases(*at, st, scope)) at = std::move(spelled);
    }
    // The caller's operand must BE this expression: a site that hands
    // the converted node with a different AST (a cast whose subject was
    // lowered, a statement node) would otherwise be judged by the
    // wrong type and category. Agreement with the lowered type's shape
    // is the check — anything it cannot read vetoes nothing.
    const Node* x = at.get();
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return nullptr;
    const KeywordId kw = x->kind == NodeKind::BuiltinType ? x->keyword_id
                                                          : KeywordId::Invalid;
    auto is_enum = [&]() {
        if (x->kind != NodeKind::NameRef && x->kind != NodeKind::QualifiedName) {
            return false;
        }
        const Node* leaf = x;
        if (x->kind == NodeKind::QualifiedName && !x->resolved_decl
            && !x->children.empty() && x->children.back()) {
            leaf = x->children.back().get();
        }
        const Declaration* d = leaf->resolved_decl;
        return d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl;
    };
    bool agrees = false;
    switch (operand.kind) {
    case IrOperandShape::Kind::Class: {
        const Declaration* d = refbind::class_of(*x, st, scope);
        agrees = d && operand.class_ast && d->ast_node == operand.class_ast;
        break;
    }
    case IrOperandShape::Kind::Bool:
        agrees = kw == KeywordId::Bool;
        break;
    case IrOperandShape::Kind::Floating:
        agrees = kw == KeywordId::Float || kw == KeywordId::Double
            || kw == KeywordId::Float16 || kw == KeywordId::Float32
            || kw == KeywordId::Float64 || kw == KeywordId::Float128
            || kw == KeywordId::BFloat16 || kw == KeywordId::GnuFloat128;
        break;
    case IrOperandShape::Kind::Integer:
        switch (kw) {
        case KeywordId::Char: case KeywordId::Char8T:
        case KeywordId::Char16T: case KeywordId::Char32T:
        case KeywordId::WCharT: case KeywordId::Short:
        case KeywordId::Int: case KeywordId::Long:
        case KeywordId::Signed: case KeywordId::Unsigned:
        case KeywordId::Int128:
            agrees = true;
            break;
        default:
            agrees = is_enum();
            break;
        }
        break;
    case IrOperandShape::Kind::Pointer:
        // #2593 — a `nullptr` operand lowers to a pointer (`Pointer(Void)`,
        // #1314) and the ranker types it `BuiltinType(Nullptr)`.
        agrees = x->kind == NodeKind::PointerType || kw == KeywordId::Nullptr;
        break;
    case IrOperandShape::Kind::Array:
        agrees = x->kind == NodeKind::ArrayType;
        break;
    case IrOperandShape::Kind::MemberPointer:
        agrees = x->kind == NodeKind::MemberPointerType;
        break;
    case IrOperandShape::Kind::Unknown:
        break;
    }
    return agrees ? std::move(at) : nullptr;
}

// refbind S5 (#2275) — see overload.h.
refbind::Category argument_value_category(const Node& arg,
                                          const Node* inferred,
                                          SymbolTable& st,
                                          const Scope* scope) {
    return arg_category(arg, inferred, st, scope);
}

refbind::Category cast_value_category(const Node& cast, SymbolTable& st, const Scope* scope) {
    return category_of_cast(cast, st, scope);
}

refbind::Category ConditionalConversion::category() const {
    if (!type) return refbind::Category::Unknown;
    if (type->kind != NodeKind::ReferenceType) return refbind::Category::PRValue;
    return type->punct_id == PunctuatorId::Amp ? refbind::Category::LValue : refbind::Category::XValue;
}

ConditionalConversion conditional_conversion(const Node& e, const Node& first, const Node& second,
                                             SymbolTable& st, const Scope* scope, int depth) {
    using refbind::Category;
    ConditionalConversion out;
    if (e.kind != NodeKind::TernaryExpr || e.children.size() != 3 || !e.children[1] || !e.children[2]
        || e.children[1]->kind == NodeKind::ThrowExpr || e.children[2]->kind == NodeKind::ThrowExpr) return out;
    struct Arm {
        const Node* type = nullptr;       // of the object, without cv
        const Declaration* cls = nullptr;
        unsigned cv = 0;
        Category category = Category::Unknown;
    } arms[2];
    std::optional<TypeShape> shapes[2];
    for (int i = 0; i < 2; ++i) {
        const Node* t = i ? &second : &first;
        while (t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
        shapes[i] = type_shape(*t, st, scope);
        if (!shapes[i] || shapes[i]->levels.size() != 1 || shapes[i]->function()) return out;
        arms[i] = {shapes[i]->core, shapes[i]->is_class ? shapes[i]->named : nullptr, shapes[i]->levels[0].cv,
                   Category::Unknown};
    }
    const bool same = same_shape_core(*shapes[0], *shapes[1], st);
    const bool classes = arms[0].cls && arms[1].cls;
    if (same ? arms[0].cv == arms[1].cv : !classes) return out;
    const auto base_of = [&](const Arm& base, const Arm& derived) {
        return same || derives_from(derived.cls, base.cls, st);
    };
    if (!base_of(arms[1], arms[0]) && !base_of(arms[0], arms[1])) return out;
    for (int i = 0; i < 2; ++i) {
        arms[i].category = arg_category(*e.children[i + 1], i ? &second : &first, st, scope, depth + 1);
        if (arms[i].category == Category::Unknown) return out;
    }
    if (!classes && (arms[0].category != arms[1].category || arms[0].category == Category::PRValue)) return out;
    // The type that `from` is converted to so as to match `to`: a reference that binds it
    // directly (/4.1, /4.2), or else for classes the type itself (/4.3).
    const auto target = [&](const Arm& from, const Arm& to) -> NodePtr {
        if (!base_of(to, from) || (from.cv & ~to.cv)) return nullptr;
        const bool lvalue = to.category == Category::LValue
            && (from.category == Category::LValue || (from.category == Category::XValue && to.cv == kCvConst));
        const bool xvalue = to.category == Category::XValue && from.category == Category::XValue;
        if (!lvalue && !xvalue && !classes) return nullptr;
        const auto around = [&](NodeKind kind, NodePtr inner) {
            auto n = std::make_unique<Node>();
            n->kind = kind;
            n->start_loc = e.start_loc;
            n->end_loc = e.end_loc;
            n->children.push_back(std::move(inner));
            return n;
        };
        NodePtr type = deep_copy(*to.type);
        if (type->kind == NodeKind::NameRef && !type->resolved_decl) type->resolved_decl = to.cls;
        for (const auto& [bit, keyword] : {std::pair{kCvConst, KeywordId::Const}, {kCvVolatile, KeywordId::Volatile}}) {
            if (!(to.cv & bit)) continue;
            type = around(NodeKind::QualifiedType, std::move(type));
            type->keyword_id = keyword;
        }
        if (!lvalue && !xvalue) return type;
        type = around(NodeKind::ReferenceType, std::move(type));
        type->punct_id = lvalue ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
        return type;
    };
    NodePtr second_type = target(arms[0], arms[1]);
    NodePtr first_type = target(arms[1], arms[0]);
    out.ill_formed = !second_type && !first_type;
    if (out.ill_formed || (second_type && first_type)) return out;
    out.to_base = !same;
    out.arm = second_type ? 1 : 2;
    out.type = second_type ? std::move(second_type) : std::move(first_type);
    return out;
}

// See overload.h.
bool conditional_of_two_scalar_types(const Node* then_type, const Node* else_type, SymbolTable& st, const Scope* scope) {
    return conditional_converts_scalars(then_type, else_type, st, scope);
}

// d15 — see overload.h.
NodePtr non_class_prvalue_type(const Node& t, SymbolTable& st,
                               const Scope* scope) {
    return prvalue_cv_adjusted_type(t, st, scope);
}

// refbind S5 (#2275) — see overload.h.
bool reference_param_refuses_argument(const Node& param_ref,
                                      const Node& arg_type,
                                      refbind::Category category,
                                      SymbolTable& st, const Scope* scope,
                                      const Scope* param_scope) {
    return reference_param_binding(param_ref, arg_type, category, st, scope,
                                   param_scope)
        == ReferenceParamAnswer::Refuses;
}

// refbind S6 — see overload.h.
ReferenceParamAnswer reference_param_binding(const Node& param_ref,
                                             const Node& arg_type,
                                             refbind::Category category,
                                             SymbolTable& st,
                                             const Scope* scope,
                                             const Scope* param_scope) {
    if (param_ref.kind != NodeKind::ReferenceType || param_ref.children.empty()
        || !param_ref.children[0]) {
        return ReferenceParamAnswer::Unknown;
    }
    // An unstamped ReferenceType is UNDEFINED (CLAUDE.md landmines).
    if (param_ref.punct_id != PunctuatorId::Amp
        && param_ref.punct_id != PunctuatorId::LogicalAnd) {
        return ReferenceParamAnswer::Unknown;
    }
    if (tree_has_dependent_name_ref(param_ref)) {
        return ReferenceParamAnswer::Unknown;
    }
    const NodePtr exposed_arg = alias_cv_exposed_type(arg_type, st, scope, true);
    NodePtr exposed_param =
        alias_cv_exposed_reference(param_ref, st, param_scope ? param_scope : scope);
    // `ref_binding` refuses for good only what is written without an alias:
    // `A&` with `using A = int;` is `int&`.
    if (!exposed_param) {
        NodePtr referent = type_behind_aliases(*param_ref.children[0], st,
                                               param_scope ? param_scope : scope);
        if (referent && referent->kind != NodeKind::ReferenceType && is_concrete_referent(*referent))
            exposed_param = reference_to(std::move(referent), param_ref.punct_id, param_ref);
    }
    const Node& bind_arg = exposed_arg ? *exposed_arg : arg_type;
    const refbind::Result r = refbind::ref_binding(
        bind_arg, top_cv_quals(bind_arg), category, exposed_param ? *exposed_param : param_ref,
        st, scope, param_scope, /*allow_udc=*/true);
    if (r.verdict == refbind::Verdict::Direct
        || r.verdict == refbind::Verdict::ViaTemporary) {
        return ReferenceParamAnswer::Binds;
    }
    if (r.verdict != refbind::Verdict::NotViable || !r.hard) {
        return ReferenceParamAnswer::Unknown;
    }
    switch (r.reason) {
    case refbind::Reason::CvDrop:
    case refbind::Reason::NonConstLrefNeedsTemp:
    case refbind::Reason::VolatileLrefFromRvalue:
    case refbind::Reason::RelatedLvalueToRref:
    case refbind::Reason::LvalueToRref:
    case refbind::Reason::ConvertedLvalueToRref:
    case refbind::Reason::RvalueToNonConstLref:
        return ReferenceParamAnswer::Refuses;
    default:
        // A TYPE mismatch (`IncompatibleReferent`, `ArrayExtent`) is the
        // IR scorer's own comparison of the lowered types; the veto adds
        // the binding rules only, so a semantic type the IR does not
        // share cannot take a candidate the IR finds viable out.
        return ReferenceParamAnswer::Unknown;
    }
}

// #2593 — see overload.h. `rank_args_vec`'s per-argument rank, the one
// code path both it and the IR constructor picker's tie-break read.
int argument_standard_rank(const Node& arg_type, const Node& param_type,
                           refbind::Category category, SymbolTable& st,
                           const Scope* scope, const Scope* param_scope) {
    // A member array of a const object: the caller wrote the cv over the
    // array, where the by-value view below would drop it.
    const NodePtr array = array_with_element_cv(arg_type, st, scope);
    const Node* rank_arg = array ? array.get() : &arg_type;
    const Node* rank_param = &param_type;
    by_value_param_views(rank_arg, rank_param, st, scope, param_scope);   // #1818
    return conversion_rank(*rank_arg, *rank_param, st, scope, param_scope,
                           /*allow_udc=*/true, category);
}

// See overload.h.
ListArgument list_argument_taken(const Node& list, const Node& param, SymbolTable& st,
                              const Scope* scope, const Scope* param_scope) {
    using Taken = ListArgument::Taken;
    if (list.kind != NodeKind::InitList || tree_has_dependent_name_ref(list)) return {};
    const InstanceRegistry* const registry = st.instance_registry();
    if (!initializer_list_element(param, st, param_scope, registry)) return {};
    const ListConversion c = list_conversion(list, param, st, scope, param_scope, registry);
    if (!c.known || (c.rank == kRankIncompat && c.error)) return {};
    static_assert(ListArgument::kByUser == kRankUserConversion);
    if (c.rank == kRankIncompat) return {Taken::No, ListArgument::kByUser};
    // The order of two conversions of numbers is one of single arguments.
    return {Taken::Yes, c.rank == kRankConversion + kSubConvFloatingOtherRank
                            ? kRankConversion : std::min(c.rank, kRankUserConversion)};
}

// See overload.h.
bool list_provably_unconvertible(const Node& list, const Node& param, SymbolTable& st,
                                 const Scope* scope, const Scope* param_scope, bool ill_formed) {
    if (list.kind != NodeKind::InitList || tree_has_dependent_name_ref(list)
        || tree_has_dependent_name_ref(param)) return false;
    const ListConversion c = list_conversion(list, param, st, scope, param_scope, st.instance_registry());
    return c.known && (ill_formed ? c.error || c.rank == kRankIncompat : !c.error && c.rank == kRankIncompat);
}

// See overload.h.
const char* list_initialization_error(const Node& list, const Declaration& cls, SymbolTable& st,
                                      const Scope* scope) {
    if (list.kind != NodeKind::InitList || tree_has_dependent_name_ref(list)
        || semantics::is_aggregate_class(&cls)) return nullptr;
    const std::vector<const Declaration*> ctors = class_constructor_candidates(cls, &st);
    if (std::any_of(ctors.begin(), ctors.end(), [&](const Declaration* c) {
            return c->is_template || c->associated_constraints() || c->owning_scope != cls.introduced_scope;
        })) return nullptr;
    Node type;
    type.kind = NodeKind::NameRef;
    type.text = cls.name;
    type.resolved_decl = &cls;
    const ListConversion made = list_conversion(list, type, st, scope, cls.owning_scope,
                                                st.instance_registry(), /*direct=*/true);
    if (!made.known) return nullptr;
    if (made.rank == kRankIncompat) return made.error ? nullptr : "no constructor takes the braced list";
    return made.error == kAmbiguousListCtor ? "the call of a constructor with the braced list is ambiguous" : nullptr;
}

// See overload.h.
ListTaker constructor_taking_list(const Node& list, const Declaration& cls, SymbolTable& st,
                                  const Scope* scope, bool nested) {
    using By = ListTaker::By;
    if (list.kind != NodeKind::InitList || tree_has_dependent_name_ref(list)) return {};
    const InstanceRegistry* const registry = st.instance_registry();
    Node type;
    type.kind = NodeKind::NameRef;
    type.text = cls.name;
    type.resolved_decl = &cls;
    const ListConversion made = nested ? ListConversion{}
        : list_conversion(list, type, st, scope, cls.owning_scope, registry);
    if (!made.known)
        return {!nested && !made.error && semantics::is_aggregate_class(&cls) ? By::Copy : By::Unknown};
    if (made.error && made.rank == kRankIncompat) return {};
    const bool makes_none = made.rank == kRankIncompat;
    ListTaker copy;
    copy.by_explicit = made.error == kExplicitListCtor;
    if (!makes_none && (!made.error || copy.by_explicit)) copy.by = By::Copy;
    if (semantics::is_aggregate_class(&cls)) return copy;
    // The reference of the copy constructor binds the one element itself where that is
    // a `T` ([dcl.init.list]/3.9): no list initializes an object.
    if (list.children.size() == 1 && list.children[0]) {
        const NodePtr element = infer_operand_type(*list.children[0], st, scope, registry);
        const Declaration* const of = element ? class_decl_for_type(*element, st, scope, registry) : nullptr;
        if (of && (of == &cls || is_derived_from(of, &cls))) return {};
    }
    bool complete = true;
    std::vector<const Declaration*> ctors = class_constructor_candidates(cls, &st, 0, &complete);
    if (!complete) return {};
    // The class a constructor takes a reference of the form `punct` to is `cls`.
    const auto refers_to_class = [&](const Declaration* c, PunctuatorId punct) {
        const Node* const p = c->is_template || !callable_with_one_arg(*c) ? nullptr : param_type_at(*c, 0);
        return p && p->kind == NodeKind::ReferenceType && p->punct_id == punct && !p->children.empty()
            && p->children[0] && class_decl_for_type(*p->children[0], st, c->owning_scope, registry) == &cls;
    };
    // The object made of the list is an rvalue: `T&&` takes it before `const T&`
    // ([over.ics.rank]/3.2.3).
    if (nested)
        ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* c) {
                        return refers_to_class(c, PunctuatorId::Amp) || refers_to_class(c, PunctuatorId::LogicalAnd);
                    }), ctors.end());
    else if (std::any_of(ctors.begin(), ctors.end(),
                    [&](const Declaration* c) { return refers_to_class(c, PunctuatorId::LogicalAnd); }))
        ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* c) {
                        return refers_to_class(c, PunctuatorId::Amp);
                    }), ctors.end());
    PickProbe probe;
    const PickResult pick = pick_best(ctors, {&list}, st, scope, nullptr, registry, &probe);
    if (probe.undecided || pick.template_decl) return {};
    const bool plain = std::none_of(ctors.begin(), ctors.end(), [&](const Declaration* c) {
        return c->is_template || c->associated_constraints() || c->owning_scope != cls.introduced_scope;
    });
    // The implicit copy and move constructors are no candidates here.
    if (!pick.concrete) {
        if (probe.ambiguous || probe.viable != 0)
            return {plain && (probe.ambiguous || probe.viable > 1) ? By::Ambiguous : By::Unknown};
        return makes_none ? ListTaker{plain ? By::None : By::Unknown} : copy;
    }
    if (refers_to_class(pick.concrete, PunctuatorId::Amp) || refers_to_class(pick.concrete, PunctuatorId::LogicalAnd))
        return pick.concrete->is_deleted ? ListTaker{} : copy;
    // Against these, a constructor is known to be better by a standard conversion, and one that takes a
    // `std::initializer_list` by any ([over.ics.rank]/3.1).
    const Node* const p = param_type_at(*pick.concrete, 0);
    const ListConversion c = p ? list_conversion(list, *p, st, scope, pick.concrete->owning_scope, registry)
                               : ListConversion{};
    if (!c.known || c.error || c.rank == kRankIncompat
        || (!makes_none && c.rank >= kRankUserConversion
            && !initializer_list_element(*p, st, pick.concrete->owning_scope, registry))) return {};
    return {By::Constructor, pick.concrete};
}

// See overload.h.
std::optional<bool> converting_constructor_takes(const Node& arg, const Node& param, SymbolTable& st,
                                                 const Scope* scope, const Scope* param_scope) {
    if (tree_has_dependent_name_ref(arg) || tree_has_dependent_name_ref(param)) return std::nullopt;
    const Node* target = &param;
    if (target->kind == NodeKind::ReferenceType && !target->children.empty() && target->children[0])
        target = target->children[0].get();
    const ListConversion c = copy_class_conversion(arg, *ast_helpers::peel_cv(target), st, scope,
                                                   param_scope, st.instance_registry());
    if (!c.known || c.error || (c.rank != kRankUserConversion && c.rank != kRankIncompat))
        return std::nullopt;
    if (c.rank == kRankUserConversion) return true;
    // Nothing is refused for an argument whose type is not read.
    const NodePtr type = infer_operand_type(arg, st, scope, st.instance_registry());
    return type && !tree_has_dependent_name_ref(*type) ? std::optional<bool>(false) : std::nullopt;
}

// See overload.h.
bool list_converts_to_class(const Node& list, const Node& param, SymbolTable& st,
                            const Scope* scope, const Scope* param_scope) {
    if (list.kind != NodeKind::InitList || tree_has_dependent_name_ref(list)
        || tree_has_dependent_name_ref(param)) return false;
    const ListConversion c = list_conversion(list, param, st, scope, param_scope, st.instance_registry());
    return c.known && !c.error && c.rank == kRankUserConversion;
}

// See overload.h.
bool qualification_rules_out(const Node& arg_type, const Node& param_type,
                             SymbolTable& st, const Scope* scope,
                             const Scope* param_scope) {
    // The type under the cv and the aliases of `t`; `cv` collects the cv.
    const auto bare = [&](const Node* t, const Scope* at, unsigned& cv) -> const Node* {
        cv = 0;
        for (int hop = 0; t && hop < 16; ++hop) {
            cv |= top_cv_quals(*t);
            const Node* next = peel_type_alias_chain(ast_helpers::peel_cv(t), st, at,
                                                     st.instance_registry());
            if (!next || next == t) return next;
            t = next;
        }
        return t;
    };
    const auto pointee = [](const Node* t) -> const Node* {
        return t && !t->children.empty()
                && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType
                    || t->kind == NodeKind::MemberPointerType)
            ? t->children[0].get() : nullptr;
    };
    if (!param_scope) param_scope = scope;
    unsigned ca = 0, cp = 0;
    const Node* a = &arg_type;
    if (a->kind == NodeKind::ReferenceType && !a->children.empty()) a = a->children[0].get();
    a = pointee(bare(a, scope, ca));
    const Node* p = pointee(bare(&param_type, param_scope, cp));
    bool const_so_far = true;
    for (int level = 0; a && p && level < 16; ++level) {
        a = bare(a, scope, ca);
        p = bare(p, param_scope, cp);
        if (!a || !p) return false;
        // The cv of an array is its element's ([basic.type.qualifier]/3).
        const bool arrays = a->kind == NodeKind::ArrayType && p->kind == NodeKind::ArrayType;
        while (a->kind == NodeKind::ArrayType && p->kind == NodeKind::ArrayType) {
            unsigned ea = 0, ep = 0;
            a = bare(pointee(a), scope, ea);
            p = bare(pointee(p), param_scope, ep);
            if (!a || !p) return false;
            ca |= ea;
            cp |= ep;
        }
        if ((ca & ~cp) != 0 || (ca != cp && !const_so_far)) return true;
        const_so_far = const_so_far && (cp & kCvConst) != 0;
        if (arrays || a->kind != p->kind) return false;
        a = pointee(a);
        p = pointee(p);
    }
    return false;
}

namespace overload_internal {
namespace {

// [dcl.init.list]/7 on TYPES, for `variant_fun_select`: does converting
// a NON-CONSTANT expression of type `from` to the arithmetic type `to`
// narrow? The argument of FUN is `std::forward<T>(t)`, never a constant
// expression, so every "except where the source is a constant
// expression" escape is closed. `from` is the decayed source type (an
// array or a function has become a pointer). Nullopt when a fact the
// rule needs does not fold (an enumeration's values). Only an
// arithmetic destination can narrow; every other pair answers false.
std::optional<bool> fun_conversion_narrows(const Node& from, const Node& to,
                                           SymbolTable& st,
                                           const Scope* from_scope,
                                           const Scope* to_scope) {
    const target::TargetInfo& ti = st.target_info();
    auto float_kind = [&](const Node& t, const Scope* sc)
            -> std::optional<target::FloatKind> {
        const Node* x = ast_helpers::peel_cv(peel_type_alias_chain(&t, st, sc, st.instance_registry()));
        x = ast_helpers::peel_cv(x);
        return x ? semantics::float_kind_of(*x, ti) : std::nullopt;
    };
    const std::optional<target::IntKind> d_int =
        semantics::resolved_int_kind(to, st, to_scope);
    const std::optional<target::FloatKind> d_fp =
        d_int ? std::nullopt : float_kind(to, to_scope);
    if (!d_int && !d_fp) return false;
    const Node* f = ast_helpers::peel_cv(peel_type_alias_chain(&from, st, from_scope, st.instance_registry()));
    f = ast_helpers::peel_cv(f);
    if (!f) return std::nullopt;
    // /7.5: a pointer or a pointer-to-member to bool.
    if (f->kind == NodeKind::PointerType || f->kind == NodeKind::MemberPointerType) {
        return d_int && *d_int == target::IntKind::Bool;
    }
    if (const std::optional<target::FloatKind> s_fp = float_kind(*f, from_scope)) {
        if (d_int) return true;                                   // /7.1
        // /7.2: to a floating type whose conversion rank is neither
        // greater than nor equal to the source's.
        if (semantics::equal_floating_conversion_rank(*s_fp, *d_fp, ti)) return false;
        const std::optional<target::FloatKind> wider =
            semantics::usual_arithmetic_float_kind(*s_fp, *d_fp, ti);
        return !wider || *wider != *d_fp;
    }
    if (const std::optional<target::IntKind> s_int =
            semantics::resolved_int_kind(*f, st, from_scope)) {
        if (d_fp) return true;                                    // /7.3
        return !semantics::int_kind_holds_all_of(*d_int, *s_int, ti);   // /7.4
    }
    if (const Declaration* ed = enum_decl_of_type_node(f, false, st, from_scope);
        ed && ed->ast_node && ed->ast_node->kind == NodeKind::EnumDecl) {
        // A scoped enumeration converts to no arithmetic type, so its
        // FUN is not viable in the first place; an unscoped one is an
        // integral source with the values of [dcl.enum]/8.
        if (ed->ast_node->keyword_id == KeywordId::Class
            || ed->ast_node->keyword_id == KeywordId::Struct) {
            return false;
        }
        if (d_fp) return true;                                    // /7.3
        const std::optional<bool> fits =
            semantics::enum_values_fit_resolved(*ed, *d_int, st);
        if (!fits) return std::nullopt;
        return !*fits;                                            // /7.4
    }
    return false;
}

}  // namespace
}  // namespace overload_internal

VariantFunSelection variant_fun_select(const Node& source,
                                       const std::vector<const Node*>& alternatives,
                                       SymbolTable& st, const Scope* scope) {
    VariantFunSelection out;
    // The argument `std::forward<T>(t)`: an lvalue of type U for
    // T = U&, an xvalue of type U for T = U or U&&.
    const Node* src = peel_type_alias_chain(&source, st, scope, st.instance_registry());
    refbind::Category cat = refbind::Category::XValue;
    if (src && src->kind == NodeKind::ReferenceType) {
        if (src->children.empty() || !src->children[0]) return out;
        if (src->punct_id == PunctuatorId::Amp) {
            cat = refbind::Category::LValue;
        } else if (src->punct_id != PunctuatorId::LogicalAnd) {
            return out;   // an unstamped reference is undefined (#1227)
        }
        src = src->children[0].get();
    }
    if (!src) return out;
    // The decayed source type, for the narrowing test: an array or a
    // function argument converts through its pointer.
    NodePtr decayed;
    const Node* src_core = ast_helpers::peel_cv(peel_type_alias_chain(src, st, scope, st.instance_registry()));
    if (src_core && src_core->kind == NodeKind::ArrayType && !src_core->children.empty()
        && src_core->children[0]) {
        decayed = std::make_unique<Node>();
        decayed->kind = NodeKind::PointerType;
        decayed->start_loc = src_core->start_loc;
        decayed->children.push_back(deep_copy(*src_core->children[0]));
    } else if (src_core && src_core->kind == NodeKind::FunctionType) {
        decayed = std::make_unique<Node>();
        decayed->kind = NodeKind::PointerType;
        decayed->start_loc = src_core->start_loc;
        decayed->children.push_back(deep_copy(*src_core));
    }
    const Node& narrowing_source = decayed ? *decayed : *src;
    const bool src_const = (top_cv_quals(*src) & kCvConst) != 0;
    // The conversion functions and constructors of a class that has no instance yet are not known.
    if (!semantics::in_final_fold()) {
        bool waits = request_parameter_class(*src, scope, st);
        for (const Node* alt : alternatives)
            waits |= alt && !types_equal(*src, *alt) && request_parameter_class(*alt, scope, st);
        if (waits) return out;
    }

    // One viable FUN(T_i): its implicit conversion sequence, read the way
    // `pick_best` reads a by-value parameter's.
    struct Fun {
        std::size_t index = 0;
        int rank = kRankIncompat;
        const Declaration* conversion = nullptr;
        int second_rank = kRankIncompat;
        NodePtr result_type;
        std::string specialization;
        const Declaration* target_class = nullptr;
    };
    std::vector<Fun> viable;
    for (std::size_t i = 0; i < alternatives.size(); ++i) {
        const Node* alt = alternatives[i];
        if (!alt) return out;
        Fun fun;
        fun.index = i;
        fun.rank = argument_standard_rank(*src, *alt, cat, st, scope, scope);
        if (fun.rank == kRankIncompat || fun.rank >= kRankEllipsis) continue;
        // The source of the narrowing question: the argument itself, or —
        // after a conversion FUNCTION — the type it returns (the
        // second standard conversion sequence is what can narrow).
        const Node* narrow_from = &narrowing_source;
        // A closure converts to the pointer to its function, and that to `bool`.
        const NodePtr of_closure = fun.rank >= kRankUserConversion
            ? closure_pointer_type(*src, *src, st, scope, st.instance_registry()) : nullptr;
        if (fun.rank >= kRankUserConversion) {
            const Declaration* from = refbind::class_of(*src, st, scope);
            const Declaration* to = refbind::class_of(*alt, st, scope);
            fun.target_class = to;
            (void)user_conversion_exists(*src, from, *alt, to, st, scope,
                cat == refbind::Category::LValue, src_const,
                /*to_lvalue_ref=*/false, /*allow_explicit=*/false,
                &fun.conversion, /*ranking=*/false, &fun.second_rank,
                &fun.result_type, &fun.specialization);
            const bool via_function = fun.conversion && fun.conversion->ast_node
                && fun.conversion->ast_node->kind != NodeKind::CtorDef
                && fun.conversion->ast_node->kind != NodeKind::CtorDecl;
            if (via_function) {
                if (!fun.result_type) {
                    // A conversion function whose result type nothing
                    // spelled: its narrowing is not known.
                    return out;
                }
                narrow_from = refbind::peel_ref_and_cv(fun.result_type.get());
                if (!narrow_from) return out;
            } else {
                narrow_from = of_closure.get();   // null for a constructor: never narrowing
            }
        }
        if (narrow_from) {
            const std::optional<bool> narrows =
                fun_conversion_narrows(*narrow_from, *alt, st, scope, scope);
            if (!narrows) return out;
            if (*narrows) continue;   // "not considered" ([variant.ctor]/14)
        }
        viable.push_back(std::move(fun));
    }
    // [over.match.best]: one argument, so FUN(T_a) is better than
    // FUN(T_b) exactly when its conversion sequence is better
    // ([over.ics.rank]). -1: a better, 1: b better, 0: indistinguishable.
    const auto compare = [&](const Fun& a, const Fun& b) {
        int x = a.rank, y = b.rank;
        if (x >= kRankUserConversion && y >= kRankUserConversion) {
            // /3.3: two user-defined conversion sequences compare only
            // when they use the same conversion function or constructor;
            // then by their second standard conversion sequences.
            if (!a.conversion || !b.conversion || a.conversion != b.conversion
                || a.specialization != b.specialization) {
                return 0;
            }
            const Node* result = a.result_type ? refbind::peel_ref_and_cv(a.result_type.get())
                                               : nullptr;
            const bool numeric = result && (result->kind == NodeKind::BuiltinType
                || enum_decl_of_type_node(result, true, st, scope));
            x = numeric && a.second_rank >= kRankPromotion
                ? (a.second_rank / 10) * 10 : a.second_rank;
            y = numeric && b.second_rank >= kRankPromotion
                ? (b.second_rank / 10) * 10 : b.second_rank;
            if (a.target_class && b.target_class && a.target_class != b.target_class) {
                if (semantics::derived_to_base_convertible(a.target_class, b.target_class)) return -1;
                if (semantics::derived_to_base_convertible(b.target_class, a.target_class)) return 1;
            }
        }
        return x == y ? 0 : (x < y ? -1 : 1);
    };
    out.kind = VariantFunSelection::Kind::None;
    for (std::size_t a = 0; a < viable.size(); ++a) {
        bool best = true;
        for (std::size_t b = 0; b < viable.size() && best; ++b) {
            if (a != b && compare(viable[a], viable[b]) >= 0) best = false;
        }
        if (best) {
            out.kind = VariantFunSelection::Kind::Selected;
            out.index = viable[a].index;
            return out;
        }
    }
    if (!viable.empty()) out.kind = VariantFunSelection::Kind::Ambiguous;
    return out;
}

const char* braced_argument_initialization_error(
    const Node& argument, const Node& target, SymbolTable& st,
    const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry) {
    if (argument.kind != NodeKind::InitList) return nullptr;
    const ListConversion seq = list_conversion(argument, target, st, scope,
                                               target_scope, registry);
    return seq.known ? seq.error : nullptr;
}

const char* array_initialization_error(const Node& argument, const Node& target,
    SymbolTable& st, const Scope* scope) {
    const Node* core = list_type_core(&target, st, scope, st.instance_registry());
    if (!core || core->kind != NodeKind::ArrayType) return nullptr;
    if (const Node* const text = ast_helpers::peel_parens(&argument); text && text->kind == NodeKind::StringLit) {
        if (ast_helpers::peel_cv(&target)->kind == NodeKind::ReferenceType) return nullptr;   // bound, not initialized
        const ListConversion whole = string_initializes(*text, *core, st, scope, st.instance_registry());
        return whole.known && whole.rank == kRankIncompat
            ? "the string literal is too long for the array, or its characters are of another type" : nullptr;
    }
    if (argument.kind != NodeKind::InitList) return nullptr;
    const ListConversion seq = list_conversion(argument, target, st, scope, scope, st.instance_registry());
    if (!seq.known) return nullptr;
    // The copies of an array's elements are judged one by one, each at its own place.
    if (seq.error == kDeletedElementCopy) return nullptr;
    if (seq.error) return seq.error;
    return seq.rank == kRankIncompat ? "array element cannot be initialized from its initializer list" : nullptr;
}

// Contract in validate_aggregate_init.h.
const char* explicit_list_constructor_error(const Node& list, const Node& target, bool returned,
                                            SymbolTable& st, const Scope* scope) {
    if (list.kind != NodeKind::InitList) return nullptr;
    const bool copy = returned || list.punct_id == PunctuatorId::Assign;
    const ListConversion seq = list_conversion(list, target, st, scope, scope,
                                               st.instance_registry(), /*direct=*/!copy);
    return seq.known && seq.error == kExplicitListCtor
        ? "the chosen constructor is explicit in copy-list-initialization" : nullptr;
}

bool is_initializer_list(const Node& type, SymbolTable& st, const Scope* scope) {
    return initializer_list_element(type, st, scope, st.instance_registry()) != nullptr;
}

// List narrowing is checked after overload selection. In an unevaluated
// immediate context it invalidates the expression, rather than selecting
// a worse overload which happens to avoid the narrowing conversion.
const char* call_braced_initialization_error(SymbolTable& st,
                                             const Node& call, Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]) return nullptr;
    const Node& args = *call.children[1];
    if (args.kind == NodeKind::InitList) {
        // `T{…}` creates an object of the type itself.
        const Node& type = *call.children[0];
        const Declaration* named = type.resolved_decl;
        // `const int`, `const double&`, `int*` are what a template parameter stands for.
        const bool spelled = type.kind == NodeKind::QualifiedType || type.kind == NodeKind::ReferenceType
            || type.kind == NodeKind::PointerType || type.kind == NodeKind::MemberPointerType
            || type.kind == NodeKind::ArrayType;
        if (type.kind != NodeKind::BuiltinType && type.kind != NodeKind::TemplateId && !spelled
            && !(named && named->kind == DeclKind::Type && !named->is_template)) return nullptr;
        UnevaluatedOperandScope unevaluated(scope);
        // `X{X()}` is the object that `X()` makes ([dcl.init.list]/3.2, CWG2311).
        bool prvalue = false;
        if (args.children.size() == 1 && args.children[0] && type.kind != NodeKind::BuiltinType) {
            const NodePtr from = probed_operand_type(*args.children[0], st, scope, &prvalue);
            const Declaration* const cls = from && prvalue
                ? class_decl_for_type(*unwrap_type_for_probe(from.get()), st, scope, st.instance_registry()) : nullptr;
            if (cls && cls == class_decl_for_type(type, st, scope, st.instance_registry())) return nullptr;
        }
        const ListConversion made = list_conversion(args, type, st, scope, scope,
                                                    st.instance_registry(), /*direct=*/true);
        // g++ and clang++ take an explicit constructor for the object that `const X&{1}` binds to.
        if (made.known && made.error && !(type.kind == NodeKind::ReferenceType && made.error == kExplicitListCtor))
            return made.error;
        return construction_provably_ill_formed(st, call, scope)
            ? kNoConstructorForList : nullptr;
    }
    bool has_braces = false;
    for (const auto& arg : args.children)
        has_braces |= arg && arg->kind == NodeKind::InitList;
    if (!has_braces) return nullptr;
    const Node& callee = *call.children[0];
    UnevaluatedOperandScope unevaluated(scope);
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, args, nullptr, cc)
        || cc.went_callable_object || cc.res.is_ambiguous) return nullptr;
    PickProbe probe;
    ObjectArg object;
    const bool object_known = implicit_this_object(cc, scope, object);
    PickResult pick = pick_best(cc.functions, cc.args_v, st, scope,
        explicit_template_args_of(callee), nullptr, &probe, object_known ? &object : nullptr);
    const Declaration* winner = pick.template_decl ? pick.template_decl : pick.concrete;
    if (probe.undecided || probe.ambiguous) return nullptr;
    if (!winner) return probe.arity_matches > 0 && probe.viable == 0
        ? "no viable conversion for braced argument" : nullptr;
    for (std::size_t i = 0; i < cc.args_v.size(); ++i) {
        if (cc.args_v[i]->kind != NodeKind::InitList) continue;
        const Node* type = param_type_at(*winner, i);
        if (!type) continue;
        NodePtr owned;
        if (pick.template_decl) {
            auto sub = substitute(*type, pick.template_mapping,
                                  pick.template_pack_mapping, st.target_info());
            if (!sub.ok || !sub.tree) continue;
            owned = std::move(sub.tree);
            type = owned.get();
        }
        if (const char* error = braced_argument_initialization_error(
                *cc.args_v[i], *type, st, scope, winner->owning_scope,
                st.instance_registry())) return error;
    }
    return nullptr;
}

// Do two converting constructors of `cls` tie for `arg` of the type `at`, which is no class
// ([over.match.copy], [over.best.ics.general]/10)? `S(int)` and `S(long)` for a `double`.
static bool converting_constructors_tie(const Declaration& cls, const Node& arg, const NodePtr& at, SymbolTable& st,
                                        const Scope* scope) {
    std::vector<const Declaration*> converting;
    for (const Declaration* c : class_constructor_candidates(cls, &st)) {
        if (!c) return false;
        if (c->is_explicit || param_count(*c) == 0
            || (!c->is_template && merged_param_count_min(st, *c, {}) >= 2)) continue;
        // One that copies takes no other class by a user-defined conversion (/4).
        const Node* const first = param_type_at(*c, 0);
        if (first && !c->is_template
            && class_decl_for_type(strip_cv_ref(*first), st, c->owning_scope, st.instance_registry()) == &cls) continue;
        // An inherited one is no better than the class's own ([over.match.best.general]/2.7).
        if (!converting.empty() && converting[0]->owning_scope != c->owning_scope) return false;
        converting.push_back(c);
    }
    if (converting.size() < 2) return false;
    std::vector<NodePtr> types;
    types.push_back(deep_copy(*at));
    return call_ties(st, converting, nullptr, {&arg}, types, scope, [&](const Declaration* c) {
        return candidate_substitution_fails(st, c, {&arg}, scope)
            || candidate_refused_by_proof(st, c, {&arg}, types, converting, scope); });
}

// Do two conversion functions of the class of `arg`, whose type is `type`, tie for the parameter?
bool conversion_is_ambiguous(const Node& arg, const Node& type, const Node& param, SymbolTable& st,
                             const Scope* scope, const Scope* param_scope) {
    const auto cat = arg_category(arg, &type, st, scope);
    if (arg.kind == NodeKind::InitList || cat == refbind::Category::Unknown) return false;
    const Declaration* const from = class_decl_for_type(type, st, scope, st.instance_registry());
    if (!from || !from->introduced_scope
        || class_has_no_conversion_function(*from, 0, &st, st.instance_registry())) return false;
    const Node* const to = peel_type_alias_chain(&param, st, param_scope, st.instance_registry());
    if (!to) return false;
    const Declaration* const target = class_decl_for_type(*to, st, param_scope, st.instance_registry());
    // An object of the class itself, or of a derived one, is not converted ([over.best.ics.general]/7, [dcl.init.ref]/5).
    if (target && (target == from || converts_to_base(from, target, st))) return false;
    const ProbeRefShape shape = probe_ref_shape(*to);
    bool tie = false;
    (void)select_user_conversion(type, from, *to, target, st,
        scope, cat == refbind::Category::LValue, (top_cv_quals(type) & kCvConst) != 0,
        shape.is_ref && !shape.is_const && !shape.is_rvalue_ref, false, nullptr, false, nullptr, nullptr, nullptr,
        nullptr, nullptr, &tie);
    return tie;
}

const char* implicit_conversion_access_error(const Node& argument, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope, bool* deleted_constructor, NodePtr* result,
    bool* none) {
    if (argument.kind == NodeKind::InitList) return nullptr;
    NodePtr source = infer_operand_type(argument, st, scope, st.instance_registry());
    if (!source) return nullptr;
    const Node* to_type = peel_type_alias_chain(&target, st, target_scope, st.instance_registry());
    if (!to_type) return nullptr;
    const Declaration* from = class_decl_for_type(*source, st, scope, st.instance_registry());
    const Declaration* to = class_decl_for_type(*to_type, st, target_scope, st.instance_registry());
    if (!to && !from) return nullptr;
    const Declaration* selected = nullptr;
    const ProbeRefShape ps = probe_ref_shape(*to_type);
    const auto cat = arg_category(argument, source.get(), st, scope);
    if (cat == refbind::Category::Unknown) return nullptr;
    if (!ps.is_ref && cat == refbind::Category::PRValue && from && from == to)
        return nullptr; // guaranteed copy elision, [class.copy.elision]
    // Direct reference binding invokes no copy/move constructor. Access is
    // checked only for the user conversion actually needed by the argument.
    const Node* reference = ast_helpers::peel_cv(to_type);
    if (ps.is_ref && reference && reference->kind == NodeKind::ReferenceType
        && !reference->children.empty() && reference->children[0]) {
        const refbind::Result binding = refbind::ref_binding(*source, top_cv_quals(*source),
            cat, *reference, st, scope, target_scope, false);
        if (binding.verdict == refbind::Verdict::Direct) return nullptr;
    }
    const Declaration* refused = nullptr;
    bool tie = false;
    (void)select_user_conversion(*source, from, *to_type, to, st, scope,
        cat == refbind::Category::LValue, (top_cv_quals(*source) & kCvConst) != 0,
        ps.is_ref && !ps.is_const && !ps.is_rvalue_ref, false, &selected, false, nullptr, result, nullptr, nullptr,
        &refused, &tie, none);
    if (tie) return "implicit conversion is ambiguous";
    if (result && (!selected || selected->is_constexpr)) result->reset();
    if (!selected && decl_is_deleted(refused)) {
        const NodeKind kind = refused->ast_node ? refused->ast_node->kind : NodeKind::FuncDecl;
        if (deleted_constructor) *deleted_constructor = kind == NodeKind::CtorDecl || kind == NodeKind::CtorDef;
        return "selected implicit conversion is deleted";
    }
    if (!selected && !refused && !from && to && converting_constructors_tie(*to, argument, source, st, scope))
        return "implicit conversion is ambiguous";
    if (!selected) selected = refused;
    return selected && selected_conversion_provably_inaccessible(*selected, scope, from)
        ? "selected implicit conversion is inaccessible" : nullptr;
}
