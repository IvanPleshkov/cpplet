// Overload resolution: constructor templates, and the answers of `is_constructible`, `is_assignable` and
// their nothrow and trivial forms (`probe_construct`, `probe_assign`).
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"

static std::optional<bool> initialization_nothrow(const Node& to, const Scope* to_scope,
                                                  const std::vector<const Node*>& values, SymbolTable& st,
                                                  const Scope* scope, bool copy_init, bool* waits = nullptr);

namespace overload_internal {

// `V(2.5)`, `static_cast<V>(e)`, `new V(e)` and `V{e}` choose their constructor in the lowering, where no
// class is made any more: the constraints of a constructor template, and its default template arguments,
// are asked here, for the classes that they name ([temp.constr.atomic]/3, `requires { G<T>::f(); }`).
void ask_constructor_constraints(SymbolTable& st, const Node& node, const Scope* scope) {
    const bool is_new = node.kind == NodeKind::NewExpr;
    if (!is_new && node.kind != NodeKind::CallExpr && node.kind != NodeKind::CastExpr
        && node.kind != NodeKind::NamedCast) return;
    const std::size_t at = is_new && node.is_pack ? 1 : 0;
    if (node.children.size() < at + 2 || !node.children[at] || !node.children[at + 1]) return;
    const Node& type = *node.children[at];
    if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName && type.kind != NodeKind::TemplateId) return;
    const Declaration* const cls = class_decl_for_type(type, st, scope, st.instance_registry());
    if (!cls || cls->is_template || cls->template_decl_node || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
        || (!cls->name.empty() && type.resolved_decl && type.resolved_decl->kind == DeclKind::Function
            && type.resolved_decl->owning_scope != cls->introduced_scope)) return;
    const Node& init = *node.children[at + 1];
    std::vector<const Node*> args;
    if (init.kind == NodeKind::ArgList || init.kind == NodeKind::InitList || init.kind == NodeKind::Block) {
        for (const NodePtr& a : init.children) if (a) args.push_back(a.get());
    } else {
        args.push_back(&init);
    }
    if (args.empty() || std::any_of(args.begin(), args.end(), [](const Node* a) { return tree_has_dependent_name_ref(*a); })) return;
    for (const Declaration* c : class_constructor_candidates(*cls, &st)) {
        if (!c || !c->is_template || !c->template_decl_node) continue;
        const Node* const params = !c->template_decl_node->children.empty() ? c->template_decl_node->children[0].get() : nullptr;
        const bool defaults = params && std::any_of(params->children.begin(), params->children.end(), [](const NodePtr& p) {
            return p && ast_helpers::template_param_default(*p); });
        if (c->associated_constraints() || defaults) (void)candidate_substitution_fails(st, c, args, scope);
    }
}

// CB-170 — instantiate a member-template CONSTRUCTOR during the
// semantics phase when a variable is direct-/brace-/copy-initialised
// from a class with such a ctor (`A a(42)` where `A` has
// `template<class T> A(T)`). The IR layer already does this lazily via
// `try_instantiate_ctor_template`, but that runs AFTER the final
// `instantiate_all`, so the substituted ctor body's nested template
// references (`p_(new H<T>(v))` → `new H<int>`) never get their own
// `H<int>` instantiated + IR-collected. Doing it here puts the ctor
// instance in the registry before `instantiate_all#chain`, whose
// body-scan then materialises `H<int>` like the non-ctor member-
// template path already does. Idempotent: the IR layer's later
// `instantiate_on_demand` for the same ctor hits the registry cache.
void maybe_instantiate_template_ctor(SymbolTable& st,
                                     InstanceRegistry& registry,
                                     Diagnostics& diagnostics,
                                     Node& var_decl, Scope* scope) {
    if (var_decl.children.size() < 3) return;
    const Node* type_n = var_decl.children[0].get();
    const Node* init_n = var_decl.children[2].get();
    if (!type_n || !init_n) return;

    // Gather the ctor-call argument nodes from the init shape.
    std::vector<const Node*> args;
    // #856 — COPY-initialization (`C<...> v = expr;`) parks the
    // initializer as a bare expression in the VarDecl's third slot, not
    // in a ParenGroup/ParenExpr/InitList. It selects a converting
    // constructor exactly like the direct-init forms below, so it has
    // to seed the registry too; `std::function<int(int)> f = dbl;` is
    // the shape that made this visible. Guarded further down: a
    // same-class initializer is copy/move construction, never a
    // converting ctor template, and must NOT seed a bogus instance.
    bool copy_init = false;
    if (init_n->kind == NodeKind::ParenGroup
        && !init_n->children.empty()
        && init_n->children[0]
        && init_n->children[0]->kind == NodeKind::ArgList) {
        for (const auto& c : init_n->children[0]->children) {
            if (c) args.push_back(c.get());
        }
    } else if (init_n->kind == NodeKind::ParenExpr
               || init_n->kind == NodeKind::InitList) {
        for (const auto& c : init_n->children) {
            if (c) args.push_back(c.get());
        }
    } else if (var_decl.kind == NodeKind::VarDecl) {
        copy_init = true;
        args.push_back(init_n);
    } else {
        return;
    }
    if (args.empty()) return;

    // #716 — `V<int, double> v(2.5)` spells its type as a TemplateId,
    // which ordinary lookup can't follow. Route it to the materialised
    // instance instead: the instance's class body already has the
    // enclosing template's params substituted, so deducing the ctor
    // template's own params against it yields a fully concrete ctor
    // instance. Without this the ctor template of a CLASS TEMPLATE was
    // never instantiated and its body ran with the dependent `T` still
    // in place.
    // c6f7 — an alias is not a type ([dcl.typedef]/2): `std::string
    // s(b, e);` names `basic_string<char>` through `using string =
    // …`, and the TemplateId route above is the one that reaches the
    // materialised instance. Peeled with the alias chase `infer_type`
    // uses; a non-alias is returned unchanged.
    if (type_n->kind != NodeKind::TemplateId) {
        if (const Node* un =
                peel_type_alias_chain(type_n, st, scope, &registry)) {
            if (un->kind == NodeKind::TemplateId) type_n = un;
        }
    }
    const Declaration* cls_decl =
        type_n->kind == NodeKind::TemplateId
            ? resolve_templateid_instance(*type_n, st.target_info())
            : resolve_class_decl(*type_n, st, scope);
    if (!cls_decl || cls_decl->kind != DeclKind::Type
        || !cls_decl->ast_node
        || cls_decl->ast_node->kind != NodeKind::ClassDecl) {
        return;
    }
    // #856 — copy-init from the SAME class type is copy/move
    // construction; the converting ctor template is not a viable
    // candidate, and seeding `C<T>::C<C<T>>` would materialise a body
    // the program never calls (for `std::function` that is a whole
    // `__fn_holder<R, function<R(Args...)>, Args...>` class). Peel
    // cv/reference off the initializer's inferred type and bail when it
    // names this very instance.
    if (copy_init) {
        if (NodePtr arg_ty = infer_type(*init_n, st, scope, &registry)) {
            const Node* bare = arg_ty.get();
            while (bare
                   && (bare->kind == NodeKind::ReferenceType
                       || bare->kind == NodeKind::QualifiedType)
                   && !bare->children.empty() && bare->children[0]) {
                bare = bare->children[0].get();
            }
            if (bare) {
                const Declaration* arg_cls =
                    bare->kind == NodeKind::TemplateId
                        ? resolve_templateid_instance(*bare, st.target_info())
                        : resolve_class_decl(*bare, st, scope);
                if (arg_cls == cls_decl) return;
            }
        }
    }

    const Node* class_body = nullptr;
    for (const auto& c : cls_decl->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return;

    // Synthesise an ArgList for deduction.
    Node arg_list;
    arg_list.kind = NodeKind::ArgList;
    for (const Node* a : args) arg_list.children.push_back(deep_copy(*a));

    auto ctor_arity = [](const Node& ctor) -> std::size_t {
        if (ctor.children.size() < 2 || !ctor.children[1]
            || ctor.children[1]->kind != NodeKind::ParamList) return SIZE_MAX;
        std::size_t n = 0;
        for (const auto& c : ctor.children[1]->children) {
            if (c && c->kind == NodeKind::ParamDecl) ++n;
        }
        return n;
    };

    for (const auto& member : class_body->children) {
        if (!member || member->kind != NodeKind::TemplateDecl || is_constructor_specialization(*member)) continue;
        const Node* wrapped = nullptr;
        for (const auto& tc : member->children) {
            if (!tc) continue;
            if (tc->kind == NodeKind::CtorDef
                || tc->kind == NodeKind::CtorDecl) { wrapped = tc.get(); break; }
            if (tc->kind == NodeKind::DeclModifierList) {
                for (const auto& mc : tc->children) {
                    if (mc && (mc->kind == NodeKind::CtorDef
                                || mc->kind == NodeKind::CtorDecl)) {
                        wrapped = mc.get(); break;
                    }
                }
                if (wrapped) break;
            }
        }
        if (!wrapped) continue;
        // Conservative: only when the call's arg count fits the
        // ctor's explicit-param arity. Avoids fighting variadic shapes
        // here — the IR picker handles those at the real call site;
        // this hook only needs to seed the registry so the body-scan
        // runs.
        //
        // c6f7 — a TRAILING DEFAULTED parameter is part of that
        // arity window ([dcl.fct.default]/1: the call may omit it), so
        // the std container shape `template<class It> C(It first, It
        // last, const Alloc& a = Alloc())` called as `C c(b, e)` is
        // seeded like the exact-arity one. It used to be skipped, the
        // ctor instance was first materialised by the IR layer's lazy
        // `try_instantiate_ctor_template` — after the last
        // `resolve_auto_types` — and every `auto it = first;` in its
        // body stayed `auto`. The defaulted slots take no part in
        // deduction ([temp.deduct.call]/1 deduces from the ARGUMENTS
        // given), which is what `deduce_template_args` below sees.
        const std::size_t full_arity = ctor_arity(*wrapped);
        if (full_arity == SIZE_MAX) continue;
        std::size_t min_arity = full_arity;
        {
            const Node& pl = *wrapped->children[1];
            for (std::size_t i = pl.children.size(); i-- > 0;) {
                const Node* p = pl.children[i].get();
                if (!p || p->kind != NodeKind::ParamDecl) continue;
                const bool defaulted =
                    p->children.size() >= 3 && p->children[2];
                if (!defaulted || p->is_pack) break;
                --min_arity;
            }
        }
        if (args.size() < min_arity || args.size() > full_arity) continue;

        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
        if (!deduce_template_args(*member, arg_list, st, scope,
                                   mapping, pack_mapping, storage)) {
            continue;
        }
        // c6f7 r2 — [class.copy.ctor]/5: "A member function template is
        // never instantiated to produce such a constructor signature" —
        // a first parameter of type cv X, by VALUE, with every other
        // parameter defaulted. `template<class F> function(F)` with
        // `F = function<…>` deduced from a copy `H h(other);` (an
        // alias-typed `std::function`, reached since the alias peel
        // above) is that signature: the copy ctor is the one called
        // ([over.match.best]/2.4 prefers the non-template anyway), and
        // seeding it filed a DEAD `__fn_holder<R, function<…>, Args…>`
        // class the program never constructs. The deduced binding is
        // read through the same alias chase and cv peel the caller
        // uses; a reference-typed binding (a forwarding `U&&` deduced
        // `X&`) is a different signature and is NOT skipped.
        if (args.size() == 1 && wrapped->children.size() >= 2
            && wrapped->children[1]) {
            const Node* first = nullptr;
            for (const auto& pc : wrapped->children[1]->children) {
                if (pc && pc->kind == NodeKind::ParamDecl) {
                    first = pc.get();
                    break;
                }
            }
            const Node* pt = first && !first->children.empty()
                                 ? first->children[0].get()
                                 : nullptr;
            while (pt && pt->kind == NodeKind::QualifiedType
                   && !pt->children.empty()) {
                pt = pt->children[0].get();
            }
            const Node* bound = nullptr;
            if (pt && pt->kind == NodeKind::NameRef && !first->is_pack) {
                auto it = mapping.find(pt->text);
                if (it != mapping.end()) bound = it->second;
            }
            if (bound) {
                if (const Node* un = peel_type_alias_chain(
                        bound, st, scope, &registry)) {
                    bound = un;
                }
                while (bound && bound->kind == NodeKind::QualifiedType
                       && !bound->children.empty()) {
                    bound = bound->children[0].get();
                }
            }
            if (bound && bound->kind != NodeKind::ReferenceType) {
                const Declaration* bound_cls =
                    bound->kind == NodeKind::TemplateId
                        ? resolve_templateid_instance(*bound, st.target_info())
                        : resolve_class_decl(*bound, st, scope);
                if (bound_cls == cls_decl) continue;
            }
        }
        // #1201 — a request root: only ask for what can be filed.
        if (request_key_is_dependent(mapping, pack_mapping)) return;
        const Declaration* declared = nullptr;
        if (const Scope* const of_class = cls_decl->introduced_scope)
            for (const auto& entry : of_class->by_name)
                for (const Declaration* d : entry.second) if (d && d->template_decl_node == member.get()) declared = d;
        if (declared && ctor_template_member_type_refuses(*declared, args, st, scope, &registry)) continue;
        // The classes its requires-expressions name through `G<T>::` must be
        // there when the lowering ranks the constructors.
        if (const Node* head = template_head_constraint(*member); head && holds_requires_or_fold(*head))
            (void)evaluate_constraint(*head, mapping, pack_mapping, st, scope);
        instantiate_on_demand(*member, mapping, pack_mapping, cls_decl,
                               st, registry, diagnostics);
        return;
    }
}

// Yield the param-type slot at position `i` from a ctor/method
// Declaration. CtorDef/CtorDecl shape is `(NameRef, ParamList)` —
// ParamList sits at children[1], not children[2] like FuncDef.
// Returns null when the shape doesn't match or position is OOB.
const Node* ctor_param_type_at(const Declaration& decl, std::size_t i) {
    if (!decl.ast_node) return nullptr;
    const Node& d = *decl.ast_node;
    std::size_t pl_idx = SIZE_MAX;
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        if (d.children.size() >= 2) pl_idx = 1;
    } else if (d.kind == NodeKind::FuncDef
                || d.kind == NodeKind::FuncDecl) {
        if (d.children.size() >= 3) pl_idx = 2;
    }
    if (pl_idx == SIZE_MAX) return nullptr;
    const Node& pl = *d.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return nullptr;
    std::size_t cur = 0;
    for (const auto& c : pl.children) {
        if (!c || c->kind != NodeKind::ParamDecl) continue;
        if (cur == i) {
            if (c->children.empty()) return nullptr;
            return c->children[0].get();
        }
        ++cur;
    }
    return nullptr;
}

// Count user-declared ParamDecls on a ctor/method. Used to compare
// against the intrinsic's arg count without dragging in pack-expansion
// logic (constructibility probes don't pass parameter packs).
std::size_t ctor_param_count(const Declaration& decl) {
    if (!decl.ast_node) return 0;
    const Node& d = *decl.ast_node;
    std::size_t pl_idx = SIZE_MAX;
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        if (d.children.size() >= 2) pl_idx = 1;
    } else if (d.kind == NodeKind::FuncDef
                || d.kind == NodeKind::FuncDecl) {
        if (d.children.size() >= 3) pl_idx = 2;
    }
    if (pl_idx == SIZE_MAX) return 0;
    const Node& pl = *d.children[pl_idx];
    std::size_t n = 0;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::ParamDecl) ++n;
    }
    return n;
}

// Strip top-level reference wrappers (`T&` / `T&&`) and qualified
// (`const T`) — the constructibility / assignability probes work on
// the underlying type. Standard `is_constructible<T&, U>` etc. has
// subtler reference-bind rules that we approximate by treating `T&`
// as `T` here.
const Node* unwrap_type_for_probe(const Node* t) {
    int alias_hops = 0;
    while (t) {
        if (alias_hops < 16) {
            if (const Node* alias = value_category::alias_hop_through_pin(t)) {
                ++alias_hops;
                t = alias;
                continue;
            }
        }
        if (t->kind == NodeKind::ReferenceType
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::QualifiedType
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        // `std::nullptr_t` is `decltype(nullptr)` (std/cstddef): the
        // alias hop ends at that DecltypeExpr, which no probe arm reads
        // — terminate it at the `BuiltinType(Nullptr)` the type of a
        // `nullptr` is, as `alias_target_type` does (#1303).
        if (t->kind == NodeKind::DecltypeExpr && !t->children.empty()
            && t->children[0]
            && t->children[0]->kind == NodeKind::NullPtrLit) {
            return nullptr_t_builtin_node();
        }
        break;
    }
    return t;
}

// The class-BODY scope of a possibly-templated class Declaration: a
// class template's `introduced_scope` is its TemplateParams scope,
// with the members one level down (same descent as the member-lookup
// path above). Used by the deleted-member scan so `Box<int>` sees the
// ctors of `template<class T> struct Box`.
Scope* probe_class_body_scope(const Declaration& cls) {
    Scope* s = cls.introduced_scope;
    if (!s || s->kind != ScopeKind::TemplateParams) return s;
    for (Scope* c : s->children) {
        if (c && c->kind == ScopeKind::Class) return c;
    }
    return s;
}

namespace {

// Leaf identifier of a type-name shape (`ns::Box<int>` → `Box`).
// Used to recognise a copy/move parameter spelled with the injected
// class name: inside `template<class T> struct Box`, the copy ctor's
// parameter is `const Box&`, which does not conversion_rank against
// the `Box<int>` the trait was asked about.
std::string_view probe_leaf_name(const Node& t) {
    const Node* cur = &t;
    if (cur->kind == NodeKind::TemplateId && !cur->children.empty()) {
        cur = cur->children[0].get();
    }
    if (!cur) return {};
    if (cur->kind == NodeKind::QualifiedName) {
        std::string_view leaf;
        for (const auto& c : cur->children) {
            if (c && c->kind == NodeKind::NameRef) leaf = c->text;
        }
        return leaf;
    }
    if (cur->kind == NodeKind::NameRef) return cur->text;
    return {};
}

}  // namespace

// Resolve a type-name shape (NameRef / QualifiedName / TemplateId) to
// the Declaration of the class it names. Prefers the cached
// `Node::resolved_decl` from `mark_dependent_names` so we don't need
// a scope cursor here — the intrinsic-fold caller often invokes us
// with `scope == nullptr`. Falls back to ordinary lookup when the
// cache isn't populated.
const Declaration* probe_resolve_class_decl(const Node& name_node,
                                             SymbolTable& st,
                                             const Scope* scope) {
    if (const Declaration* instance = class_decl_for_type(
            name_node, st, scope ? scope : &st.root(), st.instance_registry()))
        return instance;
    const Node* target = &name_node;
    if (target->kind == NodeKind::TemplateId
        && !target->children.empty()) {
        target = target->children[0].get();
    }
    if (!target) return nullptr;
    // Phase-1 cache fast path.
    if (target->resolved_decl
        && target->resolved_decl->kind == DeclKind::Type) {
        return target->resolved_decl;
    }
    // #2898 — `G<int>::E`: the member of the materialised instance.
    if (qualified_name_has_template_id(*target)) {
        const Declaration* d = resolve_qname_member(*target, st, scope);
        return d && d->kind == DeclKind::Type ? d : nullptr;
    }
    std::vector<std::string_view> path;
    if (target->kind == NodeKind::NameRef) {
        path.push_back(target->text);
    } else if (target->kind == NodeKind::QualifiedName) {
        for (const auto& c : target->children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    if (!scope) return nullptr;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    if (res.candidates.size() != 1) return nullptr;
    const Declaration* d = res.candidates.front();
    if (d->kind != DeclKind::Type) return nullptr;
    return d;
}

namespace {

// True if `ctor` is "trivial enough" for the trivially-constructible
// answer: compiler-generated or defaulted where it is first declared.
// cpplet doesn't model "trivial" precisely; this gives a reasonable
// approximation that's monotone (a hand-written ctor body always
// reports non-trivial).
bool ctor_looks_trivial(const Declaration& decl) {
    if (!decl.ast_node) return true;
    const Node& d = *decl.ast_node;
    if (d.kind == NodeKind::CtorDef) {
        // Trivial only when defaulted (e.g. `T() = default;` — wraps
        // through CtorDecl path) or body Block has no children.
        // Plain `CtorDef` always carries a body block, so report
        // non-trivial.
        return false;
    }
    if (d.kind == NodeKind::CtorDecl) {
        // `T() = default;`; a constructor declared without it is
        // user-provided ([dcl.fct.def.default]/5).
        return d.is_defaulted;
    }
    if (d.kind == NodeKind::FuncDef) return false;
    return true;
}

// Deleted-candidate bookkeeping for the constructibility /
// assignability probes.
//
// [dcl.fct.def.delete]/2: a deleted function still takes part in
// overload resolution — it is only the *selection* of it that makes
// the program ill-formed. So a trait may neither skip a deleted
// candidate (that would report the runner-up and answer a wrong
// `true`) nor let one match answer `true`. Rank the whole candidate
// set instead and compare the best deleted score against the best
// usable one: lower score = better match, and a deleted candidate
// only decides when it beats every usable one outright (a tie means
// the usable candidate is at least as good — the move-only shape
// `T& operator=(T&&); T& operator=(const T&) = delete;` relies on
// this, since `unwrap_type_for_probe` erases the ref/cv difference
// the real tiebreak would use).
constexpr int kProbeNoMatch = 1 << 30;

// While the constructor or `operator=` of a base or a member is asked for the implicit exception
// specification of its class: g++ and clang++ read no default arguments there, although
// [except.spec]/7.2 names them. What is protected in `base` its derived class may call
// ([class.access.base]/5), which no trait may.
struct SubobjectAsked {
    static thread_local bool now;
    static thread_local const Declaration* base;
    const bool before = now;
    const Declaration* const base_before = base;
    explicit SubobjectAsked(bool asked, const Declaration* of = nullptr) {
        now = asked;
        base = of;
    }
    ~SubobjectAsked() {
        now = before;
        base = base_before;
    }
};
thread_local bool SubobjectAsked::now = false;
thread_local const Declaration* SubobjectAsked::base = nullptr;

}  // namespace

// #2959 — the traits' test definition / expression is checked "in a
// context unrelated to" the types ([meta.unary.prop]/9, [meta.rel]/5,
// `is_assignable`'s `declval<T>() = declval<U>()`): there a private or
// protected constructor or `operator=` — an inherited constructor
// carrying its base constructor's access ([namespace.udecl]/19, #2927) —
// is selected and then refused ([over.match]/3), exactly as a deleted
// one is. So the probes below rank such a candidate with the deleted
// ones: it decides the answer (false) only when it is the best match.
bool probe_inaccessible(const Declaration& d) {
    return d.access == Declaration::Access::Private
        || (d.access == Declaration::Access::Protected
            && !(SubobjectAsked::base && d.owning_scope == SubobjectAsked::base->introduced_scope));
}

// The argument expression a trait's type operand stands for
// ([meta.unary.prop]: `declval<U>()`): `(U&&)0`, so `U&` is an lvalue
// and `U` / `U&&` an xvalue, for the overload ranking of a probe.
NodePtr probe_argument_expression(const Node& type) {
    auto expression = std::make_unique<Node>();
    expression->kind = NodeKind::CastExpr;
    NodePtr value_type = deep_copy(type);
    if (value_type->kind != NodeKind::ReferenceType) {
        auto ref = std::make_unique<Node>();
        ref->kind = NodeKind::ReferenceType;
        ref->punct_id = PunctuatorId::LogicalAnd;
        ref->children.push_back(std::move(value_type));
        value_type = std::move(ref);
    }
    expression->children.push_back(std::move(value_type));
    auto zero = std::make_unique<Node>();
    zero->kind = NodeKind::IntegerLit;
    expression->children.push_back(std::move(zero));
    return expression;
}

namespace {

struct ProbeCandidates {
    int best_usable = kProbeNoMatch;
    int best_deleted = kProbeNoMatch;
    // #2425 — what a trivial / nothrow trait asks of the SELECTED
    // function ([meta.unary.prop]: "the assignment / variable definition
    // is known not to throw"), never of every viable one: `ok` and
    // `undecided` of the best usable candidate. A tie keeps the
    // non-template ([over.match.best]/2.4). Two of a kind are `tied`:
    // this score cannot break their tie (it has no [over.ics.rank]/3.2
    // reference rules, no implicit object parameter, no derived-to-base
    // distance), so `probe_selected_ok` asks the call's own ranker.
    bool best_ok = true;
    bool best_undecided = false;
    bool best_is_template = false;
    // Every candidate at `best_deleted` is a template: a deleted
    // NON-template wins a tie with a usable template ([over.match.best]/2.4).
    bool best_deleted_non_template = false;
    struct Tied {
        const Declaration* decl;   // null: an implicit special member
        bool ok;
        bool undecided;
    };
    std::vector<Tied> tied;
    // #2954 — the deleted candidates at `best_deleted` ([dcl.fct.def.
    // delete]/2: they take part in overload resolution). When that score
    // ties `best_usable`, `probe_selected_ok` ranks them WITH `tied`: a
    // deleted winner or an ambiguity selects nothing usable. Null entries
    // (an implicit special member) make the tie one `rank` cannot judge.
    std::vector<const Declaration*> tied_deleted;

    void add(int score, bool deleted, bool ok = true, bool undecided = false,
             bool is_template = false, const Declaration* decl = nullptr) {
        if (deleted) {
            if (score < best_deleted) {
                best_deleted = score;
                best_deleted_non_template = !is_template;
                tied_deleted.assign(1, decl);
            } else if (score == best_deleted) {
                if (!is_template) best_deleted_non_template = true;
                tied_deleted.push_back(decl);
            }
            return;
        }
        if (score < best_usable
            || (score == best_usable && best_is_template && !is_template)) {
            best_usable = score;
            best_ok = ok;
            best_undecided = undecided;
            best_is_template = is_template;
            tied.assign(1, Tied{decl, ok, undecided});
        } else if (score == best_usable && best_is_template == is_template) {
            best_ok = best_ok && ok;
            best_undecided = best_undecided || undecided;
            tied.push_back(Tied{decl, ok, undecided});
        }
    }
    bool has_usable() const { return best_usable != kProbeNoMatch; }
    bool none() const { return best_usable == kProbeNoMatch && best_deleted == kProbeNoMatch; }
    bool deleted_wins() const {
        if (best_deleted == kProbeNoMatch) return false;
        return best_deleted < best_usable
            || (best_deleted == best_usable && best_is_template
                && best_deleted_non_template);
    }
};

bool probe_assign(const Node& target_type, const Node& source_type, SymbolTable& st,
                  const Scope* scope, bool require_trivial, bool require_nothrow,
                  bool* undecided = nullptr, bool* by_implicit_of_base = nullptr);
bool implicit_copy_nothrow(const Declaration* cls, bool assignment, bool move,
                           SymbolTable& st, bool* undecided);

bool implicit_default_nothrow(const Declaration* cls, SymbolTable& st, bool* undecided,
                              const Declaration* initialized = nullptr);
const Node* member_initializer(const Node& field);
bool member_initializer_throws(const Declaration& member, SymbolTable& st, bool* waits);

}  // namespace

// #2955 — a copy / move constructor or assignment operator defaulted on
// its first declaration WITHOUT a noexcept-specifier: its exception
// specification is the implicit one ([except.spec]/7), never the
// "no specifier" reading of a user-provided function.
bool defaulted_without_exception_spec(const Node& fn) {
    return fn.is_defaulted && !fn.is_noexcept && !semantics::exception_spec_of(fn);
}

namespace {

// #2425 r2 — the trivial / nothrow answer of the candidate overload
// resolution SELECTS among `cands`' best. A tie whose candidates all
// answer alike needs no break. Otherwise `rank` — the call's own ranker,
// `pick_best`, over the tied declarations — breaks it: its winner
// answers; an ambiguity ([over.match.best]/3) means nothing is selected,
// so nothing is known not to throw. A tie `rank` cannot judge (an
// implicit special member in it, an argument it cannot type) keeps the
// rule the probe had before: some tied candidate answers.
struct ProbeTiePick {
    const Declaration* winner = nullptr;
    bool ambiguous = false;
};
//
// #2954 — the tie is ranked even when its candidates answer alike, and
// for the plain `__is_constructible` / `__is_assignable` too (every
// candidate `ok`): an AMBIGUOUS set ([over.match.best]/3) makes the
// variable definition / assignment the trait tests ill-formed, so the
// answer is false whatever the tied candidates would have said.
template <class Rank>
bool probe_selected_ok(const ProbeCandidates& cands, Rank&& rank, bool* undecided) {
    const auto& tied = cands.tied;
    bool alike = true;
    bool all_declared = true;
    for (const auto& e : tied) {
        if (e.ok != tied.front().ok || e.undecided != tied.front().undecided) alike = false;
        if (!e.decl) all_declared = false;
    }
    // A deleted candidate scored alike joins the ranking (`Del(long) =
    // delete` beside `Del(unsigned)` for an `int`: ambiguous, so the
    // definition is ill-formed — [over.match.best]/3, [dcl.fct.def.
    // delete]/2).
    const bool deleted_tie = cands.best_deleted == cands.best_usable
        && !cands.tied_deleted.empty();
    for (const Declaration* d : cands.tied_deleted) {
        if (deleted_tie && !d) all_declared = false;
    }
    const std::size_t ranked = tied.size() + (deleted_tie ? cands.tied_deleted.size() : 0);
    if (ranked > 1 && all_declared) {
        std::vector<const Declaration*> decls;
        for (const auto& e : tied) decls.push_back(e.decl);
        if (deleted_tie) {
            for (const Declaration* d : cands.tied_deleted) decls.push_back(d);
        }
        const ProbeTiePick pick = rank(decls);
        for (const auto& e : tied) {
            if (pick.winner && e.decl == pick.winner) {
                if (e.undecided && undecided) *undecided = true;
                return e.ok;
            }
        }
        if (pick.winner && pick.winner->is_deleted) return false;
        if (pick.ambiguous) return false;
    }
    if (tied.empty() || alike) {
        if (cands.best_undecided && undecided) *undecided = true;
        return cands.best_ok;
    }
    bool any_ok = false, any_undecided = false;
    for (const auto& e : tied) {
        any_ok = any_ok || e.ok;
        any_undecided = any_undecided || e.undecided;
    }
    if (!any_ok && any_undecided && undecided) *undecided = true;
    return any_ok;
}

// #2954 r3 — the class a class-shaped parameter type names, compared
// by IDENTITY: cv at every level and the pointer / reference structure
// must agree, and the leaves must resolve — each from its own
// declaration's scope — to ONE class. `B` written in `D(const B&)` and
// the injected-class-name `B` in `B(const B&)` are spelled from
// different scopes, so no spelling comparison can equate them.
//
// A class template's injected-class-name, read from inside the primary
// (`TB(const TB&)` in `template<class T> struct TB`), resolves to the
// primary; in a constructor `cls` inherits from a specialization of
// that template it denotes the specialization — the base of `cls`
// whose base-specifier names the primary ([temp.local]/1).
static const Declaration* injected_name_class(const Declaration* d, const Node& leaf,
                                              const Scope* scope, const Declaration& cls,
                                              SymbolTable& st) {
    if (!d || !d->template_decl_node) return d;
    if (leaf.kind != NodeKind::NameRef || !scope || scope->owning_decl != d) return d;
    const std::vector<const Declaration*> concrete =
        concrete_member_bases(&cls, st, st.instance_registry());
    if (concrete.size() != cls.bases.size()) return d;
    const Declaration* found = nullptr;
    for (std::size_t i = 0; i < concrete.size(); ++i)
        if (cls.bases[i] == d && concrete[i] && !concrete[i]->template_decl_node) {
            if (found && found != concrete[i]) return d;
            found = concrete[i];
        }
    return found ? found : d;
}

static bool param_types_same_class(const Node* a, const Scope* sa,
                                   const Node* b, const Scope* sb,
                                   const Declaration& cls, SymbolTable& st) {
    auto take_cv = [](const Node*& n, unsigned& cv) {
        while (n && n->kind == NodeKind::QualifiedType && n->children.size() == 1) {
            if (n->keyword_id == KeywordId::Const) cv |= 1u;
            else if (n->keyword_id == KeywordId::Volatile) cv |= 2u;
            else return false;
            n = n->children[0].get();
        }
        return n != nullptr;
    };
    for (int hop = 0; hop < 16; ++hop) {
        unsigned ca = 0, cb = 0;
        if (!take_cv(a, ca) || !take_cv(b, cb) || ca != cb) return false;
        const bool ia = a->kind == NodeKind::PointerType || a->kind == NodeKind::ReferenceType;
        const bool ib = b->kind == NodeKind::PointerType || b->kind == NodeKind::ReferenceType;
        if (ia || ib) {
            if (a->kind != b->kind || a->children.size() != 1 || b->children.size() != 1)
                return false;
            if (a->kind == NodeKind::ReferenceType && a->punct_id != b->punct_id) return false;
            a = a->children[0].get();
            b = b->children[0].get();
            continue;
        }
        const Declaration* da = injected_name_class(
            class_instance_for_type(*a, st, sa, st.instance_registry()), *a, sa, cls, st);
        const Declaration* db = injected_name_class(
            class_instance_for_type(*b, st, sb, st.instance_registry()), *b, sb, cls, st);
        return da && da == db && !da->template_decl_node;
    }
    return false;
}

// Is `p` the class `c` or one of its bases (transitively)?
static bool class_is_or_base_of(const Declaration* p, const Declaration* c, SymbolTable& st,
                                int depth = 0) {
    if (!p || !c || depth > 16) return false;
    if (p == c) return true;
    for (const Declaration* base : concrete_member_bases(c, st, st.instance_registry()))
        if (class_is_or_base_of(p, base, st, depth + 1)) return true;
    return false;
}

}  // namespace

// `S(const S&) requires C = default; S(const S&);`: where the clause holds, the constructor with it is better for every
// call than another one with the same parameters ([over.match.best.general]/2.6). An explicit one is no candidate
// everywhere, so it hides explicit ones only.
static void drop_outranked_constructors(std::vector<const Declaration*>& ctors, SymbolTable& st, const Scope* scope) {
    const auto params = [](const Declaration& d) -> const Node* {
        const Node* const n = d.ast_node;
        return !d.is_template && n && (n->kind == NodeKind::CtorDef || n->kind == NodeKind::CtorDecl) && n->children.size() > 1
            && n->children[1] && n->children[1]->kind == NodeKind::ParamList ? n->children[1].get() : nullptr;
    };
    const auto same = [&](const Node& a, const Node& b) {
        if (a.children.size() != b.children.size()) return false;
        for (std::size_t i = 0; i < a.children.size(); ++i) {
            const Node* const p = a.children[i].get();
            const Node* const q = b.children[i].get();
            if (!p || !q || p->kind != q->kind) return false;
            if (p->kind == NodeKind::ParamDecl
                && (p->children.empty() || q->children.empty() || !p->children[0] || !q->children[0]
                    || !types_equal_with_identity(*p->children[0], *q->children[0], st.target_info()))) return false;
        }
        return true;
    };
    std::vector<const Declaration*> outranked;
    for (const Declaration* const best : ctors) {
        const Node* const own = best && best->associated_constraints() ? params(*best) : nullptr;
        if (!own) continue;
        std::vector<const Declaration*> worse;
        for (const Declaration* const other : ctors)
            if (other && other != best && other->owning_scope == best->owning_scope && (!best->is_explicit || other->is_explicit))
                if (const Node* const theirs = params(*other); theirs && same(*own, *theirs)
                    && is_more_constrained(best->associated_constraints(), {}, {}, other->associated_constraints(), {}, {}, st,
                                           best->owning_scope)) worse.push_back(other);
        if (worse.empty()) continue;
        const ConstraintResult holds = evaluate_associated_constraints(best->associated_constraints(), {}, {}, st, scope);
        if (holds.satisfied && !holds.undecided) outranked.insert(outranked.end(), worse.begin(), worse.end());
    }
    if (outranked.empty()) return;
    ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* d) {
        return std::find(outranked.begin(), outranked.end(), d) != outranked.end(); }), ctors.end());
}

// #2954 r2 — [namespace.udecl]/14: a constructor a using-declarator
// inherits is hidden by a constructor of the class itself with the same
// parameter-type-list (top-level cv dropped, [dcl.fct]/5; an alias
// hopped through its own pin). Without this, `struct D : B { using
// B::B; D(int); }` ties `B(int)` and `D(int)` for an `int`, and the
// probe's ranker — which has no [over.match.best]/2.7 — reads the tie
// as an ambiguity. Only non-template pairs whose every parameter is
// PROVED the same type are dropped; anything else stays a candidate.
// r3: a class-typed parameter is proved the same by the class it
// resolves to (`param_types_same_class`), and [over.match.funcs]/9 is
// applied too: to a constructor template where `object`, the class of
// the one argument, is given.
void drop_inherited_ctors_hidden_by_own(std::vector<const Declaration*>& ctors,
                                        const Declaration& cls, SymbolTable& st,
                                        std::size_t arg_count, const Declaration* object) {
    const target::TargetInfo& ti = st.target_info();
    const Scope* body = cls.introduced_scope;
    if (body && body->kind == ScopeKind::TemplateParams)
        for (const Scope* child : body->children)
            if (child && child->kind == ScopeKind::Class) { body = child; break; }
    if (!body) return;
    auto plain_params = [](const Declaration& d) {
        const Node* n = d.ast_node;
        if (!n || (n->kind != NodeKind::CtorDef && n->kind != NodeKind::CtorDecl)
            || n->children.size() < 2 || !n->children[1]
            || n->children[1]->kind != NodeKind::ParamList) return false;
        for (const auto& p : n->children[1]->children)
            if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty())
                return false;
        return true;
    };
    auto same_list = [&](const Declaration& a, const Declaration& b) {
        const std::size_t n = ctor_param_count(a);
        if (n != ctor_param_count(b)) return false;
        for (std::size_t i = 0; i < n; ++i) {
            const Node* ta = ast_helpers::peel_cv(ctor_param_type_at(a, i));
            const Node* tb = ast_helpers::peel_cv(ctor_param_type_at(b, i));
            if (!ta || !tb) return false;
            if (!same_canonical_type(*ta, *tb, ti)
                && !builtin_param_types_same(ta, tb, ti).value_or(false)
                && !param_types_same_class(ta, a.owning_scope, tb, b.owning_scope, cls, st))
                return false;
        }
        return true;
    };
    // #2954 r3 — [over.match.funcs.general]/9: an inherited constructor
    // whose first parameter is "reference to cv P" is no candidate for a
    // ONE-argument initialization of the derived class when its own class
    // C is reference-related to P and P to the derived class
    // ([dcl.init.ref]/4: T1 is reference-related to T2 when it is T2 or a
    // base of it) — P is C, or derived from C and the derived class or one
    // of its bases: the inherited copy / move constructor above all. A
    // constructor from a BASE of C stays.
    auto excluded_one_argument = [&](const Declaration& d) {
        if (arg_count != 1 || !d.owning_scope || d.owning_scope->kind != ScopeKind::Class)
            return false;
        const Declaration* c = d.owning_scope->owning_decl;
        const Node* first = ctor_param_type_at(d, 0);
        first = ast_helpers::peel_cv(first);
        if (!c || !first || first->kind != NodeKind::ReferenceType || first->children.size() != 1)
            return false;
        const Node* referent = ast_helpers::peel_cv(first->children[0].get());
        if (!referent) return false;
        const Declaration* p = class_instance_for_type(*referent, st, d.owning_scope,
                                                       st.instance_registry());
        if (!p) return false;
        // The injected-class-name of a class template names C itself.
        if (p == c && p->template_decl_node)
            return referent->kind == NodeKind::NameRef;
        return !p->template_decl_node && !c->template_decl_node
            && class_is_or_base_of(c, p, st) && class_is_or_base_of(p, &cls, st);
    };
    // `T&&`, `T&` or `const T&` of a constructor template is a reference to the argument's class.
    const auto excluded_template = [&](const Declaration& d) {
        const Node* const first = object && arg_count == 1 && d.template_decl_node
            ? ast_helpers::peel_cv(ctor_param_type_at(d, 0)) : nullptr;
        const Node* const referent = first && first->kind == NodeKind::ReferenceType && first->children.size() == 1
            ? ast_helpers::peel_cv(first->children[0].get()) : nullptr;
        return referent && referent->kind == NodeKind::NameRef && is_template_parameter_of(d, referent->text)
            && class_is_or_base_of(constructor_inherited_from(d, cls), object, st) && class_is_or_base_of(object, &cls, st);
    };
    std::vector<const Declaration*> own;
    for (const Declaration* d : ctors)
        if (d && d->owning_scope == body && !d->is_template && plain_params(*d)) own.push_back(d);
    ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* d) {
        if (d && d->is_template) return excluded_template(*d);
        if (!d || d->owning_scope == body || !plain_params(*d)) return false;
        if (excluded_one_argument(*d)) return true;
        for (const Declaration* o : own)
            if (same_list(*o, *d)) return true;
        return false;
    }), ctors.end());
}

namespace {

// Is a `cls` made by `ctor`, which takes `given` arguments, without a call of a function that may throw?
bool constructor_is_nothrow(const Declaration& ctor, const Declaration& cls, std::size_t given, SymbolTable& st,
                            bool* undecided, const SubstitutionMap* mapping = nullptr,
                            const SubstitutionPackMap* packs = nullptr) {
    if (!call_is_nothrow(*ctor.ast_node, given, st, ctor.owning_scope, undecided, mapping, packs)) return false;
    const Declaration* const base = constructor_inherited_from(ctor, cls);
    return !base || implicit_default_nothrow(&cls, st, undecided, base);
}

}  // namespace

// Does `cls` inherit `ctor` from a base and have a part besides that base that is not initialized by default
// ([class.inhctor.init]/1)? The initialization is ill-formed then.
bool inherited_constructor_deleted(const Declaration& ctor, const Declaration& cls, SymbolTable& st, bool* undecided) {
    const Declaration* const base = constructor_inherited_from(ctor, cls);
    bool waits = false;
    const bool deleted = base && semantics::class_lacks_default_init(cls, *base, st, waits);
    if (waits && undecided && !deleted && !semantics::in_final_fold()) *undecided = true;
    return deleted;
}

// Try `T(args...)` constructibility. Built-in / pointer / reference
// `T` handle via conversion_rank. Class `T` walks ctors. Aggregate
// classes (no user-written ctors) accept empty args (default-init).

// Contract in overload_internal.h.
bool is_always_explicit(const Declaration& d) {
    if (!d.is_explicit || !d.template_decl_node) return false;
    for (const NodePtr& child : d.template_decl_node->children) {
        for (const Node* mods = child.get(); mods && mods->kind == NodeKind::DeclModifierList;
             mods = mods->children.empty() ? nullptr : mods->children.back().get()) {
            for (std::size_t k = 0; k + 2 < mods->children.size(); ++k) {
                const Node* const word = mods->children[k].get();
                const Node* const next = mods->children[k + 1].get();
                if (word && word->kind == NodeKind::TokenKw && word->keyword_id == KeywordId::Explicit
                    && next && next->kind != NodeKind::TokenKw) return false;
            }
        }
    }
    return true;
}

bool probe_construct(const Node& target_type,
                      const std::vector<const Node*>& arg_types,
                      SymbolTable& st,
                      const Scope* scope,
                      bool require_trivial,
                      bool require_nothrow,
                      bool copy_init, bool* usable_copy,
                      bool* undecided) {
    const Node* t = unwrap_type_for_probe(&target_type);
    if (!t) return false;

    // #2889 — a single argument of CLASS type also reaches the target
    // through a conversion function of the source ([class.conv.fct],
    // [over.match.conv], [over.match.copy], [over.match.ref]) — a
    // template one included ([temp.deduct.conv]); the target's own
    // constructors are the ctor walks' below. Direct initialization
    // admits the explicit ones ([class.conv.fct]/2). `user_conversion_
    // exists` (#1939) is the one predicate that knows this route; it is
    // asked (no converting-constructor leg: `to_cls` is null), never
    // re-derived. An answer it cannot decide is NOT a `false`: the
    // caller keeps the answer it had before the route was tried.
    auto user_conversion_route = [&](const Node& to,
                                     const Declaration** selected,
                                     bool to_lvalue_ref,
                                     NodePtr* result) -> bool {
        if (arg_types.size() != 1 || !arg_types[0]) return false;
        const Node* src = unwrap_type_for_probe(arg_types[0]);
        if (!src) return false;
        const Scope* at = scope ? scope : &st.root();
        const Declaration* src_cls = class_instance_for_type(*src, st, at,
                                                             st.instance_registry());
        if (!src_cls) src_cls = probe_resolve_class_decl(*src, st, scope);
        if (!src_cls || src_cls->template_decl_node || !src_cls->ast_node
            || src_cls->ast_node->kind != NodeKind::ClassDecl) {
            return false;
        }
        const ProbeRefShape shape = probe_ref_shape(*arg_types[0]);
        // The type says `volatile` to the selection; `src` has lost it.
        const Node* const object = shape.is_volatile && arg_types[0]->kind == NodeKind::ReferenceType
            && !arg_types[0]->children.empty() ? arg_types[0]->children[0].get()
            : shape.is_volatile ? arg_types[0] : src;
        bool open = false;
        const bool found = user_conversion_exists(*object, src_cls, to, nullptr,
            st, at, shape.is_ref && !shape.is_rvalue_ref, shape.is_const,
            to_lvalue_ref, /*allow_explicit=*/!copy_init, selected,
            false, nullptr, result, nullptr, &open);
        return found && !open;
    };

    // Non-class targets: built-in / pointer / pointer-to-member (after
    // unwrap, references already peeled). Single-arg conversion-rank
    // check; empty args accepted as default-init (built-ins are
    // trivially default-constructible, as are pointers — zero-init). A
    // pointer-to-member is a scalar type ([basic.types.general]/9) like
    // a pointer: `is_constructible<int S::*, int S::*&>` used to fall to
    // the class arm below and answer false.
    if (t->kind == NodeKind::BuiltinType
        || t->kind == NodeKind::PointerType
        || t->kind == NodeKind::MemberPointerType
        || t->kind == NodeKind::ArrayType) {
        if (arg_types.empty()) {
            // Trivial-construction of non-class types always holds;
            // built-ins / pointers are nothrow.
            return true;
        }
        if (arg_types.size() != 1) return false;
        const Node* src = unwrap_type_for_probe(arg_types[0]);
        if (!src) return false;
        int r = conversion_rank(*src, *t, st, scope, scope,
                                  /*allow_udc=*/false,
                                  refbind::Category::Unknown);   // probe types
        if (r == kRankIncompat) {
            // #2889 — [dcl.init.general]/16.7: a class source initializes
            // a non-class object through a conversion function chosen by
            // [over.match.conv]. A reference target binds what such a
            // function returns ([dcl.init.ref]): a non-const lvalue
            // reference only an lvalue of a compatible type, read by the
            // same predicate's lvalue-reference arm ([over.match.ref],
            // 5.1.2); a reference to const the converted value, directly
            // or through a temporary (5.3, 5.4.1); an rvalue reference
            // never an lvalue result (5.4.4). A volatile-qualified lvalue
            // reference does not bind a temporary (5.3) — not read here.
            const ProbeRefShape to_shape = probe_ref_shape(target_type);
            // Direct-initialization alone makes a `bool` of a null pointer ([dcl.init.general]/16.8).
            if (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Bool && !to_shape.is_ref && !copy_init
                && src->kind == NodeKind::BuiltinType && src->keyword_id == KeywordId::Nullptr) return true;
            if (require_trivial || (to_shape.is_ref && !to_shape.is_rvalue_ref && to_shape.is_volatile)) {
                return false;
            }
            const Scope* const from_scope = scope ? scope : &st.root();
            const Declaration* const closure = class_instance_for_type(*src, st, from_scope, st.instance_registry());
            if (closure && (!to_shape.is_ref || to_shape.is_rvalue_ref || to_shape.is_const)
                && closure_converts_to(*src, *arg_types[0], *closure, *t, st, from_scope, undecided)) return true;
            const Declaration* conversion = nullptr;
            if (to_shape.is_ref && !to_shape.is_rvalue_ref && !to_shape.is_const) {
                const Node* referent = target_type.kind == NodeKind::ReferenceType
                        && !target_type.children.empty()
                    ? target_type.children[0].get() : nullptr;
                if (!referent
                    || !user_conversion_route(*referent, &conversion, true, nullptr)) {
                    return false;
                }
            } else {
                NodePtr result;
                if (!user_conversion_route(*t, &conversion, false, &result)) return false;
                if (to_shape.is_rvalue_ref) {
                    if (!result) return false;
                    const ProbeRefShape returned = probe_ref_shape(*result);
                    if (returned.is_ref && !returned.is_rvalue_ref) return false;
                    // An object of the type itself is not bound with fewer qualifiers.
                    const Node* const of = unwrap_type_for_probe(result.get());
                    if (returned.is_ref && of && ((returned.is_volatile && !to_shape.is_volatile)
                                                  || (returned.is_const && !to_shape.is_const))
                        && same_canonical_type(*of, *t, st.target_info())) return false;
                }
            }
            // The built-in copy of the converted value never throws.
            return !require_nothrow || (conversion && conversion->ast_node
                && function_is_nothrow(*conversion->ast_node, st,
                                       conversion->owning_scope, undecided));
        }
        // Built-in conversions are trivial and nothrow.
        const Scope* const at = scope ? scope : &st.root();
        return !converts_to_a_barred_base(*src, at, *t, at, st, at);
    }

    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return false;
    }

    // Class target: enumerate ctors.
    const Declaration* cls_decl = probe_resolve_class_decl(*t, st, scope);
    if (!cls_decl || !cls_decl->introduced_scope) {
        // Type alias to a built-in or unresolved — empty args
        // succeed under default-init.
        return arg_types.empty();
    }
    if (cls_decl->ast_node
        && cls_decl->ast_node->kind == NodeKind::EnumDecl) {
        // An ENUMERATION target ([meta.unary.prop]: `E t(args...);`):
        // value-initialised from nothing; from one argument only of
        // the same enumeration — no standard conversion yields an
        // enumeration ([conv], [dcl.init.general]/16.9; `E t(1);` is
        // ill-formed), or of a class type through a conversion function
        // ([over.match.conv]; an explicit one only for direct
        // initialisation). Copying an enumeration is trivial and nothrow.
        if (arg_types.empty()) return true;
        if (arg_types.size() != 1 || !arg_types[0]) return false;
        const Node* src = unwrap_type_for_probe(arg_types[0]);
        if (!src) return false;
        const Declaration* src_decl = probe_resolve_class_decl(*src, st, scope);
        if (src_decl == cls_decl) return true;
        if (!src_decl || !src_decl->ast_node
            || src_decl->ast_node->kind != NodeKind::ClassDecl
            || require_trivial || require_nothrow) {
            return false;
        }
        const Node* written = arg_types[0];
        bool src_lvalue = false;
        if (written->kind == NodeKind::ReferenceType) {
            // An unstamped reference has no value category (the
            // ReferenceType landmine): no answer, never a guess.
            if (written->punct_id != PunctuatorId::Amp
                && written->punct_id != PunctuatorId::LogicalAnd) {
                return false;
            }
            src_lvalue = written->punct_id == PunctuatorId::Amp;
            written = written->children.empty() ? nullptr
                                                : written->children[0].get();
        }
        const bool src_const = written
            && written->kind == NodeKind::QualifiedType
            && written->keyword_id == KeywordId::Const;
        const Scope* at = scope ? scope : &st.root();
        const ProbeRefShape shape = probe_ref_shape(*arg_types[0]);
        return user_conversion_exists(shape.is_volatile && written ? *written : *src, src_decl, *t, nullptr, st, at,
                                      src_lvalue, src_const || shape.is_const,
                                      /*to_lvalue_ref=*/false,
                                      /*allow_explicit=*/!copy_init);
    }
    if (cls_decl->ast_node
        && cls_decl->ast_node->kind != NodeKind::ClassDecl) {
        // Type alias (UsingAliasDecl / TypedefDecl) — we can't see
        // through to the aliased type from here. Accept empty args.
        return arg_types.empty();
    }
    // Instance declarations have qualified names (tuple<long>), while
    // their constructors retain the injected class name (tuple). Read
    // the constructor set by declaration kind, as ordinary overloads do.
    bool complete = true;
    auto ctor_set = class_constructor_candidates(*cls_decl, &st, 0, &complete);
    // The constructors of `using B<int>::B;` are known when there is a `B<int>`.
    if (!complete && undecided && !semantics::in_final_fold()) {
        *undecided = true;
        return false;
    }
    drop_outranked_constructors(ctor_set, st, scope);
    drop_inherited_ctors_hidden_by_own(ctor_set, *cls_decl, st, arg_types.size(), arg_types.size() == 1 && arg_types[0]
        ? class_decl_for_type(*unwrap_type_for_probe(arg_types[0]), st, scope, st.instance_registry()) : nullptr);
    // The implicit default constructor is better than one that is inherited ([over.match.best.general]/2.7).
    if (arg_types.empty() && default_constructor_is_implicit(ctor_set, *cls_decl, st)) ctor_set.clear();
    const auto* ctors = &ctor_set;
    bool no_constructor = false;
    // A reference binds to what a conversion function returns, no object is made ([dcl.init.ref]/5.1.2, /5.3.2).
    const auto binds_a_converted = [&] {
        if (arg_types.size() != 1 || !arg_types[0] || !probe_ref_shape(target_type).is_ref) return false;
        const Node* const named = unwrap_type_for_probe(arg_types[0]);
        const Declaration* const from = named ? probe_resolve_class_decl(*named, st, scope) : nullptr;
        return from && from != cls_decl && from->ast_node && from->ast_node->kind == NodeKind::ClassDecl
            && concrete_base_relation(from, cls_decl, st) == BaseRelation::None
            && !class_has_no_conversion_function(*from, 0, &st, st.instance_registry());
    };
    if (!usable_copy && !require_trivial && arg_types.size() == 1 && arg_types[0]) {
        const ProbeRefShape bound = probe_ref_shape(target_type);
        // No constructor competes with a function whose result the reference binds to.
        const ConvertedObject object = converted_object(*t, *cls_decl, bound.is_ref ? std::vector<const Declaration*>{} : *ctors,
                                                        *arg_types[0], st, scope, copy_init);
        if (object.way == ConvertedObject::Way::Refused) return false;
        if (object.way != ConvertedObject::Way::Unknown && bound.is_ref) {
            const ProbeRefShape made = probe_ref_shape(*object.result);
            const bool lvalue = made.is_ref && !made.is_rvalue_ref;
            const bool binds = !(made.is_const && !bound.is_const) && !(made.is_volatile && !bound.is_volatile)
                && (bound.is_rvalue_ref ? !lvalue : lvalue || bound.is_const);
            if (binds) return !require_nothrow || function_is_nothrow(*object.conversion->ast_node, st,
                                                                      object.conversion->owning_scope, undecided);
            // A constructor template may make a temporary object of the argument itself.
            if (std::none_of(ctors->begin(), ctors->end(), [](const Declaration* d) { return d && d->is_template; })) return false;
        } else if (object.way != ConvertedObject::Way::Unknown) {
            if (require_nothrow && !function_is_nothrow(*object.conversion->ast_node, st, object.conversion->owning_scope,
                                                       undecided)) return false;
            return object.way == ConvertedObject::Way::Itself
                || probe_construct(*t, {object.result.get()}, st, scope, false, require_nothrow, false, nullptr, undecided);
        }
    }
    if (!usable_copy && !binds_a_converted()) {
        using Result = ConstructorChoice::Result;
        const ConstructorChoice choice =
            choose_constructor(*t, *cls_decl, ctor_set, arg_types, st, scope, copy_init, undecided);
        no_constructor = choice.result == Result::None;   // an aggregate still takes its elements
        if (choice.result == Result::Refused
            || (no_constructor && !semantics::is_aggregate_class(cls_decl))) return false;
        if (choice.result == Result::Found && choice.constructor
            && inherited_constructor_deleted(*choice.constructor, *cls_decl, st, undecided)) return false;
        if (choice.result == Result::Found && !require_trivial && !require_nothrow) return true;
    }

    // Implicit copy / move ctor: a single argument of the same class
    // type always constructs, unless a user-declared copy/move ctor
    // that is `= delete`d wins the match. We accept it before walking
    // user-declared ctors so structs with a user-written non-copy ctor
    // still report constructible from their own type.
    // Trivial/nothrow probes must NOT short-circuit
    // past a user-declared copy/move ctor (#341): one exists → it
    // decides; none → the implicit copy is trivial and noexcept.
    // The source type is read UNWRAPPED here: `is_copy_constructible`
    // asks `__is_constructible(T, const T&)` and
    // `is_move_constructible` asks `__is_constructible(T, T&&)`, so a
    // raw-node compare would send both down the general ctor walk,
    // where no candidate models the implicit copy (a class with any
    // user-written ctor then reported NOT copy-constructible). The
    // ref/const spelling is not lost — `probe_bind_score` below reads
    // it off the original node.
    if (!no_constructor && arg_types.size() == 1 && arg_types[0]) {
        const Node* src_named = unwrap_type_for_probe(arg_types[0]);
        const Declaration* src_cls = src_named
            ? probe_resolve_class_decl(*src_named, st, scope)
            : nullptr;
        // A copy-initialisation from a DERIVED class (the by-value
        // slice, [dcl.init]/17.6.2) runs the same pick, where the base is
        // accessible at this place and unambiguous.
        const bool same_class = src_cls == cls_decl
            && (!cls_decl->is_template || (src_named && types_equal_with_identity(*src_named, *t, st.target_info())));
        if (same_class
            || (src_cls && src_cls != cls_decl
                && (converts_to_base(src_cls, cls_decl, st)
                    || (concrete_base_relation(src_cls, cls_decl, st) != BaseRelation::None
                        && !base_conversion_refused(src_cls, cls_decl, st, scope ? scope : &st.root()))))) {
            // Same-class ctor set, ranked with deletion in view. An
            // outright-winning `= delete`d copy/move ctor makes the
            // type non-constructible from its own type.
            ProbeCandidates same_cls;
            const ProbeRefShape arg_shape =
                probe_ref_shape(*arg_types[0]);
            Scope* body = probe_class_body_scope(*cls_decl);
            const auto* same_cls_ctors = ctors;
            bool user_copy_ctor = false, user_move = false;
            const Declaration* best_copy = nullptr;
            bool copy_tied = false;
            bool implicit_move_wins = false;   // when best_copy stays null
            // [class.copy.ctor]/6,8,10: the implicit copy / move
            // constructors and the deletion of a `= default` one, from
            // the subobject analysis (intrinsics.cpp
            // `constructor_facts`). Asked only when a candidate needs it.
            bool facts_ready = false;
            semantics::ConstructorFacts facts;
            auto ctor_facts = [&]() -> const semantics::ConstructorFacts& {
                if (!facts_ready) {
                    facts = semantics::constructor_facts(cls_decl, st);
                    facts_ready = true;
                    // A subobject's instance is not materialised yet:
                    // the answer waits for a later fold (#2902).
                    if (facts.pending && undecided) *undecided = true;
                }
                return facts;
            };
            if (same_cls_ctors) {
                for (const Declaration* ctor : *same_cls_ctors) {
                    if (!ctor || !ctor->ast_node) continue;
                    if (ctor->is_compiler_builtin) continue;
                    if (ctor->ast_node->kind != NodeKind::CtorDecl
                        && ctor->ast_node->kind != NodeKind::CtorDef) {
                        continue;
                    }
                    // Only a ctor callable with one argument can take
                    // the source — and only such a ctor is a copy /
                    // move constructor ([class.copy.ctor]/1-2: every
                    // parameter after the first defaulted, so
                    // `T(const T&, int = 0)` is one, `T(const T&, int)`
                    // is not). The declared-special-member reading
                    // below and the candidate set share this filter.
                    if (!callable_with_one_arg(*ctor)) continue;
                    // Which special members the class DECLARES
                    // ([class.copy.ctor]/1-3).
                    bool special = false, special_move = false;
                    if (const Node* p0 = ctor_param_type_at(*ctor, 0)) {
                        const Node* d0 = unwrap_type_for_probe(p0);
                        const ProbeRefShape s0 = probe_ref_shape(*p0);
                        if (d0 && s0.is_ref
                            && (probe_leaf_name(*d0) == cls_decl->name
                                || probe_resolve_class_decl(*d0, st, scope)
                                       == cls_decl)) {
                            if (s0.is_rvalue_ref) user_move = true;
                            else user_copy_ctor = true;
                            special = true;
                            special_move = s0.is_rvalue_ref;
                        }
                    }
                    // A requires-clause the class makes false takes the
                    // constructor out of overload resolution
                    // ([over.match.viable]/3); declared above, it still
                    // suppresses the implicit ones. An undecided
                    // constraint keeps it, as before.
                    if (ctor->associated_constraints()) {
                        const SubstitutionContext written_in(written_scope(*ctor, st));
                        const ConstraintResult cr = evaluate_associated_constraints(
                            ctor->associated_constraints(), {}, {}, st, scope);
                        if (!cr.satisfied && !cr.undecided) continue;
                    }
                    // A `= default` copy / move constructor is deleted
                    // when the implicit one would be
                    // ([dcl.fct.def.default]/5); a deleted defaulted
                    // MOVE constructor is ignored by overload resolution
                    // ([class.copy.ctor]/10).
                    bool deleted = ctor->is_deleted;
                    if (special && !deleted && ctor->ast_node->is_defaulted) {
                        const auto& f = ctor_facts();
                        if (f.known && special_move && f.defaulted_move_deleted) continue;
                        if (f.known && !special_move && f.defaulted_copy_deleted) deleted = true;
                    }
                    // #2959 — a non-public one is selected, then refused.
                    if (probe_inaccessible(*ctor)) deleted = true;
                    const Node* pt = ctor_param_type_at(*ctor, 0);
                    const Node* dst = pt ? unwrap_type_for_probe(pt)
                                         : nullptr;
                    if (!dst || !src_named) continue;
                    // Viability via conversion_rank (it answers
                    // without a scope cursor, which
                    // probe_resolve_class_decl cannot), then the
                    // copy-vs-move tiebreak the unwrapped rank erases.
                    int cr = conversion_rank(*src_named, *dst, st, scope,
                                              ctor->owning_scope,
                                              /*allow_udc=*/false,
                                              refbind::Category::Unknown);
                    if (cr == kRankIncompat) {
                        // Injected-class-name parameter of a class
                        // template (`Box(const Box&)` probed as
                        // `Box<int>`) — same class, exact match.
                        if (probe_leaf_name(*dst) != cls_decl->name) {
                            continue;
                        }
                        cr = kRankExact;
                    }
                    int b = probe_bind_score(probe_ref_shape(*pt),
                                              arg_shape);
                    if (b < 0) continue;
                    // [over.match.ctor]/1: a copy-initialisation
                    // considers only CONVERTING constructors; an
                    // explicit one is not a candidate at all.
                    if (copy_init && ctor->is_explicit) continue;
                    if (!deleted) {
                        if (cr + b < same_cls.best_usable) {
                            best_copy = ctor;
                            copy_tied = false;
                        } else if (cr + b == same_cls.best_usable) copy_tied = true;
                    }
                    same_cls.add(cr + b, deleted);
                }
            }
            // [class.copy.ctor]/6: a class that declares a move
            // constructor or a move assignment operator, and no copy
            // constructor, has its implicit copy constructor
            // (`T(const T&)`) DEFINED AS DELETED — it still takes part
            // in the choice (#1939: `is_convertible<M&, M>` false for a
            // move-only class, as `is_copy_constructible<M>`).
            if (!user_move && body) {
                if (const auto* assigns = body->find_direct("operator=")) {
                    for (const Declaration* a : *assigns) {
                        if (!a || !a->ast_node || a->is_compiler_builtin) {
                            continue;
                        }
                        if (ctor_param_count(*a) != 1) continue;
                        const Node* pt = ctor_param_type_at(*a, 0);
                        if (!pt || !probe_ref_shape(*pt).is_rvalue_ref) continue;
                        const Node* dst = unwrap_type_for_probe(pt);
                        if (dst && (probe_leaf_name(*dst) == cls_decl->name
                                    || probe_resolve_class_decl(*dst, st, scope)
                                           == cls_decl)) {
                            user_move = true;
                            break;
                        }
                    }
                }
            }
            //
            // The implicit copy constructor is declared when the class
            // declares none (/6) — a constrained-out or a non-const
            // `T(T&)` one included — and the implicit move constructor
            // when it declares no copy / move member and no destructor
            // (/8). Either is deleted by /6 or /10; a deleted implicit
            // move is ignored (/10). When the analysis cannot see a
            // subobject (`known == false`), both stay declared and
            // usable: the answer from the class's own members.
            if (!user_copy_ctor) {
                const auto& f = ctor_facts();
                const int base_rank = same_class ? kRankExact : kRankConversion;
                auto add_implicit = [&](const ProbeRefShape& param, bool deleted) {
                    const int b = probe_bind_score(param, arg_shape);
                    if (b < 0) return;
                    if (!deleted) {
                        if (base_rank + b < same_cls.best_usable) {
                            best_copy = nullptr;
                            copy_tied = false;
                            implicit_move_wins = param.is_rvalue_ref;
                        } else if (base_rank + b == same_cls.best_usable) copy_tied = true;
                    }
                    same_cls.add(base_rank + b, deleted);
                };
                ProbeRefShape implicit_copy;
                implicit_copy.is_ref = true;
                implicit_copy.is_const = !f.known || f.implicit_copy_const;
                add_implicit(implicit_copy,
                             user_move || (f.known && f.implicit_copy_deleted));
                const bool move_usable = f.known ? f.implicit_move_usable : !user_move;
                if (move_usable) {
                    ProbeRefShape implicit_move;
                    implicit_move.is_ref = true;
                    implicit_move.is_rvalue_ref = true;
                    add_implicit(implicit_move, false);
                }
            }
            const bool copy_deleted = same_cls.deleted_wins();
            // No constructor of the set takes the source: a copy
            // constructor that is constrained out or binds no such
            // source (`T(T&)` from a const one), an explicit one under
            // copy-initialisation. A constructor TEMPLATE may still take
            // it — the general pick below ranks those; without one the
            // type is not constructible from the source.
            const bool has_template_ctor = ctors && std::any_of(ctors->begin(), ctors->end(),
                [](const Declaration* d) {
                    return d && d->is_template && d->template_decl_node;
                });
            if ((copy_deleted || !same_cls.has_usable()) && !has_template_ctor) return false;
            // #2958 — a constructor TEMPLATE takes part in this pick
            // ([over.match.ctor]/1): deduced from the source, its first
            // parameter is a reference binding ranked like the copy /
            // move constructors' ([over.ics.rank]/3.2.3, /3.2.6), and it
            // wins only STRICTLY — a tie goes to the non-template, the
            // implicit ones included ([over.match.best]/2.4). Before, a
            // usable copy / move constructor answered alone:
            // `template<class U> T1(U&&) noexcept(false)` lost a `T1&`
            // to `T1(const T1&) noexcept`, so `is_nothrow_constructible
            // <T1, T1&>` read true. One-sided: only a single template,
            // its parameter a reference read to this very class, decides;
            // a pack, an undecided deduction or constraint, a by-value
            // parameter or two tied templates keep the answer below.
            if ((copy_deleted || same_cls.has_usable()) && has_template_ctor) {
                NodePtr expression = probe_argument_expression(*arg_types[0]);
                const std::vector<const Node*> arguments{expression.get()};
                const Declaration* best_template = nullptr;
                int best_template_score = kProbeNoMatch;
                bool template_tied = false;
                SubstitutionMap best_mapping;
                SubstitutionPackMap best_packs;
                for (const Declaration* ctor : *ctors) {
                    if (!ctor || !ctor->is_template || !ctor->template_decl_node
                        || !ctor->ast_node || !callable_with_one_arg(*ctor)
                        || (copy_init && is_always_explicit(*ctor))) continue;
                    const Node* pl = nullptr;
                    for (const auto& c : ctor->ast_node->children) {
                        if (c && c->kind == NodeKind::ParamList) { pl = c.get(); break; }
                    }
                    const Node* first = nullptr;
                    if (pl) {
                        for (const auto& c : pl->children) {
                            if (c && c->kind == NodeKind::ParamDecl) { first = c.get(); break; }
                        }
                    }
                    if (!first || first->is_pack || first->children.empty()
                        || !first->children[0]) continue;
                    SubstitutionMap mapping;
                    SubstitutionPackMap packs;
                    std::vector<NodePtr> storage;
                    bool cand_undecided = false;
                    const int rank = rank_template_candidate(*ctor, arguments, st, scope,
                        nullptr, mapping, packs, storage, nullptr, st.instance_registry(),
                        &cand_undecided, nullptr, &cand_undecided);
                    if (rank == kRankIncompat || cand_undecided) continue;
                    bool explicit_undecided = false;
                    if (copy_init && template_specialization_is_explicit(
                            *ctor->template_decl_node, ctor->is_explicit, mapping, packs,
                            st, scope, &explicit_undecided)) continue;
                    if (explicit_undecided) continue;
                    SubstitutionResult sub = substitute(*first->children[0], mapping, packs,
                                                        st.target_info());
                    if (!sub.ok || !sub.tree) continue;
                    const ProbeRefShape ps = probe_ref_shape(*sub.tree);
                    if (ps.unread || !ps.is_ref) continue;
                    const Node* dst = unwrap_type_for_probe(sub.tree.get());
                    if (!dst || probe_resolve_class_decl(*dst, st, scope) != cls_decl) continue;
                    const int b = probe_bind_score(ps, arg_shape);
                    if (b < 0) continue;
                    const int score = kRankExact + b;
                    if (score < best_template_score) {
                        best_template_score = score;
                        best_template = ctor;
                        template_tied = false;
                        best_mapping = std::move(mapping);
                        best_packs = std::move(packs);
                    } else if (score == best_template_score) {
                        template_tied = true;
                    }
                }
                if (best_template && !template_tied
                    && best_template_score < same_cls.best_usable
                    && best_template_score < same_cls.best_deleted) {
                    if (best_template->is_deleted || probe_inaccessible(*best_template)
                        || require_trivial) return false;
                    if (usable_copy) *usable_copy = false;
                    return !require_nothrow
                        || call_is_nothrow(*best_template->ast_node, 1, st,
                               best_template->owning_scope, undecided,
                               &best_mapping, &best_packs);
                }
            }
            if (copy_deleted) return false;
            if (same_cls.has_usable()) {
                if (usable_copy && body && !copy_tied) {
                    // A successful permissive trait probe is not a proof that
                    // an unevaluated call may initialize its by-value parameter.
                    // Access and implicitly deleted subobject operations must be
                    // known too. Unmodelled class-valued subobjects defer the type
                    // answer; they must never turn an invalid default into valid.
                    bool known = !best_copy || best_copy->access == Declaration::Access::Public
                        || best_copy->access == Declaration::Access::Unspecified;
                    const bool user_body = best_copy && best_copy->ast_node
                        && !best_copy->ast_node->is_defaulted;
                    if (!user_body && !cls_decl->bases.empty()) known = false;
                    for (const auto& bucket : body->by_name) {
                        for (const Declaration* member : bucket.second) {
                            if (!member || !member->ast_node || member->owning_scope != body) continue;
                            const Node& n = *member->ast_node;
                            if ((n.kind == NodeKind::DtorDecl || n.kind == NodeKind::DtorDef)
                                && (member->is_deleted || member->access == Declaration::Access::Private
                                    || member->access == Declaration::Access::Protected)) known = false;
                            if (user_body || member->kind != DeclKind::Variable
                                || member->is_static_member || n.children.empty()) continue;
                            const Node* type = peel_type_alias_chain(n.children[0].get(), st,
                                body, st.instance_registry());
                            for (int depth = 0; type && depth < 16; ++depth) {
                                type = ast_helpers::peel_cv(type);
                                if (!type || type->kind != NodeKind::ArrayType) break;
                                type = type->children.empty() ? nullptr : type->children[0].get();
                            }
                            if (!type) { known = false; continue; }
                            if (type->kind == NodeKind::ReferenceType) {
                                if (type->punct_id == PunctuatorId::LogicalAnd) known = false;
                            } else if (type->kind != NodeKind::BuiltinType
                                && type->kind != NodeKind::PointerType
                                && type->kind != NodeKind::MemberPointerType) known = false;
                        }
                    }
                    *usable_copy = known;
                }
                // [meta.unary.prop]/9: access is checked as if from a
                // context unrelated to the class, so a selected
                // constructor that is not public does not construct
                // (#2889). An implicit one (`best_copy == nullptr`) is
                // public ([class.copy.ctor]/7, /9).
                if (!copy_tied && best_copy && probe_inaccessible(*best_copy)) return false;
                if (!require_trivial && !require_nothrow) return true;
                // [meta.unary.prop]: exception and triviality properties belong
                // to the selected construction, not every copy/move overload.
                // In particular a throwing copy does not make a noexcept move
                // potentially throwing (#2413).
                if (copy_tied) return false;
                if (require_trivial) {
                    const Node* const p0 = best_copy ? ctor_param_type_at(*best_copy, 0) : nullptr;
                    const bool move = best_copy ? p0 && probe_ref_shape(*p0).is_rvalue_ref : implicit_move_wins;
                    if (!(move ? ctor_facts().move_trivial : ctor_facts().copy_trivial)) return false;
                }
                if (best_copy) {
                    if (require_trivial && !ctor_looks_trivial(*best_copy)) return false;
                    if (require_nothrow) {
                        const Node& fn = *best_copy->ast_node;
                        if (defaulted_without_exception_spec(fn)) {
                            const Node* p0 = ctor_param_type_at(*best_copy, 0);
                            const bool move = p0 && probe_ref_shape(*p0).is_rvalue_ref;
                            if (!implicit_copy_nothrow(cls_decl, false, move, st, undecided)) return false;
                        } else if (!call_is_nothrow(fn, 1, st, best_copy->owning_scope, undecided)) {
                            return false;
                        }
                    }
                } else if (require_nothrow
                           && !implicit_copy_nothrow(cls_decl, false, implicit_move_wins, st, undecided)) {
                    // The implicit copy / move constructor won (#2955).
                    return false;
                }
                return true;
            }
        }
    }

    // No user-written ctors → aggregate-init / default-init.
    if (!ctors || ctors->empty()) {
        // Before treating a source as an aggregate element, try conversion
        // of the whole object. Direct initialization admits an explicit
        // conversion to this class; the shared picker owns cv/ref and ranking.
        if (arg_types.size() == 1 && arg_types[0]) {
            const Node* src = unwrap_type_for_probe(arg_types[0]);
            const Declaration* src_cls = src ? probe_resolve_class_decl(*src, st, scope) : nullptr;
            const ProbeRefShape shape = probe_ref_shape(*arg_types[0]);
            const Declaration* conversion = nullptr;
            if (src_cls && user_conversion_exists(*arg_types[0], src_cls,
                    target_type, nullptr, st, scope,
                    shape.is_ref && !shape.is_rvalue_ref, shape.is_const, false,
                    !copy_init, &conversion)) {
                if (require_trivial) return false;
                return !require_nothrow || (conversion && conversion->ast_node
                                           && function_is_nothrow(*conversion->ast_node, st,
                                                  conversion->owning_scope, undecided));
            }
        }
        if (arg_types.empty())
            return !require_nothrow || implicit_default_nothrow(cls_decl, st, undecided);
        // #2057 — parenthesized aggregate initialization has one
        // argument per direct element, without brace elision. Reuse the
        // shared field walk and conversion ranking for plain aggregates.
        if (!semantics::is_aggregate_class(cls_decl)) return false;
        // Aggregate initialisation from a parenthesised list is a
        // DIRECT-initialisation ([dcl.init.general]/16.6.2.2); a
        // copy-initialisation from a non-class source (a base element
        // below, #2915) has only converting constructors (/16.6.3).
        if (copy_init) return false;
        const Node* body = semantics::class_body_of(cls_decl);
        if (!body) return true;
        // #2915 — the elements are the direct bases in declaration
        // order, then the direct non-static data members
        // ([dcl.init.aggr]/2), and an explicitly initialised union has
        // one, its first member (/19): more initialisers than that is
        // ill-formed ([dcl.init.general]/16.6.2.2). A base element is
        // copy-initialised from its initialiser, or value-initialised.
        // A base the class head does not spell as one plain type (a pack
        // expansion) keeps the old answer, with no bound.
        std::vector<const Node*> base_types;
        bool bases_read = cls_decl->ast_node != nullptr;
        auto add_base = [&](const Node& spec) {
            if (spec.is_pack || spec.children.empty() || !spec.children[0]) {
                bases_read = false;
                return;
            }
            base_types.push_back(spec.children[0].get());
        };
        if (cls_decl->ast_node) {
            for (const auto& c : cls_decl->ast_node->children) {
                if (!c) continue;
                if (c->kind == NodeKind::BaseSpec) add_base(*c);
                if (c->kind != NodeKind::BaseSpecList) continue;
                for (const auto& b : c->children) {
                    if (b && b->kind == NodeKind::BaseSpec) add_base(*b);
                }
            }
        }
        if (!bases_read || base_types.size() != cls_decl->bases.size()) {
            return true;
        }
        auto fields = semantics::own_data_members(cls_decl, st);
        // An anonymous union or struct is one element, which no argument is of the type of; null.
        for (std::size_t c = 0, at = 0; c < body->children.size(); ++c) {
            const Node* const m = semantics::peel_member(body->children[c].get());
            if (!m) continue;
            if (ast_helpers::is_anonymous_member(*m)) {
                fields.insert(fields.begin() + static_cast<std::ptrdiff_t>(at++), nullptr);
            } else if (at < fields.size() && fields[at] && fields[at]->ast_node == m) {
                ++at;
            }
        }
        if (body->keyword_id == KeywordId::Union && fields.size() > 1) {
            fields.resize(1);
        }
        const std::size_t nb = base_types.size();
        if (arg_types.size() > nb + fields.size()) return false;
        const Scope* head_scope = cls_decl->owning_scope ? cls_decl->owning_scope : scope;
        for (std::size_t i = 0; i < nb; ++i) {
            std::vector<const Node*> init;
            if (i < arg_types.size()) {
                if (!arg_types[i]) return false;
                init.push_back(arg_types[i]);
            }
            if (!probe_construct(*base_types[i], init, st, head_scope,
                                 require_trivial, require_nothrow,
                                 /*copy_init=*/!init.empty(), nullptr, undecided))
                return false;
        }
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const std::size_t a = nb + i;
            if (!fields[i]) {
                const Node* const given = a < arg_types.size() ? unwrap_type_for_probe(arg_types[a]) : nullptr;
                const Declaration* const from = given ? probe_resolve_class_decl(*given, st, scope) : nullptr;
                if (a < arg_types.size() && !(from && class_may_convert_by_template(*from, st))) return false;
                continue;
            }
            const Node* field = fields[i]->ast_node;
            if (!field || field->children.empty() || !field->children[0])
                return false;
            const Node& ft = *field->children[0];
            if (a >= arg_types.size()) {
                if (member_initializer(*field)) {
                    bool waits = false;
                    if (require_nothrow && member_initializer_throws(*fields[i], st, &waits)) return false;
                    if (waits && undecided && !semantics::in_final_fold()) *undecided = true;
                    continue;
                }
                if (probe_ref_shape(ft).is_ref) return false;
                if (!probe_construct(ft, {}, st, fields[i]->owning_scope,
                                     require_trivial, require_nothrow, false))
                    return false;
                continue;
            }
            if (!arg_types[a]) return false;
            // An array element takes no array ([dcl.init.general]/16.5).
            const Node* element = peel_type_alias_chain(&ft, st, fields[i]->owning_scope,
                                                        st.instance_registry());
            if (element && ast_helpers::peel_cv(element)->kind == NodeKind::ArrayType)
                return false;
            const Node& et = element ? *element : ft;   // `Id<T>` names no class of its own
            const ProbeRefShape shape = probe_ref_shape(*arg_types[a]);
            const refbind::Category category = shape.is_ref && !shape.is_rvalue_ref
                ? refbind::Category::LValue : refbind::Category::XValue;
            const std::optional<bool> array = array_reference_binds(et, *arg_types[a], category, st, scope, fields[i]->owning_scope);
            if (array ? !*array : conversion_rank(*arg_types[a], et, st, scope,
                                fields[i]->owning_scope, true, category)
                    == kRankIncompat) return false;
            // #2991 — [dcl.init.aggr]/4.2: the element is COPY-initialised
            // from its initialiser. From a source of the element's own
            // class, or of a class derived from it, that selects the
            // element's copy / move constructor ([dcl.init.general]
            // /16.6.2), which the conversion rank above never asks: a
            // move-only `D tag` cannot be initialised from an lvalue `D&`
            // (its copy constructor is deleted). That one case is asked of
            // the constructor pick, as a base element above is. Any other
            // source reaches the element through a converting constructor
            // or the SOURCE's conversion function (`operator
            // std::string()` into a `std::string` element), which the rank
            // already decides and `probe_construct` does not model for
            // copy-initialisation, so it keeps the rank's answer; a
            // reference element keeps it too.
            if (!probe_ref_shape(et).is_ref) {
                const Node* fu = unwrap_type_for_probe(&et);
                const Declaration* fcls =
                    fu ? probe_resolve_class_decl(*fu, st, fields[i]->owning_scope)
                       : nullptr;
                const Node* su = unwrap_type_for_probe(arg_types[a]);
                const Declaration* scls =
                    su ? probe_resolve_class_decl(*su, st, scope) : nullptr;
                if (fcls && fcls->introduced_scope
                    && !(fcls->ast_node
                         && fcls->ast_node->kind == NodeKind::EnumDecl)
                    && (!scls || scls == fcls || is_derived_from(scls, fcls)
                        || (scls->ast_node && scls->ast_node->kind == NodeKind::EnumDecl))
                    && !probe_construct(et, {arg_types[a]}, st,
                                        fields[i]->owning_scope,
                                        require_trivial, require_nothrow,
                                        /*copy_init=*/true, nullptr, undecided))
                    return false;
            }
            // A conversion function may be deleted, private, explicit or for another object.
            bool unread = false;
            const Node* const given = unwrap_type_for_probe(arg_types[a]);
            const Declaration* const by_class = given ? probe_resolve_class_decl(*given, st, scope) : nullptr;
            if (by_class && by_class->introduced_scope && by_class->ast_node
                && by_class->ast_node->kind == NodeKind::ClassDecl && !verdict_is_closure_class(by_class)
                && names_scalar_type(&et, st, fields[i]->owning_scope, /*enums=*/true)
                && !probe_construct(et, {arg_types[a]}, st, fields[i]->owning_scope, false, false, true, nullptr, &unread)
                && !unread) return false;
            // The constructor or the conversion function that makes the element may throw.
            unread = false;
            if (require_nothrow
                && probe_construct(et, {arg_types[a]}, st, fields[i]->owning_scope, false, false, true, nullptr, &unread)
                && !unread
                && !probe_construct(et, {arg_types[a]}, st, fields[i]->owning_scope, false, true, true, nullptr, &unread)
                && !unread) return false;
        }
        return true;
    }

    // An argument is an object of a derived class, whose base the parameter takes is ambiguous or not
    // accessible: the constructor is viable, and its call ill-formed ([over.best.ics.general]/2).
    const auto takes_a_barred_base = [&](const Declaration& ctor) {
        const Scope* const at = scope ? scope : &st.root();
        for (std::size_t i = 0; i < std::min(arg_types.size(), ctor_param_count(ctor)); ++i)
            if (const Node* const p = ctor_param_type_at(ctor, i);
                p && arg_types[i] && converts_to_a_barred_base(*arg_types[i], at, *p, ctor.owning_scope, st, at)) return true;
        return false;
    };
    if (std::any_of(ctors->begin(), ctors->end(), [](const Declaration* d) {
            return d && d->is_template && d->template_decl_node;
        })) {
        std::vector<NodePtr> expressions;
        std::vector<const Node*> arguments;
        for (const Node* type : arg_types) {
            if (!type) continue;
            NodePtr expression = probe_argument_expression(*type);
            arguments.push_back(expression.get());
            expressions.push_back(std::move(expression));
        }
        if (arguments.size() != arg_types.size()) return false;
        // [over.best.ics]/4: for the copy / move constructor of the class
        // itself a source of another class converts by its own conversion
        // function only, never by a constructor of this class.
        // `B(B&&)` beside a constrained-out template took any lvalue.
        const Node* only = arg_types.size() == 1 ? unwrap_type_for_probe(arg_types[0]) : nullptr;
        const Declaration* only_cls = only ? probe_resolve_class_decl(*only, st, scope) : nullptr;
        const bool unrelated = only && only_cls != cls_decl
            && !(only_cls && converts_to_base(only_cls, cls_decl, st));
        const auto takes_own_class = [&](const Declaration& ctor) {
            const Node* p0 = ctor_param_type_at(ctor, 0);
            const Node* d0 = p0 ? unwrap_type_for_probe(p0) : nullptr;
            return d0 && probe_ref_shape(*p0).is_ref
                && (probe_leaf_name(*d0) == cls_decl->name
                    || probe_resolve_class_decl(*d0, st, scope) == cls_decl);
        };
        std::vector<const Declaration*> candidates;
        for (const Declaration* ctor : *ctors) {
            if (!ctor || ctor->is_compiler_builtin) continue;
            if (copy_init && (ctor->is_template ? is_always_explicit(*ctor) : ctor->is_explicit)) continue;
            if (unrelated && !ctor->is_template && takes_own_class(*ctor)) {
                const Declaration* conversion = nullptr;
                NodePtr result;
                if (!user_conversion_route(*t, &conversion, false, &result)) continue;
            }
            if (ctor->is_template && ctor->template_decl_node) {
                SubstitutionMap mapping;
                SubstitutionPackMap packs;
                std::vector<NodePtr> storage;
                const int rank = rank_template_candidate(*ctor, arguments, st, scope,
                    nullptr, mapping, packs, storage, nullptr, st.instance_registry(),
                    undecided, nullptr, undecided);
                if (rank == kRankIncompat) continue;
                if (copy_init && template_specialization_is_explicit(*ctor->template_decl_node,
                        ctor->is_explicit, mapping, packs, st, scope, undecided)) continue;
            }
            candidates.push_back(ctor);
        }
        PickProbe probe;
        const auto pick = pick_best(candidates, arguments, st, scope, nullptr,
            st.instance_registry(), &probe);
        if (probe.undecided && undecided) *undecided = true;
        const Declaration* winner = pick.template_decl ? pick.template_decl : pick.concrete;
        if (!winner || winner->is_deleted || probe_inaccessible(*winner)
            || (!pick.template_decl && takes_a_barred_base(*winner))
            || inherited_constructor_deleted(*winner, *cls_decl, st, undecided)) return false;
        if (require_trivial && !ctor_looks_trivial(*winner)) return false;
        if (!require_nothrow) return true;
        // `C() = default;` beside a constructor template throws what its members and bases do.
        if (!pick.template_decl && defaulted_without_exception_spec(*winner->ast_node)) {
            if (arg_types.empty()) return implicit_default_nothrow(cls_decl, st, undecided);
            const Node* const p0 = ctor_param_type_at(*winner, 0);
            return implicit_copy_nothrow(cls_decl, false, p0 && probe_ref_shape(*p0).is_rvalue_ref, st, undecided);
        }
        return constructor_is_nothrow(*winner, *cls_decl, arg_types.size(), st, undecided,
                                      pick.template_decl ? &pick.template_mapping : nullptr,
                                      pick.template_decl ? &pick.template_pack_mapping : nullptr);
    }

    ProbeCandidates cands;
    // The implicit copy constructor for an object of a derived class is no declaration here.
    if (const Scope* const at = scope ? scope : &st.root();
        arg_types.size() == 1 && arg_types[0] && converts_to_a_barred_base(*arg_types[0], at, *t, at, st, at))
        cands.add(kRankConversion, /*deleted=*/true, false, false);
    // Refused below only because the rank asks no user-defined conversion,
    // or because an argument falls to a `...`.
    std::vector<const Declaration*> converting;
    bool waits = false;
    for (const Declaration* ctor : *ctors) {
        if (!ctor || ctor->is_compiler_builtin) continue;
        const SubstitutionContext written_in(written_scope(*ctor, st));
        if (ctor->associated_constraints()
            && !evaluate_associated_constraints(ctor->associated_constraints(), {}, {}, st, scope).satisfied)
            continue;
        const std::size_t pc = ctor_param_count(*ctor);
        // #2958 — [over.match.viable]/2.3: a constructor with MORE
        // parameters than arguments is viable when every parameter past
        // the arguments has a default argument (`param_count_min`, the
        // arity `pick_best` uses). Read with the exact arity only,
        // `T2(int, int = 0) noexcept(false)` was no candidate for an
        // `int`, and `T2(long) noexcept` answered the nothrow trait. The
        // defaulted tail adds nothing to the score: only the arguments'
        // conversions rank ([over.match.best]/2.1).
        const int min_args = param_count_min(*ctor);
        if (min_args < 0 || arg_types.size() < static_cast<std::size_t>(min_args)) continue;
        const bool to_ellipsis = arg_types.size() > pc && decl_has_c_ellipsis(*ctor);
        if (arg_types.size() > pc && !to_ellipsis) continue;
        bool converts = false;
        bool all_ok = true;
        int score = 0;
        for (std::size_t i = 0; i < std::min(arg_types.size(), pc); ++i) {
            const Node* pt = ctor_param_type_at(*ctor, i);
            if (!pt) { all_ok = false; break; }
            const Node* src = unwrap_type_for_probe(arg_types[i]);
            const Node* dst = unwrap_type_for_probe(pt);
            if (!src || !dst) { all_ok = false; break; }
            // #3014 — the rank below reads both sides unwrapped (`B&` as
            // `B`), so it cannot see [dcl.init.ref]/5.2: a parameter of
            // non-const lvalue reference type (`B&`, written so) binds
            // only a non-const lvalue — never the `const B&` or the
            // rvalue `B` a probe argument denotes. `N(B&)` was viable for
            // `is_constructible_v<N, const B&>`.
            // A parameter of rvalue reference type (`B&&`) binds no
            // lvalue, and no source more cv-qualified, of a type
            // reference-related to its referent (5.4.4) — `M(B&&)` was
            // viable for `B&` and `const B&`; an unrelated source binds a
            // temporary and keeps the rank's answer.
            // Both shapes are read through aliases; a side whose
            // reference or cv the walk cannot read refuses nothing.
            {
                const ProbeRefShape p = probe_ref_shape(*pt);
                const ProbeRefShape a = p.is_ref && !p.unread
                    ? probe_ref_shape(*arg_types[i]) : ProbeRefShape{};
                if (p.is_ref && !p.unread && !a.unread) {
                    const bool cv_drop = (a.is_const && !p.is_const)
                                         || (a.is_volatile && !p.is_volatile);
                    // A conversion function of another class may return the lvalue (5.1.2).
                    if (arg_types.size() > 1 && !p.is_rvalue_ref && !p.is_const) {
                        const Declaration* const sc = probe_resolve_class_decl(*src, st, scope);
                        const Declaration* const dc = probe_resolve_class_decl(*dst, st, ctor->owning_scope);
                        if (sc && sc != dc && sc->ast_node && sc->ast_node->kind == NodeKind::ClassDecl
                            && !(dc && converts_to_base(sc, dc, st))
                            && !class_has_no_conversion_function(*sc, 0, &st, st.instance_registry())) {
                            converts = true;
                            continue;
                        }
                    }
                    // ... nor (5.2) an lvalue of another fundamental type,
                    // which would need a temporary: `L(long&)` from `int&`.
                    if (!p.is_rvalue_ref && !p.is_const
                        && (!a.is_ref || a.is_rvalue_ref || cv_drop
                            || (src->kind == NodeKind::BuiltinType
                                && dst->kind == NodeKind::BuiltinType
                                && !types_equal_with_identity(*src, *dst, st.target_info())))) {
                        all_ok = false;
                        break;
                    }
                    if (p.is_rvalue_ref
                        && ((a.is_ref && !a.is_rvalue_ref) || cv_drop)) {
                        const Declaration* sc = probe_resolve_class_decl(*src, st, scope);
                        const Declaration* dc = probe_resolve_class_decl(*dst, st,
                                                                         ctor->owning_scope);
                        const bool related = sc && dc
                            ? (sc == dc || converts_to_base(sc, dc, st))
                            : (!sc && !dc && src->kind == NodeKind::BuiltinType
                               && dst->kind == NodeKind::BuiltinType
                               && types_equal_with_identity(*src, *dst, st.target_info()));
                        if (related) {
                            all_ok = false;
                            break;
                        }
                    }
                }
            }
            int r = conversion_rank(*src, *dst, st, scope,
                                     ctor->owning_scope,
                                     /*allow_udc=*/false,
                                     refbind::Category::Unknown);
            if (r == kRankIncompat) {
                // `S(std::string)` from a `const char*`, `X(int)` from a class.
                const auto is_class = [](const Declaration* d) {
                    return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl;
                };
                const Declaration* to = class_instance_for_type(*dst, st, ctor->owning_scope, st.instance_registry());
                if (undecided && (!to || to->template_decl_node)) {
                    // Its constructors are not known before the instance is made.
                    const Node* named = ast_helpers::peel_cv(peel_type_alias_chain(dst, st, ctor->owning_scope,
                                                                                    st.instance_registry()));
                    waits = waits || (named && named->kind == NodeKind::TemplateId && request_class_instance(*named, st));
                }
                // One argument becomes no object of `cls_decl` for its copy constructor ([over.best.ics]/4); one of several does.
                if (is_class(probe_resolve_class_decl(*src, st, scope))
                    || (is_class(to) && (to != cls_decl || arg_types.size() > 1))) {
                    converts = true;
                    continue;
                }
                all_ok = false;
                break;
            }
            score += r;
        }
        if (all_ok && (converts || to_ellipsis)) {
            converting.push_back(ctor);
            all_ok = false;
        }
        if (all_ok) {
            // [over.match.ctor]/1 — see the same-class pick above.
            if (!(copy_init && ctor->is_explicit)) {
                // #2425 — trivial / nothrow of the SELECTED constructor,
                // asked after the ranking (`ProbeCandidates::best_ok`):
                // asked first, `Cr(char) noexcept(false)` was dropped
                // and `Cr(int) noexcept` answered for a `char`.
                bool ok = !(require_trivial && !ctor_looks_trivial(*ctor));
                bool ctor_undecided = false;
                if (ok && require_nothrow && !ctor->is_deleted
                    && !(ctor_param_count(*ctor) == 0 && defaulted_without_exception_spec(*ctor->ast_node)
                             ? implicit_default_nothrow(cls_decl, st, &ctor_undecided)
                             : constructor_is_nothrow(*ctor, *cls_decl, arg_types.size(), st,
                                                      &ctor_undecided))) {
                    ok = false;
                }
                const bool deleted = ctor->is_deleted || probe_inaccessible(*ctor) || takes_a_barred_base(*ctor)
                    || inherited_constructor_deleted(*ctor, *cls_decl, st, &ctor_undecided);
                cands.add(score, deleted, ok, ctor_undecided, /*is_template=*/false, ctor);
            }
        }
    }
    if (cands.deleted_wins()) return false;
    if (cands.has_usable()) {
        // #2425 r2 — the constructor `T(declval<Args>()...)` selects
        // among the tied best, by the ranker a call runs (`C(int&&)`
        // over `C(const int&)` for an xvalue, [over.ics.rank]/3.2.3).
        auto rank = [&](const std::vector<const Declaration*>& tied) {
            std::vector<NodePtr> expressions;
            std::vector<const Node*> arguments;
            for (const Node* type : arg_types) {
                if (!type) return ProbeTiePick{};
                expressions.push_back(probe_argument_expression(*type));
                arguments.push_back(expressions.back().get());
            }
            PickProbe probe;
            const auto pick = pick_best(tied, arguments, st, scope, nullptr,
                                        st.instance_registry(), &probe, nullptr,
                                        /*report_equal_sequences=*/true);
            if (probe.undecided) return ProbeTiePick{};
            return ProbeTiePick{pick.concrete, probe.ambiguous};
        };
        return probe_selected_ok(cands, rank, undecided);
    }
    if (waits) {
        *undecided = true;
        return false;
    }
    // No constructor takes the arguments by standard conversions. One may
    // take them through a user-defined conversion of an argument (`X(int)`
    // from a class with `operator int`, `S(std::string)` from "s"), which a copy-
    // initialisation does not nest ([over.best.ics]/4), or through its
    // `...` ([over.ics.ellipsis]).
    if (require_trivial || arg_types.empty()) return false;
    std::vector<const Declaration*> candidates;
    for (const Declaration* ctor : converting) {
        if (copy_init && ctor->is_explicit) continue;
        if (copy_init && !(decl_has_c_ellipsis(*ctor) && ctor_param_count(*ctor) == 0)) continue;
        // The class's own copy / move constructor was asked above.
        const Node* p0 = ctor_param_type_at(*ctor, 0);
        const Node* d0 = p0 ? unwrap_type_for_probe(p0) : nullptr;
        if (arg_types.size() == 1 && d0 && probe_ref_shape(*p0).is_ref
            && (probe_leaf_name(*d0) == cls_decl->name
                || probe_resolve_class_decl(*d0, st, scope) == cls_decl)) continue;
        candidates.push_back(ctor);
    }
    if (candidates.empty()) return false;
    std::vector<NodePtr> expressions;
    std::vector<const Node*> arguments;
    for (const Node* type : arg_types) {
        if (!type) return false;
        expressions.push_back(probe_argument_expression(*type));
        arguments.push_back(expressions.back().get());
    }
    PickProbe probe;
    const auto pick = pick_best(candidates, arguments, st, scope, nullptr,
                                st.instance_registry(), &probe);
    if (probe.undecided && undecided) *undecided = true;
    const Declaration* winner = pick.concrete;
    if (!winner || probe.ambiguous || winner->is_deleted || probe_inaccessible(*winner)
        || inherited_constructor_deleted(*winner, *cls_decl, st, undecided)) return false;
    for (std::size_t i = 0; i < arguments.size() && i < ctor_param_count(*winner); ++i)
        if (const Node* const p = ctor_param_type_at(*winner, i);
            p && implicit_conversion_access_error(*arguments[i], *p, st, &st.root(), winner->owning_scope)) return false;
    if (!require_nothrow) return true;
    if (!constructor_is_nothrow(*winner, *cls_decl, arg_types.size(), st, undecided)) return false;
    // The conversions of the arguments run too.
    for (std::size_t i = 0; i < arg_types.size() && i < ctor_param_count(*winner); ++i) {
        const Node* const p = ctor_param_type_at(*winner, i);
        bool waits = false;
        const bool nothrow = p && can_construct_type(*p, {arg_types[i]}, st, winner->owning_scope, false, true,
                                                     /*copy_init=*/true, &waits);
        if (waits && undecided) *undecided = true;
        if (!nothrow) return false;
    }
    return true;
}

namespace {

// `Id<T>`, `const Id<T>&` for an alias template `Id`, or a `decltype`.
bool type_names_an_alias_template(const Node& t) {
    const Node* n = ast_helpers::peel_cv(&t);
    if (n->kind == NodeKind::ReferenceType && !n->children.empty() && n->children[0])
        n = ast_helpers::peel_cv(n->children[0].get());
    return n->kind == NodeKind::DecltypeExpr || (n->kind == NodeKind::TemplateId && template_id_names_alias_template(*n));
}

bool probe_assign(const Node& target_type,
                   const Node& source_type,
                   SymbolTable& st,
                   const Scope* scope,
                   bool require_trivial,
                   bool require_nothrow,
                   bool* undecided,
                   bool* by_implicit_of_base) {
    const Node* t = unwrap_type_for_probe(&target_type);
    const Node* u = unwrap_type_for_probe(&source_type);
    if (!t || !u) return false;

    // Built-in assignment ([expr.assign]/2-3): the right operand converts
    // to the left operand's type. Shared by the fundamental / pointer /
    // array arm and the enumeration arm below.
    auto builtin_assign = [&]() {
        // `T = U` for built-in / pointer / array T is only well-formed
        // when T is an lvalue. The only way to obtain a fundamental
        // lvalue type as the LHS of `=` is for `target_type` itself to
        // be a (non-rvalue, non-const) lvalue reference — assigning to
        // a prvalue or an rvalue reference fundamental is ill-formed.
        // Rvalue-ref shape encodes punct_id == LogicalAnd (`&&`).
        const bool t_is_lvalue_ref =
            target_type.kind == NodeKind::ReferenceType
            && target_type.punct_id != PunctuatorId::LogicalAnd;
        if (!t_is_lvalue_ref) return false;
        // Const-qualified lvalue (`const int&`) is also not assignable.
        if (target_type.children.size() >= 1
            && target_type.children[0]
            && target_type.children[0]->kind == NodeKind::QualifiedType
            && target_type.children[0]->keyword_id == KeywordId::Const) {
            return false;
        }
        int r = conversion_rank(*u, *t, st, scope, scope,
                                  /*allow_udc=*/false,
                                  refbind::Category::Unknown);   // probe types
        // Built-in assignment is trivial + nothrow.
        const Scope* at = scope ? scope : &st.root();
        if (r != kRankIncompat) return !converts_to_a_barred_base(*u, at, *t, at, st, at);
        // A class source converts by its conversion function first
        // ([expr.assign]/3, [conv.general]/3), an explicit one never.
        if (require_trivial) return false;
        const Declaration* source = class_instance_for_type(*u, st, at, st.instance_registry());
        if (!source) source = probe_resolve_class_decl(*u, st, scope);
        const ProbeRefShape shape = probe_ref_shape(source_type);
        if (!source || source->template_decl_node || !source->ast_node || shape.is_volatile
            || source->ast_node->kind != NodeKind::ClassDecl) return false;
        if (closure_converts_to(*u, source_type, *source, *t, st, at, undecided)) return true;
        const Declaration* conversion = nullptr;
        bool open = false;
        const bool found = user_conversion_exists(*u, source, *t, nullptr, st, at,
            shape.is_ref && !shape.is_rvalue_ref, shape.is_const, /*to_lvalue_ref=*/false,
            /*allow_explicit=*/false, &conversion, false, nullptr, nullptr, nullptr, &open);
        if (open && undecided) *undecided = true;
        return found && !open
            && (!require_nothrow || (conversion && conversion->ast_node
                && function_is_nothrow(*conversion->ast_node, st, conversion->owning_scope, undecided)));
    };
    if (t->kind == NodeKind::ArrayType) return false;   // no modifiable lvalue ([basic.lval]/9)
    if (t->kind == NodeKind::BuiltinType
        || t->kind == NodeKind::PointerType
        || t->kind == NodeKind::MemberPointerType) {
        return builtin_assign();
    }

    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return false;
    }

    const Declaration* cls_decl = probe_resolve_class_decl(*t, st, scope);
    // An enumeration has the built-in assignment of its own type
    // ([expr.assign]/2): no integral source converts to it.
    if (cls_decl && cls_decl->ast_node
        && cls_decl->ast_node->kind == NodeKind::EnumDecl) {
        return builtin_assign();
    }
    if (!cls_decl || !cls_decl->introduced_scope) return false;
    if (cls_decl->ast_node
        && cls_decl->ast_node->kind != NodeKind::ClassDecl) {
        return false;
    }
    Scope* cls_scope = cls_decl->introduced_scope;
    // Class-BODY scope: a class template's members sit one level below
    // `introduced_scope` (the TemplateParams scope), so `Box<int>` would
    // otherwise see no members.
    Scope* body = probe_class_body_scope(*cls_decl);
    if (!body) body = cls_scope;

    // The written shape of the source expression: an lvalue for `U&`, an
    // xvalue for `U&&` or `U` ([meta.unary.prop]: `declval<U>()`). A
    // ReferenceType node carrying neither `&` nor `&&` is unstamped and
    // has no category at all (the ReferenceType landmine): no answer.
    const ProbeRefShape src_shape = probe_ref_shape(source_type);
    bool src_unstamped = false;
    for (const Node* cur = &source_type; cur;
         cur = cur->children.empty() ? nullptr : cur->children[0].get()) {
        if (cur->kind == NodeKind::ReferenceType) {
            if (cur->punct_id != PunctuatorId::Amp
                && cur->punct_id != PunctuatorId::LogicalAnd) {
                src_unstamped = true;
            }
        } else if (cur->kind != NodeKind::QualifiedType) {
            break;
        }
    }
    if (src_unstamped) return false;
    // A const (volatile) object of class type is assignable only through
    // a const (volatile) `operator=`; neither implicit assignment
    // operator is one ([class.copy.assign]/2: `X& X::operator=(const X&)`).
    const ProbeRefShape target_shape = probe_ref_shape(target_type);
    const bool target_const = target_shape.is_const;
    const bool target_volatile = target_shape.is_volatile;
    const bool implicit_viable = !target_const && !target_volatile;
    // #2957 — [over.match.funcs]/5: a ref-qualified `operator=` binds its
    // implicit object parameter like a reference parameter: `&` (non-
    // const) needs an lvalue target, `&&` an rvalue one. `declval<T>()`
    // is an lvalue exactly when T is an lvalue reference.
    const bool target_lvalue = target_type.kind == NodeKind::ReferenceType
        && target_type.punct_id == PunctuatorId::Amp;
    auto object_viable = [&](const Declaration& op) {
        if (target_const && !op.is_const_method) return false;
        const MemberRefQual rq = member_ref_qual(&op);
        if (rq == MemberRefQual::Lvalue && !target_lvalue && !op.is_const_method)
            return false;
        if (rq == MemberRefQual::Rvalue && target_lvalue) return false;
        // A trailing requires-clause the class's instance makes false
        // takes the operator out of overload resolution ([over.match.
        // viable]/3) — std::variant's copy / move assignment over an
        // alternative that is not assignable ([variant.assign]/5,10).
        // An undecided constraint keeps it, as before.
        if (op.associated_constraints()) {
            const SubstitutionContext written_in(written_scope(op, st));
            const ConstraintResult cr = evaluate_associated_constraints(
                op.associated_constraints(), {}, {}, st, scope);
            if (!cr.satisfied && !cr.undecided) return false;
        }
        if (target_volatile
            && !(op.ast_node && op.ast_node->is_volatile_method)) {
            return false;
        }
        return true;
    };

    // Does the parameter type `dst` (written in scope `at`) name this
    // class — by its own name, the injected-class-name of a class
    // template (`const Box&` inside `Box<int>`), or a resolved pin?
    const std::string_view target_leaf = probe_leaf_name(*t);
    auto names_class = [&](const Node& dst, const Scope* at) {
        const std::string_view leaf = probe_leaf_name(dst);
        if (!leaf.empty()
            && (leaf == cls_decl->name || leaf == target_leaf)) {
            return true;
        }
        return probe_resolve_class_decl(dst, st, at) == cls_decl;
    };
    // The single parameter type of a member `operator=` declaration, or
    // null when `op` is not one.
    auto assign_param = [&](const Declaration* op) -> const Node* {
        if (!op || !op->ast_node || op->kind != DeclKind::Function) {
            return nullptr;
        }
        const Node& a = *op->ast_node;
        if (a.kind != NodeKind::FuncDef && a.kind != NodeKind::FuncDecl) {
            return nullptr;
        }
        if (a.children.size() < 2 || !a.children[1]) return nullptr;
        const Node& name = *a.children[1];
        if (name.kind != NodeKind::OperatorName
            || name.punct_id != PunctuatorId::Assign) {
            return nullptr;
        }
        if (ctor_param_count(*op) != 1) return nullptr;
        return ctor_param_type_at(*op, 0);
    };

    // [class.copy.assign]/1-3: a non-template `operator=` whose
    // parameter is the class (`C`, `C&`, `const C&`, …) is a copy
    // assignment; one taking `C&&` is a move assignment.
    bool user_copy_assign = false;
    bool user_move_assign = false;
    for (auto& [_, decls] : body->by_name) {
        for (Declaration* op : decls) {
            if (!op || op->owning_scope != body || op->is_template) continue;
            const Node* pt = assign_param(op);
            const Node* dst = pt ? unwrap_type_for_probe(pt) : nullptr;
            if (!dst || !names_class(*dst, op->owning_scope)) continue;
            const ProbeRefShape ps = probe_ref_shape(*pt);
            if (ps.is_ref && ps.is_rvalue_ref) user_move_assign = true;
            else user_copy_assign = true;
        }
    }
    // [class.copy.assign]/2,4,7: which implicit assignment operators the
    // class has, and which of them — and of its `= default` ones — are
    // deleted. ONE analysis, `semantics::assignment_operator_facts`
    // (intrinsics.cpp, beside `implicit_assignment_signatures`): bases,
    // class-type members through arrays, const and reference members,
    // the move members that delete the implicit copy, a capturing
    // closure. The lowering applies the same rules to its IR `Class`
    // (ir/lower_operators.cpp `refuse_deleted_assign`). Asked only when
    // a candidate needs it.
    bool facts_ready = false;
    semantics::AssignmentOperatorFacts facts;
    auto assign_facts = [&]() -> const semantics::AssignmentOperatorFacts& {
        if (!facts_ready) {
            facts = semantics::assignment_operator_facts(cls_decl, st);
            facts_ready = true;
            // A subobject's instance is not materialised yet: the answer
            // waits for a later fold (#2902).
            if (facts.pending && undecided) *undecided = true;
        }
        return facts;
    };
    // A class the analysis cannot see through (`known == false`: a
    // subobject whose class template specialisation is not materialised
    // yet — the trait then waits, `pending` — or a member type it does
    // not classify) keeps its implicit
    // operators declared and usable, the answer from the class's own
    // operators.
    auto settle = [](const ProbeCandidates& cands) {
        return !cands.deleted_wins() && cands.has_usable();
    };
    // A user-declared `operator=` of the class: 1 deleted, 0 usable,
    // -1 ignored (a defaulted move assignment defined as deleted, /7).
    // A `= default` one is deleted when the implicit one would be
    // ([dcl.fct.def.default]/5).
    auto user_op_state = [&](const Declaration& op, const ProbeRefShape& ps) {
        const bool defaulted = op.ast_node && op.ast_node->is_defaulted;
        if (defaulted && !op.is_deleted) {
            const auto& f = assign_facts();
            if (!f.known) return 0;
            if (ps.is_ref && ps.is_rvalue_ref) {
                return f.defaulted_move_deleted ? -1 : 0;
            }
            return f.defaulted_copy_deleted ? 1 : 0;
        }
        return op.is_deleted ? 1 : 0;
    };
    // [class.copy.assign]/9, of an `operator=` that is declared.
    auto trivial_operator = [&](const Declaration& op) {
        const Node* const param = assign_param(&op);
        if (!param || !op.ast_node || !op.ast_node->is_defaulted || op.is_template) return false;
        return probe_ref_shape(*param).is_rvalue_ref ? assign_facts().move_trivial : assign_facts().copy_trivial;
    };
    // Add the implicit copy / move assignment candidates, given the
    // score of binding each one's parameter (-1: does not bind).
    auto add_implicit = [&](ProbeCandidates& cands, int copy_score,
                            int move_score, bool converted_ok = true, bool waits = false, bool barred = false) {
        if (user_copy_assign || !implicit_viable) return;
        if (copy_score < 0 && move_score < 0) return;
        const auto& f = assign_facts();
        // #2955 — the implicit copy / move assignment is potentially-
        // throwing exactly when a subobject's is ([except.spec]/7).
        auto add_one = [&](int score, bool deleted, bool move) {
            bool u = waits;
            deleted = deleted || barred;
            const bool ok = deleted || (converted_ok && (!require_nothrow || implicit_copy_nothrow(cls_decl, true, move, st, &u))
                                        && (!require_trivial || (move ? f.move_trivial : f.copy_trivial)));
            cands.add(score, deleted, ok, u);
        };
        if (!f.known) {
            if (copy_score >= 0) add_one(copy_score, false, false);
            if (move_score >= 0 && !user_move_assign) add_one(move_score, false, true);
            return;
        }
        if (copy_score >= 0 && f.implicit_copy_declared) {
            add_one(copy_score, f.implicit_copy_deleted, false);
        }
        if (move_score >= 0 && !user_move_assign && f.implicit_move_usable) {
            add_one(move_score, false, true);
        }
    };
    // Copy-initialising the class from a source of ANOTHER type — the
    // conversion the parameter of a copy / move assignment takes
    // (explicit constructors excluded). Its result is a prvalue.
    auto implicitly_converts_to_class = [&]() {
        if (require_trivial) return false;
        const Scope* at = scope ? scope : &st.root();
        const Declaration* to_cls =
            class_decl_for_type(*t, st, at, st.instance_registry());
        if (!to_cls) return false;
        const Declaration* from_cls =
            class_decl_for_type(*u, st, at, st.instance_registry());
        const bool src_lvalue = src_shape.is_ref && !src_shape.is_rvalue_ref;
        const Node& given = src_shape.is_volatile && source_type.kind == NodeKind::ReferenceType
            && !source_type.children.empty() ? *source_type.children[0] : src_shape.is_volatile ? source_type : *u;
        return user_conversion_exists(given, from_cls, *t, to_cls, st, at,
                                      src_lvalue, src_shape.is_const,
                                      /*to_lvalue_ref=*/false);
    };
    // A parameter of the class type a converted prvalue initialises: by
    // value, `const C&`, or `C&&` — never a non-const `C&`.
    auto takes_prvalue = [](const ProbeRefShape& ps) {
        return !ps.is_ref || ps.is_rvalue_ref || ps.is_const;
    };
    // The implicit copy assignment `C& operator=(const C&)` (or `C&`,
    // /2), declared when the class declares no copy assignment of its
    // own, and the implicit move assignment `C& operator=(C&&)`.
    auto implicit_copy_param = [&]() {
        const auto& f = assign_facts();
        return ProbeRefShape{/*is_ref=*/true, /*is_rvalue_ref=*/false,
                             /*is_const=*/!f.known || f.implicit_copy_const};
    };
    const ProbeRefShape implicit_move_param{/*is_ref=*/true,
                                            /*is_rvalue_ref=*/true,
                                            /*is_const=*/false};
    // [namespace.udecl]/14: a using-declaration's `operator=` of a base
    // is hidden by one the class declares itself with the same
    // parameter-type-list, cv-qualification and ref-qualifier — it is no
    // candidate at all. The lists are compared by type identity
    // (#2425 r3: `operator=(I)` with `typedef int I;`, `operator=(const
    // int)`, `std::size_t` against `unsigned long`). A base operator
    // whose list is neither proven equal nor provably different is kept
    // in `maybe_hidden`: a tie it is part of proves no ambiguity.
    std::vector<const Declaration*> maybe_hidden;
    auto hidden_by_own = [&](const Declaration& op) {
        if (op.owning_scope == body || !op.ast_node) return false;
        for (auto& [_, own_decls] : body->by_name) {
            for (const Declaration* own : own_decls) {
                if (!own || own == &op || own->owning_scope != body || !own->ast_node) continue;
                if (!assign_param(own) || own->is_template != op.is_template) continue;
                if (own->is_const_method != op.is_const_method
                    || own->ast_node->is_volatile_method != op.ast_node->is_volatile_method
                    || member_ref_qual(own) != member_ref_qual(&op)) continue;
                if (function_param_lists_equal(own, &op, &st.target_info())) return true;
                if (!function_param_lists_provably_differ(own, &op, st.target_info()))
                    maybe_hidden.push_back(&op);
            }
        }
        return false;
    };
    // #2425 r2 — the operator `declval<T>() = declval<U>()` selects among
    // a tie the probe's score cannot break, by the ranker a call runs:
    // the implicit object argument is the target (its cv, its value
    // category — [over.match.funcs]/4-5), the argument the source
    // (`operator=(int&&)` over `operator=(const int&)` for an xvalue,
    // [over.ics.rank]/3.2.3).
    NodePtr source_expression;   // `declval<U>()`, built once
    ObjectArg target_object;
    target_object.is_const = target_const;
    target_object.is_volatile = target_volatile;
    target_object.is_rvalue = !target_shape.is_ref || target_shape.is_rvalue_ref;
    // `using B::operator=;` gives the operator the access it stands in ([namespace.udecl]/19).
    const auto barred_for_all = [&](const Declaration& op) {
        return op.owning_scope == body ? probe_inaccessible(op)
                                       : member_provably_inaccessible(*cls_decl, *cls_decl, op, &st.root());
    };
    auto rank_assign = [&](const std::vector<const Declaration*>& tied) {
        if (!source_expression) source_expression = probe_argument_expression(source_type);
        PickProbe probe;
        const auto pick = pick_best(tied, {source_expression.get()}, st, scope, nullptr,
                                    st.instance_registry(), &probe, &target_object,
                                    /*report_equal_sequences=*/true);
        if (probe.undecided) return ProbeTiePick{};
        bool proof = probe.ambiguous;
        for (const Declaration* d : tied)
            if (std::find(maybe_hidden.begin(), maybe_hidden.end(), d) != maybe_hidden.end())
                proof = false;
        return ProbeTiePick{pick.template_decl ? pick.template_decl : pick.concrete, proof};
    };

    // Implicit copy-assign / move-assign: same-class source is
    // assignable unless a user-declared same-class `operator=` that
    // is `= delete`d wins the match.
    // Trivial/nothrow probes must NOT short-circuit
    // past a user-declared same-class operator= (#341): one exists →
    // it decides; none → the implicit assign is trivial and noexcept.
    {
        const Declaration* src_cls = probe_resolve_class_decl(*u, st, scope);
        if (src_cls == cls_decl) {
            ProbeCandidates same_cls;
            NodePtr same_cls_source;   // `declval<U>()` for a template, built once
            for (auto& [_, decls] : body->by_name) {
                for (Declaration* op : decls) {
                    const Node* pt = assign_param(op);
                    const Node* dst = pt ? unwrap_type_for_probe(pt)
                                         : nullptr;
                    if (!dst) continue;
                    const Node& a = *op->ast_node;
                    if (!object_viable(*op) || hidden_by_own(*op)) continue;
                    // #2958 — an `operator=` TEMPLATE takes part in this
                    // pick too, as `probe_construct`'s same-class pick
                    // takes a constructor template: deduced from
                    // `declval<U>()`, its parameter a reference to this
                    // class scored like the copy / move assignments'
                    // ([over.ics.rank]/3.2.3, /3.2.6). `add` gives a tie
                    // to the non-template ([over.match.best]/2.4). Before,
                    // `U&` with `U = T3` never ranked against the implicit
                    // `const T3&`. Anything the deduction cannot settle,
                    // or a parameter of another type, stays out as before.
                    if (op->is_template) {
                        if (!op->template_decl_node) continue;
                        if (!same_cls_source) {
                            same_cls_source = probe_argument_expression(source_type);
                        }
                        SubstitutionMap mapping;
                        SubstitutionPackMap packs;
                        std::vector<NodePtr> storage;
                        bool rank_undecided = false;
                        const int r = rank_template_candidate(*op, {same_cls_source.get()},
                            st, scope, nullptr, mapping, packs, storage, nullptr,
                            st.instance_registry(), &rank_undecided, nullptr, &rank_undecided);
                        if (r == kRankIncompat || rank_undecided) continue;
                        SubstitutionResult sub = substitute(*pt, mapping, packs,
                                                            st.target_info());
                        if (!sub.ok || !sub.tree) continue;
                        const ProbeRefShape ps = probe_ref_shape(*sub.tree);
                        if (ps.unread || !ps.is_ref) continue;
                        const Node* sdst = unwrap_type_for_probe(sub.tree.get());
                        if (!sdst || probe_resolve_class_decl(*sdst, st, scope) != cls_decl) {
                            continue;
                        }
                        const int tb = probe_bind_score(ps, probe_ref_shape(source_type));
                        if (tb < 0) continue;
                        bool op_undecided = false;
                        bool ok = !require_trivial;
                        if (ok && require_nothrow && !op->is_deleted
                            && !function_is_nothrow(a, st, op->owning_scope, &op_undecided,
                                                    &mapping, &packs)) {
                            ok = false;
                        }
                        same_cls.add(kRankExact + tb, op->is_deleted || barred_for_all(*op),
                                     ok, op_undecided, /*is_template=*/true, op);
                        continue;
                    }
                    // Viability via conversion_rank (it answers
                    // without a scope cursor, which
                    // probe_resolve_class_decl cannot), then the
                    // copy-vs-move tiebreak the unwrapped rank erases.
                    int cr = conversion_rank(*u, *dst, st, scope,
                                              op->owning_scope,
                                              /*allow_udc=*/false,
                                              refbind::Category::Unknown);
                    if (cr == kRankIncompat) {
                        // Injected-class-name parameter of a class
                        // template — same class, exact match.
                        if (probe_leaf_name(*dst) != cls_decl->name) {
                            continue;
                        }
                        cr = kRankExact;
                    }
                    int b = probe_bind_score(probe_ref_shape(*pt),
                                              probe_ref_shape(source_type));
                    if (b < 0) continue;
                    const int state = names_class(*dst, op->owning_scope)
                        ? user_op_state(*op, probe_ref_shape(*pt))
                        : (op->is_deleted ? 1 : 0);
                    if (state < 0) continue;
                    const bool deleted = state == 1 || barred_for_all(*op);   // #2959
                    // #2425 — trivial / nothrow is a property of the
                    // operator overload resolution SELECTS, asked after
                    // ranking (`ProbeCandidates::best_ok`): the copy
                    // assignment that `S&&` also binds does not decide
                    // `is_nothrow_move_assignable` for a class whose
                    // move assignment is noexcept.
                    bool ok = !require_trivial || trivial_operator(*op);
                    bool op_undecided = false;
                    // `operator=(C)` has a copy of the operand made.
                    if (ok && !deleted && !probe_ref_shape(*pt).is_ref) {
                        if (!same_cls_source) same_cls_source = probe_argument_expression(source_type);
                        ok = parameter_initialised(*pt, op->owning_scope, *same_cls_source, st, scope) != false;
                    }
                    // #2955 — one defaulted without a noexcept-specifier
                    // has the implicit exception specification.
                    if (ok && require_nothrow && !deleted
                        && !(defaulted_without_exception_spec(a)
                                 ? implicit_copy_nothrow(cls_decl, true,
                                       probe_ref_shape(*pt).is_rvalue_ref, st,
                                       &op_undecided)
                                 : function_is_nothrow(a, st, op->owning_scope,
                                                       &op_undecided))) {
                        ok = false;
                    }
                    same_cls.add(cr + b, deleted, ok, op_undecided,
                                 /*is_template=*/false, op);
                }
            }
            if (!user_copy_assign && implicit_viable) {
                const int bc = probe_bind_score(implicit_copy_param(), src_shape);
                const int bm = probe_bind_score(implicit_move_param, src_shape);
                add_implicit(same_cls, bc < 0 ? -1 : kRankExact + bc,
                             bm < 0 ? -1 : kRankExact + bm);
            }
            // Where none binds the source, `operator=(int)` may take what a conversion function gives.
            if (!same_cls.none()) return settle(same_cls) && probe_selected_ok(same_cls, rank_assign, undecided);
        }
    }

    // Find `operator=` overloads in class scope. Their NameRef name
    // is an OperatorName, not a NameRef text. cpplet's scope_builder
    // registers them under a synthetic spelling — find by walking
    // the class scope's direct members and matching ast_node shape.
    // A derived-class source reaches a base's copy assignment by a
    // derived-to-base conversion, any other one by a converting
    // constructor (a prvalue of the class).
    const bool derived_source =
        conversion_rank(*u, *t, st, scope, scope, /*allow_udc=*/false,
                        refbind::Category::Unknown) != kRankIncompat;
    // `using B::operator=;` brings the implicit operators of `B` as well ([namespace.udecl]/1), which are
    // no declarations here: they take a `B`, or an object of a class derived from it. `owner`: that `B`.
    const Declaration* const source = derived_source || !implicit_viable || !st.instance_registry()
        ? nullptr : probe_resolve_class_decl(*u, st, scope);
    const Declaration* owner = source ? cls_decl : nullptr;
    bool barred = false;
    for (bool directly = false; owner && !directly;) {
        const NodePtr base =
            base_whose_assignment_takes(*owner, *source, st, *st.instance_registry(), directly, &barred);
        owner = base ? class_decl_for_type(*base, st, owner->introduced_scope, st.instance_registry()) : nullptr;
    }
    const auto of_class = [&](const Node& param, const Declaration& op) -> const Declaration* {
        const Node* const named = unwrap_type_for_probe(&param);
        return named ? probe_resolve_class_decl(*named, st, op.owning_scope) : nullptr;
    };
    // How well a parameter of the class of the source binds it, for the choice between those and a declared one.
    const auto binds = [&](const Node& param, const Declaration& op) {
        const ProbeRefShape shape = probe_ref_shape(param);
        return owner && shape.is_ref && of_class(param, op) == source ? std::max(0, probe_bind_score(shape, src_shape)) : 0;
    };
    // ... to a base that may be ambiguous or not accessible: the operator is viable, and its call ill-formed.
    const auto from_barred_base = [&](const Node& param, const Scope* written) {
        const Scope* const at = scope ? scope : &st.root();
        return converts_to_a_barred_base(*u, at, param, written ? written : at, st, at);
    };
    int converts = -1;   // implicitly_converts_to_class(), asked once
    auto converts_to_class = [&]() {
        if (converts < 0) converts = implicitly_converts_to_class() ? 1 : 0;
        return converts == 1;
    };
    // The conversion, and the end of the object it makes, are part of the assignment expression.
    std::optional<bool> quiet_conversion;
    auto conversion_ok = [&](bool& waits) {
        if (!require_nothrow) return true;
        if (!quiet_conversion) {
            bool open = false;
            quiet_conversion = can_construct_type(*t, {&source_type}, st, scope ? scope : &st.root(), false, true,
                                                  /*copy_init=*/true, &open);
            if (open) { quiet_conversion.reset(); waits = true; return false; }
        }
        return *quiet_conversion;
    };
    ProbeCandidates cands;
    // #2425 — trivial / nothrow is asked of the operator the ranking
    // SELECTS, after it (see `ProbeCandidates::best_ok`): asked first, a
    // throwing best match was dropped and a worse nothrow one answered,
    // and a TEMPLATE's condition was read on the primary, undecided, and
    // dropped the candidate. A template is ranked with its deduced
    // arguments, and its condition decided with them (#2899's
    // `function_is_nothrow` mapping).
    auto selected_ok = [&](const Node& a, const Declaration& op,
                           const SubstitutionMap* mapping,
                           const SubstitutionPackMap* packs, bool& op_undecided) {
        // `operator=(T)` copies the operand, by a constructor that may be deleted.
        const Node* const param = assign_param(&op);
        if (param && !probe_ref_shape(*param).is_ref) {
            if (!source_expression) source_expression = probe_argument_expression(source_type);
            const SubstitutionResult made = mapping && packs ? substitute(*param, *mapping, *packs, st.target_info())
                                                             : SubstitutionResult{};
            const Node* const type = !mapping ? param : made.ok ? made.tree.get() : nullptr;
            if (type && parameter_initialised(*type, mapping ? scope : op.owning_scope, *source_expression, st,
                                              scope) == false) return false;
        }
        if (require_trivial && !trivial_operator(op)) return false;
        if (require_nothrow && !op.is_deleted && !mapping && param && op.owning_scope != body
            && defaulted_without_exception_spec(a))   // of a base
            return implicit_copy_nothrow(op.owning_scope->owning_decl, true, probe_ref_shape(*param).is_rvalue_ref, st,
                                         &op_undecided);
        if (require_nothrow && !op.is_deleted
            && !function_is_nothrow(a, st, op.owning_scope, &op_undecided,
                                    mapping, packs)) {
            return false;
        }
        return true;
    };
    for (auto& [_, decls] : body->by_name) {
        for (Declaration* op : decls) {
            const Node* pt = assign_param(op);
            if (!pt) continue;
            const Node& a = *op->ast_node;
            if (!object_viable(*op) || hidden_by_own(*op)) continue;
            // `operator=(It<C>&)` with `template <class C> using It = decltype(dv<C&>().begin());`
            NodePtr plain;
            if (!op->is_template && type_names_an_alias_template(*pt)) {
                if (undecided && request_constraint_decltype_classes(*pt, st, op->owning_scope)) {
                    *undecided = true;
                    return false;
                }
                if (pt->kind == NodeKind::ReferenceType) {
                    if ((plain = refbind::reference_behind_alias(*pt, st))) pt = plain.get();
                } else if (const Node* const meant = type_behind_alias_template(*pt, st)) {
                    pt = meant;
                }
            }
            const Node* dst = unwrap_type_for_probe(pt);
            if (!dst) continue;
            if (op->is_template) {
                if (!op->template_decl_node) continue;
                if (!source_expression) source_expression = probe_argument_expression(source_type);
                SubstitutionMap mapping;
                SubstitutionPackMap packs;
                std::vector<NodePtr> storage;
                bool rank_undecided = false;
                const int r = rank_template_candidate(*op, {source_expression.get()},
                    st, scope, nullptr, mapping, packs, storage, nullptr,
                    st.instance_registry(), &rank_undecided, nullptr, &rank_undecided);
                if (rank_undecided && undecided) *undecided = true;
                if (r == kRankIncompat) continue;
                bool op_undecided = false;
                const bool ok = selected_ok(a, *op, &mapping, &packs, op_undecided);
                const SubstitutionResult made = owner ? substitute(*pt, mapping, packs, st.target_info()) : SubstitutionResult{};
                cands.add(r + (made.ok && made.tree ? binds(*made.tree, *op) : 0), op->is_deleted || barred_for_all(*op), ok, op_undecided,
                          /*is_template=*/true, op);
                continue;
            }
            bool op_undecided = false;
            bool ok = selected_ok(a, *op, nullptr, nullptr, op_undecided);
            // A copy / move assignment's parameter is the class itself:
            // its argument is copy-initialised from the source, through
            // a converting constructor too ([over.best.ics]/4 forbids no
            // user-defined conversion here) — `v = 1.5f` for a variant,
            // `b = vec` for a class constructible from a vector. The
            // converted prvalue binds `C`, `const C&` and `C&&` only.
            if (!op->is_template && names_class(*dst, op->owning_scope)) {
                const ProbeRefShape ps = probe_ref_shape(*pt);
                const int state = user_op_state(*op, ps);
                if (state == -1) continue;
                int score = -1;
                if (derived_source) {
                    const int b = probe_bind_score(ps, src_shape);
                    if (b >= 0) score = kRankConversion + b;
                } else if (takes_prvalue(ps) && converts_to_class()) {
                    score = kRankUserConversion + (ps.is_rvalue_ref ? 0 : 1);
                    ok = ok && conversion_ok(op_undecided);
                }
                if (score < 0) continue;
                cands.add(score, state == 1 || barred_for_all(*op) || (derived_source && from_barred_base(*t, nullptr)), ok,
                          op_undecided, /*is_template=*/false, op);
                continue;
            }
            // `operator=(A&)` takes no rvalue, `operator=(A&&)` no lvalue and nothing `const` ([dcl.init.ref]/5).
            const Node& given = source_type.kind == NodeKind::ReferenceType && !source_type.children.empty()
                ? *source_type.children[0] : source_type;
            if (pt->kind == NodeKind::ReferenceType
                && reference_param_refuses_argument(*pt, given,
                       src_shape.is_ref && !src_shape.is_rvalue_ref ? refbind::Category::LValue : refbind::Category::XValue,
                       st, scope, op->owning_scope)) continue;
            int r = conversion_rank(*u, *dst, st, scope, op->owning_scope,
                                      /*allow_udc=*/false,
                                      refbind::Category::Unknown);
            if (r != kRankIncompat) {
                cands.add(r + binds(*pt, *op),
                          op->is_deleted || barred_for_all(*op) || from_barred_base(*dst, op->owning_scope), ok,
                          op_undecided, /*is_template=*/false, op);
                continue;
            }
            // #2957 — [over.best.ics]/6, [over.ics.user]: a user-defined
            // conversion sequence initialises the parameter too — the
            // source's conversion function (`Src::operator int()` for
            // `S::operator=(int)`) or a converting constructor of the
            // parameter's class. For `is_nothrow_assignable` the
            // conversion is part of the assignment expression, so its
            // exception specification counts as well.
            if (require_trivial) continue;
            const Scope* at = scope ? scope : &st.root();
            const Declaration* from_cls =
                class_decl_for_type(*u, st, at, st.instance_registry());
            const Declaration* to_cls =
                class_decl_for_type(*dst, st, at, st.instance_registry());
            if (!from_cls && !to_cls) continue;
            const ProbeRefShape ps = probe_ref_shape(*pt);
            const bool to_lref = ps.is_ref && !ps.is_rvalue_ref && !ps.is_const;
            const Declaration* via = nullptr;
            bool conv_undecided = false;
            if (!user_conversion_exists(src_shape.is_volatile ? given : *u, from_cls, *dst, to_cls, st, at,
                                        src_shape.is_ref && !src_shape.is_rvalue_ref,
                                        src_shape.is_const, to_lref,
                                        /*allow_explicit=*/false, &via,
                                        /*ranking=*/false, nullptr, nullptr,
                                        nullptr, &conv_undecided)) {
                if (conv_undecided && undecided) *undecided = true;
                continue;
            }
            bool conv_ok = ok;
            if (conv_ok && require_nothrow && via && via->ast_node
                && !function_is_nothrow(*via->ast_node, st, via->owning_scope,
                                        &op_undecided)) {
                conv_ok = false;
            }
            cands.add(kRankUserConversion, op->is_deleted || barred_for_all(*op),
                      conv_ok, op_undecided || conv_undecided,
                      /*is_template=*/false, op);
        }
    }
    // No user-declared copy assignment: the implicit ones
    // ([class.copy.assign]/2,4), possibly deleted (/7). The converted
    // prvalue binds `const C&` and `C&&`, never `C&`.
    if (!user_copy_assign && implicit_viable) {
        if (derived_source) {
            const int bc = probe_bind_score(implicit_copy_param(), src_shape);
            const int bm = probe_bind_score(implicit_move_param, src_shape);
            add_implicit(cands, bc < 0 ? -1 : kRankConversion + bc,
                         bm < 0 ? -1 : kRankConversion + bm, true, false, from_barred_base(*t, nullptr));
        } else if (converts_to_class()) {
            bool waits = false;
            const bool ok = conversion_ok(waits);
            add_implicit(cands,
                         implicit_copy_param().is_const ? kRankUserConversion + 1 : -1,
                         kRankUserConversion, ok, waits);
        }
    }
    int of_base = kProbeNoMatch;   // the best of its implicit operators
    if (owner) {
        const auto add_of_base = [&](bool move, bool deleted, bool trivial, bool copy_const) {
            const int bind = probe_bind_score(ProbeRefShape{true, move, !move && copy_const}, src_shape);
            bool hidden = bind < 0;   // by one of the same parameter ([namespace.udecl]/14)
            for (auto& [_, decls] : body->by_name)
                for (const Declaration* op : decls) {
                    const Node* const param = op && op->owning_scope == body && !op->is_template ? assign_param(op) : nullptr;
                    const ProbeRefShape shape = param ? probe_ref_shape(*param) : ProbeRefShape{};
                    hidden = hidden || (shape.is_ref && shape.is_rvalue_ref == move && shape.is_const == (!move && copy_const)
                                        && of_class(*param, *op) == owner);
                }
            if (hidden) return;
            bool waits = false;
            const bool ok = (!require_trivial || trivial)
                && (!require_nothrow || implicit_copy_nothrow(owner, true, move, st, &waits));
            const int score = (source == owner ? kRankExact : kRankConversion) + bind;
            if (!deleted && !barred) of_base = std::min(of_base, score);
            cands.add(score, deleted || barred, ok, waits);
        };
        const semantics::AssignmentOperatorFacts of = semantics::assignment_operator_facts(owner, st);
        if (of.pending && undecided) *undecided = true;
        if (of.implicit_copy_declared || !of.known)
            add_of_base(false, of.implicit_copy_deleted, of.copy_trivial, of.implicit_copy_const);
        if (of.implicit_move_usable) add_of_base(true, false, of.move_trivial, true);
    }
    if (!settle(cands)) return false;
    if (by_implicit_of_base) *by_implicit_of_base = cands.best_usable == of_base && !cands.best_is_template;
    return probe_selected_ok(cands, rank_assign, undecided);
}

}  // namespace

// See overload_internal.h.
bool assigned_by_implicit_of_base(const Node& target, const Node& source, SymbolTable& st, const Scope* scope) {
    bool undecided = false, by_base = false;
    return probe_assign(target, source, st, scope, false, false, &undecided, &by_base) && by_base && !undecided;
}

namespace {

// #2955 — [except.spec]/7: the implicitly-declared copy / move
// constructor or assignment operator of `cls` (or one defaulted on its
// first declaration without a noexcept-specifier) is potentially-
// throwing exactly when a function it calls to initialise or assign a
// subobject is. Each direct base and non-static data member (an array
// through its element) is asked, by the same probe, whether its copy /
// move from `const B&` / `B&&` is nothrow; a reference member always
// is. `undecided` is raised when a subobject's answer waits.
bool implicit_copy_nothrow(const Declaration* cls, bool assignment, bool move,
                           SymbolTable& st, bool* undecided) {
    if (!cls) return false;
    static thread_local int depth = 0;
    if (depth >= 16) {
        if (undecided) *undecided = true;
        return false;
    }
    struct Guard {
        int& d;
        explicit Guard(int& v) : d(v) { ++d; }
        ~Guard() { --d; }
    } guard(depth);
    auto subobject_nothrow = [&](const Node& type, const Scope* scope, const Declaration* as_base) {
        const Node* t = &type;
        for (int hop = 0; t && hop < 16; ++hop) {
            const Node* core = ast_helpers::peel_cv(t);
            if (!core || core->kind != NodeKind::ArrayType || core->children.empty()) break;
            t = core->children[0].get();
        }
        if (!t) return false;
        const Node* core = ast_helpers::peel_cv(t);
        if (core && core->kind == NodeKind::ReferenceType) return true;
        NodePtr source = deep_copy(*t);
        if (!move) {
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->children.push_back(std::move(source));
            source = std::move(cv);
        }
        auto source_ref = std::make_unique<Node>();
        source_ref->kind = NodeKind::ReferenceType;
        source_ref->punct_id = move ? PunctuatorId::LogicalAnd : PunctuatorId::Amp;
        source_ref->children.push_back(std::move(source));
        NodePtr target;
        if (assignment) {
            target = std::make_unique<Node>();
            target->kind = NodeKind::ReferenceType;
            target->punct_id = PunctuatorId::Amp;
            target->children.push_back(deep_copy(*t));
        }
        auto probe = [&](bool require_nothrow, bool* waits) {
            const SubobjectAsked asked(true, as_base);
            return assignment
                ? probe_assign(*target, *source_ref, st, scope, false, require_nothrow, waits)
                : probe_construct(*t, {source_ref.get()}, st, scope, false, require_nothrow,
                                  false, nullptr, waits);
        };
        bool waits = false;
        if (probe(true, &waits)) return true;
        if (waits) {
            if (undecided) *undecided = true;
            return false;
        }
        // One-sided: only a subobject the probe can copy / move at all,
        // and not without throwing, is evidence. A subobject it cannot
        // model (an anonymous union, a closure) keeps the answer the
        // implicit member always had.
        return !probe(false, nullptr);
    };
    // `Declaration::bases` holds the template of a base that is a specialisation.
    const auto bases = concrete_member_bases(cls, st, st.instance_registry());
    if (!verdict_bases_known(*cls, &bases) && !semantics::in_final_fold()) {
        if (undecided) *undecided = true;
        return false;
    }
    for (const Declaration* base : bases) {
        if (!base) continue;
        NodePtr name = base->is_specialization ? semantics::instance_type_node(*base, *cls->ast_node, st.instance_registry()) : nullptr;
        if (!name) {
            name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = base->name;
            name->resolved_decl = const_cast<Declaration*>(base);
        }
        if (!subobject_nothrow(*name, base->owning_scope, base)) return false;
    }
    for (const Declaration* member : semantics::own_data_members(cls, st)) {
        if (!member || !member->ast_node || member->ast_node->children.empty()
            || !member->ast_node->children[0]) continue;
        if (!subobject_nothrow(*member->ast_node->children[0], member->owning_scope, nullptr)) {
            return false;
        }
    }
    return true;
}

// The members a default constructor of `cls` initializes, those of its anonymous structs and
// unions among them ([class.union.anon]/1); a union initializes none but the one with an
// initializer ([class.base.init]/9).
std::vector<const Declaration*> default_initialized_members(const Declaration* cls) {
    std::vector<const Declaration*> out = semantics::own_data_members(cls);
    if (!cls || !cls->ast_node || !cls->introduced_scope) return out;
    const auto body_of = [](const Node& decl) -> const Node* {
        for (const auto& c : decl.children) if (c && c->kind == NodeKind::ClassBody) return c.get();
        return nullptr;
    };
    const auto has_initializer = [](const Node& field) {
        const std::size_t at = field.kind == NodeKind::BitFieldDecl ? 3 : 2;
        return field.children.size() > at && field.children[at];
    };
    const std::function<void(const Node&, bool)> add = [&](const Node& body, bool in_union) {
        for (const auto& m : body.children) {
            const Node* n = m.get();
            while (n && n->kind == NodeKind::DeclModifierList)
                n = n->children.empty() ? nullptr : n->children.back().get();
            if (!n) continue;
            const bool unnamed = n->kind == NodeKind::ClassDecl && !n->children.empty() && n->children[0]
                && n->children[0]->kind == NodeKind::ClassBody;
            if (unnamed) add(*n->children[0], in_union || n->keyword_id == KeywordId::Union);
            if ((n->kind != NodeKind::VarDecl && n->kind != NodeKind::BitFieldDecl && n->kind != NodeKind::FieldDecl)
                || (in_union && !has_initializer(*n)) || n->children.size() < 2 || !n->children[1]) continue;
            const auto* const found = cls->introduced_scope->find_direct(n->children[1]->text);
            if (!found) continue;
            for (const Declaration* d : *found)
                if (d && d->kind == DeclKind::Variable && d->ast_node == n && !d->is_static_member) out.push_back(d);
        }
    };
    const Node* const body = body_of(*cls->ast_node);
    if (!body) return out;
    if (cls->ast_node->keyword_id == KeywordId::Union)
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [&](const Declaration* d) { return !d->ast_node || !has_initializer(*d->ast_node); }),
                  out.end());
    for (const auto& m : body->children)
        if (m && m->kind == NodeKind::ClassDecl && !m->children.empty() && m->children[0]
            && m->children[0]->kind == NodeKind::ClassBody)
            add(*m->children[0], m->keyword_id == KeywordId::Union);
    return out;
}

const Node* member_initializer(const Node& field) {
    const std::size_t at = field.kind == NodeKind::BitFieldDecl ? 3 : 2;
    return field.children.size() > at ? field.children[at].get() : nullptr;
}

bool member_initializer_throws(const Declaration& member, SymbolTable& st, bool* waits);

// Do the constructors and conversions that initialize an object of a type from a list promise
// not to throw ([dcl.init.list]/3, [dcl.init.aggr])? True and false are proofs. The clauses
// themselves are asked elsewhere. `scope` is where the list is written.
struct ListInitialization {
    using Answer = std::optional<bool>;
    using Clauses = ChildList;
    SymbolTable& st;
    const Scope* scope;
    bool* waits;

    static Answer both(Answer a, Answer b) {
        if (a == false || b == false) return false;
        return a && b ? a : std::nullopt;
    }

    const Declaration* class_of(const Node& type, const Scope* at) const {
        const Declaration* const cls = class_instance_for_type(type, st, at, st.instance_registry());
        if (!cls && type.kind == NodeKind::TemplateId && waits && !semantics::in_final_fold()
            && request_class_instance(type, st)) *waits = true;
        return cls;
    }

    // From `{}`, or by the default constructor.
    Answer from_nothing(const Node& type, const Scope* at) const {
        const Node* const core = list_type_core(&type, st, at, st.instance_registry());
        if (!core) return std::nullopt;
        if (core->kind == NodeKind::ArrayType || names_scalar_type(core, st, at, /*enums=*/true)) {
            Clauses none;
            std::size_t pos = 0;
            return core->kind == NodeKind::ArrayType ? array(*core, at, none, pos) : Answer(true);
        }
        const Declaration* const cls = class_of(*core, at);
        if (!cls) return std::nullopt;
        if (semantics::is_aggregate_class(cls)) {
            Clauses none;
            std::size_t pos = 0;
            return parts(*cls, none, pos);
        }
        bool unread = false;
        if (probe_construct(*core, {}, st, at, false, true, false, nullptr, &unread)) return true;
        if (unread || !probe_construct(*core, {}, st, at, false, false, false, nullptr, &unread) || unread) {
            if (unread && waits && !semantics::in_final_fold()) *waits = true;
            return std::nullopt;
        }
        return false;
    }

    // From `init`, an expression or a list.
    Answer object(const Node& type, const Scope* at, const Node& init, bool copy) const {
        static thread_local int depth = 0;
        if (depth >= 16) return std::nullopt;
        struct Guard { Guard() { ++depth; } ~Guard() { --depth; } } guard;
        const InstanceRegistry* const registry = st.instance_registry();
        const Node* const core = list_type_core(&type, st, at, registry);
        if (!core) return std::nullopt;
        if (init.kind != NodeKind::InitList) {
            if (core->kind == NodeKind::ArrayType)
                return init.kind == NodeKind::StringLit ? Answer(true) : std::nullopt;
            return initialization_nothrow(type, at, {&init}, st, scope, copy, waits);
        }
        const Clauses& clauses = init.children;
        if (std::any_of(clauses.begin(), clauses.end(),
                        [](const NodePtr& c) { return !c || c->kind == NodeKind::PackExpansion; })) return std::nullopt;
        if (clauses.empty()) return from_nothing(*core, at);
        const Node* const only = clauses.size() == 1 ? clauses[0].get() : nullptr;
        if (core->kind == NodeKind::ArrayType) {
            if (only && only->kind == NodeKind::StringLit) return true;
            std::size_t pos = 0;
            return array(*core, at, clauses, pos);
        }
        if (names_scalar_type(core, st, at, /*enums=*/true))
            return only ? object(type, at, *only, copy) : std::nullopt;
        const Declaration* const cls = class_of(*core, at);
        if (!cls) return std::nullopt;
        if (semantics::is_aggregate_class(cls)) {
            if (only && takes_whole(*core, *cls, at, *only))
                return initialization_nothrow(type, at, {only}, st, scope, copy, waits);
            std::size_t pos = 0;
            return parts(*cls, clauses, pos);
        }
        for (const Declaration* c : class_constructor_candidates(*cls, &st)) {
            const Node* const p = c && param_count_min(*c) <= 1 ? param_type_at(*c, 0) : nullptr;
            const auto element = p ? initializer_list_element(*p, st, c->owning_scope, registry) : nullptr;
            if (!element) continue;
            const auto taken = list_argument_taken(init, *p, st, scope, c->owning_scope).taken;
            if (taken == ListArgument::Taken::No) continue;
            if (taken == ListArgument::Taken::Unknown || c->is_template) return std::nullopt;
            bool undecided = false;
            Answer all = call_is_nothrow(*c->ast_node, 1, st, c->owning_scope, &undecided);
            if (undecided) return std::nullopt;
            for (const NodePtr& x : clauses) all = both(all, object(*element, c->owning_scope, *x, true));
            return all;
        }
        // The one parameter that `{x}` initializes is initialized from `x` too.
        if (only && only->kind == NodeKind::InitList && only->children.size() == 1) return object(type, at, *only, copy);
        if (only && only->kind == NodeKind::InitList && only->children.empty()) {
            // `X{{}}` runs a constructor with one argument, or copies what `X{}` makes.
            Answer all;
            for (const Declaration* c : class_constructor_candidates(*cls, &st)) {
                if (!c || !c->ast_node || param_count_min(*c) > 1) continue;
                bool undecided = false;
                const bool quiet = call_is_nothrow(*c->ast_node, 1, st, c->owning_scope, &undecided);
                if (undecided || (all && *all != quiet)) return std::nullopt;
                all = quiet;
            }
            return all;
        }
        std::vector<const Node*> values;
        for (const NodePtr& c : clauses) {
            if (c->kind == NodeKind::InitList || c->kind == NodeKind::DesignatedInit) return std::nullopt;
            values.push_back(c.get());
        }
        return initialization_nothrow(*core, at, values, st, scope, false, waits);
    }

    // Is the clause `c` an object of the aggregate `cls`, or does it convert to one
    // ([dcl.init.aggr]/14)? Otherwise it initializes the first element.
    bool takes_whole(const Node& type, const Declaration& cls, const Scope* at, const Node& c) const {
        if (c.kind == NodeKind::InitList) return false;
        const NodePtr from = infer_operand_type(c, st, scope, st.instance_registry());
        const Declaration* const source = from
            ? class_instance_for_type(strip_cv_ref(*from), st, scope, st.instance_registry()) : nullptr;
        return source && (source == &cls || is_derived_from(source, &cls)
                          || initialization_nothrow(type, at, {&c}, st, scope, true).has_value());
    }

    // The next element, of `type`, from the clause at `pos` or from none.
    Answer element(const Node& type, const Scope* at, const Declaration* member, const Clauses& clauses,
                   std::size_t& pos) const {
        if (pos >= clauses.size()) {
            const Node* const init = member ? member_initializer(*member->ast_node) : nullptr;
            if (!init) return from_nothing(type, at);
            bool later = false;
            if (member_initializer_throws(*member, st, &later)) return false;
            if (later && waits) *waits = true;
            return later ? std::nullopt : Answer(true);
        }
        const Node& c = *clauses[pos];
        const Node* const core = list_type_core(&type, st, at, st.instance_registry());
        if (!core) return std::nullopt;
        if (c.kind != NodeKind::InitList && c.kind != NodeKind::StringLit) {
            if (core->kind == NodeKind::ArrayType) return array(*core, at, clauses, pos);
            const Declaration* const cls = names_scalar_type(core, st, at, /*enums=*/true) ? nullptr : class_of(*core, at);
            if (cls && semantics::is_aggregate_class(cls) && !takes_whole(*core, *cls, at, c))
                return parts(*cls, clauses, pos);
        }
        ++pos;
        return object(type, at, c, /*copy=*/true);
    }

    Answer array(const Node& type, const Scope* at, const Clauses& clauses, std::size_t& pos) const {
        if (type.children.empty() || !type.children[0]) return std::nullopt;
        const Node* const bound = type.children.size() > 1 ? type.children[1].get() : nullptr;
        const std::size_t n = bound && bound->kind == NodeKind::IntegerLit
            ? static_cast<std::size_t>(bound->int_value) : 0;
        Answer all = true;
        std::size_t i = 0;
        for (; pos < clauses.size() && (n == 0 || i < n); ++i) {
            const std::size_t before = pos;
            all = both(all, element(*type.children[0], at, nullptr, clauses, pos));
            if (pos == before) return both(all, std::nullopt);
        }
        // g++ and clang++ do not count the constructor that `{}` runs for the elements left.
        return all;
    }

    Answer parts(const Declaration& cls, const Clauses& clauses, std::size_t& pos) const {
        const Node* const body = semantics::class_body_of(&cls);
        if (!body) return std::nullopt;
        Answer all = true;
        for (const Declaration* base : concrete_member_bases(&cls, st, st.instance_registry())) {
            Node name;
            name.kind = NodeKind::NameRef;
            name.text = base->name;
            name.resolved_decl = const_cast<Declaration*>(base);
            all = both(all, element(name, base->owning_scope, nullptr, clauses, pos));
        }
        return both(all, members(cls, *body, body->keyword_id == KeywordId::Union, clauses, pos));
    }

    // A member as an element: a data member, or an anonymous class with the members in it.
    struct Part {
        const Declaration* field = nullptr;
        const Node* anonymous = nullptr;
        std::vector<Part> inner;

        bool any(const std::function<bool(const Declaration&)>& test) const {
            return field ? test(*field)
                         : std::any_of(inner.begin(), inner.end(), [&](const Part& p) { return p.any(test); });
        }
    };

    // The parts that `body`, of `cls` or of an anonymous class in it, declares; none when one is not understood.
    static std::optional<std::vector<Part>> parts_of(const Declaration& cls, const Node& body) {
        std::vector<Part> out;
        for (const NodePtr& m : body.children) {
            const Node* n = m.get();
            while (n && n->kind == NodeKind::DeclModifierList) n = n->children.empty() ? nullptr : n->children.back().get();
            if (!n) continue;
            if (ast_helpers::is_anonymous_member(*n)) {
                const auto own = std::find_if(n->children.begin(), n->children.end(), [](const NodePtr& c) {
                    return c && c->kind == NodeKind::ClassBody; });
                auto inner = parts_of(cls, **own);
                if (!inner) return std::nullopt;
                out.push_back({nullptr, n, std::move(*inner)});
                continue;
            }
            if ((n->kind != NodeKind::VarDecl && n->kind != NodeKind::BitFieldDecl && n->kind != NodeKind::FieldDecl)
                || ast_helpers::is_unnamed_bit_field(*n)) continue;
            const auto* const found = cls.introduced_scope && n->children.size() > 1 && n->children[0] && n->children[1]
                ? cls.introduced_scope->find_direct(n->children[1]->text) : nullptr;
            if (!found) return std::nullopt;
            const auto of_node = [&](const Declaration* d) { return d && d->kind == DeclKind::Variable && d->ast_node == n; };
            const auto d = std::find_if(found->begin(), found->end(), of_node);
            if (d == found->end()) return std::nullopt;
            if (!(*d)->is_static_member) out.push_back({*d, nullptr, {}});
        }
        return out;
    }

    // A variant member with an initializer: the one in an anonymous struct makes that no such member.
    static bool initialized(const Part& p) {
        return p.field ? member_initializer(*p.field->ast_node) != nullptr
                       : p.anonymous->keyword_id == KeywordId::Union && std::any_of(p.inner.begin(), p.inner.end(), initialized);
    }

    Answer members(const Declaration& cls, const Node& body, bool is_union, const Clauses& clauses, std::size_t& pos) const {
        const auto parts = parts_of(cls, body);
        return parts ? members(*parts, is_union, clauses, pos) : std::nullopt;
    }

    Answer members(const std::vector<Part>& parts, bool is_union, const Clauses& clauses, std::size_t& pos) const {
        const bool designated = pos == 0 && !clauses.empty() && clauses[0]->kind == NodeKind::DesignatedInit;
        const auto clause_for = [&](const Declaration& f) -> const Node* {
            const Node* value = nullptr;
            for (const NodePtr& c : clauses)
                if (c->children.size() == 2 && c->children[0] && c->children[0]->text == f.name) value = c->children[1].get();
            return value;
        };
        Answer all = true;
        for (const Part& p : parts) {
            const bool inner_union = p.anonymous && p.anonymous->keyword_id == KeywordId::Union;
            Clauses nothing;
            if (designated) {
                const bool named = p.any([&](const Declaration& f) { return clause_for(f) != nullptr; });
                std::size_t none = clauses.size(), first = 0;
                if (!named && is_union) continue;
                if (p.anonymous)   // `{.m = 1}` names a member of an anonymous class as its own
                    all = both(all, members(p.inner, inner_union, named ? clauses : nothing, first));
                else
                    all = both(all, named ? object(*p.field->ast_node->children[0], p.field->owning_scope, *clause_for(*p.field), true)
                                          : element(*p.field->ast_node->children[0], p.field->owning_scope, p.field, clauses, none));
                continue;
            }
            // A union initializes one member, without a clause the one with an initializer.
            if (is_union && pos >= clauses.size() && !initialized(p) && std::any_of(parts.begin(), parts.end(), initialized))
                continue;
            if (!p.anonymous) {
                all = both(all, element(*p.field->ast_node->children[0], p.field->owning_scope, p.field, clauses, pos));
            } else if (pos < clauses.size() && clauses[pos]->kind == NodeKind::InitList) {
                std::size_t first = 0;
                all = both(all, members(p.inner, inner_union, clauses[pos++]->children, first));
            } else {
                all = both(all, members(p.inner, inner_union, clauses, pos));
            }
            if (is_union) break;
        }
        if (designated) pos = clauses.size();
        return all;
    }
};

// Does the default member initializer of `member` provably call a function that may throw? The
// constructor or the conversion that takes the value is part of it.
bool member_initializer_throws(const Declaration& member, SymbolTable& st, bool* waits) {
    const SubobjectAsked asked(false);
    const Node* const init = member_initializer(*member.ast_node);
    if (!init) return false;
    // Nothing else may ask for the instance that a type in the initializer needs.
    const std::function<bool(const Node&)> request = [&](const Node& n) {
        bool any = n.kind == NodeKind::TemplateId && !class_instance_for_type(n, st, member.owning_scope,
                                                                              st.instance_registry())
            && request_class_instance(n, st);
        for (const NodePtr& c : n.children) any = (c && request(*c)) || any;
        return any;
    };
    if (waits && !semantics::in_final_fold() && !tree_has_dependent_name_ref(*init) && request(*init)) *waits = true;
    const bool list = init->kind == NodeKind::InitList;
    std::vector<const Node*> values;
    if (list) for (const auto& c : init->children) values.push_back(c.get());
    else values.push_back(init);
    for (const Node* value : values) {
        if (!value) return false;
        if (initializer_proven_nothrow(*value, st, member.owning_scope, waits)) continue;
        if (value->kind == NodeKind::CallExpr && value->children.size() == 2 && value->children[0] && value->children[1]
            && (value->children[0]->kind == NodeKind::NameRef || value->children[0]->kind == NodeKind::QualifiedName
                || value->children[0]->kind == NodeKind::TemplateId)
            && construction_nothrow(*value->children[0], *value->children[1], st, member.owning_scope, waits) == false)
            return true;
        Node question;
        question.kind = NodeKind::NoexceptExpr;
        question.start_loc = value->start_loc;
        question.end_loc = value->end_loc;
        question.children.push_back(deep_copy(*value));
        if (semantics::evaluate_instance_exception_condition(question, st, member.owning_scope) == false) return true;
    }
    const Scope* const scope = member.owning_scope;
    return ListInitialization{st, scope, waits}.object(*member.ast_node->children[0], scope, *init, !list) == false;
}

// The implicit default constructor of `cls`, or one defaulted on its first
// declaration, throws exactly when the constructor of a base or member or the
// initializer of a member may ([except.spec]/7). False is a proof: a part that
// cannot be read counts as one that does not throw.
// `initialized`: a base that a constructor `cls` inherits from it initializes; the others and the
// members are as a default constructor leaves them ([class.inhctor.init]/1).
bool implicit_default_nothrow(const Declaration* cls, SymbolTable& st, bool* undecided,
                              const Declaration* initialized) {
    if (!cls) return false;
    static thread_local int depth = 0;
    if (depth >= 16) {
        if (undecided) *undecided = true;
        return false;
    }
    struct Guard {
        int& d;
        explicit Guard(int& v) : d(v) { ++d; }
        ~Guard() { --d; }
    } guard(depth);
    // What cannot be read yet is asked again; the last fold answers.
    const auto unread = [&] {
        if (semantics::in_final_fold()) return true;
        if (undecided) *undecided = true;
        return false;
    };
    const auto constructs = [&](const Node& type, const Scope* scope, const Declaration* as_base) {
        const Node* t = &type;
        for (int hop = 0; hop < 16; ++hop) {
            const Node* core = ast_helpers::peel_cv(t);
            if (!core || core->kind != NodeKind::ArrayType || core->children.empty()
                || !core->children[0]) break;
            t = core->children[0].get();
        }
        const Node* core = ast_helpers::peel_cv(t);
        // A reference or a const scalar needs an initializer ([class.default.ctor]/2).
        if (core && (core->kind == NodeKind::ReferenceType
                     || (core != t && core->kind == NodeKind::BuiltinType))) return true;
        // A specialisation without an instance says nothing yet.
        const Node* named = ast_helpers::peel_cv(peel_type_alias_chain(core, st, scope, st.instance_registry()));
        if (named && (named->kind == NodeKind::TemplateId || qualified_name_has_template_id(*named))
            && !class_instance_for_type(*named, st, scope, st.instance_registry())
            && !enum_decl_of_type_node(named, true, st, scope)) {
            if (named->kind == NodeKind::TemplateId && !semantics::in_final_fold())
                (void)request_class_instance(*named, st);
            return unread();
        }
        bool waits = false;
        const SubobjectAsked asked(true, as_base);
        if (probe_construct(*t, {}, st, scope, false, true, false, nullptr, &waits)) return true;
        if (waits) return unread();
        return !probe_construct(*t, {}, st, scope, false, false, false, nullptr, nullptr);
    };
    // `Declaration::bases` holds the template of a base that is a specialisation.
    const auto bases = concrete_member_bases(cls, st, st.instance_registry());
    if (!verdict_bases_known(*cls, &bases) && !unread()) return false;
    for (const Declaration* base : bases) {
        if (!base || base->template_decl_node || base == initialized) continue;
        if (initialized && concrete_base_relation(base, initialized, st) != BaseRelation::None) {
            if (!implicit_default_nothrow(base, st, undecided, initialized)) return false;
            continue;
        }
        Node name;
        name.kind = NodeKind::NameRef;
        name.text = base->name;
        name.resolved_decl = const_cast<Declaration*>(base);
        if (!constructs(name, base->owning_scope, base)) return false;
    }
    for (const Declaration* member : default_initialized_members(cls)) {
        const Node* field = member ? member->ast_node.get() : nullptr;
        if (!field || field->children.empty() || !field->children[0]) continue;
        const Node* const init = member_initializer(*field);
        if (!init) {
            if (!constructs(*field->children[0], member->owning_scope, nullptr)) return false;
            continue;
        }
        bool waits = false;
        if (member_initializer_throws(*member, st, &waits) || (waits && !unread())) return false;
    }
    return true;
}

}  // namespace

const Declaration* deleted_conversion(const Node& arg, const Node& at, const Node& pt, SymbolTable& st,
                                      const Scope* scope, const Scope* param_scope, NodePtr* result) {
    const Declaration* const from = class_decl_for_type(at, st, scope, st.instance_registry());
    const Declaration* const to = class_decl_for_type(pt, st, param_scope, st.instance_registry());
    const refbind::Category category = arg_category(arg, &at, st, scope);
    if ((!to && !from) || category == refbind::Category::Unknown) return nullptr;
    const ProbeRefShape shape = probe_ref_shape(pt);
    const Declaration *selected = nullptr, *refused = nullptr;
    (void)select_user_conversion(at, from, pt, to, st, scope, category == refbind::Category::LValue,
                                 (top_cv_quals(at) & kCvConst) != 0,
                                 shape.is_ref && !shape.is_const && !shape.is_rvalue_ref, /*allow_explicit=*/false,
                                 &selected, /*ranking=*/false, nullptr, result, nullptr, nullptr, &refused);
    return !selected && decl_is_deleted(refused) && refused->ast_node ? refused : nullptr;
}

}  // namespace overload_internal

bool has_constructor_template(const Declaration& cls, SymbolTable& st) {
    const auto ctors = class_constructor_candidates(cls, &st);
    return std::any_of(ctors.begin(), ctors.end(), [](const Declaration* d) { return d && d->is_template; });
}

ConstructorRival converting_ctor_rival(const Declaration& fn, const Node& from_type,
                                       const Declaration& from_cls, const Declaration& to_cls,
                                       SymbolTable& st, const Scope* scope,
                                       bool src_lvalue, bool src_const,
                                       const Declaration** ctor) {
    if (to_cls.kind != DeclKind::Type || !to_cls.introduced_scope || &from_cls == &to_cls)
        return ConstructorRival::None;
    NodePtr source = add_cv_wrappers(deep_copy(from_type), src_const ? kCvConst : 0u);
    if (src_lvalue) {
        auto ref = std::make_unique<Node>();
        ref->kind = NodeKind::ReferenceType;
        ref->punct_id = PunctuatorId::Amp;
        ref->children.push_back(std::move(source));
        source = std::move(ref);
    }
    const NodePtr arg = declval_expression(*source);
    const std::optional<ConvertingConstructor> best = converting_constructor_for(
        *arg, to_cls, st, scope ? scope : to_cls.owning_scope, /*allow_explicit=*/false);
    if (!best) return ConstructorRival::None;
    const MemberRefQual ref = member_ref_qual(&fn);
    const ObjectBinding object{fn.is_const_method && !src_const,
                               ref == MemberRefQual::None ? ObjectBinding::Ref::None
                                   : ref == MemberRefQual::Rvalue ? ObjectBinding::Ref::Rvalue
                                                                  : ObjectBinding::Ref::Lvalue,
                               fn.is_template || (fn.specialization_of && fn.specialization_of->is_template)};
    if (ctor) *ctor = best->chosen;
    switch (constructor_against_function(*best, object, src_const, !src_lvalue, /*direct=*/false)) {
    case CopyRoute::Constructor: return ConstructorRival::Better;
    case CopyRoute::Tie: return ConstructorRival::Ambiguous;
    default: return ConstructorRival::None;
    }
}

bool expression_object_provably_const(const Node& expr, SymbolTable& st, const Scope* scope) {
    const RecvCv cv = expr_object_cv(expr, scope, false, &st);
    return cv == RecvCv::Const || cv == RecvCv::ConstVolatile;
}

bool reference_init_provably_ill_formed(const Node& ref_type, const Node& init,
                                        const Declaration& var, SymbolTable& st,
                                        const Scope* scope, std::string& why) {
    if (ref_type.kind != NodeKind::ReferenceType
        || tree_has_dependent_name_ref(ref_type)
        || tree_has_dependent_name_ref(init)) {
        return false;
    }
    NodePtr at = infer_operand_type(init, st, scope, st.instance_registry());
    if (!at || tree_has_dependent_name_ref(*at)) return false;
    return arg_provably_cannot_bind(ref_type, *at, init, var, st, scope, why);
}

// The comparison behind `pick_implicit_assignment` and
// `select_implicit_assignment`. A null `selected` means no declared
// `operator=` of the receiver's class is viable, so the implicit copy /
// move assignment is the whole candidate set ([over.match.oper]/3: an
// assignment has no non-member candidate, and [over.match.oper]/7
// keeps a class left operand out of the built-in ones).
static ImplicitAssignmentPick pick_implicit_assignment_among(const Node& expr,
    const Declaration* selected, SymbolTable& st, const Scope* scope) {
    if (expr.kind != NodeKind::BinaryOp || expr.punct_id != PunctuatorId::Assign
        || expr.children.size() != 2 || !expr.children[0] || !expr.children[1])
        return {};
    const Declaration* competing = selected;
    if (competing && competing->specialization_of
        && competing->specialization_of->is_template)
        competing = competing->specialization_of;
    // #1905 — a NON-template `operator=` competes too: the implicitly
    // declared copy / move assignment is a candidate beside every
    // declared `operator=` that is not itself a copy assignment
    // ([class.copy.assign]/2-4, `implicit_assignment_signatures` says
    // whether it is declared), so `Bit& operator=(bool)` reached through
    // `operator bool` must lose to the implicit `operator=(const Bit&)`
    // for a `Bit` right operand (exact match beats a user-defined
    // conversion). This used to ask the comparison of templates only.
    const InstanceRegistry* registry = st.instance_registry();
    NodePtr lhs = infer_operand_type(*expr.children[0], st, scope, registry);
    NodePtr rhs = infer_operand_type(*expr.children[1], st, scope, registry);
    const Declaration* cls = lhs ? class_decl_for_type(*lhs, st, scope, registry) : nullptr;
    // #2619 — a right operand of a class DERIVED from the receiver's
    // reaches the implicit `const X&` / `X&&` too, by a derived-to-base
    // reference binding ([dcl.init.ref]/5, Conversion rank): `b = d`
    // with `B::operator=(bool)` and a `D : B` that has `operator bool`
    // is the implicit copy (a standard conversion beats a user-defined
    // one, [over.ics.rank]/2.1). `pick_best` below ranks the binding.
    //
    // #2785 — with NO declared candidate the right operand may be of
    // any type: `p = k` with a converting `P(K)` reaches the implicit
    // `const P&` / `P&&` through that user-defined conversion
    // ([over.best.ics]/4 allows it for an assignment operand), and
    // `pick_best` ranks it, beside a declared candidate as well: for `x = 5`
    // the implicit operator of a non-const `x` is better than an
    // `operator=(const Y&) const`, both by a constructor from `long`.
    if (!cls || !rhs) return {};
    auto signatures = semantics::implicit_assignment_signatures(cls, st);
    // #2839 — the one shape whose implicit pair is DECLARED whatever the
    // copyability model can prove: the receiver's class declares no
    // `operator=` of its own, and the competing candidate is a base's,
    // brought in by a using-declaration. The implicit copy assignment is
    // then declared ([class.copy.assign]/2), and a base member of the
    // signature of a copy / move assignment of the derived class is
    // hidden by it ([namespace.udecl]/4), so it still competes
    // ([over.match.funcs]: the implicit object parameter is the derived
    // class's, /4). With no declared candidate at all the pair is the
    // whole set, by the same paragraph. The model's unknown (a subobject
    // with an `operator=` template, #2839's `B`) leaves only whether the
    // implicit members are DELETED unproven (`shape_known`): so whether a
    // move assignment takes part is tried both ways below, the pick
    // speaks only when both agree, and it never claims `is_deleted`.
    bool shapes_unknown = false;
    if (!signatures.known && signatures.shape_known
        && (!competing || competing->owning_scope)) {
        const Scope* cs = class_scope_of(*cls);
        std::vector<Declaration*> own;
        if (cs) class_own_member_set(cs, "operator=", own);
        bool foreign_only = cs && (!competing || competing->owning_scope != cs);
        for (const Declaration* d : own) {
            if (!d || d->owning_scope == cs) foreign_only = false;
        }
        if (!foreign_only || !signatures.copy_present) return {};
        shapes_unknown = true;
    }
    if (!signatures.known && !shapes_unknown) return {};
    if (!signatures.copy_present && !signatures.move_present)
        return {ImplicitAssignmentPick::None, false, true};
    ObjectArg object;
    if (!expression_object_arg(*expr.children[0], scope, object, &st)) return {};
    // Keep the receiver's structured spelling. A registry declaration's
    // name may already include its namespace/template arguments; placing
    // that text in a fresh NameRef would qualify the owner twice.
    const Node* self = ast_helpers::peel_cv(lhs.get());
    if (self && self->kind == NodeKind::ReferenceType && !self->children.empty())
        self = ast_helpers::peel_cv(self->children[0].get());
    if (!self) return {};
    auto self_type = [&]() { return deep_copy(*self); };
    auto reference = [&](bool move, bool constant) {
        NodePtr type = self_type();
        if (constant) {
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->children.push_back(std::move(type));
            type = std::move(cv);
        }
        auto ref = std::make_unique<Node>();
        ref->kind = NodeKind::ReferenceType;
        ref->punct_id = move ? PunctuatorId::LogicalAnd : PunctuatorId::Amp;
        ref->children.push_back(std::move(type));
        return ref;
    };
    auto signature = [&](bool move) {
        auto fn = std::make_unique<Node>();
        fn->kind = NodeKind::FuncDecl;
        fn->children.push_back(reference(false, false));
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::OperatorName;
        name->punct_id = PunctuatorId::Assign;
        fn->children.push_back(std::move(name));
        auto params = std::make_unique<Node>();
        params->kind = NodeKind::ParamList;
        auto param = std::make_unique<Node>();
        param->kind = NodeKind::ParamDecl;
        param->children.push_back(reference(move, !move && signatures.copy_const));
        params->children.push_back(std::move(param));
        fn->children.push_back(std::move(params));
        return fn;
    };
    // One comparison of the declared winner against the implicit pair of
    // the given shape.
    auto compare = [&](bool copy_const, bool move_present)
            -> ImplicitAssignmentPick {
        signatures.copy_const = copy_const;
        NodePtr copy_ast = signature(false), move_ast = signature(true);
        Declaration copy, move;
        copy.kind = move.kind = DeclKind::Function;
        copy.name = move.name = "operator=";
        copy.owning_scope = move.owning_scope = const_cast<Scope*>(class_scope_of(*cls));
        copy.ast_node = copy_ast.get();
        move.ast_node = move_ast.get();
        copy.is_deleted = !shapes_unknown && signatures.copy_deleted;
        std::vector<const Declaration*> candidates;
        if (competing) candidates.push_back(competing);
        if (signatures.copy_present) candidates.push_back(&copy);
        if (move_present) candidates.push_back(&move);
        PickProbe probe;
        const PickResult pick = pick_best(candidates, {expr.children[1].get()}, st, scope,
                                         nullptr, registry, &probe, &object);
        if (probe.undecided || probe.ambiguous)
            return {ImplicitAssignmentPick::None, false, false, !probe.undecided && !shapes_unknown};
        if (pick.concrete == &copy) return {ImplicitAssignmentPick::Copy, copy.is_deleted, true};
        if (pick.concrete == &move) return {ImplicitAssignmentPick::Move, false, true};
        return {ImplicitAssignmentPick::None, false, true};
    };
    if (!shapes_unknown) {
        return compare(signatures.copy_const, signatures.move_present);
    }
    // #2839 — with and without the implicit move assignment the answer
    // must agree; a split, an undecided or an ambiguous comparison is no
    // answer. The pick is never "proven" (`known` false).
    const bool copy_const = signatures.copy_const;
    ImplicitAssignmentPick first =
        compare(copy_const, !signatures.move_suppressed);
    if (!first.known) return {};
    const bool implicit_wins = first.kind != ImplicitAssignmentPick::None;
    if (!signatures.move_suppressed) {
        const ImplicitAssignmentPick r = compare(copy_const, false);
        if (!r.known
            || (r.kind != ImplicitAssignmentPick::None) != implicit_wins) {
            return {};
        }
    }
    first.is_deleted = false;
    first.known = false;
    return first;
}

ImplicitAssignmentPick pick_implicit_assignment(const Node& expr,
    const Declaration* selected, SymbolTable& st, const Scope* scope) {
    if (!selected) return {};
    return pick_implicit_assignment_among(expr, selected, st, scope);
}

ImplicitAssignmentPick select_implicit_assignment(const Node& expr,
    SymbolTable& st, const Scope* scope) {
    if (!scope || expr.resolved_decl || expr.kind != NodeKind::BinaryOp
        || expr.punct_id != PunctuatorId::Assign || expr.children.size() != 2
        || !expr.children[0] || !expr.children[1]) return {};
    // `pick_best` types the right operand, which may hold another
    // class assignment; the same bound `assignment_provably_deleted`
    // keeps.
    static thread_local int depth = 0;
    if (depth >= 8) return {};
    struct Guard { int& depth; explicit Guard(int& d) : depth(d) { ++depth; }
                   ~Guard() { --depth; } } guard(depth);
    const InstanceRegistry* registry = st.instance_registry();
    NodePtr lhs = infer_operand_type(*expr.children[0], st, scope, registry);
    // The implicit assignment is a non-const, non-volatile member: a
    // cv-qualified receiver does not bind its implicit object parameter.
    if (!lhs || value_category::is_cv_qualified_type(lhs.get(), KeywordId::Const, {})
        || value_category::is_cv_qualified_type(lhs.get(), KeywordId::Volatile, {}))
        return {};
    if (!class_decl_for_type(*lhs, st, scope, registry)) return {};
    // The declared half: the member ranker's winner among the class's
    // own `operator=` (a template's primary when it was not
    // materialised). An undecided or ambiguous declared set is no proof.
    PickProbe probe;
    const Declaration* selected = nullptr;
    (void)try_member_operator(st, {expr.children[0].get(), expr.children[1].get()},
        scope, "operator=", nullptr, nullptr, &probe, &selected, registry);
    if (probe.undecided || probe.ambiguous) return {};
    return pick_implicit_assignment_among(expr, selected, st, scope);
}

NodePtr lvalue_reference_to(NodePtr type) {
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = PunctuatorId::Amp;
    ref->children.push_back(std::move(type));
    return ref;
}

// Is `op`, a defaulted `operator=`, deleted because a base or a member of its class
// `cls` cannot be assigned ([class.copy.assign]/7)? A deleted one that moves leaves the object to the one that copies.
static bool defaulted_assignment_is_deleted(const Declaration& op, const Declaration& cls, SymbolTable& st) {
    const Node* const from = op.is_template || !op.ast_node || !op.ast_node->is_defaulted ? nullptr : param_type_at(op, 0);
    const Declaration* const owner = op.owning_scope ? op.owning_scope->owning_decl : nullptr;
    if (!from || !owner || (owner != &cls && owner != cls.specialization_of)) return false;
    const auto facts = semantics::assignment_operator_facts(&cls, st);
    if (facts.pending) note_class_request_waited_for();
    if (!facts.known || facts.pending) return false;
    const bool copy_deleted = facts.implicit_copy_declared ? facts.implicit_copy_deleted : facts.defaulted_copy_deleted;
    const bool moves = from->kind == NodeKind::ReferenceType && from->punct_id == PunctuatorId::LogicalAnd;
    return moves ? facts.defaulted_move_deleted && copy_deleted : facts.defaulted_copy_deleted;
}

bool assignment_provably_deleted(const Node& expr, SymbolTable& st, const Scope* scope,
                                 const Scope* access_from, bool throwing) {
    if (expr.kind != NodeKind::BinaryOp || expr.punct_id != PunctuatorId::Assign
        || expr.children.size() != 2 || !expr.children[0] || !expr.children[1]) return false;
    static thread_local int depth = 0;
    if (depth >= 8) return false;
    struct Guard { int& depth; explicit Guard(int& d) : depth(d) { ++depth; }
                   ~Guard() { --depth; } } guard(depth);
    UnevaluatedOperandScope unevaluated(scope);
    NodePtr lhs = infer_type(*expr.children[0], st, scope, st.instance_registry());
    NodePtr rhs = infer_type(*expr.children[1], st, scope, st.instance_registry());
    const Declaration* target = lhs ? class_decl_for_type(*lhs, st, scope, st.instance_registry()) : nullptr;
    const bool list = expr.children[1]->kind == NodeKind::InitList;
    if (!target || (!rhs && !(throwing && list))) return false;
    const Declaration* selected = nullptr;
    PickProbe probe;
    (void)try_member_operator(st, {expr.children[0].get(), expr.children[1].get()},
        scope, "operator=", nullptr, nullptr, &probe, &selected, st.instance_registry());
    if (throwing && list) {
        // `x = {1}` makes an object for the implicit operator, and for one that takes the class; an `int` is
        // the better conversion ([over.ics.list]).
        const Node* const p = selected ? param_type_at(*selected, 0) : nullptr;
        if (probe.undecided || probe.ambiguous || (selected && (selected->is_template || !p))) return false;
        const Declaration* const taken = p ? class_decl_for_type(strip_cv_ref(*p), st, selected->owning_scope,
                                                                st.instance_registry()) : target;
        if (selected && (!taken || taken == target) && declared_throwing(*selected, st, nullptr)) return true;
        bool waits = false;
        const bool made = taken == target
            && construction_nothrow(strip_cv_ref(*lhs), *expr.children[1], st, scope, &waits) == false;
        if (waits) note_class_request_waited_for();
        return made && !waits;
    }
    // `x = 0` makes an object for the implicit operator, or for the parameter of the declared one.
    if (!throwing && !list && !probe.undecided && !probe.ambiguous
        && !class_decl_for_type(strip_cv_ref(*rhs), st, scope, st.instance_registry())
        && !request_associated_classes(*rhs, st, scope)   // a specialization that is not there yet
        && (!selected ? parameter_initialised(strip_cv_ref(*lhs), scope, *expr.children[1], st, scope) == false
                      : !selected->is_template
                            && uses_a_barred_conversion(*selected, {expr.children[1].get()}, st, scope))) return true;
    if (!throwing && !list && !probe.undecided && !probe.ambiguous && selected
        && defaulted_assignment_is_deleted(*selected, *target, st)) return true;
    // A class that declares no operator has the implicit ones alone, the copy
    // deleted by a declared move constructor or by a member ([class.copy.assign]/4,7).
    const auto implicit = selected || probe.undecided || probe.ambiguous
        ? pick_implicit_assignment(expr, selected, st, scope)
        : pick_implicit_assignment_among(expr, nullptr, st, scope);
    if (implicit.ambiguous) return !throwing;
    // The parameter is a reference to a base of the right operand ([dcl.init.ref]/5).
    const auto binds_barred_base = [&](const Node* param, const Scope* written) {
        return !list && param && !tree_has_dependent_name_ref(*param)
            && converts_to_a_barred_base(*rhs, scope, *param, written, st, access_from ? access_from : scope);
    };
    if (implicit.kind != ImplicitAssignmentPick::None && (!throwing || implicit.is_deleted))
        return !throwing && (implicit.is_deleted || binds_barred_base(lhs.get(), scope));
    if (const Node* const p = !throwing && selected && !selected->is_template ? param_type_at(*selected, 0) : nullptr;
        p && p->kind == NodeKind::ReferenceType && binds_barred_base(p, selected->owning_scope)) return true;
    if (!implicit.known && selected && selected->is_template
        && class_decl_for_type(*rhs, st, scope, st.instance_registry()) == target)
        return false; // Implicit candidates are outside this proof's supported model.
    if (selected && deleted_or_inaccessible(selected, access_from, target, st))
        return !st.instance_registry() || !implicit_of_base_is_chosen(expr, st, scope, *st.instance_registry());
    if (!throwing) return false;
    // No implicit operator is better for a value of no class: it takes a constructor of the target.
    const bool declared_wins = implicit.known ? implicit.kind == ImplicitAssignmentPick::None
        : !probe.undecided && !probe.ambiguous && !tree_has_dependent_name_ref(*rhs)
              && !class_decl_for_type(strip_cv_ref(*rhs), st, scope, st.instance_registry());
    if (declared_wins && selected && declared_throwing(*selected, st, nullptr)) return true;
    // A defaulted operator assigns the bases and the members by their own ([except.spec]/7), and a
    // condition may ask for one: the answer of the trait.
    const auto with_category = [&](const Node& e, NodePtr& type) {
        if (type->kind != NodeKind::ReferenceType && arg_category(e, type.get(), st, scope) == refbind::Category::LValue)
            type = lvalue_reference_to(std::move(type));
    };
    with_category(*expr.children[0], lhs);
    with_category(*expr.children[1], rhs);
    bool waits = false;
    const bool may_throw = can_assign_type(*lhs, *rhs, st, scope, false, /*require_nothrow=*/false, &waits) && !waits
        && !can_assign_type(*lhs, *rhs, st, scope, false, /*require_nothrow=*/true, &waits);
    if (waits) note_class_request_waited_for();
    return may_throw && !waits;
}

// Does the initialization of a `to` from `values` call no function that may throw? Null when it is
// not known, or ill-formed: a constant may be converted where its type is not. `to_scope` is
// where `to` is written. `waits`: an instance of a class template will tell.
static std::optional<bool> initialization_nothrow(const Node& to, const Scope* to_scope,
                                                  const std::vector<const Node*>& values, SymbolTable& st,
                                                  const Scope* scope, bool copy_init, bool* waits) {
    const InstanceRegistry* const registry = st.instance_registry();
    NodePtr target = deep_copy(to);
    // The peel reads through `const X&`, whose reference is what counts here.
    const bool name = to.kind == NodeKind::NameRef || to.kind == NodeKind::QualifiedName || to.kind == NodeKind::TemplateId;
    if (const Node* const named = name ? peel_type_alias_chain(&to, st, to_scope, registry) : nullptr)
        target = deep_copy(*named);
    if (tree_has_dependent_name_ref(*target)) return std::nullopt;
    UnevaluatedOperandScope unevaluated(scope);   // `f()` may have no pin
    std::vector<NodePtr> owned;
    std::vector<const Node*> types;
    for (const Node* v : values) {
        v = ast_helpers::peel_parens(v);
        NodePtr type = v->kind == NodeKind::InitList ? nullptr : infer_operand_type(*v, st, scope, registry);
        // The type inferred for a string literal is the pointer; it is an lvalue of an array type ([lex.string]/10).
        if (v->kind == NodeKind::StringLit && v->ud_suffix.empty()
            && !names_scalar_type(target.get(), st, to_scope, /*enums=*/true)) {
            types.push_back(owned.emplace_back(lvalue_reference_to(string_literal_array_type(*v))).get());
            continue;
        }
        // The value of `a, b` is that of `b`.
        if (v->kind == NodeKind::CommaExpr && !v->children.empty() && v->children.back()
            && (!type || arg_category(*v, type.get(), st, scope) == refbind::Category::Unknown)) {
            v = v->children.back().get();
            type = infer_operand_type(*v, st, scope, registry);
        }
        if (!type || tree_has_dependent_name_ref(*type) || type_contains_auto_anchor(*type)) return std::nullopt;
        refbind::Category category = arg_category(*v, type.get(), st, scope);
        if (type->kind != NodeKind::ReferenceType) {
            // `*it` and `m[0]` of a class are calls too; the built-in ones are lvalues.
            if (category == refbind::Category::LValue && !v->resolved_decl
                && ((v->kind == NodeKind::UnaryOp && v->punct_id == PunctuatorId::Star) || v->kind == NodeKind::SubscriptExpr)
                && choose_operator(*v, st, scope, v).function) category = refbind::Category::PRValue;
            // The type of a call that returns no reference is that of a prvalue ([expr.call]/15).
            if (category == refbind::Category::Unknown && v->kind == NodeKind::CallExpr)
                category = refbind::Category::PRValue;
            if (category == refbind::Category::Unknown) return std::nullopt;
            // A prvalue of the class is the object itself ([dcl.init.general]/16.6.1).
            const Declaration* const made = class_instance_for_type(strip_cv_ref(*type), st, scope, registry);
            if (values.size() == 1 && category == refbind::Category::PRValue && made
                && made == class_instance_for_type(strip_cv_ref(*target), st, to_scope, registry)) return true;
            if (category == refbind::Category::LValue) type = lvalue_reference_to(std::move(type));
        }
        types.push_back(type.get());
        owned.push_back(std::move(type));
    }
    if (values.size() == 1 && names_scalar_type(target.get(), st, to_scope, /*enums=*/true)
        && names_scalar_type(types[0], st, scope, /*enums=*/true)) return true;
    bool undecided = false;
    const bool constructible = can_construct_type(*target, types, st, to_scope, false, false, copy_init, &undecided);
    const bool nothrow = constructible && !undecided
        && can_construct_type(*target, types, st, to_scope, false, true, copy_init, &undecided);
    if (undecided && waits && !semantics::in_final_fold()) *waits = true;   // for the instance of a class template
    if (!constructible) return std::nullopt;
    return undecided ? std::nullopt : std::optional<bool>(nothrow);
}

// Does passing `value` to a parameter of the type `to` provably call a function that may throw: the conversion or
// the copy that initializes the parameter, or the destructor of the object made for it, both of which are part of
// the full-expression of the call ([expr.call]/6)? An argument and a default argument are asked alike. A class
// without an instance yet is requested (`class_requests_waited_for`).
static bool passing_throws(const Node& to, const Scope* to_scope, const Node& value, SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (!semantics::in_final_fold() && request_parameter_class(to, to_scope, st)) return false;
    if (value.kind == NodeKind::InitList) {
        if (construction_nothrow(strip_cv_ref(to), value, st, to_scope, nullptr) == false) return true;
    } else if (initialization_nothrow(to, to_scope, {&value}, st, scope, true) == false) {
        return true;
    }
    const Node* const named = peel_type_alias_chain(&to, st, to_scope, registry);
    if (!named || tree_has_dependent_name_ref(*named)) return false;
    const Node& object = strip_cv_ref(*named);
    const Declaration* const cls = class_instance_for_type(object, st, to_scope, registry);
    if (!cls || semantics::destructor_callable(object, st, to_scope, /*nothrow=*/true) != false) return false;
    const bool reference = to.kind == NodeKind::ReferenceType || named->kind == NodeKind::ReferenceType;
    if (!reference || value.kind == NodeKind::InitList) return true;
    // A reference is bound to a temporary of the class when no class gives an object to bind to.
    const UnevaluatedOperandScope unevaluated(scope);
    const NodePtr type = infer_operand_type(value, st, scope, registry);
    if (!type || tree_has_dependent_name_ref(*type)) return false;
    if (names_scalar_type(type.get(), st, scope, /*enums=*/true)) return true;
    const Declaration* const from = class_instance_for_type(strip_cv_ref(*type), st, scope, registry);
    return from && from != cls && concrete_base_relation(from, cls, st) == BaseRelation::None
        && class_has_no_conversion_function(*from, 0, &st, registry);
}

// Do the arguments of the call `e` provably reach the parameters of the function it selects
// through a conversion or a copy that may throw? `x[a]` and `x += a` call a member too, and `a + b`, `-a` call
// a function of both operands or of the one.
static bool arguments_proven_throwing(const Node& e, SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    std::vector<const Node*> args;
    std::string member;   // the operator that an object is called with
    const Node* object = nullptr;
    if (e.kind == NodeKind::CallExpr) {
        for (const NodePtr& a : e.children[1]->children) args.push_back(a.get());
        object = ast_helpers::peel_parens(e.children[0].get());
        member = "operator()";
    } else if ((e.kind == NodeKind::SubscriptExpr || e.kind == NodeKind::BinaryOp) && e.children.size() == 2) {
        object = e.children[0].get();
        args.push_back(e.children[1].get());
        member = e.kind == NodeKind::SubscriptExpr ? "operator[]" : "operator" + std::string(punct_spelling(e.punct_id));
    }
    const Declaration* d = nullptr;
    if ((e.kind == NodeKind::BinaryOp && e.punct_id != PunctuatorId::Assign) || e.kind == NodeKind::UnaryOp) {
        const OperatorChoice choice = choose_operator(e, st, scope, &e);
        if (choice.function && (!choice.member || choice.rewritten)) {
            d = choice.function;
            args.clear();
            for (const NodePtr& operand : e.children) args.push_back(operand.get());
            if (choice.reversed) std::reverse(args.begin(), args.end());
            if (choice.member) args.erase(args.begin());
        }
    }
    if ((!object && !d) || args.empty() || std::any_of(args.begin(), args.end(), [](const Node* a) {
            return !a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList; })) return false;
    const auto throws = [&](const Node* p, const Scope* at, const Node& a) {
        return p && !tree_has_dependent_name_ref(*p) && passing_throws(*p, at, a, st, scope);
    };
    if (e.kind == NodeKind::CallExpr) d = pick_unevaluated_callee(st, e, const_cast<Scope*>(scope)).decl;
    if (d && d->ast_node && d->kind == DeclKind::Function) {
        if (ast_helpers::has_explicit_object_parameter(*d->ast_node)) return false;
        const Node* const heading = d->is_template && d->template_decl_node && !d->template_decl_node->children.empty()
            ? d->template_decl_node->children[0].get() : nullptr;
        const std::vector<NodePtr> named = e.kind != NodeKind::CallExpr ? std::vector<NodePtr>{}
            : explicit_template_parameters(*d, explicit_template_args_of(*object), args.size(), st);
        for (std::size_t i = 0; i < args.size() && static_cast<int>(i) < param_count(*d); ++i) {
            const Node* const p = param_type_at(*d, static_cast<int>(i));
            if (i < named.size() && named[i] ? throws(named[i].get(), scope, *args[i])
                                             : throws(p, d->owning_scope, *args[i])) return true;
            // `f(T)` copies the argument.
            if (!heading || !p || p->kind != NodeKind::NameRef || (i < named.size() && named[i])
                || std::none_of(heading->children.begin(), heading->children.end(), [&](const NodePtr& t) {
                       return t && !t->is_pack && ast_helpers::template_param_name(*t) == p->text; })) continue;
            const NodePtr type = infer_operand_type(*args[i], st, scope, registry);
            const Node* const made = type ? &strip_cv_ref(*type) : nullptr;
            if (made && class_instance_for_type(*made, st, scope, registry) && throws(made, scope, *args[i])) return true;
        }
        return false;
    }
    const NodePtr type = infer_operand_type(*object, st, scope, registry);
    if (!type || tree_has_dependent_name_ref(*type)) return false;
    if (class_instance_for_type(strip_cv_ref(*type), st, scope, registry)) {
        if (e.kind == NodeKind::BinaryOp) {
            const OperatorCandidates set = operator_candidates(st, {object, args[0]}, scope, member, registry);
            if (!set.complete || set.any_non_member_viable || set.members.empty()) return false;
            // `x = x`: the implicit operator takes the object itself.
            if (e.punct_id == PunctuatorId::Assign
                && select_implicit_assignment(e, st, scope).kind != ImplicitAssignmentPick::None) return false;
        }
        std::vector<NodePtr> owned;
        std::vector<const Node*> types;
        for (const Node* a : args) {
            owned.push_back(infer_operand_type(*a, st, scope, registry));
            if (!owned.back() || tree_has_dependent_name_ref(*owned.back())) return false;
            types.push_back(owned.back().get());
        }
        const CallOperatorPick pick = pick_call_operator_of_type(*type, types, st, scope, member);
        if (pick.kind != CallOperatorPick::Winner) return false;
        for (std::size_t i = 0; i < args.size() && i < pick.params.size(); ++i)
            if (throws(pick.params[i].get(), scope, *args[i])) return true;
        return false;
    }
    // Through a pointer or a reference to a function.
    const Node* fn = e.kind == NodeKind::CallExpr ? peel_type_alias_chain(&strip_cv_ref(*type), st, scope, registry) : nullptr;
    if (fn && fn->kind == NodeKind::PointerType && !fn->children.empty())
        fn = peel_type_alias_chain(fn->children[0].get(), st, scope, registry);
    if (!fn || fn->kind != NodeKind::FunctionType || fn->children.size() < 2 || !fn->children[1]) return false;
    const auto& params = fn->children[1]->children;
    for (std::size_t i = 0; i < args.size() && i < params.size(); ++i) {
        const Node* const p = params[i].get();
        if (throws(p && p->kind == NodeKind::ParamDecl && !p->children.empty() ? p->children[0].get() : p, scope, *args[i]))
            return true;
    }
    return false;
}

// Does the built-in operator `e` provably convert an operand of class type by a function that
// may throw? `!x`, `x && y`, `x || y` and `x ? 1 : 2` convert to `bool` ([conv]/4); any other operator
// is read only for a class all of whose conversion functions may, or give one type.
static bool operands_proven_throwing(const Node& e, SymbolTable& st, const Scope* scope) {
    const bool condition = e.kind == NodeKind::TernaryExpr;
    if (!condition && e.kind != NodeKind::BinaryOp && e.kind != NodeKind::UnaryOp && e.kind != NodeKind::SubscriptExpr)
        return false;
    const bool subscript = e.kind == NodeKind::SubscriptExpr;
    if (!condition && ((subscript && e.children.size() != 2)
                       || (e.kind == NodeKind::UnaryOp && e.punct_id == PunctuatorId::Amp))) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    if (!condition && e.punct_id == PunctuatorId::Assign) {
        // `i = x` converts `x` to the type of `i` ([expr.ass]/3).
        const NodePtr to = e.children.size() == 2 ? infer_operand_type(*e.children[0], st, scope, registry) : nullptr;
        const NodePtr from = to ? infer_operand_type(*e.children[1], st, scope, registry) : nullptr;
        const Node* const scalar = to ? peel_type_alias_chain(&strip_cv_ref(*to), st, scope, registry) : nullptr;
        return scalar && from && !tree_has_dependent_name_ref(*from)
            && (scalar->kind == NodeKind::BuiltinType || scalar->kind == NodeKind::PointerType)
            && class_instance_for_type(strip_cv_ref(*from), st, scope, registry)
            && initialization_nothrow(*scalar, scope, {e.children[1].get()}, st, scope, /*copy_init=*/true) == false;
    }
    std::vector<const Node*> operands;
    for (std::size_t i = 0; i < (condition ? 1 : e.children.size()); ++i) operands.push_back(e.children[i].get());
    if (!condition) {
        const OperatorCandidates set = operator_candidates(
            st, operands, scope, subscript ? "operator[]" : "operator" + std::string(punct_spelling(e.punct_id)), registry);
        if (!set.complete || set.any_viable) return false;
    }
    for (const Node* o : operands) {
        const NodePtr type = o ? infer_operand_type(*o, st, scope, registry) : nullptr;
        if (!type || tree_has_dependent_name_ref(*type)
            || !class_instance_for_type(strip_cv_ref(*type), st, scope, registry)) continue;
        if (condition || e.punct_id == PunctuatorId::LogicalNot || e.punct_id == PunctuatorId::LogicalAnd
            || e.punct_id == PunctuatorId::LogicalOr) {
            Node truth;
            truth.kind = NodeKind::BuiltinType;
            truth.keyword_id = KeywordId::Bool;
            if (initialization_nothrow(truth, scope, {o}, st, scope, /*copy_init=*/false) == false) return true;
            continue;
        }
        // The conversions of an object that is not called: no class declares this operator.
        NodePtr lvalue;
        if (type->kind != NodeKind::ReferenceType && arg_category(*o, type.get(), st, scope) == refbind::Category::LValue)
            lvalue = lvalue_reference_to(deep_copy(*type));
        const auto conversions = pick_call_operator_of_type(lvalue ? *lvalue : *type, {}, st, scope, "operator()").conversions;
        if (!conversions.empty() && std::all_of(conversions.begin(), conversions.end(), [&](const auto& c) {
                return c.is_template ? c.function && declared_throwing(*c.function, st, nullptr) : !c.nothrow; })) return true;
        // Of several to one type the object chooses: `operator int()` before `operator int() const`.
        if (conversions.size() < 2 || std::any_of(conversions.begin(), conversions.end(), [&](const auto& c) {
                return c.is_template || !c.type || !conversions[0].type
                    || !same_canonical_type(strip_cv_ref(*c.type), strip_cv_ref(*conversions[0].type), st.target_info()); }))
            continue;
        if (initialization_nothrow(strip_cv_ref(*conversions[0].type), scope, {o}, st, scope, /*copy_init=*/true) == false)
            return true;
    }
    return false;
}

// `c ? x : y` converts an operand of another type, and copies one that is no prvalue where the result
// is an object ([expr.cond]/4-7). Does that provably call a function that may throw?
static bool conditional_proven_throwing(const Node& e, SymbolTable& st, const Scope* scope) {
    using refbind::Category;
    if (e.kind != NodeKind::TernaryExpr || e.children.size() != 3 || !e.children[1] || !e.children[2]) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    NodePtr type = infer_operand_type(e, st, scope, registry);
    if (!type || tree_has_dependent_name_ref(*type)
        || (type->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Void)) return false;
    struct Arm { const Node* value; NodePtr type; Category category; const Declaration* cls; };
    const auto arm = [&](const Node& x) {
        NodePtr t = infer_operand_type(x, st, scope, registry);
        const Category category = t ? arg_category(x, t.get(), st, scope) : Category::Unknown;
        const Declaration* const cls = t ? class_instance_for_type(strip_cv_ref(*t), st, scope, registry) : nullptr;
        return Arm{&x, std::move(t), category, cls};
    };
    const Arm arms[2] = {arm(*e.children[1]), arm(*e.children[2])};
    if (!arms[0].type || !arms[1].type) return false;
    const bool glvalues = arms[0].category == arms[1].category
        && (arms[0].category == Category::LValue || arms[0].category == Category::XValue);
    // Of one class, or of a class and its base: the result is one of the two objects (/4.1, /4.2).
    if (glvalues && (same_canonical_type(strip_cv_ref(*arms[0].type), strip_cv_ref(*arms[1].type), st.target_info())
                     || (arms[0].cls && arms[1].cls
                         && (concrete_base_relation(arms[0].cls, arms[1].cls, st) != BaseRelation::None
                             || concrete_base_relation(arms[1].cls, arms[0].cls, st) != BaseRelation::None)))) return false;
    // A conversion function that returns a reference gives the object itself.
    for (int i = 0; i < 2; ++i) {
        const Arm &from = arms[i], &to = arms[1 - i];
        const bool lvalue = to.category == Category::LValue;
        if (!from.cls || !to.cls || (!lvalue && to.category != Category::XValue)) continue;
        NodePtr given;
        const Declaration* function = nullptr;
        const PunctuatorId as = lvalue ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
        const Node& object = from.type->kind == NodeKind::ReferenceType ? *from.type->children[0] : *from.type;
        if (!user_conversion_exists(object, from.cls, strip_cv_ref(*to.type), to.cls, st, scope, from.category == Category::LValue,
                                    value_category::is_cv_qualified_type(&object, KeywordId::Const, {}), false, false,
                                    &function, false, nullptr, &given)
            || !function || !given || given->kind != NodeKind::ReferenceType || given->punct_id != as) continue;
        type = lvalue_reference_to(deep_copy(*given->children[0]));
        type->punct_id = as;
        return passing_throws(*type, scope, *from.value, st, scope);
    }
    return passing_throws(*type, scope, *arms[0].value, st, scope) || passing_throws(*type, scope, *arms[1].value, st, scope);
}

std::optional<bool> construction_nothrow(const Node& type, const Node& list, SymbolTable& st,
                                         const Scope* scope, bool* waits, bool temporary) {
    const InstanceRegistry* const registry = st.instance_registry();
    const Node* const named = ast_helpers::peel_cv(peel_type_alias_chain(&type, st, scope, registry));
    if (named && named->kind == NodeKind::ArrayType) {
        // `A{x, y}`, and `A(x)`, which initializes the first element from `x` ([expr.static.cast]/4).
        const ChildList& given = list.children;
        if (std::any_of(given.begin(), given.end(), [](const NodePtr& a) {
                return !a || a->kind == NodeKind::PackExpansion; })) return std::nullopt;
        const Node* element = named;
        while (element && element->kind == NodeKind::ArrayType)
            element = element->children.empty() ? nullptr
                : ast_helpers::peel_cv(peel_type_alias_chain(element->children[0].get(), st, scope, registry));
        if (element && temporary && semantics::destructor_callable(*element, st, scope, /*nothrow=*/true) == false)
            return false;
        const ListInitialization initialization{st, scope, waits};
        std::size_t pos = 0;
        return list.kind == NodeKind::InitList ? initialization.object(*named, scope, list, /*copy=*/false)
            : given.empty() ? std::nullopt : initialization.array(*named, scope, given, pos);
    }
    const Declaration* const cls = named ? class_instance_for_type(*named, st, scope, registry) : nullptr;
    if (!cls || cls->is_template || cls->template_decl_node || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) {
        if (!cls && named) (void)default_construction_nothrow(*named, st, scope, waits);
        return std::nullopt;
    }
    if (temporary && semantics::destructor_callable(*named, st, scope, /*nothrow=*/true) == false) return false;
    if (list.kind == NodeKind::InitList && (!list.children.empty() || semantics::is_aggregate_class(cls)))
        return ListInitialization{st, scope, waits}.object(*named, scope, list, /*copy=*/false);
    if (std::any_of(list.children.begin(), list.children.end(), [](const NodePtr& a) {
            return !a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList; })) return std::nullopt;
    const std::size_t given = list.children.size();
    if (given == 0) {
        const std::optional<bool> nothrow = default_construction_nothrow(*named, st, scope, waits);
        if (nothrow) return nothrow;
    } else {
        std::vector<const Node*> values;
        for (const NodePtr& a : list.children) values.push_back(a.get());
        const std::optional<bool> nothrow = initialization_nothrow(*named, scope, values, st, scope, false, waits);
        if (nothrow) return nothrow;
        if (given == 1) {
            // The implicit copy and move constructors take an object of the class.
            const NodePtr from = infer_operand_type(*list.children[0], st, scope, registry);
            if (!from || !names_scalar_type(from.get(), st, scope, /*enums=*/true)) return std::nullopt;
        }
    }
    bool any = false, any_plain = false, plain_throws = true, plain_quiet = true, throws = true;
    std::vector<const Declaration*> constructors = class_constructor_candidates(*cls, &st);
    if (given == 0 && default_constructor_is_implicit(constructors, *cls, st)) constructors.clear();
    for (const Declaration* c : constructors) {
        if (!c || !c->ast_node || c->is_compiler_builtin) return std::nullopt;
        if (ctor_needs_arguments(*c) > given
            || (given > ctor_param_count(*c) && !decl_has_c_ellipsis(*c) && !param_list_has_pack(*c))) continue;
        bool rest_undecided = false;
        const Declaration* const base = constructor_inherited_from(*c, *cls);
        const bool may = declared_nothrow(*c, st, nullptr, given) == false
            || (base && !implicit_default_nothrow(cls, st, &rest_undecided, base) && !rest_undecided);
        any = true;
        throws = throws && may;
        if (!c->is_template && !c->associated_constraints()) {
            bool undecided = false;
            any_plain = true;
            plain_throws = plain_throws && may;
            plain_quiet = plain_quiet && constructor_is_nothrow(*c, *cls, given, st, &undecided) && !undecided;
        }
    }
    if (given == 0 && any_plain && plain_quiet) return true;
    // Without arguments no template is better than a function that is none.
    return (given == 0 && any_plain ? plain_throws : any && throws) ? std::optional<bool>(false) : std::nullopt;
}

bool overload_internal::default_constructor_is_implicit(const std::vector<const Declaration*>& ctors, const Declaration& cls, SymbolTable& st) {
    if (all_constructors_inherited(ctors, cls)) return true;
    const InheritedDefaultConstructor inherited = inherited_default_constructor(cls, st);
    return inherited.base && !inherited.constructor;
}

// See overload.h.
InheritedDefaultConstructor inherited_default_constructor(const Declaration& cls, SymbolTable& st) {
    InheritedDefaultConstructor found;
    const std::vector<const Declaration*> bases = bases_whose_constructors_are_inherited(cls, st, &found.waits);
    if (found.waits || bases.empty()) return found;
    const std::vector<const Declaration*> constructors = class_constructor_candidates(cls, &st);
    // Its own one, declared or implicit, hides the others.
    const auto own = [&](const Declaration* c) { return c && !constructor_inherited_from(*c, cls); };
    if (std::none_of(constructors.begin(), constructors.end(), own)
        || std::any_of(constructors.begin(), constructors.end(), [&](const Declaration* c) {
               return own(c) && ctor_needs_arguments(*c) == 0; })) return found;
    const auto add = [&](const InheritedDefaultConstructor& one) {
        // Two of equal rank are ambiguous; a template is worse than a function.
        if (found.base && one.constructor && one.constructor->is_template) return true;
        if (found.base && !(found.constructor && found.constructor->is_template)) return false;
        found = one;
        return true;
    };
    for (const Declaration* base : bases) {
        const std::vector<const Declaration*> named = class_constructor_candidates(*base, &st);
        const auto of_base = [&](const Declaration* c) { return c && !constructor_inherited_from(*c, *base); };
        // [class.default.ctor]/1: a base that declares no constructor has an implicit one.
        if (std::none_of(named.begin(), named.end(), of_base)) {
            if (!add({base, nullptr, false})) return {};
            continue;
        }
        // Its own one hides what it inherits ([namespace.udecl]/14).
        bool hides = false;
        for (const Declaration* c : named) {
            if (!of_base(c) || ctor_needs_arguments(*c) != 0) continue;
            hides = true;
            if (!c->is_deleted && !probe_inaccessible(*c) && !add({base, c, ctor_param_count(*c) != 0})) return {};
        }
        if (hides) continue;
        const InheritedDefaultConstructor further = inherited_default_constructor(*base, st);
        if (further.waits || (further.base && !add(further))) return {nullptr, nullptr, false, further.waits};
    }
    return found;
}

// See overload.h.
std::optional<bool> new_nothrow(const Node& expr, SymbolTable& st, const Scope* scope, bool* waits) {
    const InstanceRegistry* const registry = st.instance_registry();
    const std::size_t at = expr.is_pack ? 1 : 0;   // the placement arguments
    if (expr.children.size() <= at || !expr.children[at] || tree_has_dependent_name_ref(expr)) return std::nullopt;
    const Node* const init = expr.children.size() > at + 1 ? expr.children[at + 1].get() : nullptr;
    const auto named = [&](const Node* t) { return ast_helpers::peel_cv(peel_type_alias_chain(t, st, scope, registry)); };
    const Node* element = named(expr.children[at].get());
    NodePtr deduced;
    if (element && ast_helpers::is_auto_builtin(*element) && init && init->children.size() == 1 && init->children[0]) {
        deduced = infer_operand_type(*init->children[0], st, scope, registry);
        element = deduced ? named(&strip_cv_ref(*deduced)) : nullptr;
    }
    bool array = false;
    while (element && element->kind == NodeKind::ArrayType && !element->children.empty()) {
        array = true;
        element = named(element->children[0].get());
    }
    if (!element) return std::nullopt;
    const Declaration* cls = class_instance_for_type(*element, st, scope, registry);
    if (cls && cls->ast_node && cls->ast_node->kind == NodeKind::EnumDecl) cls = nullptr;
    if (cls && (cls->is_template || cls->template_decl_node || !cls->ast_node
                || cls->ast_node->kind != NodeKind::ClassDecl)) return std::nullopt;
    if (!cls && !names_scalar_type(element, st, scope, /*enums=*/true) && !names_nullptr_type(*element, st, scope))
        return std::nullopt;
    // The allocation function: a member of the class, or one of the global namespace ([expr.new]/12).
    const std::string_view name = array ? "operator new[]" : "operator new";
    std::vector<Declaration*> found;
    if (cls && expr.punct_id != PunctuatorId::ScopeResolution) {
        const Scope* const members = class_scope_of(*cls);
        if (!members) return std::nullopt;
        class_own_member_set(members, name, found);
        bool ambiguous = false, undecided = false;
        if (found.empty()) collect_class_base_members(cls, name, found, ambiguous, &undecided);
        // A base without an instance yet may declare one.
        if (undecided && waits && !semantics::in_final_fold()) *waits = true;
        if (ambiguous || undecided) return std::nullopt;
    }
    if (found.empty()) {
        if (!expr.is_pack) return false;   // `operator new(std::size_t)` ([new.delete.single]/3)
        if (const auto* const global = st.root().find_direct(name)) found = *global;
    }
    Node type;
    type.kind = NodeKind::BuiltinType;
    type.keyword_id = KeywordId::Char;
    type.text = "char";
    Node size;
    size.kind = NodeKind::SizeofType;
    size.start_loc = type.start_loc = expr.start_loc;
    size.end_loc = type.end_loc = expr.end_loc;
    size.children.push_back(deep_copy(type));
    std::vector<const Node*> args;
    const std::function<void(const Node&)> placement = [&](const Node& n) {
        if (n.kind != NodeKind::CommaExpr && n.kind != NodeKind::ArgList) { args.push_back(&n); return; }
        for (const NodePtr& c : n.children) if (c) placement(*c);
    };
    if (expr.is_pack) placement(*expr.children[0]);
    if (std::any_of(args.begin(), args.end(), [](const Node* a) {
            return a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList; })) return std::nullopt;
    args.insert(args.begin(), &size);
    const UnevaluatedOperandScope unevaluated(scope);
    const std::vector<const Declaration*> candidates = member_call_candidates(found, /*is_dtor_call=*/false);
    PickProbe probe;
    const PickResult pick = pick_best(candidates, args, st, scope, nullptr, registry, &probe, nullptr);
    const Declaration* const allocation = pick.template_decl ? pick.template_decl : pick.concrete;
    const std::optional<bool> quiet = allocation ? declared_nothrow(*allocation, st, &pick, args.size()) : std::nullopt;
    if (quiet == false) return false;
    for (std::size_t i = 1; pick.concrete && i < args.size() && static_cast<int>(i) < param_count(*pick.concrete); ++i)
        if (const Node* const p = param_type_at(*pick.concrete, static_cast<int>(i));
            p && passing_throws(*p, pick.concrete->owning_scope, *args[i], st, scope)) return false;
    if (!cls) return quiet;
    NodePtr list = init ? deep_copy(*init) : std::make_unique<Node>();
    if (!init) list->kind = NodeKind::ArgList;
    else if (init->kind != NodeKind::ArgList) list->kind = NodeKind::InitList;
    const bool elements = !init || deduced || (init->children.empty() && array);
    const std::optional<bool> made = construction_nothrow(elements ? *element : *expr.children[at], *list, st, scope,
                                                          waits, /*temporary=*/false);
    return made && *made ? quiet : made;
}

NodePtr destroyed_type(const Node& destructor_name, SymbolTable& st, const Scope* scope) {
    NodePtr type = infer_operand_type(*destructor_name.children[0], st, scope, st.instance_registry());
    if (type) reduce_inferred_alias_ids(type, st);
    if (!type || tree_has_dependent_name_ref(*type)) return nullptr;
    const auto object = [&](const Node& t) {
        const Node* const named = peel_type_alias_chain(peel_ref_cv(t).core, st, scope, st.instance_registry());
        return named ? peel_ref_cv(*named).core : nullptr;
    };
    const Node* t = object(*type);
    if (t && destructor_name.punct_id == PunctuatorId::Arrow)
        t = t->kind == NodeKind::PointerType && !t->children.empty() ? object(*t->children[0]) : nullptr;
    return t ? deep_copy(*t) : nullptr;
}

// `x.operator int()` where the class of `x` does not declare it: a base does, or a conversion function
// template gives it. Do all of them promise nothing?
static bool names_a_throwing_conversion_template(const Node& callee, SymbolTable& st, const Scope* scope) {
    if (callee.kind != NodeKind::MemberAccess || callee.children.size() != 2 || !callee.children[0]
        || !callee.children[1] || callee.children[1]->kind != NodeKind::NameRef
        || callee.children[1]->text.rfind("operator ", 0) != 0 || callee.punct_id == PunctuatorId::Arrow) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    UnevaluatedOperandScope unevaluated(scope);
    const NodePtr type = infer_operand_type(*callee.children[0], st, scope, registry);
    const Declaration* const cls = type && !tree_has_dependent_name_ref(*type)
        ? class_instance_for_type(strip_cv_ref(*type), st, scope, registry) : nullptr;
    if (!cls) return false;
    bool throws = false;
    std::vector<const Declaration*> classes{cls};
    for (std::size_t i = 0; i < classes.size(); ++i) {
        const Scope* const body = classes[i] ? class_scope_of(*classes[i]) : nullptr;
        if (!body || classes.size() > 64) return false;
        if (const auto* const own = body->find_direct(callee.children[1]->text))   // of a base
            return i > 0 && std::all_of(own->begin(), own->end(), [&](const Declaration* d) {
                return d && d->kind == DeclKind::Function && declared_throwing(*d, st, nullptr); });
        for (const auto& [name, declared] : body->by_name) {
            if (name.rfind("operator ", 0) != 0) continue;
            for (const Declaration* const d : declared) {
                if (!d || !d->is_template) continue;
                if (!declared_throwing(*d, st, nullptr)) return false;
                throws = true;
            }
        }
        for (const Declaration* const b : concrete_member_bases(classes[i], st, registry)) classes.push_back(b);
    }
    return throws;
}

// Is the `operator()` that `object(args)` selects, `object` being of the class `type`, one that may throw?
static bool call_operator_proven_throwing(const Node& object, const Node& type, const Node& args, SymbolTable& st,
                                          const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (args.kind != NodeKind::ArgList || tree_has_dependent_name_ref(type)
        || !class_instance_for_type(strip_cv_ref(type), st, scope, registry)) return false;
    std::vector<const Node*> given;
    for (const NodePtr& a : args.children) {
        if (!a || a->kind == NodeKind::PackExpansion) return false;
        given.push_back(a.get());
    }
    NodePtr of = deep_copy(type);
    if (type.kind != NodeKind::ReferenceType && arg_category(object, &type, st, scope) == refbind::Category::LValue) {
        auto ref = std::make_unique<Node>();
        ref->kind = NodeKind::ReferenceType;
        ref->punct_id = PunctuatorId::Amp;
        ref->children.push_back(std::move(of));
        of = std::move(ref);
    }
    const CallOperatorPick pick = pick_call_operator_of_type(*of, {}, st, scope, "operator()", &given);
    if (pick.kind == CallOperatorPick::Winner) return !pick.nothrow && !pick.nothrow_undecided;
    // `object.f()(args)`: the conversion function, the function it leads to, and the arguments.
    const Declaration* const f = conversion_for_object_call(object, args, st, scope, registry);
    if (!f || !f->ast_node || f->ast_node->children.empty()) return false;
    if (declared_throwing(*f, st, nullptr)) return true;
    const Node* const to = f->ast_node->children[0].get();
    const Node* const function = to ? w73_over_over::target_function_type(
        peel_type_alias_chain(&strip_cv_ref(*to), st, f->owning_scope, registry), st, f->owning_scope, registry) : nullptr;
    if (!function) return false;
    if (!function->is_noexcept && !semantics::exception_spec_of(*function)) return true;
    if (function->children.size() < 2 || !function->children[1]) return false;
    const auto& params = function->children[1]->children;
    for (std::size_t i = 0; i < given.size() && i < params.size(); ++i) {
        const Node* const p = params[i] && params[i]->kind == NodeKind::ParamDecl && !params[i]->children.empty()
            ? params[i]->children[0].get() : params[i].get();
        if (p && passing_throws(*p, f->owning_scope, *given[i], st, scope)) return true;
    }
    return false;
}

// See overload.h.
NodePtr with_type_of_decltype(const Node& e, SymbolTable& st, const Scope* scope, bool& unknown) {
    const bool cast = e.kind == NodeKind::CastExpr || (e.kind == NodeKind::NamedCast && e.keyword_id == KeywordId::StaticCast);
    if ((e.kind != NodeKind::CallExpr && !cast) || e.children.size() != 2 || !e.children[0] || !e.children[1]
        || e.children[0]->kind != NodeKind::DecltypeExpr) return nullptr;
    NodePtr type = infer_decltype_type(*e.children[0], st, scope, st.instance_registry());
    if (!type || type->kind == NodeKind::DecltypeExpr || tree_has_dependent_name_ref(*type) || semantics::is_undeduced_class(*type, scope)) {
        unknown = true;
        return nullptr;
    }
    auto read = std::make_unique<Node>();
    copy_node_payload(*read, e, CopyResolvedDecl::Yes);
    // `T(x)` is the cast `(T)x` ([expr.type.conv]/2), also for a `T` that is a reference.
    const bool of_one = e.kind == NodeKind::CallExpr && e.children[1]->kind == NodeKind::ArgList && e.children[1]->children.size() == 1
        && e.children[1]->children[0] && type->kind != NodeKind::NameRef && type->kind != NodeKind::QualifiedName && type->kind != NodeKind::TemplateId;
    if (of_one) read->kind = NodeKind::CastExpr;
    read->children.push_back(std::move(type));
    read->children.push_back(deep_copy(of_one ? *e.children[1]->children[0] : *e.children[1]));
    return read;
}

bool expression_proven_throwing(const Node& e, SymbolTable& st, const Scope* scope,
                                const Scope* definition_scope) {
    const UnevaluatedOperandScope unevaluated(scope);
    bool unknown = false;
    if (const NodePtr read = with_type_of_decltype(e, st, scope, unknown)) return expression_proven_throwing(*read, st, scope, definition_scope);
    switch (e.kind) {
    case NodeKind::ThrowExpr:
        return true;
    case NodeKind::LambdaExpr: case NodeKind::NoexceptExpr: case NodeKind::SizeofExpr: case NodeKind::SizeofType:
    case NodeKind::DecltypeExpr: case NodeKind::RequiresExpr: case NodeKind::TemplateArgList:
        return false;
    default:
        break;
    }
    if (e.kind == NodeKind::CallExpr && e.children.size() == 2 && e.children[0] && e.children[1]) {
        const Node& callee = *ast_helpers::peel_cv(ast_helpers::peel_parens(e.children[0].get()));
        if (callee.is_destructor_name && !callee.children.empty() && callee.children[0]) {
            const NodePtr type = destroyed_type(callee, st, scope);
            return (type && semantics::destructor_callable(*type, st, scope, true) == false)
                || expression_proven_throwing(*callee.children[0], st, scope, definition_scope);
        }
        if (names_a_throwing_conversion_template(callee, st, scope)) return true;
        if (callee.kind == NodeKind::LambdaExpr && !callee.is_noexcept) {
            // `[](int u) noexcept(C) { … }(1)`: the lambda spells it.
            const Node* const spec = semantics::exception_spec_of(callee);
            const Node* const condition = spec && !spec->children.empty() ? spec->children[0].get() : nullptr;
            if (!spec || (condition && semantics::evaluate_instance_exception_condition(*condition, st, scope) == false))
                return true;
        }
        const bool names = callee.kind == NodeKind::NameRef || callee.kind == NodeKind::QualifiedName
            || callee.kind == NodeKind::TemplateId;
        if ((names || callee.kind == NodeKind::ArrayType)
            && construction_nothrow(callee, *e.children[1], st, scope, nullptr) == false) return true;
        if (names && call_provably_has_no_viable_candidate(st, e, const_cast<Scope*>(scope), definition_scope,
                                                           nullptr, /*throwing=*/true)) return true;
        if (e.children[1]->kind == NodeKind::ArgList && arguments_proven_throwing(e, st, scope)) return true;
        // A member function, a base's and a specialisation of a template included.
        std::optional<bool> nothrow;
        if ((names || callee.kind == NodeKind::MemberAccess)
            && pick_unevaluated_callee(st, e, const_cast<Scope*>(scope), &nothrow).decl && nothrow == false) return true;
        // A pointer or a reference to a function that promises nothing.
        if (callee.kind == NodeKind::TemplateId || callee_is_object(st, callee, scope)) {
            const InstanceRegistry* const registry = st.instance_registry();
            const bool member = callee.kind == NodeKind::BinaryOp && !callee.resolved_decl && callee.children.size() == 2 && callee.children[1]
                && (callee.punct_id == PunctuatorId::DotStar || callee.punct_id == PunctuatorId::ArrowStar);
            const NodePtr type = infer_operand_type(member ? *callee.children[1] : callee, st, scope, registry);
            if (type && !member && callee.kind != NodeKind::TemplateId
                && call_operator_proven_throwing(callee, *type, *e.children[1], st, scope)) return true;
            const Node* called = !type || tree_has_dependent_name_ref(*type) ? nullptr
                : peel_type_alias_chain(&strip_cv_ref(*type), st, scope, registry);
            if (called && member)
                called = called->kind == NodeKind::MemberPointerType && !called->children.empty()
                    ? called->children[0].get() : nullptr;
            if (called && callee.kind == NodeKind::TemplateId && called->kind != NodeKind::PointerType) called = nullptr;
            const Node* const function = w73_over_over::target_function_type(called, st, scope, registry);
            if (function && !function->is_noexcept && !semantics::exception_spec_of(*function)) return true;
        }
    }
    if ((e.kind == NodeKind::SubscriptExpr || e.kind == NodeKind::BinaryOp || e.kind == NodeKind::UnaryOp)
        && arguments_proven_throwing(e, st, scope)) return true;
    // `x->m` calls `x.operator->()` ([over.ref]/1).
    if (e.kind == NodeKind::MemberAccess && e.punct_id == PunctuatorId::Arrow && !e.children.empty() && e.children[0]) {
        const InstanceRegistry* const registry = st.instance_registry();
        UnevaluatedOperandScope unevaluated(scope);
        NodePtr object = deep_copy(*e.children[0]);
        for (int hop = 0; hop < 16; ++hop) {
            const NodePtr type = infer_operand_type(*object, st, scope, registry);
            if (!type || tree_has_dependent_name_ref(*type)
                || !class_instance_for_type(strip_cv_ref(*type), st, scope, registry)) break;
            const CallOperatorPick pick = pick_call_operator_of_type(*type, {}, st, scope, "operator->");
            if (pick.kind != CallOperatorPick::Winner) break;
            if (!pick.nothrow && !pick.nothrow_undecided) return true;
            object = class_arrow_call(e, std::move(object));
        }
    }
    // `int(x)`, `(int)x`, `static_cast<int>(x)`.
    const Node* const converted = e.children.size() != 2 || !e.children[0] || !e.children[1] ? nullptr
        : e.kind == NodeKind::CastExpr
              || (e.kind == NodeKind::NamedCast && e.keyword_id == KeywordId::StaticCast) ? e.children[1].get()
        : e.kind == NodeKind::CallExpr && e.children[0]->kind == NodeKind::BuiltinType
              && e.children[1]->children.size() == 1 ? e.children[1]->children[0].get() : nullptr;
    // A cast to `void` converts nothing ([expr.static.cast]/4).
    const Node* const to = converted ? peel_type_alias_chain(e.children[0].get(), st, scope, st.instance_registry()) : nullptr;
    if (to && !(to->kind == NodeKind::BuiltinType && to->keyword_id == KeywordId::Void)) {
        // The object made is destroyed as well, the one a reference is bound to included.
        bool waits = false;
        if (converted->kind != NodeKind::InitList && converted->kind != NodeKind::PackExpansion) {
            Node list;
            list.kind = NodeKind::ArgList;
            list.children.push_back(deep_copy(*converted));
            if (to->kind != NodeKind::ReferenceType
                && construction_nothrow(*e.children[0], list, st, scope, &waits) == false) return true;
            if (to->kind == NodeKind::ReferenceType
                && passing_throws(*e.children[0], scope, *converted, st, scope)) return true;
        }
        if (initialization_nothrow(*e.children[0], scope, {converted}, st, scope, false, &waits) == false) return true;
        if (waits) note_class_request_waited_for();
    }
    if (operands_proven_throwing(e, st, scope)) return true;
    if (conditional_proven_throwing(e, st, scope)) return true;
    if (semantics::new_or_delete_may_throw(e, st, scope)
        || assignment_provably_deleted(e, st, scope, nullptr, /*throwing=*/true)
        || expression_provably_selects_deleted(e, st, scope, nullptr, /*throwing=*/true)) return true;
    return std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) {
        return c && expression_proven_throwing(*c, st, scope, definition_scope);
    });
}

std::optional<bool> default_construction_nothrow(const Node& type, SymbolTable& st, const Scope* scope,
                                                 bool* waits) {
    const Declaration* const cls = class_instance_for_type(type, st, scope, st.instance_registry());
    const Node* const named = peel_type_alias_chain(&type, st, scope, st.instance_registry());
    if (!cls && named && named->kind == NodeKind::TemplateId && !semantics::in_final_fold()) {
        request_class_instance(*named, st);
        if (waits) *waits = true;
    }
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || cls->template_decl_node || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) return std::nullopt;
    bool declared = false, defaulted = false;
    for (const Declaration* c : class_constructor_candidates(*cls, &st)) {
        if (!c || !c->ast_node) return std::nullopt;
        if (constructor_inherited_from(*c, *cls)) continue;
        declared = true;
        if (ctor_needs_arguments(*c) > 0) continue;
        if (!defaulted_without_exception_spec(*c->ast_node)) return std::nullopt;
        defaulted = true;
    }
    if (declared && !defaulted) return std::nullopt;
    bool undecided = false;
    const bool nothrow = implicit_default_nothrow(cls, st, &undecided);
    if (undecided && waits) *waits = true;
    return undecided ? std::nullopt : std::optional<bool>(nothrow);
}

// `noexcept(noexcept(T()))` of an instance no fold has reached yet: a step that
// may throw is proven at any time, and an operand that calls no function or only
// the default constructor of a class is read here.
static std::optional<bool> proven_noexcept_condition(const Node& condition, SymbolTable& st,
                                                     const Scope* scope) {
    const Node* const c = ast_helpers::peel_parens(&condition);
    if (!c || c->kind != NodeKind::NoexceptExpr) return std::nullopt;
    const std::function<bool(const Node&)> calls = [&](const Node& n) {
        const bool conversion = n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::BuiltinType && n.children[0]->keyword_id != KeywordId::Auto;
        return (n.kind != NodeKind::NoexceptExpr && n.kind != NodeKind::ArgList
                && n.kind != NodeKind::BuiltinType && n.kind != NodeKind::IntegerLit && !conversion)
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& x) { return x && calls(*x); });
    };
    const auto value = semantics::evaluate_instance_exception_condition(*c, st, scope, /*settle=*/false);
    if (value != true || !calls(*c)) return value;
    // `X()` calls the default constructor of the class `X`.
    const Node* const x = ast_helpers::peel_parens(c->children[0].get());
    static thread_local int depth = 0;
    if (depth >= 8 || !x || x->kind != NodeKind::CallExpr || x->children.size() != 2 || !x->children[0]
        || !x->children[1] || !x->children[1]->children.empty()) return std::nullopt;
    const Declaration* const cls = class_instance_for_type(*x->children[0], st, scope, st.instance_registry());
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || cls->template_decl_node || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) return std::nullopt;
    struct Guard { Guard() { ++depth; } ~Guard() { --depth; } } guard;
    bool waits = false;
    const bool nothrow = probe_construct(*x->children[0], {}, st, scope, false, true, false, nullptr, &waits);
    return waits ? std::nullopt : std::optional<bool>(nothrow);
}

static NodePtr node_at(const Node& place, NodeKind kind, NodePtr child) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = place.start_loc;
    n->end_loc = place.end_loc;
    if (child) n->children.push_back(std::move(child));
    return n;
}

// See overload_internal.h.
bool overload_internal::element_types_of_pack(const Node& param, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                              std::vector<NodePtr>& types, SymbolTable& st) {
    const Node& type = *param.children[0];
    const NodePtr list = node_at(param, NodeKind::TemplateArgList, type.kind == NodeKind::PackExpansion
        ? deep_copy(type) : node_at(param, NodeKind::PackExpansion, deep_copy(type)));
    SubstitutionResult made = substitute(*list, mapping, packs, st.target_info());
    if (!made.ok || !made.tree
        || std::any_of(made.tree->children.begin(), made.tree->children.end(),
                       [](const NodePtr& t) { return !t || t->kind == NodeKind::PackExpansion; })) return false;
    for (NodePtr& t : made.tree->children) types.push_back(std::move(t));
    return true;
}

// Contract in overload.h.
bool name_own_parameter_packs(const Node& function, const std::vector<const Node*>& where, const SubstitutionMap& mapping,
                              const SubstitutionPackMap& packs, SubstitutionPackMap& named, std::vector<NodePtr>& storage,
                              SymbolTable& st) {
    const auto list_of = std::find_if(function.children.begin(), function.children.end(),
                                      [](const NodePtr& c) { return c && c->kind == NodeKind::ParamList; });
    if (list_of == function.children.end()) return false;
    const Node& param_list = **list_of;
    bool any = false;
    for (const NodePtr& p : param_list.children) {
        if (!p || p->kind != NodeKind::ParamDecl || p->children.size() < 2 || !p->children[0] || !p->children[1]
            || p->children[1]->kind != NodeKind::NameRef || p->children[1]->text.empty()) continue;
        const Node& type = *p->children[0];
        if (!p->is_pack && type.kind != NodeKind::PackExpansion) continue;
        const std::string_view name = p->children[1]->text;
        const std::function<bool(const Node&)> names_it = [&](const Node& n) {
            return (n.kind == NodeKind::NameRef && n.text == name)
                || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_it(*c); });
        };
        if (std::none_of(where.begin(), where.end(), [&](const Node* n) { return n && names_it(*n); })) continue;
        std::vector<NodePtr> types;
        if (!element_types_of_pack(*p, mapping, packs, types, st)) continue;
        std::vector<const Node*> elements;
        for (NodePtr& t : types) {
            while (t->kind == NodeKind::ReferenceType && !t->children.empty() && t->children[0]) t = std::move(t->children[0]);
            NodePtr cast = node_at(*p, NodeKind::NamedCast, node_at(*p, NodeKind::PointerType, std::move(t)));
            cast->keyword_id = KeywordId::StaticCast;
            cast->children.push_back(node_at(*p, NodeKind::NullPtrLit, nullptr));
            NodePtr object = node_at(*p, NodeKind::UnaryOp, std::move(cast));
            object->punct_id = PunctuatorId::Star;
            elements.push_back(object.get());
            storage.push_back(std::move(object));
        }
        if (!any) named = packs;
        named[name] = std::move(elements);
        any = true;
    }
    return any;
}

// Does evaluating a default argument of `function` that a call with `given` arguments uses provably throw?
// It is part of the call ([intro.execution]/4), and so is the initialization of the parameter. `scope`: where
// `function` is declared.
static bool default_argument_throws(const Node& function, std::size_t given, SymbolTable& st, const Scope* scope,
                                    const SubstitutionMap* mapping, const SubstitutionPackMap* packs) {
    static thread_local int depth = 0;   // `struct S { S(const S& = S()); };`
    const auto params = std::find_if(function.children.begin(), function.children.end(), [](const NodePtr& c) {
        return c && c->kind == NodeKind::ParamList; });
    if (params == function.children.end() || depth >= 8) return false;
    struct Guard {
        Guard() { ++depth; }
        ~Guard() { --depth; }
    } const guard;
    const bool of_template = (mapping && !mapping->empty()) || (packs && !packs->empty());
    static const SubstitutionPackMap no_packs;
    const auto specialized = [&](const Node& n) -> NodePtr {
        if (!of_template) return deep_copy(n);
        SubstitutionResult sub = substitute(n, mapping ? *mapping : SubstitutionMap{}, packs ? *packs : no_packs,
                                            st.target_info());
        return sub.ok ? std::move(sub.tree) : nullptr;
    };
    std::size_t i = 0;
    for (const NodePtr& p : (*params)->children) {
        if (!p || p->kind != NodeKind::ParamDecl || p->is_pack) break;
        if (p->keyword_id == KeywordId::This || i++ < given || p->children.size() < 3 || !p->children[0] || !p->children[2])
            continue;
        const NodeKind value_kind = p->children[2]->kind;
        const NodeKind type_kind = strip_cv_ref(*p->children[0]).kind;
        if ((type_kind == NodeKind::BuiltinType || type_kind == NodeKind::PointerType)
            && (value_kind == NodeKind::IntegerLit || value_kind == NodeKind::BoolLit || value_kind == NodeKind::CharLit
                || value_kind == NodeKind::FloatLit || value_kind == NodeKind::StringLit
                || value_kind == NodeKind::NullPtrLit)) continue;
        const NodePtr type = specialized(*p->children[0]);
        const NodePtr value = specialized(*p->children[2]);
        if (!type || !value || tree_has_dependent_name_ref(*type)) continue;
        if ((value->kind != NodeKind::InitList && expression_proven_throwing(*value, st, scope, scope))
            || passing_throws(*type, scope, *value, st, scope)) return true;
    }
    return false;
}

// Contract in overload.h.
bool call_is_nothrow(const Node& function, std::size_t given, SymbolTable& st, const Scope* enclosing_scope,
                     bool* undecided, const SubstitutionMap* mapping, const SubstitutionPackMap* packs) {
    if (!function_is_nothrow(function, st, enclosing_scope, undecided, mapping, packs)) return false;
    if (SubobjectAsked::now) return true;
    const long waited_before = class_requests_waited_for();
    if (default_argument_throws(function, given, st, enclosing_scope, mapping, packs)) return false;
    if (class_requests_waited_for() == waited_before) return true;
    if (undecided) *undecided = true;
    return false;
}

bool function_is_nothrow(const Node& function, SymbolTable& st,
    const Scope* enclosing_scope, bool* undecided,
    const SubstitutionMap* mapping, const SubstitutionPackMap* packs) {
    // `noexcept(condition)` ([except.spec]/2): a condition decided
    // already is stamped on its NoexceptSpec (fold_constants.h); an
    // instance's substituted copy is evaluated here, in its own scope.
    // Undecided reads as potentially-throwing, and says so.
    const Node* spec = semantics::exception_spec_of(function);
    if (!spec || spec->children.empty() || !spec->children[0]) return function.is_noexcept;
    if (spec->keyword_id == KeywordId::True) return true;
    if (spec->keyword_id == KeywordId::False) return false;
    const SubobjectAsked asked(false);
    const Scope* scope = st.scope_for(&function);
    if (!scope) scope = enclosing_scope;
    // #2899 — a picked function TEMPLATE: the specialisation's condition,
    // the primary's with the deduced arguments substituted
    // ([except.spec]/13, [temp.inst]/14). `template<class T> V(T&&)
    // noexcept(is_nothrow_constructible_v<long, T>)` asked of `V` from
    // `int` evaluates `is_nothrow_constructible_v<long, int>`. A
    // substitution that fails keeps the undecided answer.
    NodePtr substituted;
    if ((mapping && !mapping->empty()) || (packs && !packs->empty())) {
        static const SubstitutionPackMap no_packs;
        const Scope* const outer = scope;
        const SubstitutionMap bound = mapping ? *mapping : SubstitutionMap{};
        SubstitutionPackMap with_own_packs;
        std::vector<NodePtr> storage;
        if (name_own_parameter_packs(function, {spec->children[0].get()}, bound, packs ? *packs : no_packs,
                                     with_own_packs, storage, st)) packs = &with_own_packs;
        scope = parameter_scope_of_atom(*spec->children[0], bound, packs ? *packs : no_packs, st, scope,
                                        st.scope_for(&function));
        SubstitutionResult sub = substitute(*spec->children[0], bound, packs ? *packs : no_packs, st.target_info());
        if (sub.ok && sub.tree) {
            substituted = std::move(sub.tree);
            if (scope != outer) pin_parameters(*substituted, *scope);
            // A member of a specialisation the substitution produced
            // (`sizeof(typename W<long>::type)`, `U = typename
            // W<T>::type`) is read through the primary's body, as a
            // substituted constraint atom is (constraint.cpp).
            name_types_of_condition(substituted, st, scope, scope != outer);
        }
    }
    const Node& condition = substituted ? *substituted : *spec->children[0];
    // #2943 — a specialisation's condition (substituted here, or one of
    // an instance tree, which no scope is bound to) folds the
    // `noexcept(e)` operators its pattern left for it.
    auto value = (substituted || !st.scope_for(&function))
        ? semantics::evaluate_instance_exception_condition(condition, st, scope)
        : semantics::evaluate_exception_condition(condition, st, scope);
    if (!value) value = proven_noexcept_condition(condition, st, scope);
    if (!value && !semantics::in_final_fold()) semantics::request_classes_of_objects(condition, st);
    if (!value && undecided) *undecided = true;
    return value.value_or(false);
}

// #2924 — `T t(declval<U>());` for a REFERENCE `T` ([meta.unary.prop]/9)
// binds a reference ([dcl.init.ref]) and constructs nothing, but
// `probe_construct` reads `T&` as `T` (`unwrap_type_for_probe`): `int&`
// from `long&` was answered as `int` from `long`. The binding rules that
// decide such a pair are read here; a pair they leave open keeps the
// probe's answer (nullopt):
//   * a reference takes exactly one initialiser ([dcl.init.ref]/1);
//   * a non-const or volatile lvalue reference binds only a
//     reference-compatible lvalue, or the lvalue a conversion function
//     of a class source returns (/5.1) — never a temporary (/5.2);
//   * a reference-RELATED source binds no reference to a less
//     cv-qualified type, and no rvalue reference binds a related
//     lvalue (/5.4.4);
//   * a function referent binds only a function lvalue whose type is
//     reference-compatible with it (/4: `void() noexcept` with
//     `void()`, by [conv.fctptr]); no conversion makes a function.
// The source's value category is `declval<U>()`'s: an lvalue for
// `U = X&` and for a function type, an xvalue otherwise. A direct
// binding is trivial and nothrow; through a conversion function it is
// neither trivial nor nothrow unless that function is.
static std::optional<bool> probe_construct_reference(
        const Node& target, const std::vector<const Node*>& args,
        SymbolTable& st, const Scope* scope, bool require_trivial,
        bool require_nothrow, bool copy_init, bool* undecided, bool* unread) {
    // A pair that no rule here was read for: the answer that `probe_construct` gives is one about an object.
    const auto open = [unread]() -> std::optional<bool> {
        if (unread) *unread = true;
        return std::nullopt;
    };
    auto hop = [](const Node* t) {
        for (int i = 0; t && i < 16; ++i) {
            const Node* next = value_category::alias_hop_through_pin(t);
            if (!next) break;
            t = next;
        }
        return t;
    };
    // The cv-qualifiers of a type as a set, read through every nested
    // QualifiedType layer (`const volatile T` is two), and the type
    // under them.
    auto peel_cv = [&hop](const Node* t, unsigned& cv) {
        cv = 0;
        for (int i = 0; t && i < 16; ++i) {
            t = hop(t);
            if (!t || t->kind != NodeKind::QualifiedType
                || t->children.empty() || !t->children[0]) {
                break;
            }
            if (t->keyword_id == KeywordId::Const) cv |= kCvConst;
            else if (t->keyword_id == KeywordId::Volatile) cv |= kCvVolatile;
            else break;
            t = t->children[0].get();
        }
        return t;
    };
    const Node* ref = hop(&target);
    if (!ref || ref->kind != NodeKind::ReferenceType
        || ref->children.empty() || !ref->children[0]) {
        return open();
    }
    // An unstamped ReferenceType is undefined (the ReferenceType
    // landmine): no answer, never a guess.
    if (ref->punct_id != PunctuatorId::Amp
        && ref->punct_id != PunctuatorId::LogicalAnd) {
        return open();
    }
    if (args.size() != 1) return false;
    const Node* u = args[0] ? hop(args[0]) : nullptr;
    if (!u) return open();
    bool src_lvalue = false;
    if (u->kind == NodeKind::ReferenceType) {
        if (u->children.empty() || !u->children[0]) return open();
        if (u->punct_id == PunctuatorId::Amp) src_lvalue = true;
        else if (u->punct_id != PunctuatorId::LogicalAnd) return open();
        u = u->children[0].get();
    }
    const Node* referent = ref->children[0].get();
    unsigned cv1 = 0, cv2 = 0;
    const Node* t1 = peel_cv(referent, cv1);
    const Node* t2 = peel_cv(u, cv2);
    if (!t1 || !t2) return open();
    // A collapsed reference ([dcl.ref]/6) is not read here.
    if (t1->kind == NodeKind::ReferenceType
        || t2->kind == NodeKind::ReferenceType) {
        return open();
    }
    if (t1->kind == NodeKind::ArrayType && t2->kind == NodeKind::ArrayType) {
        const auto binds = array_reference_binds(*ref, *u, src_lvalue ? refbind::Category::LValue : refbind::Category::XValue,
                                                 st, scope, scope);
        if (binds) return *binds;
    }
    const bool rref = ref->punct_id == PunctuatorId::LogicalAnd;
    const bool binds_temporary =
        rref || ((cv1 & kCvConst) != 0 && (cv1 & kCvVolatile) == 0);
    auto name_shaped = [](const Node* t) {
        return t->kind == NodeKind::NameRef
            || t->kind == NodeKind::QualifiedName
            || t->kind == NodeKind::TemplateId;
    };
    const Declaration* c2 =
        name_shaped(t2) ? probe_resolve_class_decl(*t2, st, scope) : nullptr;
    if (name_shaped(t2) && !c2) return open();
    const bool src_class = c2 && c2->ast_node
        && c2->ast_node->kind == NodeKind::ClassDecl;

    // A function referent ([dcl.init.ref]/5.1, /5.3.1: a function
    // lvalue binds an lvalue and an rvalue reference alike).
    if (t1->kind == NodeKind::FunctionType
        || t2->kind == NodeKind::FunctionType) {
        if (t1->kind == NodeKind::FunctionType
            && t2->kind == NodeKind::FunctionType) {
            return same_function_signature(*t2, *t1, st.target_info())
                && (t2->is_noexcept || !t1->is_noexcept);
        }
        if (t1->kind == NodeKind::FunctionType) {
            // A conversion function yielding a function lvalue is not
            // read here.
            if (src_class) return open();
            return false;
        }
        // A function source, an object referent: only a temporary of
        // the referent's type (a function-to-pointer conversion) binds.
        if (!binds_temporary) return false;
        return std::nullopt;
    }

    enum class Rel { Compatible, RelatedNotCompatible, Unrelated };
    Rel rel = Rel::Unrelated;
    const Declaration* c1 =
        name_shaped(t1) ? probe_resolve_class_decl(*t1, st, scope) : nullptr;
    if (name_shaped(t1) && !c1) return open();
    if (c1 || c2) {
        // Reference-related ([dcl.init.ref]/4): the same class or
        // enumeration, or the referent a base class of the source's.
        bool related = false;
        if (c1 && c2 && c1 == c2) {
            // Two spellings of a class template the registry does not
            // hold yet name its primary: not one type for sure.
            if (c1->is_template) return open();
            related = true;
        } else if (c1 && c2 && derives_from(c2, c1, st)) {
            // An inaccessible or ambiguous base is not judged here.
            if (concrete_base_relation(c2, c1, st) != BaseRelation::Convertible) return open();
            related = true;
        } else if (c1 && c2) {
            // Unrelated only where the source's whole base graph is read (a base may be recorded as the primary
            // of its template, CB-211).
            std::vector<const Declaration*> work{c2};
            std::unordered_set<const Declaration*> seen;
            while (!work.empty()) {
                const Declaration* c = work.back();
                work.pop_back();
                if (!c || c->is_template) return open();
                if (!seen.insert(c).second) continue;
                for (const Declaration* b : concrete_member_bases(c, st, st.instance_registry())) work.push_back(b);
            }
        }
        if (related) {
            rel = (cv2 & ~cv1) != 0 ? Rel::RelatedNotCompatible
                                    : Rel::Compatible;
        }
    } else {
        switch (classify_reference_binding(*u, *referent, st, scope, scope)) {
        case RefBinding::Compatible: rel = Rel::Compatible; break;
        case RefBinding::RelatedNotCompatible:
            rel = Rel::RelatedNotCompatible;
            break;
        case RefBinding::Unrelated: rel = Rel::Unrelated; break;
        case RefBinding::Unknown: return open();
        }
    }

    if (!binds_temporary) {
        if (src_lvalue && rel == Rel::Compatible) return true;
        if (!src_class) return false;
        // /5.1.2: the lvalue a conversion function of the source class
        // returns. Direct-initialisation admits an explicit one.
        const Declaration* conversion = nullptr;
        bool conversion_undecided = false;
        const bool ok = user_conversion_exists(*t2, c2, *referent, nullptr,
            st, scope ? scope : &st.root(), src_lvalue,
            (cv2 & kCvConst) != 0, /*to_lvalue_ref=*/true,
            /*allow_explicit=*/!copy_init, &conversion, false, nullptr,
            nullptr, nullptr, &conversion_undecided);
        if (conversion_undecided) {
            if (undecided) *undecided = true;
            return false;
        }
        if (!ok || require_trivial) return false;
        if (!require_nothrow) return true;
        return conversion && conversion->ast_node
            && function_is_nothrow(*conversion->ast_node, st,
                                   conversion->owning_scope, undecided);
    }
    if (rel != Rel::Unrelated) {
        if ((cv2 & ~cv1) != 0) return false;
        if (rref && src_lvalue) return false;
    }
    // /5.1.2, /5.3.2: what a conversion function of the source class yields comes before an object
    // made for the reference, and two functions of which none is the better one bind nothing.
    if (rel == Rel::Unrelated && src_class && !require_trivial) {
        const Declaration *conversion = nullptr, *refused = nullptr;
        bool binds = false, tie = false;
        const bool found = select_user_conversion(*u, c2, *ref, nullptr, st, scope ? scope : &st.root(), src_lvalue,
            (cv2 & kCvConst) != 0, /*to_lvalue_ref=*/false, /*allow_explicit=*/!copy_init, &conversion, false,
            nullptr, nullptr, nullptr, nullptr, &refused, &tie, nullptr, &binds);
        if (binds && (tie || refused)) return false;
        if (binds && found && conversion && conversion->ast_node)
            return !require_nothrow || function_is_nothrow(*conversion->ast_node, st, conversion->owning_scope, undecided);
    }
    // Bound to the object itself: no constructor is asked (/5.1.1, /5.3.1).
    if (rel == Rel::Compatible && (c1 || c2)) return true;
    // Bound to an object that is copy-initialized, by no `explicit` constructor (/5.4.1). Whether an `explicit`
    // conversion function makes one is not judged.
    if (rel == Rel::Unrelated && !copy_init && c1 && c1->ast_node && c1->ast_node->kind == NodeKind::ClassDecl) {
        bool waits = false;
        const bool made = probe_construct(target, args, st, scope, require_trivial, require_nothrow, /*copy_init=*/true,
                                          nullptr, &waits);
        if (waits && undecided) *undecided = true;
        if (made || waits || !src_class) return made;
        const bool by_function = user_conversion_exists(*t2, c2, *referent, nullptr, st, scope ? scope : &st.root(),
            src_lvalue, (cv2 & kCvConst) != 0, /*to_lvalue_ref=*/false, /*allow_explicit=*/true, nullptr, false, nullptr,
            nullptr, nullptr, &waits);
        if (!by_function && !waits) return false;
    }
    return std::nullopt;
}

// With `using V = void;` `void*` for `V*`: the ranks of pointers compare what is written behind the `*`.
void expose_pointees(NodePtr& type, SymbolTable& st, const Scope* scope) {
    NodePtr* at = &type;
    for (int hops = 0; *at && hops < 32; ++hops) {
        const NodeKind kind = (*at)->kind;
        if (kind == NodeKind::PointerType || kind == NodeKind::ReferenceType || kind == NodeKind::QualifiedType
            || kind == NodeKind::ArrayType) {
            if ((*at)->children.empty()) return;
            at = &(*at)->children[0];
            continue;
        }
        if (kind != NodeKind::NameRef && kind != NodeKind::QualifiedName && kind != NodeKind::TemplateId
            && kind != NodeKind::DecltypeExpr) return;
        const Node* const named = kind == NodeKind::DecltypeExpr ? at->get()
            : peel_type_alias_chain(at->get(), st, scope, st.instance_registry());
        if (named && named->kind == NodeKind::DecltypeExpr) {   // `using C = decltype(x);`
            const Node* const meant = type_behind_alias_template(*named, st);
            if (!meant) return;
            *at = deep_copy(*meant);
            continue;
        }
        if (!named || named == at->get()
            || (named->kind != NodeKind::BuiltinType && named->kind != NodeKind::QualifiedType && named->kind != NodeKind::PointerType
                && named->kind != NodeKind::ArrayType && named->kind != NodeKind::FunctionType)) return;
        *at = deep_copy(*named);
    }
}

// The type that a probe is asked for, without alias templates and, with `using R = int&`,
// `int&` for `const R&` and `const R` ([dcl.ref]/1, /6).
void reduce_probe_type(NodePtr& type, SymbolTable& st, const Scope* scope) {
    if (!type) return;
    reduce_inferred_alias_ids(type, st);
    if (!type) return;
    if (NodePtr collapsed = collapsed_reference_argument(*type, st, scope)) type = std::move(collapsed);
    expose_pointees(type, st, scope);
}

bool can_construct_type(const Node& target_type,
                        const std::vector<const Node*>& arg_types,
                        SymbolTable& st,
                        const Scope* scope,
                        bool require_trivial,
                        bool require_nothrow,
                        bool copy_init, bool* undecided, bool* unread) {
    if (undecided) *undecided = false;
    if (unread) *unread = false;
    NodePtr target = deep_copy(target_type);
    reduce_probe_type(target, st, scope);
    std::vector<NodePtr> owned;
    std::vector<const Node*> arguments;
    for (const Node* argument : arg_types) {
        NodePtr type = argument ? deep_copy(*argument) : nullptr;
        reduce_probe_type(type, st, scope);
        // An expression of a function type is an lvalue.
        const bool rvalue = type && type->kind == NodeKind::ReferenceType && type->punct_id == PunctuatorId::LogicalAnd
            && !type->children.empty();
        const Node* const function = !type ? nullptr : rvalue ? type->children[0].get() : type.get();
        if (function && function->kind != NodeKind::ReferenceType && names_function_type(*function, st, scope))
            type = lvalue_reference_to(deep_copy(*function));
        arguments.push_back(type.get());
        owned.push_back(std::move(type));
    }
    if (undecided) {
        auto unmaterialized = [&](const Node* type) {
            type = unwrap_type_for_probe(type);
            // #2898 — a member of a specialisation (`G<int>::E`) is read
            // from the materialised instance; before it exists the name
            // resolves to nothing, or to the primary's member, which
            // two specialisations share.
            if (type && qualified_name_head_unmaterialized(*type, st, scope)) {
                return true;
            }
            return type && type->kind == NodeKind::TemplateId
                && !class_decl_for_type(*type, st, scope ? scope : &st.root(), st.instance_registry());
        };
        if (unmaterialized(target.get())) { *undecided = true; return false; }
        for (const Node* type : arguments)
            if (unmaterialized(type)) { *undecided = true; return false; }
    }
    if (const Declaration* const cls = target && target->kind != NodeKind::ReferenceType
            ? class_decl_for_type(*unwrap_type_for_probe(target.get()), st, scope, st.instance_registry()) : nullptr;
        cls && verdict_is_closure_class(cls) && closure_not_made_from(*cls, arguments, st, scope)) return false;
    if (const std::optional<bool> bound = probe_construct_reference(
            *target, arguments, st, scope, require_trivial, require_nothrow,
            copy_init, undecided, unread)) {
        return *bound;
    }
    return probe_construct(*target, arguments, st, scope,
                            require_trivial, require_nothrow, copy_init, nullptr, undecided);
}

bool can_assign_type(const Node& target_type,
                     const Node& source_type,
                     SymbolTable& st,
                     const Scope* scope,
                     bool require_trivial,
                     bool require_nothrow,
                     bool* undecided) {
    if (undecided) *undecided = false;
    // The operands are reduced as `can_construct_type` reduces its own:
    // an alias-template id the substitution made concrete
    // (`head_t<Ts...>&` in a member template's constraint, with the
    // class's `Ts` bound) names the type its alias denotes, and the
    // probe below resolves a class by its pin, which on such an id is
    // the ALIAS — `is_assignable_v<head_t<Ts...>&, T>` read `false`.
    NodePtr target = deep_copy(target_type);
    reduce_probe_type(target, st, scope);
    NodePtr source = deep_copy(source_type);
    reduce_probe_type(source, st, scope);
    if (!target || !source) return false;
    if (undecided) {
        auto unmaterialized = [&](const Node* type) {
            type = unwrap_type_for_probe(type);
            return type && type->kind == NodeKind::TemplateId
                && !class_decl_for_type(*type, st, scope ? scope : &st.root(),
                                        st.instance_registry());
        };
        if (unmaterialized(target.get()) || unmaterialized(source.get())) {
            *undecided = true;
            return false;
        }
    }
    return probe_assign(*target, *source, st, scope,
                         require_trivial, require_nothrow, undecided);
}
