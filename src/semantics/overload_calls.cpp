// Overload resolution: function calls and member calls (`resolve_callee`, `resolve_member_call`) and the
// value category and cv of the object.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"
#include "semantics/deferred_members.h"
#include "semantics/scope_builder.h"

namespace overload_internal {
namespace {

// c6f7 — an alias is not a type ([dcl.typedef]/2): an object declared
// through a type ALIAS (`using M = E<unsigned>; M m; m()` — every
// `std::minstd_rand` / `std::mt19937` engine of <random>) has the class
// the alias names, and [over.call.object]/1 looks for `operator()` in
// THAT class. The object-call collector and its instance twin below
// both read the variable's declared type slot, found `TypeAlias` there
// instead of a class and declined — the call was never dispatched, and
// `auto v = m();` stayed `auto`. Peeled with the one alias chase
// `infer_type` uses (the pin first, then lookup from the scope the
// variable was declared in), then the reference / cv wrappers the
// alias itself may carry, the same way the callers peel the slot.
static const Node* peel_object_type_alias(const Node* t, SymbolTable& st,
                                          const Scope* from,
                                          const InstanceRegistry* registry) {
    // `using reference = value_type&;`: under the wrappers of an alias there may be another one.
    for (int hop = 0; t && hop < 16; ++hop) {
        const Node* un = peel_type_alias_chain(t, st, from, registry);
        if (!un || un == t) return t;
        while ((un->kind == NodeKind::ReferenceType || un->kind == NodeKind::QualifiedType)
               && !un->children.empty() && un->children[0]) {
            un = un->children[0].get();
        }
        t = un;
    }
    return t;
}

// w31 — `specialization_for_template_id` lives in specialize.cpp since
// w110 (#2122): the scope builder reads the same pick for a
// using-declaration whose qualifier names a class-template
// specialisation.

// c6f4b — [over.call.object]/1: the `operator()` overloads a call
// THROUGH the variable `d` (an object of class type — a lambda, a
// function object, a CPO / niebloid like `ranges::begin`) considers.
// Appends them to `functions` and answers whether it found any. Hoisted
// out of `resolve_callee`'s callable-object arm so the resolver and
// `infer_type` (through `call_operator_for_object_call`) collect ONE
// set: a second copy would drift the way the key spellers did.
// CB-106 (hoisted for #1940) — the registry instance a receiver's
// TemplateId type names (`V<int>`, `std::less<int*>`), spelled with the
// scope-walk contract, retried with the bare leaf head when the head is
// qualified. `canon_out` receives the first spelling (for the
// member-call trace). Null when none is filed.
static const Instance* find_receiver_tid_instance(
        SymbolTable& st, const InstanceRegistry& registry, const Node& base,
        const char* what, std::string* canon_out) {
    std::string instance_canon;
    // #1049 A5/A7 — CHECK the speller's verdict. A failed spell
    // leaves the partially-appended text behind (`tuple<`,
    // `function<R(`); probing the registry with it can only ever
    // MISS (a filed key always closes its `>`), but it charged a
    // map lookup and reported a bogus `asked=` under
    // CPPLET_DBG_KEYS.
    const bool spelled = spell_tid_canonical(base, instance_canon, st.target_info());
    if (!spelled) keydbg::note_unspellable(instance_canon, "member-call receiver");
    keydbg::Context kctx(&base, &st, what);
    const Instance* inst = nullptr;
    if (spelled && !instance_canon.empty()) {
        inst = registry.find(instance_canon);
    }
    if (canon_out) *canon_out = instance_canon;
    if (!inst && !base.children.empty() && base.children[0]
        && base.children[0]->kind == NodeKind::QualifiedName
        && !base.children[0]->children.empty()
        && base.children[0]->children.back()) {
        Node bare;
        bare.kind = NodeKind::TemplateId;
        auto leaf_ptr = std::make_unique<Node>();
        leaf_ptr->kind = NodeKind::NameRef;
        leaf_ptr->text = base.children[0]->children.back()->text;
        bare.children.push_back(std::move(leaf_ptr));
        if (base.children.size() >= 2 && base.children[1]) {
            bare.children.push_back(deep_copy(*base.children[1]));
        }
        std::string bare_canon;
        if (spell_tid_canonical(bare, bare_canon, st.target_info())
            && !bare_canon.empty()) {
            inst = registry.find(bare_canon);
        }
    }
    return inst;
}

// The member (Class) scope of an instance, or null.
static const Scope* instance_class_scope(const Instance* inst) {
    if (!inst || !inst->decl || !inst->decl->introduced_scope) return nullptr;
    const Scope* inst_scope = inst->decl->introduced_scope;
    if (inst_scope->kind != ScopeKind::Class) {
        for (const Scope* c : inst_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                inst_scope = c;
                break;
            }
        }
    }
    return inst_scope->kind == ScopeKind::Class ? inst_scope : nullptr;
}

// `Out<short>::In<long>`: the class a member class template of an instance
// names. A path of plain names cannot spell it, and the last part of the name
// says nothing of `Out<short>`. Null for every other type, a dependent one, and
// one whose class is not known yet.
static const Declaration* class_of_nested_template_id(
        const Node& t, SymbolTable& st, const Scope* from,
        const InstanceRegistry* registry) {
    if (!has_nested_template_head(t)) return nullptr;
    const Declaration* cls = class_decl_for_type(t, st, from, registry);
    return cls && cls->kind == DeclKind::Type && !cls->is_template && !cls->is_dependent
            && scope_pred::is_class(cls->introduced_scope)
        ? cls : nullptr;
}

}  // namespace

bool collect_object_call_operators(SymbolTable& st,
                                   const Declaration& d,
                                   const Scope* scope,
                                   std::vector<const Declaration*>& functions,
                                   const InstanceRegistry* registry) {
    if (d.kind != DeclKind::Variable) return false;
    const Node* t = nullptr;
    if (d.synthesized_type) t = d.synthesized_type.get();
    else if (d.ast_node
             && (d.ast_node->kind == NodeKind::VarDecl
                  || d.ast_node->kind == NodeKind::ParamDecl
                  || d.ast_node->kind == NodeKind::FieldDecl)
             && !d.ast_node->children.empty()) {
        t = d.ast_node->children[0].get();
    }
    // #2045 — decltype may query a call before resolve_auto has
    // rewritten its variable. infer_type already owns deduction through
    // an auto initializer; use that answer for the same candidate set.
    NodePtr inferred;
    const Node* anchor = t;
    while (anchor && (anchor->kind == NodeKind::ReferenceType
                       || anchor->kind == NodeKind::QualifiedType)
           && !anchor->children.empty())
        anchor = anchor->children[0].get();
    if (anchor && anchor->kind == NodeKind::BuiltinType
        && anchor->keyword_id == KeywordId::Auto) {
        Node name;
        name.kind = NodeKind::NameRef;
        name.text = d.name;
        name.resolved_decl = &d;
        inferred = infer_type(name, st, scope, registry);
        if (inferred) t = inferred.get();
    }
    if (!t) return false;
    return collect_call_operators_of_type(
        st, t, d.owning_scope ? d.owning_scope : scope, registry, functions);
}

bool collect_call_operators_of_type(
        SymbolTable& st, const Node* t, const Scope* from,
        const InstanceRegistry* registry,
        std::vector<const Declaration*>& functions) {
    // Peel a single `ReferenceType` / `QualifiedType` wrapper —
    // an `auto&& self` of closure-class type carries the
    // class NameRef inside a ReferenceType; the call-through
    // semantics are identical.
    while (t && (t->kind == NodeKind::ReferenceType
                  || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t) return false;
    t = peel_object_type_alias(t, st, from, nullptr);
    // `decltype(G{}) m{42};` — the class the specifier denotes
    // ([dcl.type.decltype]/1), read where the object was declared. One
    // that has no answer yet stays unknown, as before.
    NodePtr denoted;
    if (t && t->kind == NodeKind::DecltypeExpr) {
        denoted = infer_decltype_type(*t, st, from, registry);
        if (!denoted) return false;
        t = denoted.get();
        while (t && (t->kind == NodeKind::ReferenceType
                      || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) {
            t = t->children[0].get();
        }
        t = peel_object_type_alias(t, st, from, nullptr);
        if (!t) return false;
    }
    // The type slot may be a bare `NameRef` (`Less cmp`) OR a
    // class-template instance `TemplateId(Cls, args)` (`Less
    // <int> cmp` or a deduced `Less<T>` inside a function
    // template body). For TemplateId, treat its head NameRef
    // as the class-name to look up; the class's
    // `introduced_scope` reaches the (template-defined)
    // `operator()` via `find_direct` the same way the bare
    // NameRef path does.
    // Build the lookup path. For a bare NameRef or
    // TemplateId(NameRef, …) the path is just the leaf. For
    // a QualifiedName head (`std::less<int>` style) the path
    // walks the full namespace chain so the lookup actually
    // finds the template in `std::` instead of failing
    // unqualified inside `main`. The QualifiedName's
    // resolved_decl pin is already populated by
    // `mark_dependent_names`, but lookup wants the path
    // re-walked through scope so that explicit / partial
    // specs in the namespace surface too.
    // Short-circuit: if the type slot already carries a
    // `resolved_decl` pin on its name component, use that
    // declaration directly. Without this, an `auto cl =
    // make_clz(1);` whose deduced type is a bare
    // `TemplateId(NameRef __ClosureN, …)` in another
    // namespace can't be relocated by ordinary lookup from
    // the call site's scope chain (the call lives in `main`,
    // the type in `std::ranges`, with no using-directive
    // connecting them) — the callable-object dispatch went
    // inert and the templated `operator()` never got
    // instantiated. The explicit-construct shape
    // (`std::ranges::Cls<int> cl{1};`) sidesteps this because
    // the type slot is already a `QualifiedName` carrying
    // the path. CB-210.
    const Declaration* const nested_instance =
        class_of_nested_template_id(*t, st, from, registry);
    const Declaration* pinned_type = nested_instance;
    if (!nested_instance) {
        const Node* head_for_pin = t->kind == NodeKind::TemplateId && !t->children.empty()
            ? t->children[0].get() : t;
        // The pin of `r::Less` is on its last component or on the qualified
        // name itself; `r` may name a namespace alias of another block.
        if (head_for_pin && head_for_pin->kind == NodeKind::QualifiedName
            && !head_for_pin->children.empty() && head_for_pin->children.back()
            && (head_for_pin->children.back()->resolved_decl
                || head_for_pin->children.back()->kind != NodeKind::NameRef)) {
            head_for_pin = head_for_pin->children.back().get();
        }
        if (head_for_pin
            && head_for_pin->resolved_decl
            && head_for_pin->resolved_decl->kind == DeclKind::Type
            && head_for_pin->resolved_decl->introduced_scope) {
            pinned_type = head_for_pin->resolved_decl;
        }
    }
    std::vector<std::string_view> tpath;
    if (t->kind == NodeKind::NameRef) {
        tpath.push_back(t->text);
    } else if (t->kind == NodeKind::TemplateId
               && !t->children.empty()) {
        const Node& tid_head = *t->children[0];
        if (tid_head.kind == NodeKind::NameRef) {
            tpath.push_back(tid_head.text);
        } else if (tid_head.kind == NodeKind::QualifiedName) {
            for (const auto& c : tid_head.children) {
                if (c && c->kind == NodeKind::NameRef) {
                    tpath.push_back(c->text);
                }
            }
        }
    } else if (t->kind == NodeKind::QualifiedName) {
        for (const auto& c : t->children) {
            if (c && c->kind == NodeKind::NameRef) {
                tpath.push_back(c->text);
            }
        }
    }
    if (tpath.empty() && !pinned_type) return false;
    LookupRequest tr;
    tr.path = tpath;
    // Use the variable's own owning scope as the lookup base
    // so the type name resolves where the variable was
    // declared, not where the call site sits. Without this,
    // `ns::func(5)` (where `func` is `inline constexpr fn{}`
    // inside `ns`) tries to look up `fn` from `main` and
    // misses, leaving the callable-object dispatch inert and
    // the templated `operator()` un-instantiated. CB-102.
    tr.from_scope = const_cast<Scope*>(from);
    tr.kind = LookupKind::Ordinary;
    LookupResult tres = pinned_type ? LookupResult{}
                                    : lookup(st, tr);
    if (pinned_type) {
        tres.candidates.push_back(
            const_cast<Declaration*>(pinned_type));
    }
    // Class-template name lookups can surface both the primary
    // template Declaration and one or more specialisations
    // (`std::less` + `std::less<void>` etc.) — they share the
    // bare name. Walk the candidate list and pick the first
    // `DeclKind::Type` whose `introduced_scope` reaches
    // `operator()` via the class-scope drill below. For the
    // common case of "primary defines the methods, specialisations
    // override behaviour with their own bodies", picking the
    // primary is fine — `lower_call_expr`'s subsequent
    // `find_method` on the variable's concrete IR class is the
    // ground truth for which body actually runs.
    const Declaration* cls = nullptr;
    // Prefer the primary template (or only Type) over an
    // explicit specialisation so the `select_specialization`
    // call below sees the canonical template Declaration.
    // Explicit-spec lookup will route to the right body via
    // its own match.
    for (const Declaration* cand : tres.candidates) {
        if (cand->kind != DeclKind::Type) continue;
        if (!cand->introduced_scope) continue;
        if (cand->is_specialization) continue;
        cls = cand;
        break;
    }
    if (!cls) {
        for (const Declaration* cand : tres.candidates) {
            if (cand->kind == DeclKind::Type && cand->introduced_scope) {
                cls = cand;
                break;
            }
        }
    }
    if (!cls) return false;

    // Specialisation-aware class-scope selection. When the
    // variable's type is a `TemplateId(Tmpl, <args>)` (or
    // `<>` defaulted), and `Tmpl` has explicit / partial
    // specialisations, prefer the spec whose pattern matches
    // the requested args — its body owns the operator()
    // shape the user actually wrote (e.g.
    // `equal_to<void>` has a template operator(),
    // `equal_to<T>` for `T != void` has a plain
    // `operator()(const T&, const T&)`). Falls back to the
    // primary's scope when no spec matches.
    const Declaration* class_decl = cls;
    if (t->kind == NodeKind::TemplateId && !nested_instance) {
        if (const Declaration* spec = specialization_for_template_id(st, *cls, *t)) {
            class_decl = spec;
        }
    }

    // Locate the Class scope. For a non-template class
    // `introduced_scope` IS the Class scope directly. For a
    // class template it's the wrapping `TemplateParams` scope
    // — drill in to find the inner Class scope so the per-
    // class `operator()` is reachable via `find_direct`.
    const Scope* class_scope = class_decl->introduced_scope;
    if (class_scope->kind != ScopeKind::Class) {
        for (Scope* child : class_scope->children) {
            if (child && child->kind == ScopeKind::Class) {
                class_scope = child;
                break;
            }
        }
    }
    // #1940 — CB-106 for an object of class-template-INSTANCE type
    // (`Less<int>{}(1, 2)`, `std::less<int*>{}(p, q)`): the primary's
    // `operator()(const T&, const T&)` still spells the primary's `T`,
    // so the picker can rank it against nothing; the filed instance's
    // own member scope holds it with `T` substituted — the same
    // receiver-instance scope member access reads.
    // w110 (#2122) — also when a PARTIAL / explicit specialisation's
    // pattern was picked above: the filed instance is built from that
    // same pattern, and only its scope holds the members with the
    // arguments substituted and its using-declarations mapped onto the
    // base instances (an overload chain `using ov<Ts...>::operator();`
    // through `ov<T, Ts...>`). The pattern body stays the answer when
    // no instance is filed (an explicit specialisation is no instance).
    // (A question of a constraint makes no instance, but reads one that is there.)
    const InstanceRegistry* const instances = registry ? registry : st.instance_registry();
    const Node* not_made = nullptr;
    if (instances && !nested_instance) {
        const Node* tid = t;
        if (tid->kind == NodeKind::QualifiedName && !tid->children.empty()
            && tid->children.back()
            && tid->children.back()->kind == NodeKind::TemplateId) {
            tid = tid->children.back().get();
        }
        if (tid->kind == NodeKind::TemplateId) {
            if (const Scope* is = instance_class_scope(
                    find_receiver_tid_instance(
                        st, *instances, *tid,
                        "scope-walk (object-call receiver)", nullptr))) {
                class_scope = is;
            } else if (const Declaration* const made = class_decl_for_type(*t, st, from, instances);
                       made && made->is_specialization && !made->is_template && scope_pred::is_class(made->introduced_scope)) {
                class_scope = made->introduced_scope;   // `n::Outer::In<int>` of a class `Outer`
            } else {
                not_made = tid;
            }
        }
    }
    // w10 (#1791) — the class's OWN set by the one producer
    // (lookup.h `class_own_member_set`), as member access reads it:
    // `using Base::operator(); int operator()(double);` keeps the
    // base's `operator()(int)` a candidate, and a class-template
    // base's using-declared operators are the instance's.
    std::vector<Declaration*> own_ops;
    class_own_member_set(class_scope, std::string_view("operator()"),
                         own_ops);
    note_undecided_using(class_scope, std::string_view("operator()"), *t, st.target_info());
    // #2133 — [class.member.lookup]/5: a class that declares no
    // `operator()` has its bases' merged set, by the walk member access
    // runs (a declaring base contributes ITS own set, so `G<T> : D<T>`
    // with D's `using B<T>::operator();` sees B<T>'s). Left empty, the
    // IR's name-only fallback took D's own operator, which hides the
    // using-introduced one by name. An ambiguous merge stays unpinned.
    if (own_ops.empty() && class_scope->owning_decl
        && !class_scope->owning_decl->bases.empty()) {
        bool base_ambiguous = false;
        collect_class_base_members(class_scope->owning_decl,
                                   std::string_view("operator()"), own_ops,
                                   base_ambiguous);
        if (base_ambiguous) return false;
    }
    // A question that makes no instances: `using F::operator()...;` names nothing in the template, and the instance has them.
    if (own_ops.empty() && !registry && st.instance_registry() && t->kind == NodeKind::TemplateId)
        return collect_call_operators_of_type(st, t, from, st.instance_registry(), functions);
    if (own_ops.empty()) return false;
    // `operator()(const K&)` and `operator()(K&&)` of a template: which one takes an lvalue, its text does not say. The
    // instance does, in the next round.
    if (own_ops.size() > 1 && not_made && class_decl->is_template && request_class_instance(*not_made, st)) return false;
    for (Declaration* op : own_ops) {
        if (op->kind == DeclKind::Function) functions.push_back(op);
    }
    return !functions.empty();
}

const Declaration* object_call_outer_class_instance(
        SymbolTable& st, const InstanceRegistry& registry,
        const Declaration& d) {
    if (d.kind != DeclKind::Variable) return nullptr;
    const Node* rt = nullptr;
    if (d.synthesized_type) rt = d.synthesized_type.get();
    else if (d.ast_node
             && (d.ast_node->kind == NodeKind::VarDecl
                  || d.ast_node->kind == NodeKind::ParamDecl
                  || d.ast_node->kind == NodeKind::FieldDecl)
             && !d.ast_node->children.empty()) {
        rt = d.ast_node->children[0].get();
    }
    return outer_class_instance_of_type(st, registry, rt, d.owning_scope);
}

// #1940 — the type-node core of the above (shared with the class-prvalue
// callee route).
const Declaration* outer_class_instance_of_type(
        SymbolTable& st, const InstanceRegistry& registry,
        const Node* rt, const Scope* from) {
    while (rt
           && (rt->kind == NodeKind::ReferenceType
                || rt->kind == NodeKind::QualifiedType)
           && !rt->children.empty()) {
        rt = rt->children[0].get();
    }
    rt = peel_object_type_alias(rt, st, from, &registry);
    // For `std::Cls<...>`, the type slot is a `QualifiedName`
    // wrapping the TemplateId at its leaf. Peel to the leaf so
    // the canonical lookup hits the registry the same way as
    // the unqualified `Cls<...>` spelling. CB-135 follow-on.
    if (rt && rt->kind == NodeKind::QualifiedName
        && !rt->children.empty() && rt->children.back()
        && rt->children.back()->kind == NodeKind::TemplateId) {
        rt = rt->children.back().get();
    }
    if (!rt || rt->kind != NodeKind::TemplateId) return nullptr;
    if (const Declaration* nested = class_of_nested_template_id(*rt, st, from, &registry))
        return nested->is_specialization ? nested : nullptr;
    // Build the canonical from the bare class name (strip
    // any namespace prefix on the TemplateId head) — the
    // instance registry keys instances by their bare name
    // within the owning namespace, so `foo::D<int>` is
    // registered as `D<int>`. Without this strip the CB-135
    // path missed namespace-scoped class-template instances,
    // leaving the materialised `operator()` without
    // `owning_class` and the body's member accesses
    // unresolved ("ambiguous or unresolved name" on `lo_` /
    // `hi_`). CB-140.
    std::string outer_canon;
    if (!rt->children.empty() && rt->children[0]) {
        const Node& bare_head =
            canonical::template_id_head_leaf(*rt->children[0]);
        // #1049 A5 — the shared `bare head + args` frame.
        // SCOPE-WALK contract: the head through
        // `spell_tid_canonical` at its own defaults, the args
        // through the strip-default variant so a nested TID
        // arg (`vector<int>::iterator` whose `vector<int>` got
        // its allocator default filled in place) re-spells the
        // way the registry recorded it. CB-135 follow-on.
        if (!canonical::spell_template_id(
                bare_head,
                rt->children.size() >= 2 ? rt->children[1].get()
                                         : nullptr,
                [](const Node& n, std::string& o, const target::TargetInfo& ti) {
                    return spell_tid_canonical(n, o, ti);
                },
                [](const Node& n, std::string& o, const target::TargetInfo& ti) {
                    return spell_tid_canonical_arg_strip_filled(n, o, ti);
                },
                outer_canon, st.target_info())) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    keydbg::Context kctx(rt, &st, "scope-walk strip-filled (CB-135)");
    const Instance* spec = registry.find(outer_canon);
    if (!spec) {
        // Retry with trailing template-param defaults
        // completed inside the args (`equal_to<>` →
        // `equal_to<void>`) — see
        // spell_tid_canonical_fill_defaults.
        std::string filled;
        if (spell_tid_canonical_fill_defaults(*rt, filled, st.target_info())) {
            spec = registry.find(filled);
        }
    }
    if (spec && spec->decl && spec->decl->is_specialization) {
        return spec->decl;
    }
    return nullptr;
}

// The members `f` that `View<int>::sen<true>::f` names, and `sen<true>::f` within `View<int>`: the class is filed
// with the members of `View<int>`, where no path of names leads. And those of `ptr<int>::f` with an alias template
// `ptr` of the class around: a class template `ptr` outside has that name too. Empty for any other callee.
static LookupResult members_of_member_template_instance(const Node& callee, SymbolTable& st, const Scope* scope,
                                                        const InstanceRegistry* registry) {
    LookupResult out;
    const Node* const name = callee.kind == NodeKind::TemplateId && !callee.children.empty()
        ? callee.children[0].get() : &callee;
    if (!name || name->kind != NodeKind::QualifiedName || name->children.size() < 2 || !name->children.back()
        || name->children.back()->kind != NodeKind::NameRef || !name->children[name->children.size() - 2]
        || name->children[name->children.size() - 2]->kind != NodeKind::TemplateId) return out;
    const NodePtr before = deep_copy(*name);
    before->children.pop_back();
    before->resolved_decl = nullptr;
    const Node& written = before->children.size() == 1 ? *before->children[0] : *before;
    if (tree_has_dependent_name_ref(written)) return out;
    const Declaration* const cls = class_decl_for_type(written, st, scope, registry ? registry : st.instance_registry());
    if (!cls || cls->is_template || cls->is_dependent || !cls->owning_scope
        || (cls->owning_scope->kind != ScopeKind::Class
            && !template_id_names_alias_template(*before->children.back()))) return out;
    const ClassMembers members = class_member_lookup(*cls, *name->children.back(), st);
    if (members.found && !members.unknown) out.candidates.assign(members.found->begin(), members.found->end());
    return out;
}

// The members `f` of the class that `rest` is in `rest::f`, with `using rest = typename M<Q>::type;`: no path of names
// leads there. One that is an instance to be made is asked for. Empty for any other callee.
static LookupResult members_behind_member_type(const Node& callee, SymbolTable& st, const Scope* scope,
                                               const InstanceRegistry* registry) {
    LookupResult out;
    const Node* const name = callee.kind == NodeKind::TemplateId && !callee.children.empty() ? callee.children[0].get() : &callee;
    if (!name || name->kind != NodeKind::QualifiedName || name->children.size() < 2 || !name->children.back()
        || name->children.back()->kind != NodeKind::NameRef) return out;
    NodePtr type = deep_copy(*name);
    type->children.pop_back();
    type->resolved_decl = nullptr;
    if (type->children.size() == 1) {
        NodePtr only = std::move(type->children[0]);
        type = std::move(only);
    }
    // `Tag<E>::id`: a path of names that needs nothing from here.
    if (type->kind == NodeKind::TemplateId || tree_has_dependent_name_ref(*type)) return out;
    if (!registry) registry = st.instance_registry();
    // Alias after alias; only an instance knows a dependent one, `using rest = typename Un<List<T...>>::type;`.
    for (int hop = 0; type->kind == NodeKind::NameRef; ++hop) {
        const Declaration* alias = type->resolved_decl;
        if (!alias) {
            LookupRequest at;
            at.path = {type->text};
            at.from_scope = const_cast<Scope*>(scope);
            const LookupResult found = lookup_visible_at(st, at, callee.tu_order);
            alias = found.candidates.size() == 1 ? found.candidates[0] : nullptr;
        }
        const Node* const target = alias && alias->ast_node ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
        if (!target) break;
        if (hop == 16 || tree_has_dependent_name_ref(*target)) return out;
        scope = alias->owning_scope;
        NodePtr behind = deep_copy(*target);
        type = std::move(behind);
    }
    const long guesses = undecided_alias_pick_count();
    NodePtr reduced = deep_copy(*type);
    reduce_inferred_alias_ids(reduced, st);
    if (undecided_alias_pick_count() == guesses) type = std::move(reduced);   // a guess is no class to look in
    const Node* const named = type ? ast_helpers::peel_cv(type.get()) : nullptr;
    // (`Un<List<int>>::rest`, not reduced: the class template's own text is no answer.)
    if (named && named->kind == NodeKind::QualifiedName && named->children.size() > 1 && named->children[0]
        && named->children[0]->kind == NodeKind::TemplateId) {
        request_class_instance(*named->children[0], st);
        return out;
    }
    const Declaration* const cls = named ? class_decl_for_type(*named, st, scope, registry) : nullptr;
    if (!cls || cls->is_template || cls->is_dependent) {
        if (named) request_class_instance(*named, st);
        return out;
    }
    const ClassMembers members = class_member_lookup(*cls, *name->children.back(), st);
    if (members.found && !members.unknown) out.candidates.assign(members.found->begin(), members.found->end());
    return out;
}

bool is_object_declared_after(const Declaration& d, const Node& name) {
    return d.kind == DeclKind::Variable && d.owning_scope
        && (d.owning_scope->kind == ScopeKind::Namespace || d.owning_scope->kind == ScopeKind::Global)
        && d.ast_node && d.ast_node->tu_order && name.tu_order && d.ast_node->tu_order > name.tu_order;
}

bool collect_call_candidates(SymbolTable& st, const Node& callee,
                             Scope* scope, const Node& args,
                             const InstanceRegistry* registry,
                             CallCandidates& out) {
    LookupResult members = members_of_member_template_instance(callee, st, scope, registry);
    auto path = callee_path(callee, st);
    if (path.empty() && members.found_any()) path = {members.candidates[0]->name, members.candidates[0]->name};
    if (path.empty()) return false;

    LookupRequest req;
    req.path = path;
    const Node* lookup_name = &callee;
    if (callee.kind == NodeKind::TemplateId && !callee.children.empty()
        && callee.children[0]) lookup_name = callee.children[0].get();
    const Node* const first_name = lookup_name->kind == NodeKind::QualifiedName && !lookup_name->children.empty()
        && lookup_name->children[0] ? lookup_name->children[0].get() : lookup_name;      // `ps` of `ps::f`
    req.from_scope = first_name->ordinary_lookup_scope
        ? const_cast<Scope*>(first_name->ordinary_lookup_scope) : scope;
    if (req.from_scope && !req.from_scope->tu_index) req.tu = unit_of_written(callee);   // `static int n = f();`
    req.kind = LookupKind::Ordinary;
    req.definition_context = path.size() == 1 && !is_global_qualified_name(callee);
    // #1242 — a leading `::` names the global namespace exactly: the
    // candidate set comes from THERE, never from the enclosing class
    // (where a member of the same name would hide it) or a block.
    apply_global_qualifier(st, callee, req);
    const bool global_qualified = is_global_qualified_name(callee);
    // #1601 r2 — an unqualified name is looked up AT the call: a scope
    // whose every declaration of it comes later has not declared it yet
    // ([basic.scope.pdecl]), so the walk goes on outward — the #682
    // filter below only drops late candidates beside a visible one, and
    // a later `D::h` hid an earlier `::h` completely. An instantiated
    // body or an alias copy carries the DEFINITION's `tu_order`, so the
    // same point serves the template's definition context too.
    LookupResult& res = out.res;
    // #1931 — a range-for's rewritten `begin(__range)` / `end(__range)`
    // ([stmt.ranged]/1.3) is looked up in the associated namespaces
    // ONLY: no ordinary lookup, so an enclosing class's own `begin`
    // neither hides the ADL set nor joins it.
    // So is the `get<I>(e)` of a structured binding ([dcl.struct.bind]/4),
    // whose callee is a template-id.
    const Node& callee_name = callee.kind == NodeKind::TemplateId && !callee.children.empty() && callee.children[0]
        ? *callee.children[0] : callee;
    const bool adl_only = callee_name.kind == NodeKind::NameRef
        && callee_name.is_adl_only && path.size() == 1 && !global_qualified;
    if (adl_only) {
        res = LookupResult{};
    } else {
        // The first name of a qualified one is looked up at the call too:
        // a later `using a::T;` of the block does not change `T::v()`.
        if (path.size() > 1 && !req.declared_before_order) req.declared_before_order = callee.tu_order;
        res = members.found_any() ? std::move(members)
            : (path.size() == 1 && !global_qualified)
            ? lookup_visible_at(st, req, callee.tu_order)
            : lookup(st, req);
        if (path.size() > 1 && !res.found_any()) res = members_behind_member_type(callee, st, scope, registry);
    }
    // #1601 — [temp.res]/[temp.dep.candidate]: an unqualified callee
    // name already BOUND where it was written keeps that binding's
    // candidate set when it is carried somewhere else. An alias
    // template's type-id is copied to its USE site (`A::Ref<int>` =
    // `decltype(mk<int>())` expanded inside `namespace B`), where
    // ordinary lookup from the use scope finds `B::mk` and hides the
    // `A::mk` the alias's own scope bound: `A::Ref<int>` then denoted
    // `int`, not `int&`, silently. When the use-site set does not
    // contain the pinned function, the set is looked up in the pin's
    // OWN namespace scope instead — only when that set contains the
    // pin, so a hidden friend (never found by ordinary lookup) and a
    // stale pin change nothing. ADL at the use site still merges
    // below. A class-scope pin is left alone: an instance's members
    // are separate declarations from the primary's the pin may name.
    if (!adl_only && path.size() == 1 && !global_qualified) {
        const Node* nm = &callee;
        if (nm->kind == NodeKind::TemplateId && !nm->children.empty()
            && nm->children[0]) {
            nm = nm->children[0].get();
        }
        const Declaration* pin = nm->kind == NodeKind::NameRef
            ? nm->resolved_decl : nullptr;
        auto holds = [](const LookupResult& r, const Declaration* d) {
            return std::find(r.candidates.begin(), r.candidates.end(), d)
                   != r.candidates.end();
        };
        if (pin && (pin->kind == DeclKind::Function
                    || pin->kind == DeclKind::Variable)
            && pin->owning_scope
            && (pin->owning_scope->kind == ScopeKind::Namespace
                || pin->owning_scope->kind == ScopeKind::Global)
            && pin->owning_scope != scope
            && !holds(res, pin)) {
            // #1601 r2 — the pin's scope set as seen at the DEFINITION
            // (the callee's own position): a pin the definition could
            // not see is not trusted (`holds` fails → nothing changes),
            // and the set it yields replaces only the use-site ORDINARY
            // set ([temp.dep.candidate]); ADL at the use site is merged
            // below, and the #682 filter still drops late overloads.
            LookupRequest def_req = req;
            def_req.from_scope = pin->owning_scope;
            LookupResult def_res =
                lookup_visible_at(st, def_req, callee.tu_order);
            if (!def_res.is_ambiguous && holds(def_res, pin)) {
                // The arguments may have bound the name in an earlier round; their lookup
                // ignores using-directives ([basic.lookup.argdep]/4), so it does not see
                // the unnamed namespace beside the pin.
                const auto beside_in_unnamed = [&](const Declaration* d) {
                    for (const Scope* s = d->owning_scope; s && s != pin->owning_scope; s = s->parent)
                        if (s->is_unnamed_namespace) return true;
                    return false;
                };
                auto& found = def_res.candidates;
                if (std::any_of(found.begin(), found.end(), beside_in_unnamed)) {
                    std::vector<const Node*> written;
                    for (const auto& c : args.children) written.push_back(c.get());
                    const auto around = associated_entities(written, st, scope, nullptr).namespaces;
                    if (std::find(around.begin(), around.end(), pin->owning_scope) != around.end())
                        found.erase(std::remove_if(found.begin(), found.end(), beside_in_unnamed), found.end());
                }
                res = std::move(def_res);
            }
        }
    }
    if (res.is_ambiguous) return true;
    // #682: point-of-declaration filtering of ordinary lookup. A
    // qualified name sees what its scope declares before the call too
    // ([basic.lookup.general]/1); the ADL merge below is filtered at the
    // call outside a template only (#3127) — inside one it is the
    // point-of-instantiation half of two-phase lookup.
    auto& functions = out.functions;
    functions = filter_functions(res, &callee,
                                 &st.target_info());
    // #1882 — a template-id names a TEMPLATE ([temp.names]/1), and a
    // constructor is never found by name ([class.ctor.general]/1). Inside
    // a member of an INSTANCE (`W<int>`) the instance's constructors are
    // filed under the bare name `W`, so `W<double>(1.5)` — written, or
    // deduced from `::W(1.5)` — found `W<int>`'s constructors and built a
    // `W<int>`. Without them the call is the functional cast it is
    // everywhere else: its class is the one the template-id names.
    if (callee.kind == NodeKind::TemplateId) {
        functions.erase(std::remove_if(functions.begin(), functions.end(),
                                       [](const Declaration* d) {
                                           return d && is_ctor_decl(*d);
                                       }),
                        functions.end());
    }

    // Callable-object dispatch: if the callee is a Variable whose
    // type is a class with `operator()` in its scope, re-target the
    // call through that operator. Closes the loop on lambdas —
    // `auto f = lambda; f(args)` resolves to the closure class's
    // call operator. Also handles qualified-name CPOs (`ns::func(5)`
    // where `func` is a `constexpr fn{}` with a templated
    // `operator()`) — the qualified-name path was originally
    // gated on `path.size() == 1`, leaving templated CPOs at the
    // post-resolve `find_method` fallback which doesn't drive
    // template instantiation. CB-102.
    bool& went_callable_object = out.went_callable_object;
    if (functions.empty()) {
        for (const Declaration* d : res.candidates) {
            // #3035 — [basic.scope.pdecl]: an unqualified callee does not
            // name a namespace-scope OBJECT declared after the call (the
            // instantiated body of a template carries the definition's
            // `tu_order`). `lookup_visible_at` keeps such a late candidate
            // when nothing earlier exists; as a function it is dropped by
            // the #682 filter above, as an object it is dropped here. The
            // shape is a CPO's own `operator()` calling `begin(t)` for
            // ADL, with `inline constexpr __begin_fn begin{};` declared
            // after the class: only the argument's `begin` is a
            // candidate there — the CPO is not, so it cannot call itself
            // (which a const / constexpr CPO object did, since every
            // ADL-merged non-member is "not viable" for a const object
            // argument).
            if (path.size() == 1 && d && is_object_declared_after(*d, *lookup_name)) continue;
            if (collect_object_call_operators(st, *d, scope, functions,
                                              registry)) {
                went_callable_object = true;
                break;
            }
        }
    }

    // Collect args once — both ADL and the picker need them.
    auto& args_v = out.args_v;
    if (args.kind == NodeKind::ArgList) {
        args_v.reserve(args.children.size());
        for (const auto& c : args.children) args_v.push_back(c.get());
    }

    // Argument-dependent lookup: only for unqualified callees, and
    // only when ordinary lookup didn't surface a hiding local. We
    // extend (never replace) the candidate set, so passing through
    // both sources and deduping by ast_node is the safe merge.
    // The associated set includes both namespaces (for non-friend
    // free functions) and classes (for inline-defined hidden friends).
    // #1242 — `::f(x)` is a QUALIFIED name even though only one
    // component survives the parser's strip, and
    // [basic.lookup.argdep]/1 excludes qualified names from ADL.
    // #2442 — `(f)(x)`: a parenthesised name is no unqualified-id
    // ([basic.lookup.argdep]/1), so its call has no ADL half. The
    // resolver's mark_walk unwrapped the parentheses and stamped the
    // name (`NodePayload::is_adl_suppressed`).
    if (!callee.is_adl_suppressed && path.size() == 1 && !global_qualified
        && call_adl_allowed(res)) {
        // #1931 — the ADL-only range-for call hands the registry through
        // so the range's class-template INSTANCE contributes its hidden
        // friends, the same set `rewrite_range_for_to_adl` saw.
        auto assoc = associated_entities(args_v, st, scope,
                                         adl_only ? registry : nullptr);
        auto adl = adl_lookup_functions(path[0], assoc.namespaces, assoc.classes, scope, unit_of_written(callee));
        // #3127 — outside a template, ADL runs AT the call: each
        // associated namespace is searched as a qualified lookup at that
        // point ([basic.lookup.argdep]/4), and a function declared after
        // it is not in scope there ([basic.scope.pdecl]/1), so a later
        // `N::h(Y)` must not beat an earlier `::h(...)`. The #682 rule is
        // applied to ordinary ∪ ADL, the RAW ordinary set (its forward
        // declarations prove a late definition visible) with the same
        // `NoneVisible::KeepAll` policy, and only the ADL survivors are
        // merged. Inside a template — the primary's body, or an
        // instance's copy carrying the DEFINITION's `tu_order` — the ADL
        // half is the point-of-instantiation lookup of
        // [temp.dep.candidate] and stays whole, as in `resolve_operator`.
        // So does a call CARRIED out of a template into the scope it is
        // resolved in — an alias template's type-id expanded at its use
        // (`E::K<N::S>` = `decltype(k(T()))` in `main`): its nodes keep
        // the definition's `tu_order`, which precedes the scope's own.
        bool carried = false;
        for (const Scope* s = scope; s; s = s->parent) {
            if (s->ast_node && s->ast_node->tu_order) {
                carried = callee.tu_order < s->ast_node->tu_order;
                break;
            }
        }
        if (!adl.empty() && out.adl_at_call && callee.tu_order && !carried
            && g_instance_body_depth == 0 && g_template_body_depth == 0
            && !scope_inside_template(scope)
            && !scope_inside_template(lookup_name->ordinary_lookup_scope)) {
            // In a complete-class context — a member function body, a
            // default argument, a default member initializer, a member of
            // a nested class ([class.mem.general]/7) — a hidden friend
            // declared LATER in the class is visible to ADL
            // ([basic.lookup.argdep]/4: friends of an associated class),
            // so the cutoff is the END of the outermost enclosing class,
            // never earlier than the call. A namespace function declared
            // after the class still comes after it. A closure class is no
            // such context; its lambda's enclosing scopes are followed.
            const Node* outer_class = nullptr;
            for (const Scope* s = scope; s;
                 s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
                if (s->kind == ScopeKind::Class && !s->lambda_enclosing
                    && s->ast_node
                    && s->ast_node->kind == NodeKind::ClassDecl) {
                    outer_class = s->ast_node;
                }
            }
            Node cutoff;
            cutoff.tu_order = callee.tu_order;
            if (outer_class) cutoff.tu_order = std::max(cutoff.tu_order, last_written_in(*outer_class) + 1);
            std::vector<const Declaration*> at_call =
                dedupe_by_ast_node(function_decls_of(res), adl);
            drop_declarations_after(at_call, cutoff);
            std::unordered_set<const Node*> kept;
            for (const Declaration* d : at_call) {
                if (d && d->ast_node) kept.insert(d->ast_node);
            }
            adl.erase(std::remove_if(adl.begin(), adl.end(),
                                     [&](const Declaration* d) {
                                         return d && d->ast_node
                                             && !kept.count(d->ast_node);
                                     }),
                      adl.end());
        }
        if (!adl.empty()) {
            functions = dedupe_by_ast_node(functions, adl);
            // The ADL merge can re-introduce a forward declaration that
            // `filter_functions` already dropped (the same free function
            // is reachable by both ordinary lookup and ADL). Re-run the
            // redeclaration collapse so a forward-decl + definition pair
            // doesn't tie the picker into an ambiguity. CB-167.
            // #1604 — with the target, so a declaration spelling its
            // parameter `const I&` collapses onto a definition spelling
            // it `const O::I&` (one canonical identity in one namespace).
            drop_forward_redeclarations(functions, &st.target_info());
        }
    }

    return true;
}

static void request_classes_of_called_member(const Declaration& called, SymbolTable& st, const Scope* s);

// May the call be refused as an ambiguous one? A call in a template that is not instantiated, or in a requirement, is not.
static bool ambiguity_may_be_noted(const PickProbe& probe) {
    return !probe.undecided && unviable_verdict_wanted() && !g_template_body_depth && !g_requirement_depth
        && !g_verdict_mute_depth;
}

// Is it proven that none of the functions that `callee` names is the best one for the arguments?
static bool no_function_is_best(const Node& callee, const CallCandidates& cc, const Node* template_arguments,
                                const PickProbe& probe, SymbolTable& st, const Scope* scope) {
    if (probe.viable < 2 || template_arguments || probe.arg_types.size() != cc.args_v.size()) return false;
    for (const NodePtr& t : probe.arg_types) if (!t || tree_has_dependent_name_ref(*t)) return false;
    return call_ties(st, cc.functions, &callee, cc.args_v, probe.arg_types, scope, [&](const Declaration* d) {
        return deduction_provably_fails(st, *d, cc.args_v, probe.arg_types, scope)
            || candidate_refused_by_proof(st, d, cc.args_v, probe.arg_types, cc.res.candidates, scope); });
}

// Has partial ordering proven that two of these templates are no better than each other? Two of one namespace may be
// declarations of one template, if not both are definitions. For a call `f<int>(0)` the templates have type parameters alone:
// the conversion of a value to the type of its parameter is not compared.
static bool two_templates_tie(const PickProbe& probe, const Node* template_arguments) {
    if (!probe.ambiguous || probe.tied_templates.empty() || probe.viable_on_trust) return false;
    const Declaration* const first = probe.tied_templates.front();
    const Scope* const space = function_namespace_owner(first);
    const auto takes_types = [](const Declaration* d) {
        const Node* const params = d->template_decl_node ? ast_helpers::child_at(*d->template_decl_node, 0) : nullptr;
        return params && std::all_of(params->children.begin(), params->children.end(), [](const NodePtr& p) {
            return p && p->kind == NodeKind::TemplateTypeParam; });
    };
    const auto defined = [](const Declaration* d) { return d->ast_node && d->ast_node->kind == NodeKind::FuncDef; };
    if (template_arguments && !std::all_of(probe.tied_templates.begin(), probe.tied_templates.end(), takes_types)) return false;
    return space && std::any_of(probe.tied_templates.begin(), probe.tied_templates.end(), [&](const Declaration* d) {
        const Scope* const other = function_namespace_owner(d);
        return d != first && ((other && other != space) || (defined(d) && defined(first))); });
}

void resolve_callee(SymbolTable& st,
                     InstanceRegistry& registry,
                     Diagnostics& diagnostics,
                     Node& callee, Scope* scope,
                     const Node& args) {
    const DecltypeAnswersKept one_question;   // the candidates ask the same of the same types
    callee.excess_template_args_accepted = 0;
    callee.call_proven_unviable = false;
    CallCandidates cc;
    cc.adl_at_call = true;
    if (!collect_call_candidates(st, callee, scope, args, &registry, cc)) {
        return;
    }
    LookupResult& res = cc.res;
    auto& functions = cc.functions;
    auto& args_v = cc.args_v;
    const bool went_callable_object = cc.went_callable_object;

    if (res.is_ambiguous) {
        if (unviable_verdict_wanted() && !g_template_body_depth
            && !g_requirement_depth && !g_verdict_mute_depth)
            record_or_stamp_unviable(callee, callee,
                "qualified lookup of '" + callee_spelling(callee) + "' is ambiguous");
        return;
    }
    bool qualified_free_set = is_global_qualified_name(callee)
        || callee.kind == NodeKind::QualifiedName;
    for (const Declaration* d : functions)
        qualified_free_set &= d && !d->is_template && function_namespace_owner(d);
    if (functions.empty()) return;
    const Node* tpl_args = explicit_template_args_of(callee);
    // #1394 — the probe is what turns "no winner" into a VERDICT at
    // the pin site below; it also owns the arg-type cache, so nothing
    // is inferred twice.
    PickProbe probe;
    ObjectArg object;
    const bool object_known = object_of_the_call(cc, scope, object, st);
    PickResult pick = pick_best(functions, args_v, st, scope, tpl_args,
                                 nullptr, &probe, object_known ? &object : nullptr,
                                 qualified_free_set, qualified_free_set);
    // CB-135: callable-object dispatch on a class-template
    // instance (`s(42)` where `s : S<int>`) picked the inner
    // member-template `operator()`. Find the receiver's
    // class-template instance Declaration so the instantiator
    // can register the materialised method under the
    // substituted class name (`S<int>::operator()<int>`, not
    // `S::operator()<int>`) — that's the canonical class
    // prefix `collect_one_function` matches against when
    // attaching the new method to its owning IR Class. Mirrors
    // the same fix in `resolve_member_call`.
    const Declaration* cb135_outer_class_inst = nullptr;
    if (went_callable_object && pick.template_decl) {
        for (const Declaration* d : res.candidates) {
            if (const Declaration* o =
                    object_call_outer_class_instance(st, registry, *d)) {
                cb135_outer_class_inst = o;
                break;
            }
        }
    }
    // #2373: resolve an unevaluated call normally, but do not demand a
    // function body merely to read a non-dependent explicit return type.
    // Calls using default arguments retain their instantiation path: those
    // defaults themselves must be checked even in an unevaluated operand.
    const Declaration* signature_only = nullptr;
    if (g_decltype_depth && pick.template_decl && !went_callable_object) {
        const Declaration& d = *pick.template_decl;
        const Node* fn = d.ast_node;
        int fixed = param_count(d);
        if (fn && fn->children.size() > 2 && fn->children[2]) {
            for (const auto& p : fn->children[2]->children)
                if (p && p->kind == NodeKind::ParamDecl && p->is_pack) --fixed;
        }
        if (fn && (fn->kind == NodeKind::FuncDef || fn->kind == NodeKind::FuncDecl)
            && !fn->children.empty() && fn->children[0]
            && fixed >= 0 && args_v.size() >= static_cast<std::size_t>(fixed)
            && !return_needs_deduction(*fn->children[0])) {
            signature_only = &d;
        }
    }
    const Declaration* picked = signature_only ? signature_only : cb135_outer_class_inst
        ? materialise_pick_with_outer(pick, cb135_outer_class_inst,
                                       st, registry, diagnostics, scope)
        : materialise_pick(pick, st, registry, diagnostics, scope);
    // C8 / P2573 — the "call to deleted function" diagnostic is
    // emitted at IR-lower time (see `lower_call.cpp`), where every
    // call shape (single-overload direct, multi-overload picker,
    // ctor call) routes through a single target-resolution choke
    // point. Emitting here as well would double-report the multi-
    // overload case.
    if (picked) {
        // `ranges::end(x)`: the last name stays the object, see below.
        if (went_callable_object && callee.kind == NodeKind::QualifiedName && callee.resolved_decl
            && callee.resolved_decl->kind == DeclKind::Variable && !callee.children.empty()
            && callee.children.back() && callee.children.back()->kind == NodeKind::NameRef
            && !callee.children.back()->resolved_decl) {
            callee.children.back()->resolved_decl = callee.resolved_decl;
        }
        callee.resolved_decl = picked;
        request_classes_of_called_member(*picked, st, scope);
        // For TemplateId callees, also pin `resolved_decl` on the
        // inner NameRef — `lower_call_expr` reads it from there to
        // keep the `callee.kind == NameRef` fast path uniform.
        if (callee.kind == NodeKind::TemplateId
            && !callee.children.empty()
            && callee.children[0]->kind == NodeKind::NameRef) {
            callee.children[0]->resolved_decl = picked;
        }
        // For QualifiedName callees pin on the leaf NameRef too so
        // the IR lowerer's `name_node->resolved_decl` path picks
        // up the binding for chains like `using T = …; T::method`.
        // EXCEPT when the picked target came from callable-object
        // dispatch — there the leaf is the receiver Variable
        // (`func`), and the lower-time callable-object branch needs
        // to recover `&func` as the `this` arg via the leaf's
        // original Variable binding. Re-pinning to the operator()
        // would force the call to drop the implicit `this`. CB-102.
        if (callee.kind == NodeKind::QualifiedName
            && !went_callable_object
            && !callee.children.empty()
            && callee.children.back()
            && callee.children.back()->kind == NodeKind::NameRef) {
            callee.children.back()->resolved_decl = picked;
        }
        if (!went_callable_object
            || object_converts_to_nothing(res.candidates, st, scope)) {
            note_sole_candidate_unviable(callee, callee_spelling(callee), args_v,
                                         functions, picked, probe, st, scope);
        }
    } else if ((!went_callable_object
                || object_converts_to_nothing(res.candidates, st, scope))
               && note_constrained_out_call(callee, callee_spelling(callee),
                                            args_v, probe, st)) {
        // reported
    } else if (went_callable_object) {
        if (object_converts_to_nothing(res.candidates, st, scope)) {
            note_sole_candidate_unviable(callee, callee_spelling(callee), args_v,
                                         functions, nullptr, probe, st, scope);
            if (object_known && probe.ambiguous && ambiguity_may_be_noted(probe))
                record_or_stamp_unviable(callee, callee, "call of the object '" + callee_spelling(callee) + "' is ambiguous"
                                         " (the object and the arguments rank no 'operator()' best)");
        }
    } else {
        // #1394 — the missing `else`. Nothing was picked: either the
        // ranker refused every candidate (the verdict) or this walk
        // simply could not decide (silence). `note_unviable_call`
        // owns that distinction; without it the callee keeps whatever
        // ORDINARY LOOKUP pinned and the call runs.
        //
        // Callable-object dispatch is excluded: there the candidate
        // set is a class's `operator()` overloads reached through a
        // VARIABLE, and the receiver is not one of `args_v`, so the
        // arity and the argument list the probe recorded describe a
        // different call than the one being judged.
        if (ambiguity_may_be_noted(probe)
            && (probe.reference_ambiguity || (qualified_free_set && probe.ambiguous && probe.namespace_ambiguity)
                || two_templates_tie(probe, tpl_args)
                || no_function_is_best(callee, cc, tpl_args, probe, st, scope))) {
            std::string arg_spelling;
            if (verdict_arg_list(args_v, probe.arg_types, arg_spelling, st.target_info())) {
                record_or_stamp_unviable(callee, callee,
                    "call to function '" + callee_spelling(callee)
                    + "' is ambiguous (no candidate has the best argument conversions)");
            }
        }
        note_nondeduced_braced_call(callee, args_v, probe);
        note_excess_explicit_args(callee, functions, tpl_args, probe,
                                  args_v.size(), /*member_call=*/false, st.target_info());
        note_ranker_refusal(callee, [&] {
            note_unviable_call(callee, args_v, functions, probe, st, scope);
        });
        note_explicit_template_unviable(callee, callee_spelling(callee), args_v,
                                        functions, tpl_args, probe, st, scope);
    }
}

namespace {

// Strip a single PointerType wrapper if present — used to map `p->m`
// (where p is `T*`) to "look up `m` in T's class scope".
const Node& strip_pointer(const Node& t) {
    if (t.kind == NodeKind::PointerType && !t.children.empty()) {
        return *t.children[0];
    }
    return t;
}

// Value category of a method-call receiver expression (AST level):
// true for an rvalue (prvalue/xvalue), false for an lvalue. Mirrors
// the IR-layer `ast_receiver_is_rvalue`. CB-162.
//
// #2043 r2 — the three-valued half first (`receiver_value_category`,
// the value category read off a call's DECLARED RETURN TYPE and a
// cast's TARGET TYPE); only a receiver it cannot prove falls to the
// historical guess below (every call and cast an rvalue), which feeds
// nothing stronger than `narrow_ref_qualified_members`' preference.
enum class RecvCat { Unknown, LValue, RValue };
RecvCat receiver_value_category(const Node& e, SymbolTable* st = nullptr,
                                const Scope* scope = nullptr);

}  // namespace

bool member_receiver_is_rvalue(const Node& e, SymbolTable* st,
                               const Scope* scope) {
    switch (receiver_value_category(e, st, scope)) {
        case RecvCat::LValue: return false;
        case RecvCat::RValue: return true;
        case RecvCat::Unknown: break;
    }
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return member_receiver_is_rvalue(*e.children[0], st, scope);
    }
    if (e.kind == NodeKind::CallExpr || e.kind == NodeKind::CastExpr
        || e.kind == NodeKind::NamedCast) {
        return true;
    }
    if (e.kind == NodeKind::MemberAccess) {
        if (e.punct_id == PunctuatorId::Arrow) return false;
        return !e.children.empty() && e.children[0]
            && member_receiver_is_rvalue(*e.children[0], st, scope);
    }
    return false;  // NameRef / ThisExpr / `*p` / subscript → lvalue
}

namespace {

// Best-effort const-ness of a method-call receiver (AST level): a
// NameRef to a `const`-declared variable, or a parenthesised such.
// Defaults false — full cv-tracking isn't modelled, but the common
// non-const-lvalue monadic-op receiver is handled. CB-162.
bool member_receiver_is_const(const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return member_receiver_is_const(*e.children[0]);
    }
    if (e.kind == NodeKind::NameRef && e.resolved_decl
        && e.resolved_decl->ast_node) {
        const Node& d = *e.resolved_decl->ast_node;
        if ((d.kind == NodeKind::VarDecl || d.kind == NodeKind::ParamDecl)
            && !d.children.empty() && d.children[0]) {
            const Node* ty = d.children[0].get();
            // Peel reference to reach the cv-qualified referent.
            if (ty->kind == NodeKind::ReferenceType
                && !ty->children.empty() && ty->children[0]) {
                ty = ty->children[0].get();
            }
            return ty && ty->kind == NodeKind::QualifiedType
                && ty->keyword_id == KeywordId::Const;
        }
    }
    // A call's result is const iff the callee's return type is const-
    // qualified (`const T f()` prvalue receiver → `const&&`). CB-162 edge.
    if (e.kind == NodeKind::CallExpr && !e.children.empty()
        && e.children[0]) {
        const Node& callee = *e.children[0];
        const Declaration* fd = nullptr;
        if (callee.kind == NodeKind::NameRef) {
            fd = callee.resolved_decl;
        } else if (callee.kind == NodeKind::MemberAccess
                   && callee.children.size() >= 2 && callee.children[1]) {
            fd = callee.children[1]->resolved_decl;
        }
        if (fd && fd->ast_node && !fd->ast_node->children.empty()
            && fd->ast_node->children[0]) {
            const Node* rt = fd->ast_node->children[0].get();
            return rt->kind == NodeKind::QualifiedType
                && rt->keyword_id == KeywordId::Const;
        }
    }
    return false;
}

}  // namespace

// #2043 — [over.match.funcs]/4-5 + [over.ics.rank]/3.2.3, 3.2.6: the
// implicit object parameter of member `d` against the receiver `obj`,
// as a conversion rank. The ONE rule every member ranker applies
// (through `pick_best`'s `ObjectArg`):
//   * a STATIC member has no object parameter → `kNoObjectIcs`, never
//     better or worse than another candidate's, whatever the receiver;
//   * a const receiver cannot bind a non-const member's `O&` / `O&&`
//     → NOT VIABLE (not merely worse);
//   * `&`-qualified: a non-const one needs an lvalue (a `const&` one
//     binds an rvalue too); `&&`-qualified needs an rvalue;
//   * an unqualified member binds any value category (/5);
//   * binding a const member to a non-const receiver adds cv
//     (`kRankCvAdjust`, 3.2.6); a `&`-qualified member bound to an
//     rvalue is worse than a `&&`-qualified one (3.2.3 — which does
//     NOT apply to an unqualified member).
int object_param_rank(const Declaration& d, const ObjectArg& obj) {
    if (d.is_static_member) return kNoObjectIcs;
    if (d.kind != DeclKind::Function) return kNoObjectIcs;
    // [class.dtor]/5 — a destructor can be invoked for a const, volatile
    // or const volatile object, of either value category: its object
    // parameter binds them all (`const U* u; u->~U();`).
    if (d.ast_node && (d.ast_node->kind == NodeKind::DtorDef
                       || d.ast_node->kind == NodeKind::DtorDecl)) {
        return kRankExact;
    }
    if (obj.is_const && !d.is_const_method) return kRankIncompat;
    const bool method_volatile = d.ast_node && d.ast_node->is_volatile_method;
    if (obj.is_volatile && !method_volatile) return kRankIncompat;
    int rank = kRankExact;
    switch (member_ref_qual(&d)) {
        case MemberRefQual::Lvalue:
            if (obj.is_rvalue) {
                if (!d.is_const_method || method_volatile) return kRankIncompat;
                rank += 5;
            }
            break;
        case MemberRefQual::Rvalue:
            if (!obj.is_rvalue) return kRankIncompat;
            break;
        case MemberRefQual::None:
            break;
    }
    if (d.is_const_method && !obj.is_const) rank += kRankCvAdjust;
    if (method_volatile && !obj.is_volatile) rank += kRankCvAdjust;
    return rank;
}

namespace {

bool receiver_cv_has(RecvCv cv, unsigned bit) {
    return cv != RecvCv::Unknown && (static_cast<unsigned>(cv) & bit) != 0;
}

RecvCv combine_receiver_cv(RecvCv own, RecvCv inherited, bool is_mutable) {
    if (own == RecvCv::Unknown || inherited == RecvCv::Unknown)
        return RecvCv::Unknown;
    unsigned inherited_bits = static_cast<unsigned>(inherited);
    if (is_mutable) inherited_bits &= ~1u;
    return static_cast<RecvCv>(static_cast<unsigned>(own) | inherited_bits);
}

RecvCv type_node_cv(const Node* t, int hops);
RecvCv type_node_cv(const Node* t) { return type_node_cv(t, 0); }

RecvCv type_node_cv(const Node* t, int hops) {
    while (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t) return RecvCv::Unknown;
    // #2043 r2 — a plain alias (`using const_reference = const T&;` in
    // an instance) is followed through its PINNED declaration, the one
    // hop `value_category` owns; bounded, an alias TEMPLATE is not
    // followed (below: Unknown).
    if (hops < 8) {
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            return type_node_cv(next, hops + 1);
        }
    }
    if (t->kind == NodeKind::QualifiedType) {
        unsigned cv = 0;
        const Node* base = t;
        while (base && base->kind == NodeKind::QualifiedType) {
            if (base->keyword_id == KeywordId::Const) cv |= 1u;
            if (base->keyword_id == KeywordId::Volatile) cv |= 2u;
            base = base->children.empty() ? nullptr : base->children[0].get();
        }
        // cv applied to a reference alias is ignored, just as for a
        // written ReferenceType. Reuse the shared reference proof.
        const auto category = value_category::return_type_category(base);
        if (category == value_category::OpCallCategory::LValue
            || category == value_category::OpCallCategory::XValue) cv = 0;
        const RecvCv inherited = hops < 8 ? type_node_cv(base, hops + 1)
                                          : RecvCv::Unknown;
        if (inherited != RecvCv::Unknown) cv |= static_cast<unsigned>(inherited);
        return cv ? static_cast<RecvCv>(cv) : inherited;
    }
    // This reader also serves scalar subobjects. A concrete builtin or
    // pointer without a cv wrapper is known non-const, so a const
    // receiver can qualify its non-mutable field through the same chain.
    if ((t->kind == NodeKind::BuiltinType && t->keyword_id != KeywordId::Auto)
        || t->kind == NodeKind::PointerType || t->kind == NodeKind::MemberPointerType)
        return RecvCv::NonConst;
    const Node* name = t;
    // #2260 — a qualified specialization can be represented with the
    // TemplateId inside the QualifiedName, or around its head. Follow
    // both layouts to the same class declaration before reading cv.
    // QualifiedName may carry the pin itself while its leaf is unpinned.
    while (name && !name->resolved_decl && !name->children.empty()) {
        if (name->kind == NodeKind::TemplateId) {
            name = name->children[0].get();
        } else if (name->kind == NodeKind::QualifiedName) {
            name = name->children.back().get();
        } else {
            break;
        }
    }
    if (!name || (name->kind != NodeKind::NameRef
                  && name->kind != NodeKind::QualifiedName
                  && name->kind != NodeKind::TemplateId)
        || !name->resolved_decl
        || name->resolved_decl->kind != DeclKind::Type
        || !name->resolved_decl->ast_node) {
        return RecvCv::Unknown;
    }
    // A typedef / alias (template) may carry cv or a reference: only a
    // CLASS (or enum) name is known non-const.
    const Node& dn = *name->resolved_decl->ast_node;
    if (dn.kind == NodeKind::TypedefDecl
        || dn.kind == NodeKind::UsingAliasDecl) {
        return RecvCv::Unknown;
    }
    if (dn.kind == NodeKind::TemplateDecl) {
        for (const auto& c : dn.children) {
            if (c && (c->kind == NodeKind::UsingAliasDecl
                      || c->kind == NodeKind::TypedefDecl)) {
                return RecvCv::Unknown;
            }
        }
    }
    return RecvCv::NonConst;
}

RecvCv pointee_type_cv(const Node* t) {
    for (int hops = 0; t && hops < 16; ++hops) {
        if ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            t = next;
            continue;
        }
        break;
    }
    if (!t || t->kind != NodeKind::PointerType || t->children.empty())
        return RecvCv::Unknown;
    return type_node_cv(t->children[0].get());
}

// #970 — cv selection must read the same alias-template reduction as
// receiver lookup. Otherwise `Parent = conditional_t<C, const V, V>`
// makes the class visible but keeps its cv unknown, and a mutable
// overload can win for C=true. Normalize only the owned inferred copy;
// declaration types and the expression's inherited cv stay untouched.
RecvCv declared_receiver_cv(const Node* t, bool pointee, SymbolTable* st) {
    NodePtr reduced;
    if (t && st && unevaluated_type_spells_reducible_alias(*t)) {
        reduced = deep_copy(*t);
        reduce_inferred_operand_type(reduced, *st);
        t = reduced.get();
    }
    // `decltype(c) y;`, `X y;` for `using X = decltype(c)`, `decltype(c)&& y`:
    // a const `c` makes `y` const.
    const Node* behind = t;
    for (int hops = 0; behind && hops < 16; ++hops) {
        if (behind->kind == NodeKind::NameRef)
            behind = value_category::alias_hop_through_pin(behind);
        else if (behind->kind == NodeKind::ReferenceType && !behind->children.empty())
            behind = behind->children[0].get();
        else break;
    }
    if (behind && st && behind->kind == NodeKind::DecltypeExpr) {
        t = behind;
        // The scope of a pattern would find the pattern's `k`, a `const T`.
        const Scope* at = t->decltype_definition_scope;
        NodePtr named = infer_decltype_type(*t, *st, scope_inside_template(at) ? nullptr : at,
                                            st->instance_registry());
        if (named && !tree_has_dependent_name_ref(*named)) {
            reduced = std::move(named);
            t = reduced.get();
        }
    }
    const RecvCv cv = pointee ? pointee_type_cv(t) : type_node_cv(t);
    if (cv != RecvCv::Unknown || !st) return cv;
    // `using pointer = typename traits<I>::pointer; pointer operator->() const;`: behind the alias is
    // the member of a specialization, whose type is read as if it was written there.
    const Node* target = t;
    bool hopped = false;
    for (int hops = 0; target && hops < 16; ++hops) {
        if (target->kind == NodeKind::ReferenceType || (pointee && target->kind == NodeKind::QualifiedType)) {
            target = target->children.empty() ? nullptr : target->children[0].get();
        } else if (const Node* next = value_category::alias_hop_through_pin(target)) {
            target = next;
            hopped = true;
        } else break;
    }
    if (!hopped || !target || !unevaluated_type_spells_reducible_alias(*target)
        || tree_has_dependent_name_ref(*target)) return cv;
    return declared_receiver_cv(target, pointee, st);
}

// #2043 r3 — is the declared type node `t` a REFERENCE, three-valued:
// the ONE reader of "reference or not" for a receiver's declared /
// cast-target / functional-cast type. It follows plain aliases (and
// cv wrappers over them) BEFORE it tests for a reference — through
// `value_category::return_type_category`, the reader a call's return
// type goes through — so `using OR = O&; static_cast<OR>(g)` and
// `typedef O& OR2;` read as `O&`, never as "a class, so a prvalue".
// A cv answer from `type_node_cv` is NEVER proof of "not a
// reference" (it strips references by design). The one shape the
// return-type reader leaves unproven that is provably NOT a
// reference is a specialization of a CLASS template (`W<int>`,
// `std::string` -> `basic_string<char>`): its head names a template
// declaring a class, never an alias template. Anything else not
// proven — an alias TEMPLATE id (`Ref<O>`), `decltype`, a dependent
// spelling, an unstamped reference — is Unknown.
enum class DeclRef { Unknown, NotRef, LRef, RRef };

DeclRef declared_ref_kind(const Node* t) {
    using value_category::OpCallCategory;
    switch (value_category::return_type_category(t)) {
        case OpCallCategory::LValue: return DeclRef::LRef;
        case OpCallCategory::XValue: return DeclRef::RRef;
        case OpCallCategory::PRValue: return DeclRef::NotRef;
        case OpCallCategory::Builtin: break;
    }
    // #2113: use the shared proof, including class-template heads pinned
    // directly to a ClassDecl as well as heads pinned to a TemplateDecl.
    return value_category::type_provably_non_reference(t) ? DeclRef::NotRef
                                                        : DeclRef::Unknown;
}

// #2076 — does the written type `t` (looked up from `from`) name a
// CLASS — a class or a class template's specialization, possibly
// through a chain of non-template aliases (`std::string` ->
// `basic_string<char>`) — so that it is neither cv-qualified nor a
// reference? A pinned name answers through its pin, an unpinned one
// through ordinary lookup of the written path. A cv / reference /
// pointer wrapper, an alias template, a dependent or ambiguous name
// proves nothing (false).
bool written_type_names_class(const Node* t, SymbolTable& st,
                              const Scope* from, int hops) {
    if (!t || hops > 8) return false;
    const bool is_tid = t->kind == NodeKind::TemplateId;
    const Node* name = is_tid
        ? (t->children.empty() ? nullptr : t->children[0].get()) : t;
    if (!name || name->is_dependent) return false;
    const Node* leaf = name;
    LookupRequest req;
    if (name->kind == NodeKind::NameRef) {
        req.path.push_back(name->text);
    } else if (name->kind == NodeKind::QualifiedName) {
        if (name->children.empty() || !name->children.back()) return false;
        leaf = name->children.back().get();
        for (const auto& c : name->children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
            req.path.push_back(c->text);
        }
    } else {
        return false;
    }
    std::vector<const Declaration*> cands;
    if (leaf->resolved_decl) {
        cands.push_back(leaf->resolved_decl);
    } else {
        if (!from) return false;
        req.from_scope = const_cast<Scope*>(from);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (!res.found_any() || res.is_ambiguous) return false;
        cands.assign(res.candidates.begin(), res.candidates.end());
    }
    bool is_class = false;
    for (const Declaration* d : cands) {
        if (!d || !d->ast_node) continue;
        const Node& dn = *d->ast_node;
        // A non-template alias: judge its target where it is written.
        if (!is_tid && (dn.kind == NodeKind::UsingAliasDecl
                        || dn.kind == NodeKind::TypedefDecl)) {
            const Node* tgt = dn.kind == NodeKind::UsingAliasDecl
                ? (dn.children.size() >= 2 ? dn.children[1].get() : nullptr)
                : (dn.children.empty() ? nullptr : dn.children[0].get());
            // (A redeclared alias is found once per declaration; each
            // must name a class.)
            if (!written_type_names_class(tgt, st, d->owning_scope,
                                          hops + 1)) {
                return false;
            }
            is_class = true;
            continue;
        }
        if (d->kind != DeclKind::Type) return false;
        // A class (template) Declaration names its ClassDecl (the
        // primary flagged `is_template`, an explicit specialization
        // filed under the same name) or the wrapping TemplateDecl.
        if (dn.kind == NodeKind::ClassDecl) {
            is_class = true;
            continue;
        }
        if (!is_tid || dn.kind != NodeKind::TemplateDecl) return false;
        for (const auto& c : dn.children) {
            if (!c) continue;
            if (c->kind == NodeKind::UsingAliasDecl
                || c->kind == NodeKind::TypedefDecl) {
                return false;
            }
            if (c->kind == NodeKind::ClassDecl) is_class = true;
        }
    }
    return is_class;
}

}  // namespace

// #2076 — a DATA MEMBER's declared type whose class name the scope
// builder left unpinned (`std::vector<int> children;` pins only `std`),
// so neither `type_node_cv` nor `declared_ref_kind` can prove it a plain
// class: proven by `written_type_names_class` from the member's own
// class scope. Only an unpinned name is judged here; a pinned one keeps
// the pin readers' answer.
bool unpinned_field_type_is_class(const Declaration& f, SymbolTable& st) {
    if (!f.ast_node || !f.owning_scope
        || f.owning_scope->kind != ScopeKind::Class) {
        return false;
    }
    const Node& fn = *f.ast_node;
    if ((fn.kind != NodeKind::VarDecl && fn.kind != NodeKind::FieldDecl)
        || fn.children.empty() || !fn.children[0]) {
        return false;
    }
    const Node* t = fn.children[0].get();
    const Node* name = t->kind == NodeKind::TemplateId
        ? (t->children.empty() ? nullptr : t->children[0].get()) : t;
    if (!name) return false;
    const Node* leaf = name->kind == NodeKind::QualifiedName
        ? (name->children.empty() ? nullptr : name->children.back().get())
        : name;
    if (!leaf || leaf->resolved_decl) return false;
    return written_type_names_class(t, st, f.owning_scope, 0);
}

namespace {

const Node* declared_type_of(const Declaration* d) {
    if (d && d->synthesized_type) return d->synthesized_type.get();
    if (!d || !d->ast_node) return nullptr;
    const Node& n = *d->ast_node;
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl)
        && !n.children.empty()) {
        return n.children[0].get();
    }
    return nullptr;
}

// Requires-expression parameters are bound in a temporary evaluation scope,
// so their expressions may have no declaration pin after substitution.
const Declaration* object_name_decl(const Node& e, SymbolTable* st, const Scope* scope) {
    if (e.resolved_decl) return e.resolved_decl;
    if (!st || !scope || e.kind != NodeKind::NameRef) return nullptr;
    LookupRequest req;
    req.path.push_back(e.text);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult result = lookup_declared_before(*st, req, e.tu_order);   // #2612
    if (result.is_ambiguous || result.candidates.size() != 1) return nullptr;
    return result.candidates[0];
}

// #2076 — the declaration the member of `a.m` / `p->m` names: its pin,
// or — when the resolver never pinned it (a DATA member is not a call:
// `n.children` reaches here unpinned) and a symbol table is at hand —
// the data member `infer_type`'s own class lookup finds
// (`member_access_field_decl`, deduce_members.cpp). Without it a member of a
// const object read as an UNKNOWN cv, so the implicit object argument
// of `n.children.rbegin()` was never ranked and the `auto` it
// initialises took the first same-name overload's return type.
const Declaration* access_member_decl(const Node& e, SymbolTable* st,
                                      const Scope* scope) {
    const Declaration* f = e.children[1]->resolved_decl;
    if (!f && st) f = member_access_field_decl(e, *st, scope, st->instance_registry());
    return f;
}

// `this` inside the member function enclosing `scope`.
RecvCv this_pointee_cv(const Scope* scope,
                        const Scope* implicit_member_owner = nullptr) {
    bool in_nested_lambda = false;
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind != ScopeKind::Function) continue;
        const Node* fn = s->ast_node;
        if (!fn) return RecvCv::Unknown;
        if (fn->kind == NodeKind::RequiresExpr) continue;   // the scope of its parameters
        // `[w = f(v)]` in the body of a closure: its member `v`, read there.
        if (fn->kind == NodeKind::LambdaExpr && implicit_member_owner
            && implicit_member_owner->lambda_enclosing) {
            in_nested_lambda = true;
            continue;
        }
        if (in_nested_lambda && s->parent != implicit_member_owner) return RecvCv::Unknown;
        if (fn->kind == NodeKind::CtorDef || fn->kind == NodeKind::DtorDef) {
            return RecvCv::NonConst;
        }
        if (fn->kind != NodeKind::FuncDef) return RecvCv::Unknown;
        // A written `this` in a lambda denotes the enclosing object.
        // A bare capture field instead uses the closure's implicit
        // object, whose cv is that of operator() (#2111). Distinguish
        // them by the declaration owner, preserving the explicit-this
        // conservative answer and reference/mutable-member exceptions.
        const Scope* p = s->parent;
        if (p && p->owning_decl
            && p->owning_decl->name.substr(0, 8) == "__lambda"
            && p != implicit_member_owner) {
            return RecvCv::Unknown;
        }
        return static_cast<RecvCv>((fn->keyword_id == KeywordId::Const ? 1u : 0u)
                                   | (fn->is_volatile_method ? 2u : 0u));
    }
    return RecvCv::Unknown;
}

// #3035 — a constexpr object is const ([dcl.constexpr]/10), a `const`
// its declared type slot does not carry (#3031). The OWN cv of the
// variable `d` that the expression `e` names is read off `e`'s INFERRED
// type — `infer_type` applies #3031's one predicate,
// `qualify_constexpr_object`, to the type the slot denotes — so
// `constexpr V cv{}; cv.get()` ranks `get() const` exactly as `const V
// c{}` does, while a constexpr REFERENCE (spelled `V&`, through an alias
// or as `decltype((gv))`, whose slot is no reference until it is
// computed) is not an object and its referent keeps its own cv. Anything
// else returns `own` unchanged.
RecvCv constexpr_object_own_cv(RecvCv own, const Declaration* d,
                               const Node& e, SymbolTable* st,
                               const Scope* scope) {
    if (!st || !d || d->kind != DeclKind::Variable || !d->is_constexpr
        || receiver_cv_has(own, 1u)) {
        return own;
    }
    NodePtr ty = infer_type(e, *st, scope, st->instance_registry());
    if (!ty) return own;
    const RecvCv qcv = declared_receiver_cv(ty.get(), false, st);
    if (!receiver_cv_has(qcv, 1u)) return own;
    return own == RecvCv::Unknown
        ? qcv : static_cast<RecvCv>(static_cast<unsigned>(own) | 1u);
}

RecvCv expr_object_cv_direct(const Node& e, const Scope* scope, bool pointee,
                             SymbolTable* st);

}  // namespace

// The cv of the object `e` designates (`pointee`: of the object `e`
// points to, by itself or through its class's `operator->`).
RecvCv expr_object_cv(const Node& e, const Scope* scope, bool pointee,
                      SymbolTable* st) {
    const RecvCv cv = expr_object_cv_direct(e, scope, pointee, st);
    if (cv != RecvCv::Unknown || !pointee || !st || e.is_dependent) return cv;
    // `e->` on a class is `e.operator->()->` ([over.ref]/1), repeated while
    // that is a class again.
    NodePtr object = deep_copy(e);
    for (int hop = 0; hop < 4; ++hop) {
        NodePtr call = class_arrow_call(e, std::move(object));
        NodePtr type = infer_operand_type(*call, *st, scope, st->instance_registry());
        if (!type || tree_has_dependent_name_ref(*type)) return RecvCv::Unknown;
        const RecvCv through = declared_receiver_cv(type.get(), true, st);
        if (through != RecvCv::Unknown) return through;
        object = std::move(call);
    }
    return RecvCv::Unknown;
}

namespace {

// `t`, or under its cv what the alias template's id in it stands for; `held` keeps that. The cv
// of a reference goes ([dcl.ref]/1).
const Node* through_alias_template(const Node* t, SymbolTable* st, NodePtr& held) {
    const Node* core = t ? ast_helpers::peel_cv(t) : nullptr;
    if (!st || !core || (core->kind != NodeKind::TemplateId && core->kind != NodeKind::QualifiedName)
        || tree_has_dependent_name_ref(*core)) return t;
    if (core != t && (held = collapsed_reference_argument(*t, *st))) return held.get();
    if (core->kind != NodeKind::TemplateId || !names_alias_with_arguments(*core)) return t;
    NodePtr named = alias_reduce_hook(*st)(*core);
    if (!named) return t;
    held = deep_copy(*t);
    NodePtr* slot = &held;
    while ((*slot)->kind == NodeKind::QualifiedType && !(*slot)->children.empty() && (*slot)->children[0])
        slot = &(*slot)->children[0];
    *slot = std::move(named);
    return held.get();
}

RecvCv expr_object_cv_direct(const Node& e, const Scope* scope, bool pointee,
                             SymbolTable* st) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return expr_object_cv(*e.children[0], scope, pointee, st);
    }
    if (e.kind == NodeKind::ThisExpr) {
        // A lambda's `this` (bind_capture_types): the captured pointer's
        // pointee, or the captured copy itself (`[*this]`).
        if (!e.children.empty() && e.children[0]) {
            if (!pointee) return RecvCv::Unknown;
            return expr_object_cv(*e.children[0], scope, e.int_value != 1, st);
        }
        // #2300 T7d-4 — the closure's own object bind_capture_types reaches
        // a capture through (`int_value` 2): the call operator's cv.
        if (e.int_value == 2 && pointee)
            return closure_object_is_const(scope) ? RecvCv::Const : RecvCv::NonConst;
        return pointee ? this_pointee_cv(scope) : RecvCv::Unknown;
    }
    // Read compound/call result types through the same producer as every
    // overload operand. This also applies recursively to a field's base;
    // the field's own inferred type alone does not carry inherited cv.
    if (st && (e.kind == NodeKind::CallExpr || e.kind == NodeKind::BinaryOp
               || e.kind == NodeKind::UnaryOp || e.kind == NodeKind::SubscriptExpr
               || e.kind == NodeKind::TernaryExpr || e.kind == NodeKind::CommaExpr
               || e.kind == NodeKind::QualifiedName)) {
        NodePtr type = infer_operand_type(e, *st, scope, st->instance_registry());
        if (type && !tree_has_dependent_name_ref(*type)) {
            const RecvCv cv = declared_receiver_cv(type.get(), pointee, st);
            if (cv != RecvCv::Unknown) return cv;
        }
    }
    if (e.kind == NodeKind::NameRef) {
        const Declaration* d = object_name_decl(e, st, scope);
        NodePtr held;
        const Node* t = through_alias_template(declared_type_of(d), st, held);
        // `auto&& q = r; auto b = q.begin();`: until `q` has its type, its initializer says whether it is const.
        if (NodePtr type = st && t && type_contains_auto_anchor(*t)
                ? infer_operand_type(e, *st, scope, st->instance_registry()) : nullptr;
            type && !type_contains_auto_anchor(*type) && !tree_has_dependent_name_ref(*type)) {
            held = std::move(type);
            t = held.get();
        }
        if (pointee) return declared_receiver_cv(t, true, st);
        // #2076 — a data member whose class name is unpinned
        // (`std::vector<Ctrl> ctrl_;`) is proven a class by lookup.
        const bool plain_class = st && d && d->kind == DeclKind::Variable
            && (unpinned_field_type_is_class(*d, *st)
                || ((d->synthesized_type
                     || (d->ast_node && d->ast_node->kind == NodeKind::ParamDecl))
                    && written_type_names_class(t, *st, d->owning_scope, 0)));
        const RecvCv own = constexpr_object_own_cv(
            plain_class ? RecvCv::NonConst : declared_receiver_cv(t, false, st),
            d, e, st, scope);
        // A non-static data member named bare is `this->m`: its cv is
        // the enclosing member function's (unless `mutable`, a
        // reference, or const-declared itself).
        if (d && d->kind == DeclKind::Variable && !d->is_static_member
            && d->owning_scope && d->owning_scope->kind == ScopeKind::Class
            && own != RecvCv::Unknown && t) {
            switch (plain_class ? DeclRef::NotRef : declared_ref_kind(t)) {
                case DeclRef::NotRef:
                    return combine_receiver_cv(
                        own, this_pointee_cv(scope, d->owning_scope),
                        d->is_mutable_member);
                case DeclRef::Unknown: return RecvCv::Unknown;
                default: break;   // a reference member: its referent's cv
            }
        }
        return own;
    }
    if (e.kind == NodeKind::MemberAccess && e.children.size() == 2
        && e.children[0] && e.children[1]) {
        const Declaration* f = access_member_decl(e, st, scope);
        NodePtr held;
        const Node* ft = through_alias_template(declared_type_of(f), st, held);
        if (!ft) return RecvCv::Unknown;
        if (pointee) return declared_receiver_cv(ft, true, st);
        // #2076 — an unpinned class name is proven by lookup instead.
        const bool plain_class = st && unpinned_field_type_is_class(*f, *st);
        // #3035 — a `static constexpr` member is const (`s.sm.get()`).
        const RecvCv own = constexpr_object_own_cv(
            plain_class ? RecvCv::NonConst : declared_receiver_cv(ft, false, st),
            f, e, st, scope);
        if (own == RecvCv::Unknown) return RecvCv::Unknown;
        // #2076 — a STATIC data member named through an object is not a
        // subobject of it ([expr.ref]/6.1): its own cv only.
        if (f->is_static_member) return own;
        // A reference member's referent keeps its own cv.
        const DeclRef fref = plain_class ? DeclRef::NotRef
                                         : declared_ref_kind(ft);
        if (fref == DeclRef::Unknown) return RecvCv::Unknown;
        if (fref != DeclRef::NotRef) return own;
        const bool arrow = e.punct_id == PunctuatorId::Arrow;
        return combine_receiver_cv(own,
            expr_object_cv(*e.children[0], scope, arrow, st), f->is_mutable_member);
    }
    if (e.kind == NodeKind::CallExpr && !e.children.empty()
        && e.children[0]) {
        const Node& callee = *e.children[0];
        const Declaration* fd = nullptr;
        if (callee.kind == NodeKind::NameRef) {
            fd = callee.resolved_decl;
        } else if (callee.kind == NodeKind::MemberAccess
                   && callee.children.size() >= 2 && callee.children[1]) {
            fd = callee.children[1]->resolved_decl;
        }
        if (!fd || fd->kind != DeclKind::Function || fd->is_template
            || fd->is_dependent || !fd->ast_node) {
            return RecvCv::Unknown;
        }
        const Node* rt = value_category::decl_return_slot(*fd);
        if (!rt) return RecvCv::Unknown;
        return declared_receiver_cv(rt, pointee, st);
    }
    // #2043 r2 — an operator the resolver dispatched to a user-defined
    // `operatorX` (`v[i]`, `*it`) is a call: its object is its declared
    // return type's (the pin `operator_call_result_category` reads).
    if ((e.kind == NodeKind::SubscriptExpr || e.kind == NodeKind::UnaryOp)
        && e.resolved_decl && e.resolved_decl->kind == DeclKind::Function
        && value_category::declares_operator(*e.resolved_decl)
        && !e.resolved_decl->is_template && !e.resolved_decl->is_dependent
        && e.resolved_decl->ast_node) {
        const Node* rt = value_category::decl_return_slot(*e.resolved_decl);
        if (!rt) return RecvCv::Unknown;
        return declared_receiver_cv(rt, pointee, st);
    }
    // #2043 r2 — a cast's object is its TARGET type's (`static_cast<O&>`,
    // `(const O&)o`, `static_cast<O&&>`).
    if ((e.kind == NodeKind::NamedCast || e.kind == NodeKind::CastExpr)
        && !e.children.empty() && e.children[0]) {
        const Node* t = e.children[0].get();
        return declared_receiver_cv(t, pointee, st);
    }
    return RecvCv::Unknown;
}

// #2043 r2 — the VALUE CATEGORY of a member-call receiver `e`, three-
// valued: the one reader both the implicit object argument
// (`member_object_arg`) and the historical `member_receiver_is_rvalue`
// consult. A call's category is its DECLARED return type's and a cast's
// is its TARGET type's (`value_category::return_type_category`, the same
// reader a user-defined operator's result goes through: `T&` lvalue,
// `T&&` xvalue, a provable non-reference prvalue); a named object, `*p`,
// a built-in subscript and `a->m` are lvalues; `a.m` is the object's
// category unless `m` is declared a reference. Anything else — an
// unresolved callee, an alias the reader cannot follow, a dependent
// return, or unlike conditional arms — is UNKNOWN, and an unknown category never lets
// the object parameter refuse a member.
// #2043 r3 — the value category of an expression whose type is the
// declared type `t`: an lvalue for an lvalue reference, an xvalue for
// an rvalue reference, a prvalue for a provable non-reference — a cast
// ([expr.static.cast]/1, [expr.cast]/1) and a functional cast
// ([expr.type.conv]/2) are judged by their target this way.
RecvCat category_of_declared_type(const Node* t) {
    switch (declared_ref_kind(t)) {
        case DeclRef::LRef: return RecvCat::LValue;
        case DeclRef::RRef:
        case DeclRef::NotRef: return RecvCat::RValue;
        case DeclRef::Unknown: break;
    }
    return RecvCat::Unknown;
}

RecvCat receiver_value_category(const Node& e, SymbolTable* st,
                                const Scope* scope) {
    using value_category::OpCallCategory;
    auto from_op = [](OpCallCategory c) {
        switch (c) {
            case OpCallCategory::LValue: return RecvCat::LValue;
            case OpCallCategory::XValue:
            case OpCallCategory::PRValue: return RecvCat::RValue;
            case OpCallCategory::Builtin: break;
        }
        return RecvCat::Unknown;
    };
    // #2198: a substituted call's category belongs to its semantic result
    // type, not an unreduced alias in the primary declaration's return slot.
    const bool call_result = e.kind == NodeKind::CallExpr
        || (e.resolved_decl && e.resolved_decl->kind == DeclKind::Function);
    if (st && call_result) {
        NodePtr type = infer_operand_type(e, *st, scope, st->instance_registry());
        if (type && !tree_has_dependent_name_ref(*type)) {
            const RecvCat cat = category_of_declared_type(type.get());
            if (cat != RecvCat::Unknown) return cat;
        }
    }
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return e.children.size() == 1 && e.children[0]
                ? receiver_value_category(*e.children[0], st, scope)
                : RecvCat::Unknown;
        case NodeKind::NameRef: {
            // A variable / parameter (of any reference type) or a data
            // member named bare is an lvalue; anything else is not
            // judged.
            const Declaration* d = object_name_decl(e, st, scope);
            return d && d->kind == DeclKind::Variable ? RecvCat::LValue
                                                       : RecvCat::Unknown;
        }
        case NodeKind::UnaryOp:
        case NodeKind::SubscriptExpr: {
            const OpCallCategory c =
                value_category::operator_call_result_category(e);
            if (c != OpCallCategory::Builtin) return from_op(c);
            if (e.resolved_decl) return RecvCat::Unknown;  // unprovable op
            if (e.kind == NodeKind::SubscriptExpr) {
                // An element of an rvalue array is an xvalue ([expr.sub]/2).
                return st && argument_value_category(e, nullptr, *st, scope)
                                 == refbind::Category::XValue
                    ? RecvCat::RValue : RecvCat::LValue;
            }
            return e.punct_id == PunctuatorId::Star ? RecvCat::LValue
                                                    : RecvCat::Unknown;
        }
        case NodeKind::BinaryOp: {
            if (e.resolved_decl || !st || e.children.size() != 2)
                return RecvCat::Unknown;
            // The type producer proves these builtin forms (including the
            // member-pointer owner), rather than guessing from punctuation.
            NodePtr type = infer_operand_type(e, *st, scope, st->instance_registry());
            if (!type || tree_has_dependent_name_ref(*type)) return RecvCat::Unknown;
            if (e.punct_id == PunctuatorId::Assign
                || e.punct_id == PunctuatorId::ArrowStar) return RecvCat::LValue;
            if (e.punct_id == PunctuatorId::DotStar)
                return receiver_value_category(*e.children[0], st, scope);
            return RecvCat::Unknown;
        }
        case NodeKind::CommaExpr:
            return !e.resolved_decl && !e.children.empty() && e.children.back()
                ? receiver_value_category(*e.children.back(), st, scope)
                : RecvCat::Unknown;
        case NodeKind::TernaryExpr: {
            if (!st || e.children.size() != 3 || !e.children[1] || !e.children[2])
                return RecvCat::Unknown;
            const RecvCat a = receiver_value_category(*e.children[1], st, scope);
            const RecvCat b = receiver_value_category(*e.children[2], st, scope);
            if (a == RecvCat::Unknown || b == RecvCat::Unknown) return RecvCat::Unknown;
            NodePtr at = infer_operand_type(*e.children[1], *st, scope, st->instance_registry());
            NodePtr bt = infer_operand_type(*e.children[2], *st, scope, st->instance_registry());
            if (at && bt) {
                const ConditionalConversion to = conditional_conversion(e, *at, *bt, *st, scope);
                if (to.arm) return to.category() == refbind::Category::LValue ? RecvCat::LValue : RecvCat::RValue;
                const refbind::Category by = category_of_converted_conditional(e, *st, scope);
                if (by != refbind::Category::Unknown) return by == refbind::Category::LValue ? RecvCat::LValue : RecvCat::RValue;
            }
            const Node* ac = at ? peel_object_type_alias(&strip_cv_ref(*at),
                *st, scope, st->instance_registry()) : nullptr;
            const Node* bc = bt ? peel_object_type_alias(&strip_cv_ref(*bt),
                *st, scope, st->instance_registry()) : nullptr;
            if (!ac || !bc || !same_canonical_type(*ac, *bc, st->target_info())) return RecvCat::Unknown;
            return a == RecvCat::LValue && b == RecvCat::LValue
                ? RecvCat::LValue : RecvCat::RValue;
        }
        case NodeKind::MemberAccess: {
            if (e.punct_id == PunctuatorId::Arrow) return RecvCat::LValue;
            if (e.punct_id != PunctuatorId::Dot || e.children.size() != 2
                || !e.children[0] || !e.children[1]) {
                return RecvCat::Unknown;
            }
            const Declaration* f = access_member_decl(e, st, scope);
            if (!f || f->kind != DeclKind::Variable) return RecvCat::Unknown;
            // [expr.ref]/6.1 — a static data member is an lvalue.
            if (f->is_static_member) return RecvCat::LValue;
            const Node* ft = declared_type_of(f);
            // #2076 — an unpinned class name is proven by lookup instead.
            const DeclRef fref =
                st && unpinned_field_type_is_class(*f, *st)
                    ? DeclRef::NotRef : declared_ref_kind(ft);
            switch (fref) {
                case DeclRef::LRef:
                case DeclRef::RRef:
                    return RecvCat::LValue;   // [expr.ref]/6.1
                case DeclRef::Unknown: return RecvCat::Unknown;
                case DeclRef::NotRef: break;
            }
            return receiver_value_category(*e.children[0], st, scope);
        }
        case NodeKind::CallExpr: {
            if (e.children.empty() || !e.children[0]) return RecvCat::Unknown;
            const Node& callee = *e.children[0];
            const Declaration* fd = callee.resolved_decl;
            if (!fd && callee.kind == NodeKind::MemberAccess
                && callee.children.size() == 2 && callee.children[1]) {
                fd = callee.children[1]->resolved_decl;
            }
            if (!fd) fd = e.resolved_decl;
            if (!fd || !fd->ast_node) return RecvCat::Unknown;
            // `T(args)` — a functional cast: `(T)arg` for one argument
            // ([expr.type.conv]/2), an lvalue for an lvalue-reference
            // (alias) `T`, a prvalue for a class. The type is judged by
            // the ONE reader, never by its cv (#2043 r3).
            if (fd->kind == DeclKind::Type) {
                return category_of_declared_type(&callee);
            }
            if (fd->kind != DeclKind::Function || fd->is_dependent) {
                return RecvCat::Unknown;
            }
            const Node* rt = value_category::decl_return_slot(*fd);
            if (value_category::decltype_names_lvalue_ref(rt)) {
                return RecvCat::LValue;
            }
            return from_op(value_category::return_type_category(rt));
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            if (e.children.empty() || !e.children[0]) return RecvCat::Unknown;
            // #2043 r3 — the TARGET through the one reader that follows
            // an alias BEFORE the reference test (`static_cast<OR>(g)`
            // with `using OR = O&;` is an lvalue, not a prvalue).
            if (st) {
                const refbind::Category c = category_of_cast(e, *st, scope);
                if (c != refbind::Category::Unknown) return c == refbind::Category::LValue ? RecvCat::LValue : RecvCat::RValue;
            }
            const RecvCat cat = category_of_declared_type(e.children[0].get());
            // `static_cast<Ref<T>>(x)`: an alias template no pin leads through.
            if (cat == RecvCat::Unknown && st && e.children[0]->kind == NodeKind::TemplateId) {
                if (const NodePtr target = try_reduce_alias_template_id(*e.children[0], *st))
                    return category_of_declared_type(target.get());
            }
            return cat;
        }
        default:
            return RecvCat::Unknown;
    }
}

}  // namespace

bool implicit_this_object(const CallCandidates& cc, const Scope* scope, ObjectArg& object) {
    if (cc.went_callable_object || cc.functions.empty()) return false;
    for (const Declaration* d : cc.functions)
        if (!d || !d->owning_scope || d->owning_scope->kind != ScopeKind::Class) return false;
    const RecvCv cv = this_pointee_cv(scope);
    if (cv == RecvCv::Unknown) return false;
    object.is_const = receiver_cv_has(cv, 1u);
    object.is_volatile = receiver_cv_has(cv, 2u);
    object.is_rvalue = false;
    return true;
}

// The object that the functions `cc` of a call by a name are called for: the variable `c` of `c(1)`,
// or `*this`. False where there is none, or what it is is not known.
bool object_of_the_call(const CallCandidates& cc, const Scope* scope, ObjectArg& object, SymbolTable& st) {
    if (!cc.went_callable_object) return implicit_this_object(cc, scope, object);
    const auto variable = std::find_if(cc.res.candidates.begin(), cc.res.candidates.end(), [](const Declaration* d) {
        return d && d->kind == DeclKind::Variable; });
    return variable != cc.res.candidates.end() && variable_object_arg(**variable, scope, object, st);
}

// #2043 — the receiver of `member_access` as an `ObjectArg`; false when
// its cv OR (r2) its value category is not known (see `RecvCv`,
// `RecvCat`). `->` is always an lvalue.
bool member_object_arg(const Node& member_access, const Scope* scope,
                       ObjectArg& obj, SymbolTable* st) {
    if (member_access.children.empty() || !member_access.children[0]) {
        return false;
    }
    return expression_object_arg(*member_access.children[0], scope, obj, st,
                                 member_access.punct_id == PunctuatorId::Arrow);
}

// #2260 — ordinary member calls and member operators describe their
// implicit object through the same cv/category authority.
bool expression_object_arg(const Node& recv, const Scope* scope,
                           ObjectArg& obj, SymbolTable* st, bool pointee) {
    const RecvCv cv = expr_object_cv(recv, scope, pointee, st);
    const RecvCat cat = pointee ? RecvCat::LValue
                                : receiver_value_category(recv, st, scope);
    if (cv == RecvCv::Unknown || cat == RecvCat::Unknown) return false;
    obj.is_const = receiver_cv_has(cv, 1u);
    obj.is_volatile = receiver_cv_has(cv, 2u);
    obj.is_rvalue = cat == RecvCat::RValue;
    return true;
}

// Narrow a candidate set that mixes ref-qualified member overloads
// (the `optional`/`expected` 4-way `& / const& / && / const&&` set)
// to the value-category- and const-appropriate candidate, so the
// single-pick instantiation path materialises the right template
// overload. No-op when no candidate is ref-qualified. CB-162.
void narrow_ref_qualified_members(std::vector<const Declaration*>& cands,
                                   const Node& member_access, SymbolTable* st,
                                   const Scope* scope) {
    if (cands.size() <= 1) return;
    bool any_rq = false;
    for (const Declaration* d : cands) {
        if (member_ref_qual(d) != MemberRefQual::None) { any_rq = true; break; }
    }
    if (!any_rq) return;
    const Node& recv = *member_access.children[0];
    const bool rvalue = (member_access.punct_id == PunctuatorId::Arrow)
        ? false : member_receiver_is_rvalue(recv, st, scope);
    const bool is_const = (member_access.punct_id == PunctuatorId::Arrow)
        ? false : member_receiver_is_const(recv);
    // 1. Value-category viability.
    std::vector<const Declaration*> viable;
    for (const Declaration* d : cands) {
        switch (member_ref_qual(d)) {
            case MemberRefQual::Lvalue: if (!rvalue) viable.push_back(d); break;
            case MemberRefQual::Rvalue: if (rvalue)  viable.push_back(d); break;
            case MemberRefQual::None:   viable.push_back(d); break;
        }
    }
    if (viable.empty()) return;
    // 2. const preference: exact const-match, else a const fallback
    //    for a non-const receiver.
    std::vector<const Declaration*> matched, fallback;
    for (const Declaration* d : viable) {
        if (d->is_const_method == is_const) matched.push_back(d);
        else if (d->is_const_method && !is_const) fallback.push_back(d);
    }
    if (!matched.empty()) cands = std::move(matched);
    else if (!fallback.empty()) cands = std::move(fallback);
    else cands = std::move(viable);
}

// The candidate set of a member call `o.name(args)` from the class
// scope's same-name hit: the Function declarations (deduped by AST
// node, destructors kept only for a pseudo-destructor call), member
// TEMPLATES included, generated specialisations dropped beside their
// primary. Shared by `resolve_member_call` and the unevaluated ranker
// `pick_unevaluated_among` (#2031) so both rank ONE set.
std::vector<const Declaration*> member_call_candidates(
        const std::vector<Declaration*>& hit_set, bool is_dtor_call) {
    const std::vector<Declaration*>* hit = &hit_set;
    std::vector<const Declaration*> member_fns;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : *hit) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen.insert(d->ast_node).second) continue;
        // Pseudo-destructor call `p->~T()` — keep only DtorDef /
        // DtorDecl candidates. Both ctors and dtors register under
        // the bare class name in the class's introduced_scope and
        // are disambiguated by `ast_node->kind`. Without the filter,
        // `pick_best` sees a 0-arg default-ctor candidate alongside
        // the dtor and rejects the call as ambiguous.
        if (is_dtor_call) {
            if (!d->ast_node) continue;
            const NodeKind k = d->ast_node->kind;
            if (k != NodeKind::DtorDef && k != NodeKind::DtorDecl) continue;
        } else if (d->ast_node) {
            // Symmetric guard: an explicit member-call by class name
            // (no `~`) means a ctor call shape, which isn't legal on
            // an existing object — but it can't pick the dtor either.
            const NodeKind k = d->ast_node->kind;
            if (k == NodeKind::DtorDef || k == NodeKind::DtorDecl) continue;
        }
        member_fns.push_back(d);
    }
    // #1231 — an ALREADY-MATERIALISED specialization is NOT an
    // overload candidate. `class_scope` here is the INSTANCE's class
    // scope, and `materialise_pick` files every member-template
    // instance it creates back into it under the member's bare name.
    // So the candidate set this lookup returns GROWS with each
    // distinct deduction: `deque<string>::emplace_back` is one
    // candidate on the first call site, two after
    // `emplace_back(std::move(s))` filed `emplace_back<string>`, and
    // three once `emplace_back(some_const_string_ref)` filed
    // `emplace_back<const string&>` beside it. At three `pick_best`
    // finds no unique best, `materialise_pick` returns null and the
    // call site is left with NO pin — and the IR side cannot recover
    // it, because instances live on the IR Class under their MANGLED
    // names (`emplace_back<...>`) while the call spells the bare one,
    // so `find_method` misses and the site becomes
    // `Placeholder "method not found"`. Every previously-working
    // `emplace_back(std::move(x))` in the TU broke the moment a
    // second deduction of the same member template appeared
    // (8 sites across 6 functions of src/preprocessor/preprocessor.cpp).
    //
    // [temp.over]/[temp.expl.spec]: overload resolution considers the
    // TEMPLATE, and deduction regenerates the specialization; a
    // specialization already generated is not a separate candidate.
    // Drop them whenever a primary template survives to regenerate
    // them — `materialise_pick` deduces from the primary and the
    // registry hands back the existing instance for a key it already
    // holds, so this is idempotent, not a re-instantiation. Guarded
    // twice: only when a primary is present, and never emptying the
    // set (a scope holding ONLY specializations keeps them, so no
    // call that resolved before can stop resolving).
    {
        bool has_primary = false;
        for (const Declaration* d : member_fns) {
            if (d->is_template && !d->is_specialization) {
                has_primary = true;
                break;
            }
        }
        if (has_primary) {
            std::vector<const Declaration*> kept;
            kept.reserve(member_fns.size());
            for (const Declaration* d : member_fns) {
                // No discriminator for a USER-WRITTEN explicit
                // specialization exists on the Declaration: neither
                // `specialization_of` nor `specialization_args` is
                // null on a GENERATED instance (keeping decls with
                // `specialization_args` set brought the six-function
                // regression straight back — measured), and cpplet
                // never selects a user-written explicit member-
                // template specialization anyway (round-2 review,
                // spec1-3: identical before and after — #1250).
                if (!d->is_specialization) kept.push_back(d);
            }
            if (!kept.empty()) member_fns = std::move(kept);
        }
    }
    return member_fns;
}

// `obj.method(args)` / `ptr->method(args)` resolution. The callee is
// a `MemberAccess(receiver, method-NameRef)`. We infer the
// receiver's type, find the class scope it points into, look up the
// method name there, and run pick_best against `args`.
//
// The picked Declaration is annotated on the method-NameRef child
// (the lowest-level name) so the dump shows `(NameRef foo -> foo@…)`.
// `receiver_class_out` (#1931): when non-null, receives the class scope
// the receiver's member lookup ran in (the instance's for a template-id
// receiver) — set only once the receiver class is PROVEN, i.e. at the
// point the member set is about to be read; untouched on every early
// bail-out above it.
// #1910 — the class a receiver type node names BY IDENTITY when it is a
// MEMBER class of a concrete class (`scope_pred::is_concrete_member_class`):
// `struct G { struct Q {…}; Q q(); }` spells `q`'s return type as a bare
// `Q`, the resolver pinned it at `G::Q` where it was written
// ([basic.lookup.general]: names in a member's declarator are looked up
// in its class), and `infer_type` hands that node back as written — to a
// use site (`g.q() = 5`, `auto r = g.q(); r.k()`) where the bare name
// finds nothing or, with a namespace-scope `::Q`, a DIFFERENT class.
// Null for any other pin, which keeps the by-name lookup (it reaches a
// class-template instance's grafted scope).
const Declaration* concrete_member_class_pin(const Node& type) {
    if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName)
        return nullptr;
    const Declaration* pin = type.resolved_decl;
    if (!pin && type.kind == NodeKind::QualifiedName && !type.children.empty()
        && type.children.back()) {
        pin = type.children.back()->resolved_decl;
    }
    return scope_pred::is_concrete_member_class(pin) ? pin : nullptr;
}

// #3201 — the class a receiver type node names BY IDENTITY when it is a
// FUNCTION-LOCAL class: #1367's rule in `resolve_member_call`, for the
// operand of an operator. A local class is reachable by its bare name
// only from inside its own function, and an instance body
// (`Less<fn()::C>::operator()`'s `a < b`) or a hoisted closure is
// outside it: the by-name lookup from there found a namespace-scope
// `C` of the same name, which has no `operator<`, so the expression
// fell through to the builtin `<`. The resolver pinned the NameRef where
// the declaration was written, and substitute carries that Type pin
// into the instance, so the pin is the one entity.
const Declaration* block_local_class_pin(const Node& type) {
    if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName)
        return nullptr;
    const Declaration* pin = type.resolved_decl;
    if (!pin && type.kind == NodeKind::QualifiedName && !type.children.empty()
        && type.children.back()) {
        pin = type.children.back()->resolved_decl;
    }
    if (!pin || pin->kind != DeclKind::Type || !pin->introduced_scope
        || pin->name.empty()) {
        return nullptr;
    }
    for (const Scope* s = pin->owning_scope; s; s = s->parent) {
        if (s->kind == ScopeKind::Function || s->kind == ScopeKind::Block)
            return pin;
        if (s->kind != ScopeKind::Class) break;  // ns / global
    }
    return nullptr;
}

// `model::X` in `namespace app { model::X make(); }`, seen from outside of `app` (`auto x =
// app::make();`): the name is one of `app`, the class is the one it is pinned to.
const Declaration* namespace_class_pin(const Node& type) {
    if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName) return nullptr;
    const Declaration* pin = type.resolved_decl;
    if (!pin && type.kind == NodeKind::QualifiedName && !type.children.empty() && type.children.back())
        pin = type.children.back()->resolved_decl;
    const bool in_namespace = pin && pin->owning_scope
        && (pin->owning_scope->kind == ScopeKind::Namespace || pin->owning_scope->kind == ScopeKind::Global);
    return in_namespace && pin->kind == DeclKind::Type && !pin->is_template && !pin->is_dependent && !pin->template_decl_node
        && scope_pred::is_class(pin->introduced_scope) ? pin : nullptr;
}

bool has_nested_template_head(const Node& type) {
    return type.kind == NodeKind::TemplateId && !type.children.empty()
        && type.children[0] && type.children[0]->kind == NodeKind::QualifiedName
        && std::any_of(type.children[0]->children.begin(), type.children[0]->children.end(),
            [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; });
}

// `Q<int>{1}.with(2).with(3)`, where `with` returns a larger class each time: from some depth on nobody asks for
// what a member function names until it is called (`collect_deferred_pointee_ids`). Nobody may call
// `int go() const { return many().go(); }`, and the chain would have no end: a call in a member function of a class
// template instance counts once that function is called.
namespace {

struct CallsInMemberFunctions {
    std::unordered_set<std::uint64_t> called;   // by `Node::serial` of the function
    std::unordered_map<std::uint64_t, std::vector<const Declaration*>> waiting;
};

// The member function around `s` that is called by its name and in no other way (as an operator, a constructor or a
// virtual function is); null where there is none.
const Node* named_member_function_around(const Scope* s) {
    const Node* function = nullptr;
    for (; s; s = s->parent) {
        if (s->kind == ScopeKind::Function && s->ast_node
            && (s->ast_node->kind == NodeKind::FuncDef || s->ast_node->kind == NodeKind::TemplateDecl)) function = s->ast_node;
        if (s->kind != ScopeKind::Class || !s->owning_decl || !s->owning_decl->is_specialization) continue;
        if (!function || function->kind != NodeKind::FuncDef) return nullptr;
        const Node* const name = ast_helpers::child_at(*function, 1);
        const auto* const named = name && name->kind == NodeKind::NameRef ? s->find_direct(name->text) : nullptr;
        if (!named) return nullptr;
        const auto d = std::find_if(named->begin(), named->end(), [&](const Declaration* m) { return m && m->ast_node == function; });
        const bool by_name = d != named->end() && !is_ctor_decl(**d) && !(*d)->is_virtual && !(*d)->is_template
            && name->text.substr(0, 8) != "operator" && name->text.substr(0, 1) != "~";
        return by_name ? function : nullptr;
    }
    return nullptr;
}

}  // namespace

static void request_classes_of_called_member(const Declaration& called, SymbolTable& st, const Scope* s) {
    static thread_local CallsInMemberFunctions calls;
    const Declaration* const own = called.owning_scope ? called.owning_scope->owning_decl : nullptr;
    if (!called.ast_node || !own || !own->is_specialization) return;
    const Node* const caller = named_member_function_around(s);
    if (caller && !calls.called.count(caller->serial)) {
        calls.waiting[caller->serial].push_back(&called);
        return;
    }
    const auto request = [&](const auto& again, const Node& n) -> void {
        if (n.kind == NodeKind::TemplateId) (void)request_class_instance(n, st);
        for (const auto& c : n.children)
            if (c) again(again, *c);
    };
    std::vector<const Declaration*> work{&called};
    while (!work.empty()) {
        const Node* const f = work.back()->ast_node;
        work.pop_back();
        if (!f) continue;
        if (member_function_is_deferred(*f)) request(request, *f);
        calls.called.insert(f->serial);
        const auto waiting = calls.waiting.find(f->serial);
        if (waiting == calls.waiting.end()) continue;
        work.insert(work.end(), waiting->second.begin(), waiting->second.end());
        calls.waiting.erase(waiting);
    }
}

void resolve_member_call(SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          Node& member_access, Scope* scope,
                          const Node& args,
                          const Scope** receiver_class_out,
                          bool* names_functions_only_out) {
    const DecltypeAnswersKept one_question;
    // #2442 — `names_functions_only_out` makes this a PROBE: it answers
    // whether the member the access names denotes member FUNCTIONS only
    // (the object's class's member set, the same set the call would
    // rank) and returns before ranking or pinning anything. Left false
    // when the receiver or the member cannot be found yet.
    if (names_functions_only_out) *names_functions_only_out = false;
    member_access.volatile_receiver_unviable = false;
    if (member_access.kind != NodeKind::MemberAccess) return;
    if (member_access.children.size() != 2) return;
    Node& method = *member_access.children[1];
    method.excess_template_args_accepted = 0;
    method.call_proven_unviable = false;
    const bool is_dtor_call = member_access.is_destructor_name;
    // CB-138: the member slot can be a TemplateId
    // (`obj.fn<I>(args)` — explicit template args). Treat it
    // like a NameRef for the lookup-name extraction below, then
    // pass the TemplateArgList through to `pick_best` so it
    // pre-binds the explicit template params during deduction.
    const auto method_name = ast_helpers::member_function_name(method);
    Node* method_name_node = is_dtor_call ? &method
        : const_cast<Node*>(method_name.leaf);
    NodePtr method_qualifier = is_dtor_call ? nullptr
        : ast_helpers::member_function_qualifier(method_name);
    const Node* member_explicit_targs = !is_dtor_call && method_name.template_id
        ? ast_helpers::child_at(*method_name.template_id, 1) : nullptr;
    // For a regular member call the method slot must be a name;
    // a pseudo-destructor call `p->~T()` may carry a substituted
    // type-shape (BuiltinType for `T = int`, etc.) — we still
    // resolve through the receiver type.
    if (!is_dtor_call && method_name_node->kind != NodeKind::NameRef) return;

    // #729 — hand the registry through so the receiver inference can
    // fall back to the structural instance match when no string key
    // resolves from this scope (lambda bodies nested in namespaces
    // were the observable failure: `msg.append(p, n)` on a local
    // std::string never pinned there).
    NodePtr recv_type = infer_operand_type(*member_access.children[0], st, scope,
                                           &registry);
    if (!recv_type) return;
    // #2194: references/cv wrap the pointer returned by an accessor.
    // Peel them before following ->, then read the pointee's class.
    const Node* base_p = &strip_cv_ref(*recv_type);
    if (member_access.punct_id == PunctuatorId::Arrow) {
        // A class receiver still owes its operator-> call(s); its own
        // same-named member is not the member reached by this arrow.
        // `pointer operator->() const` with `using pointer = typename Traits<T>::type;`: the pointer is
        // behind the aliases.
        if (base_p->kind == NodeKind::NameRef || base_p->kind == NodeKind::QualifiedName) {
            const Node* const named = peel_type_alias_chain(base_p, st, scope, &registry);
            if (!named || tree_has_dependent_name_ref(*named)) return;
            base_p = &strip_cv_ref(*named);
        }
        if (base_p->kind != NodeKind::PointerType) return;
        base_p = &strip_cv_ref(strip_pointer(*base_p));
    }
    // #3164 — a member-qualified name ([basic.lookup.qual.general]/2,
    // C++20 [basic.lookup.classref]/4): the `S` of `gobj.S::f()` is
    // looked up in the class of the object expression FIRST, where a
    // class's own name always finds its injected-class-name ([class.pre]/2;
    // [class.mem.general] forbids any member of that name). So when the
    // receiver's declared type is a NameRef pinned to a non-template
    // class named exactly as a bare, unqualified one-component
    // qualifier, the qualifier IS the receiver's class — whatever `S`
    // means at the call site (inside `namespace n { struct S; }` it is
    // `n::S`, which `gobj`, a `::S`, has no subobject of). Any other
    // shape (a base's name, `::S::`, a template, a multi-component
    // qualifier) keeps the call-site lookup below.
    const Declaration* member_qualified_class = nullptr;
    if (method_qualifier && method_qualifier->kind == NodeKind::NameRef
        && !method_qualifier->is_global_qualified
        && base_p->kind == NodeKind::NameRef) {
        const Declaration* pin = base_p->resolved_decl;
        if (pin && pin->kind == DeclKind::Type && !pin->is_template
            && !pin->is_dependent && !pin->name.empty()
            && pin->name == method_qualifier->text
            && scope_pred::is_class(pin->introduced_scope)) {
            member_qualified_class = pin;
        }
    }
    // An explicit base qualifier chooses the member lookup scope; the
    // implicit object argument still comes from the actual receiver below.
    // Lowering validates that this qualifier names a reachable subobject.
    if (method_qualifier) base_p = method_qualifier.get();
    // Extract the lookup path. For a `vector<int>` receiver the
    // recv_type is a `TemplateId` whose head names the primary
    // template — possibly qualified (`std::vector`). For a `NameRef`
    // receiver (non-template class) the name IS the lookup. Other
    // shapes (trivially-typed pseudo-destructor `p->~int()`, etc.)
    // leave resolved_decl null and let the lowerer emit a no-op.
    std::vector<std::string_view> class_path;
    auto collect_path = [&class_path](const Node& n) {
        if (n.kind == NodeKind::NameRef) {
            class_path.push_back(n.text);
        } else if (n.kind == NodeKind::QualifiedName) {
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NameRef) {
                    class_path.push_back(c->text);
                } else if (c) {
                    // H6 residue (a) — a component that is not a plain
                    // name (`W<int>::In`'s TemplateId) cannot be walked
                    // by name. Dropping it looked the LEAF up alone,
                    // from the call site: `W<int>::In i; i.g()` pinned
                    // a namespace-scope `::In::g` ([basic.lookup.qual]
                    // looks `In` up in `W<int>`, never outside it).
                    // Leave the receiver unresolved instead; the IR
                    // types it through the instance.
                    class_path.clear();
                    return;
                }
            }
        }
    };
    // #729 — the receiver's declared type may be a namespace-scope
    // ALIAS (`std::string`): the looked-up alias Declaration carries
    // no member scope, so the resolution used to give up right here
    // whenever the callsite's scope couldn't otherwise reach the
    // class (lambda bodies nested in namespaces were the observable
    // failure — `msg.append(p, n)` never pinned). Chase the alias
    // target and retry, bounded.
    const Declaration* class_d = nullptr;
    // #1367 — IDENTITY beats the name when the receiver's declared
    // type is a FUNCTION-LOCAL class. The path collected above is a
    // bare `S`, and a local class is reachable by that name only from
    // inside its own function: `lower_lambdas` (which runs BEFORE
    // `build_scopes`) hoists a closure's `operator()` to NAMESPACE
    // scope, so the lookup below ran from there and, whenever a
    // same-named class existed at namespace scope, found the WRONG
    // one — silently, since both classes answer `who()`
    // (`[](S& v){ return v.who(); }` over a local `S` called the
    // namespace `S`'s method: 19 where clang says 29). The receiver's
    // type node already carries the right answer — `infer_type`
    // returns the DECLARED type, whose NameRef the resolver pinned in
    // the scope the declaration was written in — so use that
    // Declaration instead of re-deriving it from a string. Kept to
    // the block-local case on purpose: for a namespace / class-scope
    // receiver the name IS a valid handle and the lookup below also
    // reaches the grafted scope of a template INSTANCE, which a
    // phase-1 pin at the primary would not.
    {
        const Declaration* pin = base_p->resolved_decl;
        if (!pin && base_p->kind == NodeKind::QualifiedName
            && !base_p->children.empty() && base_p->children.back()) {
            pin = base_p->children.back()->resolved_decl;
        }
        if (pin && pin->kind == DeclKind::Type && pin->introduced_scope) {
            bool block_local = false;
            for (const Scope* s = pin->owning_scope; s; s = s->parent) {
                if (s->kind == ScopeKind::Function
                    || s->kind == ScopeKind::Block) {
                    block_local = true;
                    break;
                }
                if (s->kind != ScopeKind::Class) break;  // ns / global
            }
            // #1136 — the SAME argument one scope kind out: a class
            // that is TU-LOCAL (`namespace { struct Tok … };`, a
            // file-scope `static` class) is reachable by its bare name
            // only from its OWN translation unit, but the lookup below
            // asks from `scope` with no TU context — inside a template
            // INSTANCE body every node carries the PRIMARY's
            // `tu_index` (the shared header's), so #798's filter stands
            // down and the merged bucket answers with whichever TU's
            // `Tok` came first. `getval<$tu2::Tok>`'s `t.val()`
            // therefore pinned `$tu1::Tok::val` — the instance KEY and
            // the lowered parameter type were already right, only the
            // member pin was wrong — and TU 2 silently ran TU 1's body
            // (exit 50, or a FieldAccess trap when the layouts differ).
            // The receiver's type node carries the correct per-instance
            // answer (substitute's [E1] policy carries a Type pin
            // across the template boundary, and the dump proves it:
            // `(NameRef Tok -> Tok@4:13)` in one instance, `@2:13` in
            // the other), so identity beats the name here for exactly
            // the reason it does for a block-local class.
            const bool tu_local = pin->tu_local_index != 0;
            // #1910 — and a member class of a concrete class: its bare
            // name is valid only inside its owner, see
            // `concrete_member_class_pin`.
            const bool member_class = concrete_member_class_pin(*base_p) == pin;
            if ((block_local || tu_local || member_class)
                && !pin->name.empty()) {
                class_d = pin;
                // The pseudo-destructor path below reads the class's
                // own name out of `class_path` (`~S` and `S` share a
                // `by_name` bucket), so fill it in even though this
                // path did no lookup.
                class_path.push_back(pin->name);
            }
        }
    }
    // #3162 — identity beats the name for a NAMESPACE-scope class too,
    // when the name means another entity at the call site: `f` is looked
    // up in the class of the object expression ([class.member.lookup]/1,
    // [basic.lookup.qual]), and the receiver's type node is the object's
    // DECLARED type, whose NameRef the resolver pinned where the
    // declaration was written. Looked up again from the call site, `S`
    // in `gobj.f()` inside `namespace n { struct S; }` is `n::S` (and
    // `q::qobj.f()` from the global namespace reaches `::S`), so the
    // shadowing class's member was called. The pin wins only when it is
    // a non-template namespace-scope class with a member scope and the
    // use-site hit is a declaration of another scope — a different
    // entity by construction, as #3161's `infer_type` arm rules
    // (deduce_expressions.cpp); a redeclaration, a template, a qualifier written at
    // the call (`obj.B::f()`) and a use-site miss keep the lookup below.
    if (!class_d && !method_qualifier && base_p->kind == NodeKind::NameRef) {
        const Declaration* pin = base_p->resolved_decl;
        if (pin && pin->kind == DeclKind::Type && !pin->is_template
            && !pin->is_dependent && !pin->name.empty()
            && scope_pred::is_class(pin->introduced_scope)
            && pin->owning_scope
            && (pin->owning_scope->kind == ScopeKind::Namespace
                || pin->owning_scope->kind == ScopeKind::Global)) {
            LookupRequest use_req;
            use_req.path = {base_p->text};
            use_req.from_scope = scope;
            use_req.kind = LookupKind::Ordinary;
            use_req.tu = base_p->tu_index;
            const LookupResult use_res = lookup(st, use_req);
            bool other_entity = false;
            if (use_res.found_any() && !use_res.is_ambiguous) {
                for (const Declaration* d : use_res.candidates) {
                    if (d && d->owning_scope != pin->owning_scope) {
                        other_entity = true;
                        break;
                    }
                }
            }
            if (other_entity) {
                class_d = pin;
                class_path.push_back(pin->name);
            }
        }
    }
    // #3164 — the qualifier names the receiver's own class (above).
    if (member_qualified_class) {
        class_d = member_qualified_class;
        class_path.clear();
        class_path.push_back(member_qualified_class->name);
    }
    bool nested_template_receiver = has_nested_template_head(*base_p);
    // The receiver's class is an instance that identity gave: its scope is the member scope to read, and
    // no name has to be spelled for it (`Outer<double>::Inner<int> x;` inside a namespace is filed with it).
    bool member_template_instance_receiver = false;
    // A qualified receiver may cross a template instance, e.g.
    // O<long>::NN. The shared type resolver walks that instance's
    // scope; a name-only path cannot represent this qualifier.
    if (!class_d && (base_p->kind == NodeKind::QualifiedName
                     || nested_template_receiver)) {
        const Declaration* nested = class_decl_for_type(*base_p, st, scope, &registry);
        if (nested && scope_pred::is_class(nested->introduced_scope)
            && !nested->is_template && !nested->is_dependent) {
            class_d = nested;
            class_path.push_back(nested->name);
            member_template_instance_receiver = true;
        }
    }
    // #2734 — identity beats the name for a MEMBER class template too.
    // `It<false> begin();` inside `struct TV` names `TV::It<false>`
    // ([temp.names]/1), and `auto it = v.begin();` deduces that return
    // type as written: a bare `It<false>` whose head the resolver
    // pinned at `TV::It` where it was written. From the use site the
    // by-name lookup below cannot see `It` at all (it is a member of
    // TV), and the CB-106 scope-walk spelling `It<false>` lacks the
    // owner the instance is filed under (`TV::It<false>`), so the
    // call `it.get()` was never pinned and `auto x = it.get()` stayed
    // untyped. The pinned primary knows its owning class; the shared
    // type resolver reads the instance from that owner's bucket.
    if (!class_d && base_p->kind == NodeKind::TemplateId
        && !base_p->children.empty() && base_p->children[0]) {
        const Declaration* primary =
            class_template_primary(*base_p->children[0]);
        // A template of a namespace alike: `auto o = std::make_optional(1);` has the type
        // `optional<int>`, a name that means nothing where `o.value_or(2)` is written.
        const Scope* const of = primary ? primary->owning_scope : nullptr;
        if (of && (scope_pred::is_class(of) || of->kind == ScopeKind::Namespace || of->kind == ScopeKind::Global)) {
            // The instance BY IDENTITY of `primary` only — never the
            // by-name fallback of `class_decl_for_type`, which can hand
            // back a same-named class of another owner (a namespace
            // `It` beside `TV::It`) and pin the wrong member.
            const Declaration* inst =
                class_template_instance_decl(*base_p, primary);
            // `subrange<int*>` with the default argument `kind K = kind_of<I, S>::value`.
            if (!inst) inst = class_instance_with_default_values(*base_p, st, registry);
            if (inst && scope_pred::is_class(inst->introduced_scope)
                && !inst->is_template && !inst->is_dependent) {
                class_d = inst;
                class_path.push_back(inst->name);
                member_template_instance_receiver = true;
            }
        }
    }
    // Names inside an alias's target are written in the ALIAS'S OWN
    // scope (`using string = basic_string<...>` spells a bare
    // `basic_string` only resolvable from inside std) — after the
    // first hop, look up from there instead of the callsite.
    Scope* lookup_from = scope;
    // ONE alias hop, shared by the pinned first hop below and the
    // by-name loop: retarget `base_p` at the alias's target and continue
    // the lookup from the alias's own scope. False when `d` has no alias
    // node (the callers then stop, as before).
    std::vector<NodePtr> alias_types;
    auto hop_alias = [&](const Declaration& d) -> bool {
        if (!d.ast_node) return false;
        const Node* tgt = ast_helpers::alias_target_of(*d.ast_node);
        if (!tgt) return false;
        base_p = &strip_cv_ref(*tgt);
        if (d.owning_scope) lookup_from = const_cast<Scope*>(d.owning_scope);
        // `using string = basic_string<char>;` with an alias template of that name in std::pmr is a
        // `std::basic_string` with an allocator of its own.
        NodePtr hold;
        const Node& reduced = strip_cv_ref(reduced_alias_with_arguments(*base_p, st, hold));
        if (hold) alias_types.push_back(std::move(hold)), base_p = &reduced;
        return true;
    };
    // w41 — identity beats the name for an ALIAS receiver type too. A
    // pinned alias NameRef means the alias it was pinned to where it
    // was WRITTEN; the receiver's type node can be a copy carried to a
    // scope where the same text names something else. `auto t =
    // Clk::now();` deduces `now`'s declared return type, the
    // class-scope alias `Clk::time_point` spelled bare, and after
    // `using namespace ch;` the by-name lookup below found the class
    // TEMPLATE `ch::time_point` instead: `t.since()` pinned the
    // PRIMARY's member, whose return type is the dependent `Dur`, so
    // `auto d = t.since()` stayed untyped (std::chrono's
    // `system_clock::now().time_since_epoch()`). Take the hop from the
    // pin — the same retarget the loop performs for an alias it found by
    // name — and let the loop continue from the alias's own scope; a
    // target can be such a copy again (`using reference = Rf;` in a class
    // template, with an alias of its user for `Rf`). A Type pin is left to
    // the by-name lookup (#1367's note: it also reaches a template
    // INSTANCE's grafted scope).
    const auto follow_pinned_aliases = [&] {
        for (int hop = 0; hop < 8; ++hop) {
            const Declaration* pin = alias_pin(*base_p);
            if (!pin || (hop > 0 && !means_one_type(*base_p)) || !hop_alias(*pin)) return;
        }
    };
    if (!class_d) follow_pinned_aliases();
    for (int hop = 0; !class_d && hop < 4; ++hop) {
        if (has_nested_template_head(*base_p) || !alias_types.empty()) {
            const Declaration* nested = class_decl_for_type(*base_p, st, lookup_from, &registry);
            if (nested && !nested->is_template && !nested->is_dependent
                && scope_pred::is_class(nested->introduced_scope)) {
                class_d = nested;
                class_path = {nested->name};
                nested_template_receiver = true;
                member_template_instance_receiver = true;
                break;
            }
        }

        class_path.clear();
        if (base_p->kind == NodeKind::NameRef
            || base_p->kind == NodeKind::QualifiedName) {
            collect_path(*base_p);
        } else if (base_p->kind == NodeKind::TemplateId
                   && !base_p->children.empty()
                   && base_p->children[0]) {
            collect_path(*base_p->children[0]);
        }
        if (class_path.empty()) return;

        LookupRequest class_req;
        class_req.path = class_path;
        class_req.from_scope = lookup_from;
        class_req.kind = LookupKind::Ordinary;
        // #1325 — WHICH TU is asking. Same datum, same reason as
        // #1312's `req.tu` in the lowerer's alias chase and
        // `bind_lookup_request_from_node`'s pin: the unnamed
        // namespaces of every TU of a `--program` build share ONE
        // Scope (#763/#798), so two TUs that both write
        // `namespace { using L = <TU-local class>; }` put both `L`s
        // in one `find_direct` bucket, and with `req.tu` left at 0
        // #798's TU-local filter stands down and the bucket answers
        // with whichever registered FIRST. The receiver's own TYPE
        // node carries the right answer (the field type of a class
        // -template instance is a COPY of the template ARGUMENT
        // written at the use site, so it keeps the USE site's TU —
        // not the pattern's, which is what the `f` NameRef beside it
        // carries). #1136's identity-beats-name arm above already
        // covers the case where that node names the class DIRECTLY;
        // an ALIAS in between has no `introduced_scope`, so it falls
        // through to this by-name lookup, which is the one that has
        // to be filtered. `decl_visible_in_tu` stands down whenever
        // either side is 0, so single-TU runs are byte-identical.
        class_req.tu = base_p->tu_index;
        LookupResult class_res = lookup(st, class_req);
        if (!class_res.found_any()) {
            // `auto t = q::make();` has the type that `make` returns, `S` or
            // `O<long>` as it is written there: here the name finds nothing, and
            // means what it was bound to.
            const Node* const head = base_p->kind == NodeKind::TemplateId ? base_p->children[0].get() : base_p;
            const Declaration* const bound = head->kind == NodeKind::NameRef ? head->resolved_decl : nullptr;
            if (!bound || bound->kind != DeclKind::Type || bound->is_dependent || !bound->introduced_scope) return;
            class_d = bound;
            break;
        }
        if (class_res.is_ambiguous) return;
        // Pick the first DeclKind::Type candidate. cpplet's `lookup`
        // surfaces both the canonical Declaration and a "bare-name
        // alias" pointing at the same underlying template — accepting
        // the first Type-kind hit lets local class templates `V`
        // (which surface as size=2) resolve the same way as
        // namespace-qualified ones (`std::vector`, size=1).
        class_d = nullptr;
        for (const Declaration* d : class_res.candidates) {
            if (d && d->kind == DeclKind::Type) { class_d = d; break; }
        }
        if (!class_d) return;
        class_d = template_id_identity(*base_p, class_d);
        if (class_d->introduced_scope) break;
        // Alias decl — retarget `base_p` and go around. Only NameRef
        // receivers stay NameRef-shaped here; a TemplateId target
        // also feeds the CB-106 instance lookup below.
        if (!hop_alias(*class_d)) return;
        follow_pinned_aliases();
        class_d = nullptr;
    }
    if (!class_d || !class_d->introduced_scope) return;
    const Node& base = *base_p;
    // For class templates, `introduced_scope` is the TemplateParams
    // wrapper — the actual member scope is the Class child. Mirror
    // the walk in `infer_type` / `deduce_expressions.cpp`.
    const Scope* class_scope = class_d->introduced_scope;
    if (class_scope->kind != ScopeKind::Class) {
        for (const Scope* c : class_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                class_scope = c;
                break;
            }
        }
    }
    // For a class-template receiver (`V<int> v; v.method(...)`), the
    // primary V's class scope still holds member templates with
    // dependent param types (e.g. `template<class... Args> emplace(T*
    // pos, Args&&...)` — T is V's outer param, unsubstituted in the
    // primary's body). The V<int> instance has the same member
    // template with T substituted to int. Look up the receiver's
    // canonical instance in the registry and use its class scope
    // when the receiver is a TemplateId; that way the picker sees
    // candidates whose param types (`int*`) match the call arg
    // shape directly without needing outer-T plumbing through
    // deduce_pattern. CB-106.
    // #1931 — a template-id receiver whose INSTANCE scope was not found
    // is read through the primary's scope below; a partial or explicit
    // specialization may declare other members, so that scope does not
    // prove which member names the receiver class has.
    bool receiver_class_proven = true;
    // #2387: lookup of the head can find an inherited injected class
    // name (A<int> inside D : A<int>). Written template arguments still
    // select their own specialization, e.g. A<char>, even when that
    // lookup result is already a concrete class.
    // #2734: a member-template receiver resolved by identity above is
    // already the instance; its scope IS the member scope to read.
    if (base.kind == NodeKind::TemplateId
        && !member_template_instance_receiver) {
        receiver_class_proven = false;
        std::string instance_canon;
        // #1049 A5/A7 — CHECK the speller's verdict. A failed spell
        // leaves the partially-appended text behind (`tuple<`,
        // `function<R(`); probing the registry with it can only ever
        // MISS (a filed key always closes its `>`), but it charged a
        // map lookup and reported a bogus `asked=` under
        // CPPLET_DBG_KEYS. Same at the three sites below.
        const Instance* inst = find_receiver_tid_instance(
            st, registry, base, "scope-walk (member-call receiver)",
            &instance_canon);
        static const bool dbg_pick = std::getenv("CPPLET_DBG_PICK") != nullptr;
        if (dbg_pick) {
            std::fprintf(stderr, "[member-call] receiver tid canon=%s inst=%p method=%s\n",
                         instance_canon.c_str(), (const void*)inst,
                         std::string(method_name_node->text).c_str());
        }
        if (const Scope* inst_scope = instance_class_scope(inst)) {
            class_scope = inst_scope;
            receiver_class_proven = true;
        } else if (!inst && base.children.size() >= 2 && base.children[1]
                   && !tree_has_dependent_name_ref(*base.children[1])) {
            // #772 — the receiver names a CONCRETE instance that the
            // registry does not hold YET (`auto r = mk(1, 5)` where
            // `mk`'s body spells `iota_view<W, B>(w, b)`: the instance
            // is born when that body is instantiated, one round after
            // this call site is first visited). Falling through pinned
            // `r.end()` to the PRIMARY's `end` — a method whose return
            // type is the dependent `iterator` / an `auto` over the
            // primary's `if constexpr` — and pins are sticky, so no
            // later round ever re-targeted it: `auto e = r.end()`
            // stayed untyped and `*e` dereferenced garbage. Leave the
            // site unpinned instead; the chain's next resolve round,
            // after `instantiate_all`, finds the instance above.
            return;
        }
    }

    // For a pseudo-destructor call, the receiver-class name is what
    // the dtor and ctor share — same `by_name` bucket. Use the
    // class name itself when the marker is set; otherwise the
    // method NameRef's text.
    // #2967 — a conversion-function-id is looked up by the TYPE it
    // names: `d.operator BSV<char>()` reaches `operator SV()` filed
    // under its own spelling (`using SV = BSV<char>`).
    std::string_view lookup_name = is_dtor_call
        ? class_path.back()
        : conversion_function_member_key(class_scope, *method_name_node,
                                         st.target_info());
    if (receiver_class_out && receiver_class_proven) {
        *receiver_class_out = class_scope;
    }
    // w10 (#1791 #1788) — the receiver class's OWN set by the one
    // producer unqualified lookup uses (lookup.h `class_own_member_set`),
    // not the raw bucket: own declarations ahead of using-introduced
    // functions ([namespace.udecl]/15) and a class-template base's
    // using-declared functions as the base INSTANCE's overload set.
    // Read raw, the bucket held `using Base<T>::f`'s PRIMARY entries
    // only, so `d.f(7)` pinned the primary's `f(int)` — no method of
    // the instance — and the IR bound the derived `f(double)`.
    std::vector<Declaration*> own_set;
    class_own_member_set(class_scope, lookup_name, own_set);
    if (!is_dtor_call) {
        note_undecided_using(class_scope, lookup_name, *method_name_node, st.target_info());
    }
    // [class.member.lookup]/5 — the class declares nothing of that
    // name: the set is the bases' merged set, by the SAME walk
    // unqualified lookup runs (collect_from_bases, whose declaring
    // base contributes ITS own set through the producer above — so
    // `r.f(7)` on `R2<int> : D<int>` sees D's `using Base<T>::f`
    // unhiding `Base<int>::f(int)`). An ambiguous merge is left
    // unpinned: the IR's member lookup reports it. Never for a
    // destructor call — a base's destructor is not the receiver's.
    if (own_set.empty() && !is_dtor_call && class_scope->owning_decl
        && !class_scope->owning_decl->bases.empty()) {
        bool base_ambiguous = false;
        collect_class_base_members(class_scope->owning_decl, lookup_name,
                                   own_set, base_ambiguous);
        if (base_ambiguous) return;
        // [class.member.lookup] finds ONE declaration set, but calling a
        // non-static member through it also needs an unambiguous
        // derived-to-base conversion of the object ([P5c], #528: `D :
        // L, R` over `L, R : H`, `d.f()`). The Declaration graph does
        // not record which base edges are virtual, so a candidate
        // whose class is reached along more than one path is left
        // unpinned — the IR's member lookup, which counts subobjects,
        // decides it as before.
        std::function<int(const Declaration*, const Declaration*, int)>
            paths = [&](const Declaration* from, const Declaration* to,
                        int depth) -> int {
            if (!from || depth > 64) return 0;
            if (from == to) return 1;
            int n = 0;
            for (const Declaration* b : from->bases) {
                n += paths(b, to, depth + 1);
                if (n > 1) return n;
            }
            return n;
        };
        for (const Declaration* d : own_set) {
            const Declaration* owner =
                (d && d->owning_scope) ? d->owning_scope->owning_decl
                                       : nullptr;
            if (owner && paths(class_scope->owning_decl, owner, 0) > 1) {
                return;
            }
        }
    }
    const std::vector<Declaration*>* hit = &own_set;
    if (hit->empty()) return;
    if (names_functions_only_out) {
        LookupResult members;
        members.candidates.assign(hit->begin(), hit->end());
        *names_functions_only_out = is_dtor_call || members.is_function_only();
        return;
    }
    std::vector<const Declaration*> member_fns =
        member_call_candidates(*hit, is_dtor_call);
    // CB-214 step 2: field-as-callable. `parent_->fun_(arg)` where
    // `fun_` is a class-typed Field on the receiver (the lambda
    // stored inside `transform_view`). When the lookup found a
    // Variable (Field) but no Function, re-target the call through
    // that Variable's class type's `operator()`. The callable-object
    // dispatch of `resolve_callee` on the MemberAccess-callee path,
    // through the same collector (`collect_call_operators_of_type`)
    // since #2737. Source: every range-adaptor view's iterator
    // dereference shape.
    bool went_field_callable_object = false;
    // #2737 — the field's object type, as the shared collector and the
    // outer-instance helper both read it (`decltype(l) f;` resolved to
    // the closure / class type it denotes; `field_decltype_keep` owns
    // that node for the rest of the call).
    const Node* field_callable_type = nullptr;
    const Scope* field_callable_from = nullptr;
    NodePtr field_decltype_keep;
    if (member_fns.empty() && !is_dtor_call) {
        for (const Declaration* d : *hit) {
            if (d->kind != DeclKind::Variable) continue;
            // Peel the Field's type slot to the class TID/NameRef.
            const Node* t = nullptr;
            if (d->synthesized_type) t = d->synthesized_type.get();
            else if (d->ast_node
                     && (d->ast_node->kind == NodeKind::FieldDecl
                          || d->ast_node->kind == NodeKind::VarDecl)
                     && !d->ast_node->children.empty()) {
                t = d->ast_node->children[0].get();
            }
            while (t && (t->kind == NodeKind::ReferenceType
                          || t->kind == NodeKind::QualifiedType)
                   && !t->children.empty()) {
                t = t->children[0].get();
            }
            const Scope* from = d->owning_scope ? d->owning_scope : scope;
            // #2737 — a field declared `decltype(l) f;` (the way a
            // closure type is named outside a template) carries no
            // class name to look up: ask the decltype for the type it
            // denotes, from the field's own scope, as the variable
            // `decltype` arm of `infer_type` does (#2031).
            NodePtr decltype_type;
            if (t && t->kind == NodeKind::DecltypeExpr
                && !tree_has_dependent_name_ref(*t)) {
                decltype_type = infer_decltype_type(*t, st, from, &registry);
                t = decltype_type.get();
            }
            if (!t) continue;
            // #2737 — [over.call.object]/1 asks only for the class type
            // of the object: collect its `operator()` set with the ONE
            // collector a named object's call uses (#1052) — for a
            // class-template instance (`W<int> f;`) that is the FILED
            // instance's member scope, so the pick's template_decl is the
            // instance member a named `W<int> w; w(41L)` also deduces
            // from, and both reach one specialisation (one key, one body).
            if (collect_call_operators_of_type(st, t, from, &registry,
                                               member_fns)) {
                went_field_callable_object = true;
                field_callable_type = t;
                field_callable_from = from;
                field_decltype_keep = std::move(decltype_type);
                break;
            }
        }
    }
    if (member_fns.empty()) return;

    std::vector<const Node*> args_v;
    if (args.kind == NodeKind::ArgList) {
        args_v.reserve(args.children.size());
        for (const auto& c : args.children) args_v.push_back(c.get());
    }
    // pick_best handles both concrete and template Declarations,
    // routing template candidates through `rank_template_candidate`
    // for argument-driven deduction. The instantiator side
    // (`materialise_pick`) then materialises the concrete instance
    // and threads `owning_class` through so the method's body sees
    // `this` in lower_call_expr.
    // pick_best handles both concrete and template Declarations,
    // routing template candidates through `rank_template_candidate`
    // for argument-driven deduction. The instantiator side
    // (`materialise_pick`) then materialises the concrete instance
    // and threads `owning_class` through so the method's body sees
    // `this` in lower_call_expr.
    if (member_fns.empty()) return;
    // Ref-qualified overload narrowing (CB-162): for the
    // `optional`/`expected` monadic-op set (`foo() & / const& / && /
    // const&&`) keep only the candidate matching the receiver's value
    // category and const-ness, so the single-pick instantiation path
    // materialises the right template overload (the IR-layer
    // `find_method` applies the same rule among collected instances).
    //
    // #2043 — superseded for the member's OWN call by the implicit
    // object parameter, ranked as the first argument inside
    // `pick_best` (`object_param_rank`): a const receiver makes a
    // non-const member NOT VIABLE, a const member on a non-const
    // receiver is viable but worse only where the argument
    // conversions tie, a static member is untouched by the receiver.
    // The field-as-callable re-target keeps the narrowing: there the
    // object is the FIELD, whose `mutable`-ness this does not model.
    // A receiver whose cv is not known keeps the narrowing too (see
    // `RecvCv`: an unknown cv never pins a member by a guess).
    ObjectArg object;
    const bool object_known = !went_field_callable_object
        && member_object_arg(member_access, scope, object, &st);
    if (!object_known) {
        narrow_ref_qualified_members(member_fns, member_access, &st, scope);
    }
    const std::size_t verdicts_before = g_unviable_calls.size();
    PickProbe member_probe;
    PickResult pick = pick_best(member_fns, args_v, st, scope,
                                 member_explicit_targs, nullptr,
                                 &member_probe,
                                 object_known ? &object : nullptr);
    if (!pick.concrete && !pick.template_decl) {
        note_nondeduced_braced_call(method, args_v, member_probe);
        note_excess_explicit_args(method, member_fns,
                                  member_explicit_targs, member_probe,
                                  args_v.size(), /*member_call=*/true, st.target_info());
    }
    // #2218: preserve a proven refusal in instance trees as well. The
    // lowerer owns reachability for eagerly instantiated unused bodies.
    if (object_known && object.is_volatile && !pick.concrete && !pick.template_decl) {
        bool all_refused = true;
        for (const Declaration* d : member_fns) {
            if (!d || object_param_rank(*d, object) != kRankIncompat) {
                all_refused = false;
                break;
            }
        }
        member_access.volatile_receiver_unviable = all_refused;
    }
    // #2043 — the one verdict the object parameter PROVES on its own:
    // every candidate is a non-static member the receiver cannot bind
    // (a non-const member on a const object, `&` on an rvalue, `&&` on
    // an lvalue). Recorded like #1394's refusals, drained only after
    // the resolve fixpoint converged, never in an uninstantiated body.
    if (object_known && !pick.concrete && !pick.template_decl
        && unviable_verdict_wanted() && g_template_body_depth == 0
        && !g_requirement_depth && !g_verdict_mute_depth) {
        bool all_refused = true;
        for (const Declaration* d : member_fns) {
            if (!d || object_param_rank(*d, object) != kRankIncompat) {
                all_refused = false;
                break;
            }
        }
        if (all_refused) {
            UnviableCall rec;
            rec.loc.line =
                static_cast<std::uint32_t>(method.start_loc.line);
            rec.loc.column =
                static_cast<std::uint32_t>(method.start_loc.column);
            rec.message = "no viable member function '"
                + std::string(method_name_node->text) + "': the object is "
                + (object.is_const ? "const" : "non-const")
                + (object.is_volatile ? " volatile" : "")
                + (object.is_rvalue ? " (an rvalue)" : " (an lvalue)")
                + " and no candidate's implicit object parameter binds it";
            record_or_stamp_unviable(method, method, std::move(rec.message));
        } else if (member_probe.ambiguous) {
            // #2043 r2 — the receiver's cv AND value category are KNOWN
            // and the ranker PROVED two candidates' conversion vectors
            // (object argument first) cross: [over.match.best]/2 says
            // ill-formed. Without this the call stays unpinned and the
            // IR's `find_method` → `pick_by_const` picks by constness
            // SILENTLY. An unknown receiver keeps that old path.
            UnviableCall rec;
            rec.loc.line =
                static_cast<std::uint32_t>(method.start_loc.line);
            rec.loc.column =
                static_cast<std::uint32_t>(method.start_loc.column);
            rec.message = "call to member function '"
                + std::string(method_name_node->text)
                + "' is ambiguous (the implicit object argument and the "
                  "arguments rank no candidate best)";
            record_or_stamp_unviable(method, method, std::move(rec.message));
        }
    }
    // refbind S4 — every candidate refused, each for a PROVEN reason:
    // its implicit object parameter cannot bind the object, or an
    // argument cannot bind its parameter. The set must be exactly the
    // class's functions of that name (no data member or field-as-
    // callable in it). An all-object refusal at the TU root is #2043's
    // verdict above, reported once.
    if (object_known && !pick.concrete && !pick.template_decl
        && !member_probe.ambiguous
        && std::all_of(hit->begin(), hit->end(),
                       [](const Declaration* d) {
                           return d && d->kind == DeclKind::Function;
                       })
        && !class_using_set_undecided(class_scope, lookup_name)) {
        bool all_object_refused = true;
        for (const Declaration* d : member_fns) {
            if (!d || object_param_rank(*d, object) != kRankIncompat) {
                all_object_refused = false;
                break;
            }
        }
        if (!(all_object_refused && g_record_unviable)) {
            note_ranker_refusal(method, [&] {
                note_unviable_member_call(method, method_name_node->text,
                                          member_fns, args_v, member_probe,
                                          object, st, scope);
            });
        }
    }
    // Member-template-of-class-template path: if the receiver is a
    // class-template instance (`v.eb(3, 4)` where `v: V<int>`) and
    // the picker landed on the inner method template, find the
    // substituted spec instance Declaration for the receiver type
    // and pass it through to `materialise_pick`. That lets the
    // instantiator:
    //   * augment the mapping with the outer template's params
    //     (`T → int`) so field references in the body lower
    //     correctly,
    //   * use the substituted class name as canonical prefix
    //     (`V<int>::eb<int, int>`, not `V::eb<int, int>`), so
    //     downstream resolution unambiguously identifies the
    //     owning class instance,
    //   * register the new method instance in the substituted
    //     class's scope so `collect_functions` can pick up
    //     `owning_class` for the `this` parameter.
    //
    // #2737 — a field-as-callable pick is a member of the FIELD's
    // class, not of the receiver's ([over.call.object]/1: `h.f(41L)`
    // calls `h.f.operator()(41L)`). The receiver's instance (`H<G>`
    // for `h`) is the wrong outer: binding the field's template
    // `operator()` into it filed a decoy `H<G>::operator()<long>` and
    // left the call unpinned. The outer is the instance the FIELD's
    // type names (`W<int>` for a `W<int> f;`), the one
    // `call_operator_for_object_call` uses for a named object — null
    // for a non-template class or a closure.
    const Declaration* outer_class_inst = nullptr;
    if (went_field_callable_object) {
        if (pick.template_decl && field_callable_type) {
            outer_class_inst = outer_class_instance_of_type(
                st, registry, field_callable_type, field_callable_from);
        }
    } else if (nested_template_receiver && class_scope
               && class_scope->owning_decl
               && !class_scope->owning_decl->is_template) {
        outer_class_inst = class_scope->owning_decl;
    }
    if (!outer_class_inst && !went_field_callable_object
        && pick.template_decl && base.kind == NodeKind::TemplateId) {
        // Spell the receiver type's canonical name and look it up
        // in the registry. cpplet's canonical naming strips the
        // namespace prefix (`vector<int, allocator<int>>`, not
        // `std::vector<...>`), so we also try a bare-name fallback:
        // peel any leading `ns::` prefix off the head NameRef when
        // the qualified spelling misses.
        std::string outer_canon;
        const bool spelled = spell_tid_canonical(base, outer_canon, st.target_info());
        if (!spelled) keydbg::note_unspellable(outer_canon, "member-template outer");
        keydbg::Context kctx(&base, &st, "scope-walk (member-template outer)");
        const Instance* spec = nullptr;
        if (spelled && !outer_canon.empty()) {
            spec = registry.find(outer_canon);
        }
        if (!spec) {
            // Same defaults-completed retry as the callable-object
            // path (searcher/#125 root cause).
            std::string filled;
            if (spell_tid_canonical_fill_defaults(base, filled, st.target_info())) {
                spec = registry.find(filled);
            }
        }
        if (!spec && !base.children.empty() && base.children[0]
            && base.children[0]->kind == NodeKind::QualifiedName
            && !base.children[0]->children.empty()
            && base.children[0]->children.back()) {
            // Retry with just the leaf name as the TemplateId head.
            // Synthesize a stack-local TemplateId(NameRef leaf, args)
            // and spell that.
            Node bare;
            bare.kind = NodeKind::TemplateId;
            Node leaf;
            leaf.kind = NodeKind::NameRef;
            leaf.text = base.children[0]->children.back()->text;
            bare.children.push_back(NodePtr{}); // placeholder
            // We can't move-from leaf into NodePtr easily here;
            // build via a small helper.
            auto leaf_ptr = std::make_unique<Node>();
            leaf_ptr->kind = NodeKind::NameRef;
            leaf_ptr->text = base.children[0]->children.back()->text;
            bare.children[0] = std::move(leaf_ptr);
            if (base.children.size() >= 2 && base.children[1]) {
                bare.children.push_back(deep_copy(*base.children[1]));
            }
            std::string bare_canon;
            if (spell_tid_canonical(bare, bare_canon, st.target_info())
                && !bare_canon.empty()) {
                spec = registry.find(bare_canon);
            }
        }
        if (spec && spec->decl && spec->decl->is_specialization) {
            outer_class_inst = spec->decl;
        }
    }
    const Declaration* picked = outer_class_inst
        ? materialise_pick_with_outer(pick, outer_class_inst,
                                       st, registry, diagnostics, scope)
        : materialise_pick(pick, st, registry, diagnostics, scope);
    if (picked) {
        // For the CB-138 TemplateId-method shape, pin on both the
        // outer TemplateId (so binding-pass picks it up via
        // `member_access.children[1]->resolved_decl`) and the inner
        // NameRef (so lookup paths that drill into the TemplateId
        // head see the same target).
        method.resolved_decl = picked;
        method.is_field_callable_pin = went_field_callable_object;
        if (method_name_node != &method) {
            method_name_node->resolved_decl = picked;
            method_name_node->is_field_callable_pin =
                went_field_callable_object;
        }
        request_classes_of_called_member(*picked, st, scope);
        note_sole_candidate_unviable(method, std::string(method_name_node->text),
                                     args_v, member_fns, picked, member_probe,
                                     st, scope);
    } else if (!method.call_proven_unviable
               && g_unviable_calls.size() == verdicts_before
               && !note_constrained_out_call(method,
                                             std::string(method_name_node->text),
                                             args_v, member_probe, st)) {
        note_explicit_template_unviable(method, std::string(method_name_node->text),
                                        args_v, member_fns, member_explicit_targs,
                                        member_probe, st, scope);
    }
}

}  // namespace overload_internal

NodePtr member_operator_call(const Node& at, NodePtr object, std::string_view name, const Node* argument) {
    auto access = std::make_unique<Node>();
    access->kind = NodeKind::MemberAccess;
    access->punct_id = PunctuatorId::Dot;
    auto op = std::make_unique<Node>();
    op->kind = NodeKind::NameRef;
    op->text = name;
    auto call = std::make_unique<Node>();
    call->kind = NodeKind::CallExpr;
    auto args = std::make_unique<Node>();
    args->kind = NodeKind::ArgList;
    for (Node* n : {access.get(), op.get(), call.get(), args.get()}) {
        n->start_loc = at.start_loc;
        n->end_loc = at.end_loc;
        n->tu_index = at.tu_index;
        n->tu_order = at.tu_order;
    }
    if (argument) args->children.push_back(deep_copy(*argument));
    access->children.push_back(std::move(object));
    access->children.push_back(std::move(op));
    call->children.push_back(std::move(access));
    call->children.push_back(std::move(args));
    return call;
}

NodePtr class_arrow_call(const Node& at, NodePtr object) {
    return member_operator_call(at, std::move(object), "operator->", nullptr);
}

// The class in which the call `x.m(args)`, `p->m(args)`, `x.Base::m(args)` looks for `m`, and what it finds.
struct CalledMember {
    ast_helpers::MemberFunctionName method;
    NodePtr type, named;            // they own `core`
    const Node* core = nullptr;     // the class as a type; null: it is not known
    ClassMembers members;
    bool overloaded_arrow = false;
};

static CalledMember called_member(const Node& access, SymbolTable& st, const Scope* scope) {
    CalledMember out;
    if (access.kind != NodeKind::MemberAccess || access.is_destructor_name || access.children.size() != 2
        || !access.children[0] || !access.children[1]) return out;
    out.method = ast_helpers::member_function_name(*access.children[1]);
    if (!out.method.leaf || out.method.leaf->kind != NodeKind::NameRef) return out;
    const InstanceRegistry* const registry = st.instance_registry();
    out.type = infer_operand_type(*access.children[0], st, scope, registry);
    if (!out.type) return out;
    const Node* core = &strip_cv_ref(*out.type);
    if (access.punct_id == PunctuatorId::Arrow) {
        const Node* const pointer = ast_helpers::peel_cv(peel_type_alias_chain(core, st, scope, registry));
        out.overloaded_arrow = pointer && pointer->kind != NodeKind::PointerType;
        if (out.overloaded_arrow) {
            NodePtr reached = arrow_pointer_type(*access.children[0], st, scope);
            if (!reached) return out;
            out.type = std::move(reached);
            core = out.type.get();
        } else {
            core = pointer;
        }
        if (!core || core->children.empty() || !core->children[0]) return out;
        core = &strip_cv_ref(*core->children[0]);
    }
    out.named = ast_helpers::member_function_qualifier(out.method);   // `x.Base::m()`
    if (out.named) core = out.named.get();
    if ((core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
         && core->kind != NodeKind::TemplateId) || tree_has_dependent_name_ref(*core)) return out;
    const Declaration* const cls = class_decl_for_type(*core, st, scope, registry);
    if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope) return out;
    out.members = class_member_lookup(*cls, *out.method.leaf, st);
    out.core = core;
    return out;
}

// Some functions `m` of `x.m(args)` have an explicit object parameter and some do not: is the best one of the
// first kind? It is called `S::m(x, args)` then, which has an argument more than the others may take.
static bool best_member_takes_the_object(const Node& call, SymbolTable& st, const Scope* scope) {
    MemberCallSet m;
    if (!read_member_call_set(call, st, scope, m) || m.written || m.with_object.empty()) return false;
    std::vector<CallCandidate> functions;
    for (const Declaration* d : m.raw) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) return false;
        const bool of_object = !ast_helpers::has_explicit_object_parameter(*d->ast_node);
        if (of_object && (d->is_static_member || param_list_has_pack(*d) || decl_has_c_ellipsis(*d)
                          || param_count(*d) >= static_cast<int>(m.with_object.size()))) return false;
        functions.push_back({d, of_object});
    }
    const auto refused = [&](const CallCandidate& c) {
        const std::vector<const Node*>& args = c.of_object ? m.args : m.with_object;
        const std::vector<NodePtr>& types = c.of_object ? m.arg_types : m.with_object_types;
        return !args.empty() && (deduction_provably_fails(st, *c.decl, args, types, scope, !c.of_object)
                                 || candidate_refused_by_proof(st, c.decl, args, types, {c.decl}, scope, !c.of_object));
    };
    RankedCandidates ranked;
    candidates_tie(st, functions, nullptr, m.with_object, m.with_object_types, scope, refused, nullptr, nullptr, &ranked);
    return ranked.best != SIZE_MAX && !ranked.viable[ranked.best].of_object;
}

// `X::m`, `X::m<A>` for the member `method` of the class `core`, in the place of `access`.
static NodePtr named_member(const Node& access, const Node& core, const ast_helpers::MemberFunctionName& method) {
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = access.start_loc;
        n->end_loc = access.end_loc;
        n->tu_index = access.tu_index;
        n->tu_order = access.tu_order;
        return n;
    };
    NodePtr name = node(NodeKind::QualifiedName);
    if (core.kind == NodeKind::QualifiedName) {
        for (const NodePtr& c : core.children) name->children.push_back(c ? deep_copy(*c) : nullptr);
        name->is_global_qualified = core.is_global_qualified;
        // The parts of `ns::X` are looked up again; the class is the one that was found.
        if (name->children.back() && !name->children.back()->resolved_decl)
            name->children.back()->resolved_decl = core.resolved_decl;
    } else {
        name->children.push_back(deep_copy(core));
    }
    name->children.push_back(deep_copy(*method.leaf));
    name->children.back()->resolved_decl = nullptr;
    if (!method.template_id) return name;
    NodePtr id = node(NodeKind::TemplateId);
    id->children.push_back(std::move(name));
    id->children.push_back(deep_copy(*ast_helpers::child_at(*method.template_id, 1)));
    return id;
}

NodePtr explicit_object_call(const Node& call, SymbolTable& st, const Scope* scope) {
    const bool subscript = call.kind == NodeKind::SubscriptExpr;
    if (!st.has_explicit_object_functions() || (call.kind != NodeKind::CallExpr && !subscript)
        || call.children.size() != 2 || !call.children[0] || !call.children[1]
        || (!subscript && call.children[1]->kind != NodeKind::ArgList)) return nullptr;
    const auto takes_the_object = [](const Declaration* d) {
        return d && d->kind == DeclKind::Function && d->ast_node && d->owning_scope
            && ast_helpers::has_explicit_object_parameter(*d->ast_node);
    };
    const Node* const callee = call.children[0].get();
    // `x(args)` is `x.operator()(args)` ([over.call.object]/1), `x[i]` is `x.operator[](i)` ([over.sub]/1).
    // (`X(args)` with the name of a class makes an object.)
    bool names_an_object = true;
    if (callee->kind == NodeKind::NameRef || callee->kind == NodeKind::QualifiedName || callee->kind == NodeKind::TemplateId) {
        const Declaration* const d = callee->resolved_decl ? callee->resolved_decl
            : callee->kind == NodeKind::QualifiedName && callee->children.back() ? callee->children.back()->resolved_decl : nullptr;
        names_an_object = d && d->kind == DeclKind::Variable;
    }
    // Of `x.m`, where `m` is a member function, the type asked for below is the one it returns.
    const CalledMember member_called = subscript ? CalledMember{} : called_member(*callee, st, scope);
    if (member_called.members.found && !member_called.members.found->empty() && member_called.members.found->front()
        && member_called.members.found->front()->kind == DeclKind::Function) names_an_object = false;
    if (NodePtr type = names_an_object ? infer_operand_type(*callee, st, scope, st.instance_registry()) : nullptr) {
        const Declaration* const cls = tree_has_dependent_name_ref(*type) ? nullptr
            : class_decl_for_type(strip_cv_ref(*type), st, scope, st.instance_registry());
        if (cls && cls->kind == DeclKind::Type && cls->introduced_scope && !cls->is_template) {
            const auto at = [&](NodeKind kind) {
                auto n = std::make_unique<Node>();
                n->kind = kind;
                n->start_loc = call.start_loc;
                n->end_loc = call.end_loc;
                n->tu_index = call.tu_index;
                n->tu_order = call.tu_order;
                return n;
            };
            NodePtr member = at(NodeKind::CallExpr);
            member->children.push_back(at(NodeKind::MemberAccess));
            member->children[0]->punct_id = PunctuatorId::Dot;
            member->children[0]->children.push_back(deep_copy(*callee));
            member->children[0]->children.push_back(at(NodeKind::NameRef));
            member->children[0]->children[1]->text = subscript ? "operator[]" : "operator()";
            if (subscript) {
                member->children.push_back(at(NodeKind::ArgList));
                member->children[1]->children.push_back(deep_copy(*call.children[1]));
            } else {
                member->children.push_back(deep_copy(*call.children[1]));
            }
            return explicit_object_call(*member, st, scope);
        }
    }
    if (subscript) return nullptr;
    // `m(args)` in a member function is `(*this).m(args)` ([over.call.func]/3).
    const Node* const plain = callee->kind == NodeKind::TemplateId ? ast_helpers::child_at(*callee, 0) : callee;
    if (plain && plain->kind == NodeKind::NameRef && !is_global_qualified_name(*callee)) {
        LookupRequest req;
        req.path.push_back(plain->text);
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        const LookupResult found = lookup(st, req);
        if (std::none_of(found.candidates.begin(), found.candidates.end(), takes_the_object)) return nullptr;
        const auto at = [&](NodeKind kind) {
            auto n = std::make_unique<Node>();
            n->kind = kind;
            n->start_loc = callee->start_loc;
            n->end_loc = callee->end_loc;
            n->tu_index = callee->tu_index;
            n->tu_order = callee->tu_order;
            return n;
        };
        NodePtr member = at(NodeKind::CallExpr);
        member->children.push_back(at(NodeKind::MemberAccess));
        member->children[0]->punct_id = PunctuatorId::Arrow;
        member->children[0]->children.push_back(at(NodeKind::ThisExpr));
        member->children[0]->children.push_back(deep_copy(*callee));
        member->children.push_back(deep_copy(*call.children[1]));
        return explicit_object_call(*member, st, scope);
    }
    if (!member_called.core || !member_called.members.found || member_called.members.found->empty()) return nullptr;
    const std::vector<Declaration*>& found = *member_called.members.found;
    if (!std::all_of(found.begin(), found.end(), takes_the_object)
        && (std::none_of(found.begin(), found.end(), takes_the_object) || !best_member_takes_the_object(call, st, scope)))
        return nullptr;
    const Node& access = *callee;
    const Node* const core = member_called.core;
    const auto& method = member_called.method;
    const bool arrow = access.punct_id == PunctuatorId::Arrow;
    const bool overloaded_arrow = member_called.overloaded_arrow;
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = access.start_loc;
        n->end_loc = access.end_loc;
        n->tu_index = access.tu_index;
        n->tu_order = access.tu_order;
        return n;
    };
    NodePtr object = deep_copy(*access.children[0]);
    if (arrow) {
        if (overloaded_arrow) object = class_arrow_call(access, std::move(object));
        NodePtr star = node(NodeKind::UnaryOp);
        star->punct_id = PunctuatorId::Star;
        star->children.push_back(std::move(object));
        object = std::move(star);
    }
    NodePtr name = named_member(access, *core, method);
    NodePtr args = node(NodeKind::ArgList);
    args->children.push_back(std::move(object));
    for (const NodePtr& a : call.children[1]->children) args->children.push_back(a ? deep_copy(*a) : nullptr);
    NodePtr out = node(NodeKind::CallExpr);
    out->start_loc = call.start_loc;
    out->end_loc = call.end_loc;
    out->children.push_back(std::move(name));
    out->children.push_back(std::move(args));
    return out;
}

NodePtr static_function_of_object(const Node& access, SymbolTable& st, const Scope* scope, bool evaluated) {
    if (access.children.size() != 2 || !access.children[1]) return nullptr;
    const Node* const leaf = ast_helpers::member_function_name(*access.children[1]).leaf;
    if (!leaf || !st.functions_of_objects.count(leaf->text)) return nullptr;
    const CalledMember member = called_member(access, st, scope);
    if (!member.core || !member.members.found || member.members.unknown) return nullptr;
    const std::vector<Declaration*>& found = *member.members.found;
    if (std::none_of(found.begin(), found.end(), [](const Declaration* d) { return d && d->is_static_member; })
        || !std::all_of(found.begin(), found.end(), [](const Declaration* d) {
               return d && d->kind == DeclKind::Function && d->ast_node && !ast_helpers::has_explicit_object_parameter(*d->ast_node);
           })) return nullptr;
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = access.start_loc;
        n->end_loc = access.end_loc;
        n->tu_index = access.tu_index;
        n->tu_order = access.tu_order;
        return n;
    };
    NodePtr name = named_member(access, *member.core, member.method);
    if (found.size() == 1 && !member.method.template_id && !found[0]->is_template) name->resolved_decl = found[0];
    const Node* object = access.children[0].get();
    while ((object->kind == NodeKind::ParenExpr || (object->kind == NodeKind::MemberAccess && object->punct_id == PunctuatorId::Dot))
           && !object->children.empty() && object->children[0]) object = object->children[0].get();
    if (!evaluated || (!member.overloaded_arrow && (object->kind == NodeKind::NameRef || object->kind == NodeKind::QualifiedName
                                                    || object->kind == NodeKind::ThisExpr))) return name;
    NodePtr type = node(NodeKind::BuiltinType);
    type->keyword_id = KeywordId::Void;
    type->text = "void";
    NodePtr discarded = node(NodeKind::CastExpr);
    discarded->children.push_back(std::move(type));
    discarded->children.push_back(member.overloaded_arrow ? class_arrow_call(access, deep_copy(*access.children[0])) : deep_copy(*access.children[0]));
    NodePtr both = node(NodeKind::CommaExpr);
    both->children.push_back(std::move(discarded));
    both->children.push_back(std::move(name));
    NodePtr parens = node(NodeKind::ParenExpr);
    parens->children.push_back(std::move(both));
    return parens;
}

// Is child `i` of `n` the callee of a call, in parentheses or not?
static bool is_callee(const Node& n, std::size_t i, bool n_is_callee) {
    return i == 0 && (n.kind == NodeKind::CallExpr || (n.kind == NodeKind::ParenExpr && n_is_callee));
}

static void collect_functions_of_objects(const Node& n, bool callee, bool in_class, SymbolTable& st,
                                         std::unordered_set<std::string_view>& declared, std::unordered_set<std::string_view>& read) {
    if (in_class && n.kind == NodeKind::DeclModifierList && !n.children.empty() && n.children.back()
        && std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Static; })) {
        const Node& f = *n.children.back();
        if ((f.kind == NodeKind::FuncDef || f.kind == NodeKind::FuncDecl) && f.children.size() > 1 && f.children[1]) declared.insert(declared_name_of(*f.children[1], st));
    }
    if (n.kind == NodeKind::LambdaExpr && n.keyword_id == KeywordId::Static) declared.insert("operator()");
    if (n.kind == NodeKind::MemberAccess && !callee && n.children.size() == 2 && n.children[1])
        read.insert(ast_helpers::member_function_name(*n.children[1]).leaf->text);
    for (std::size_t i = 0; i < n.children.size(); ++i)
        if (n.children[i] && !n.children[i]->children.empty())
            collect_functions_of_objects(*n.children[i], is_callee(n, i, callee),
                                         n.kind == NodeKind::ClassBody || (in_class && n.kind == NodeKind::TemplateDecl), st, declared, read);
}

void note_functions_of_objects(const Node& root, SymbolTable& st) {
    std::unordered_set<std::string_view> declared, read;
    collect_functions_of_objects(root, false, false, st, declared, read);
    for (const std::string_view name : read)
        if (declared.count(name)) st.functions_of_objects.insert(name);
}

// A node and those around it; the scope of the innermost with one is asked for the few accesses that need it.
struct NodeChain {
    const Node* node;
    const NodeChain* outer;
};

static const Scope* scope_of(const NodeChain* at, SymbolTable& st) {
    for (; at; at = at->outer)
        if (const Scope* const s = st.scope_for(at->node)) return s;
    return &st.root();
}

static void name_functions_of_objects(Node& n, SymbolTable& st, const NodeChain* outer, bool callee) {
    if (n.kind == NodeKind::TemplateDecl) return;   // its instances are asked
    const NodeChain here{&n, outer};
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        NodePtr& c = n.children[i];
        if (!c || c->children.empty()) continue;
        const bool called = is_callee(n, i, callee);
        name_functions_of_objects(*c, st, &here, called);
        if (c->kind == NodeKind::MemberAccess && !called && c->children.size() == 2 && c->children[1]
            && st.functions_of_objects.count(ast_helpers::member_function_name(*c->children[1]).leaf->text))
            if (NodePtr f = static_function_of_object(*c, st, scope_of(&here, st), n.kind != NodeKind::DecltypeExpr)) c = std::move(f);
    }
}

void name_functions_of_objects(Node& tree, SymbolTable& st) {
    if (!st.functions_of_objects.empty()) name_functions_of_objects(tree, st, nullptr, false);
}

NodePtr arrow_pointer_type(const Node& object, SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    NodePtr call;
    for (int hop = 0; hop < 16; ++hop) {
        const NodePtr type = infer_operand_type(call ? *call : object, st, scope, registry);
        if (!type || tree_has_dependent_name_ref(*type)) return nullptr;
        const Node* t = type.get();
        if (t->kind == NodeKind::ReferenceType) t = t->children.empty() ? nullptr : t->children[0].get();
        if (t) t = ast_helpers::peel_cv(peel_type_alias_chain(t, st, scope, registry));
        if (t && t->kind == NodeKind::PointerType) return deep_copy(*t);
        if (!t || (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
                   && t->kind != NodeKind::TemplateId)) return nullptr;
        call = class_arrow_call(object, call ? std::move(call) : deep_copy(object));
    }
    return nullptr;
}

// #1483 — see overload.h.
bool class_has_converting_constructor_template(const Declaration& cls, SymbolTable& st) {
    const std::vector<const Declaration*> made = class_constructor_candidates(cls, &st);
    return std::any_of(made.begin(), made.end(),
                       [](const Declaration* d) {
                           return d && d->is_template && !is_always_explicit(*d) && param_count_min(*d) < 2; });
}

bool class_provably_has_no_conversion_function(const Declaration& cls, SymbolTable& st) {
    return class_has_no_conversion_function(cls, 0, &st, st.instance_registry());
}

bool class_may_convert_by_template(const Declaration& cls, SymbolTable& st) {
    const auto bases = concrete_member_bases(&cls, st, st.instance_registry());
    if (!cls.introduced_scope || !verdict_bases_known(cls, &bases)) return true;
    for (const auto& [name, declared] : cls.introduced_scope->by_name)
        if (name.size() > 9 && name.substr(0, 9) == "operator "
            && std::any_of(declared.begin(), declared.end(), [](const Declaration* d) { return d && d->is_template; }))
            return true;
    return std::any_of(bases.begin(), bases.end(),
                       [&](const Declaration* b) { return !b || class_may_convert_by_template(*b, st); });
}

bool class_provably_converts_to_no_object_pointer(const Declaration& cls, SymbolTable& st) {
    Node object;   // `const volatile void*`
    object.kind = NodeKind::BuiltinType;
    object.keyword_id = KeywordId::Void;
    object.text = "void";
    NodePtr pointee = deep_copy(object);
    for (const KeywordId cv : {KeywordId::Const, KeywordId::Volatile}) {
        auto qualified = std::make_unique<Node>();
        qualified->kind = NodeKind::QualifiedType;
        qualified->keyword_id = cv;
        qualified->text = cv == KeywordId::Const ? "const" : "volatile";
        qualified->children.push_back(std::move(pointee));
        pointee = std::move(qualified);
    }
    Node pointer;
    pointer.kind = NodeKind::PointerType;
    pointer.children.push_back(std::move(pointee));
    const ConversionTarget target{pointer, st, cls.introduced_scope};
    return class_has_no_conversion_function(cls, 0, &st, st.instance_registry(), &target);
}

bool class_provably_converts_to_no_operand_with(const Declaration& cls, const Node& other, SymbolTable& st,
                                                const Scope* scope) {
    const Node* const t = ast_helpers::peel_cv(peel_type_alias_chain(&other, st, scope, st.instance_registry()));
    if (!t) return false;
    if (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType)
        return class_provably_converts_to_no_object_pointer(cls, st);
    const Declaration* const d = class_decl_for_type(*t, st, scope, st.instance_registry());
    const bool enumeration = d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl;
    if (!enumeration && !semantics::int_kind_of(*t) && !semantics::float_kind_of(*t, st.target_info())) return false;
    Node number;
    number.kind = NodeKind::BuiltinType;
    number.keyword_id = KeywordId::Double;
    number.text = "double";
    const ConversionTarget arithmetic{number, st, cls.introduced_scope}, own{*t, st, scope};
    return class_has_no_conversion_function(cls, 0, &st, st.instance_registry(), &arithmetic)
        && (!enumeration || class_has_no_conversion_function(cls, 0, &st, st.instance_registry(), &own));
}
