// Types of expressions and deduction: the type of a member — the return type of a member function of an instance, a
// call operator, a field, `this`, a pointer to member.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"

namespace deduce_internal {

// Read a zero-arg member's return type off a class scope (used for
// `operator*` in deref inference). Class-scope aliases on the return
// slot (`using reference = T&;`) are chased inside the same scope so
// the caller gets a spellable shape, mirroring the #517/#731 splice
// in the member-access picker.
NodePtr member_return_type(const Scope& class_scope,
                           std::string_view member) {
    const auto* hit = class_scope.find_direct(member);
    if (!hit || hit->empty()) return nullptr;
    const Node* ret = nullptr;
    for (const Declaration* d : *hit) {
        if (!d || !d->ast_node || d->is_template) continue;
        if ((d->ast_node->kind == NodeKind::FuncDef
             || d->ast_node->kind == NodeKind::FuncDecl)
            && !d->ast_node->children.empty()) {
            ret = d->ast_node->children[0].get();
            break;
        }
    }
    if (!ret) return nullptr;
    NodePtr copy = deep_copy(*ret);
    // Chase class-scope aliases on the copy's core.
    Node* core = copy.get();
    while (core
           && (core->kind == NodeKind::ReferenceType
               || core->kind == NodeKind::QualifiedType
               || core->kind == NodeKind::PointerType)
           && !core->children.empty()) {
        core = core->children[0].get();
    }
    if (core && core->kind == NodeKind::NameRef) {
        if (const auto* ahit = class_scope.find_direct(core->text)) {
            for (const Declaration* ad : *ahit) {
                if (!ad || !ad->ast_node) continue;
                const Node* tgt = nullptr;
                if (ad->ast_node->kind == NodeKind::UsingAliasDecl
                    && ad->ast_node->children.size() >= 2) {
                    tgt = ad->ast_node->children[1].get();
                } else if (ad->ast_node->kind == NodeKind::TypedefDecl
                           && !ad->ast_node->children.empty()) {
                    tgt = ad->ast_node->children[0].get();
                }
                if (tgt) {
                    NodePtr tgt_copy = deep_copy(*tgt);
                    if (core == copy.get()) {
                        copy = std::move(tgt_copy);
                    } else {
                        // core is children[0] of its parent wrapper;
                        // find the parent and swap.
                        Node* parent = copy.get();
                        while (parent && parent->children[0].get() != core) {
                            parent = parent->children[0].get();
                        }
                        if (parent) parent->children[0] = std::move(tgt_copy);
                    }
                }
                break;
            }
        }
    }
    return copy;
}

// #731 — an `auto` anchor anywhere under a Reference / Qualified /
// Pointer wrapper chain (mirrors resolve_auto.cpp's
// `contains_auto_anchor`, including the `decltype(auto)` shape). Used
// by the MemberAccess branch to recognise that a return type read off
// a PRIMARY template's method carries no information yet — the
// receiver's instance (whose copy of the method has a deduced return)
// must be consulted instead. Declared in deduce.h (#2661: the
// object-expression call picker asks it too), so defined outside the
// anonymous namespace.

// The declared return type of the function `decl` names, re-qualified
// for use OUTSIDE the namespace the function was written in. Shared by
// `infer_type`'s call/operator inference and its literal-operator
// inference (a `ud_suffix` literal is a call to its literal operator,
// [lex.ext]/2). `fn` must be `decl`'s FuncDef/FuncDecl AST node.
NodePtr resolved_return_type(const Declaration& decl, const Node& fn) {
    NodePtr ret = deep_copy(*fn.children[0]);
    // CB-160 — narrow qualification: only when the return type is a
    // QualifiedName whose FIRST segment names one of the function's
    // enclosing namespaces, prepend that namespace's parents. Catches
    // `chrono::year` written inside `namespace std::chrono { }` and
    // rewrites it to `std::chrono::year` for use sites outside that
    // namespace, without touching anything else.
    if (ret && ret->kind == NodeKind::QualifiedName
        && !ret->children.empty()
        && ret->children[0]
        && ret->children[0]->kind == NodeKind::NameRef) {
        std::string_view first_seg = ret->children[0]->text;
        // The match is against the innermost enclosing namespace
        // NAMED `first_seg`, not strictly the innermost namespace:
        // std/chrono's literal operators sit in
        // `std::chrono::literals::chrono_literals` yet still spell
        // their return types `chrono::day`, so stopping at the first
        // NamespaceDecl ancestor left them unqualifiable outside
        // `std::chrono` (#498). For the original CB-160 shape — the
        // return type written directly in the namespace it names —
        // the innermost ancestor IS the match and nothing changes.
        const Scope* s = decl.owning_scope;
        const Scope* inner_ns_scope = nullptr;
        while (s) {
            if (s->ast_node
                && s->ast_node->kind == NodeKind::NamespaceDecl
                && !s->ast_node->children.empty()
                && s->ast_node->children[0]
                && s->ast_node->children[0]->kind == NodeKind::NameRef
                && s->ast_node->children[0]->text == first_seg) {
                inner_ns_scope = s;
                break;
            }
            s = s->parent;
        }
        if (inner_ns_scope) {
            std::vector<std::string_view> outers;
            const Scope* p = inner_ns_scope->parent;
            while (p) {
                if (p->ast_node
                    && p->ast_node->kind == NodeKind::NamespaceDecl
                    && !p->ast_node->children.empty()
                    && p->ast_node->children[0]
                    && p->ast_node->children[0]->kind
                           == NodeKind::NameRef) {
                    outers.push_back(
                        p->ast_node->children[0]->text);
                }
                p = p->parent;
            }
            if (!outers.empty()) {
                auto qn = std::make_unique<Node>();
                qn->kind = NodeKind::QualifiedName;
                qn->start_loc = ret->start_loc;
                qn->end_loc = ret->end_loc;
                qn->resolved_decl = ret->resolved_decl;  // an alias is read through it
                for (auto it = outers.rbegin();
                     it != outers.rend(); ++it) {
                    auto nr = std::make_unique<Node>();
                    nr->kind = NodeKind::NameRef;
                    nr->text = *it;
                    nr->start_loc = ret->start_loc;
                    nr->end_loc = ret->end_loc;
                    qn->children.push_back(std::move(nr));
                }
                for (auto& c : ret->children) {
                    if (c) qn->children.push_back(std::move(c));
                }
                ret = std::move(qn);
            }
        }
    }
    return ret;
}

namespace {

// The return-type node handed to `substitute_member_ret` is a COPY of
// the declaration's slot, and `resolved_decl` is the one payload field
// a copy deliberately drops (#472) — so `unwrap_alias` cannot follow a
// slot that merely NAMES a class-scope alias of the primary
// (`using reference = value_type&; reference operator[](size_type);` —
// the std container shape). Resolve such a name in the primary's own
// class scope instead, which is where the alias was declared, and
// splice its target in. Aliases chain (`reference` → `value_type&` →
// `T&`), hence the recursion and its depth bound; the caller's
// substitution then turns the primary's `T` into the receiver's arg.
// Names the caller is about to substitute (the template params) are
// left alone, and alias TEMPLATES are skipped — their own params would
// arrive unbound.
//
// `peelable` is false for a name that is NOT looked up in `cls`: a
// QualifiedName's non-first component is resolved in the scope its
// predecessor names, so `Other::reference` keeps Other's `reference`
// even when the receiver class declares an alias by that name.
// Peeling it against `cls` splices a foreign target into the middle
// of the qualified name and the caller reports a type nobody wrote
// (#521). Template ARGUMENTS of such a component are ordinary names
// in the current class scope, so only the template's own name is
// suppressed, not its args.
NodePtr peel_class_scope_aliases(const Node& n,
                                 const Scope& cls,
                                 const SubstitutionMap& mapping,
                                 int depth,
                                 bool peelable = true) {
    if (peelable && depth < 8 && n.kind == NodeKind::NameRef
        && mapping.find(n.text) == mapping.end()) {
        auto it = cls.by_name.find(n.text);
        if (it != cls.by_name.end() && it->second.size() == 1
            && it->second[0] && it->second[0]->ast_node
            && !it->second[0]->template_decl_node) {
            const Node& d = *it->second[0]->ast_node;
            const Node* target = nullptr;
            if (d.kind == NodeKind::UsingAliasDecl
                && d.children.size() >= 2) {
                target = d.children[1].get();
            } else if (d.kind == NodeKind::TypedefDecl
                       && !d.children.empty()) {
                target = d.children[0].get();
            }
            if (target) {
                return peel_class_scope_aliases(*target, cls, mapping,
                                                depth + 1);
            }
        }
    }
    NodePtr out = deep_copy(n);
    const bool qualified = out->kind == NodeKind::QualifiedName;
    const bool tail_tid =
        !peelable && out->kind == NodeKind::TemplateId;
    for (std::size_t i = 0; i < out->children.size(); ++i) {
        if (!out->children[i]) continue;
        bool child_peelable = true;
        if (qualified) child_peelable = i == 0 && peelable;
        else if (tail_tid) child_peelable = i != 0;
        out->children[i] = peel_class_scope_aliases(
            *out->children[i], cls, mapping, depth, child_peelable);
    }
    return out;
}

// The injected-class-name: inside `template<class T> struct It`, a
// member's return slot spelled bare `It` names the CURRENT
// INSTANTIATION, not the naked template. It is not a template
// parameter, so `substitute` below leaves it untouched and the caller
// ends up with a type that has no template arguments — an `auto`
// initialised from `it + 1` deduced `It` and every later use of the
// variable lowered to a Placeholder (#517 item 2). Rebind every such
// NameRef to the receiver's own TemplateId.
//
// Two positions are skipped, mirroring `peel_class_scope_aliases`:
// the HEAD of a TemplateId (a slot spelled `It<U>` already carries its
// own arguments) and any non-first component of a QualifiedName (that
// one is looked up in the scope its predecessor names, so a foreign
// `Other::It` must keep its own meaning).
void bind_injected_class_name(Node& n, std::string_view cls,
                              const Node& recv_tid) {
    const bool qualified = n.kind == NodeKind::QualifiedName;
    const bool template_id = n.kind == NodeKind::TemplateId;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        Node* c = n.children[i].get();
        if (!c) continue;
        if (template_id && i == 0) continue;
        if (qualified && i != 0) continue;
        if (c->kind == NodeKind::NameRef && c->text == cls) {
            n.children[i] = deep_copy(recv_tid);
            continue;
        }
        bind_injected_class_name(*c, cls, recv_tid);
    }
}

// #987 — a member's return type that NAMES A CLASS NESTED IN THE
// PRIMARY (`iterator find();` inside `template <class V> struct Map`)
// is invariant under substitution: the nested name mentions no
// template param, so `substitute` hands it straight back and the copy
// keeps the PRIMARY's nested class as its `resolved_decl`. Two things
// then go wrong for a caller asking what `auto it = m.find();` is:
// the primary's nested class still spells its members in `V`, and the
// BARE name `iterator` is not reachable by ordinary lookup from the
// call site at all — so `it->v` inferred nothing and the range-for
// over it lowered to `Placeholder "(Reference ?).begin"`.
// Re-pin such names to the RECEIVER INSTANCE's own nested class,
// whose members are already substituted.
//
// Deliberately narrow: only a NameRef whose text names a direct TYPE
// member of the PRIMARY's class scope is touched, and only when the
// receiver instance has a nested type of the same name. The node's
// spelling is untouched — this moves a pin, never a name, so the two
// canonical-spelling contracts stay where they are.
void rebind_nested_class_names(Node& n,
                               const Scope& primary_class_scope,
                               const Scope& instance_class_scope) {
    auto nested_type = [](const std::vector<Declaration*>* v)
                           -> const Declaration* {
        if (!v) return nullptr;
        for (Declaration* d : *v) {
            if (d && d->kind == DeclKind::Type
                && (d->introduced_scope
                    || (d->ast_node && d->ast_node->kind == NodeKind::EnumDecl))) {
                return d;
            }
        }
        return nullptr;
    };
    if (n.kind == NodeKind::NameRef && !n.text.empty()
        && nested_type(primary_class_scope.find_direct(n.text))) {
        if (const Declaration* inst =
                nested_type(instance_class_scope.find_direct(n.text))) {
            n.resolved_decl = inst;
            n.is_dependent = false;   // the instance's own class
        }
    }
    for (auto& c : n.children) {
        if (c) {
            rebind_nested_class_names(*c, primary_class_scope,
                                      instance_class_scope);
        }
    }
}

}  // namespace

// The Class scope of a class Declaration: for a class TEMPLATE the
// `introduced_scope` is the TemplateParams wrapper and the members
// live one level down; for an instantiated spec it IS the Class
// scope. Same walk the member-access branch of `infer_type` does.
const Scope* class_member_scope(const Declaration* d) {
    if (!d || !d->introduced_scope) return nullptr;
    const Scope* s = d->introduced_scope;
    if (s->kind == ScopeKind::Class) return s;
    for (const Scope* c : s->children) {
        if (c && c->kind == ScopeKind::Class) return c;
    }
    return nullptr;
}

// C6 family L — the `operator()` of the closure class behind an
// IMMEDIATELY-INVOKED lambda, `[...](args)`.
//
// `resolve_callee` pins a CallExpr by looking its callee up BY NAME,
// and an IIFE's callee is a LambdaExpr node, not a name — so such a
// call is never pinned and every `expr.resolved_decl` arm of
// `infer_type` answered nothing: `auto x = [&]() -> T { … }();`
// stayed UNTYPED while the two-step `auto f = [&]() -> T { … };
// auto x = f();` typed fine (the second call's callee IS a name).
//
// The closure class is not missing at this point: `lower_lambdas`
// runs as pipeline pass #914, roughly 150 passes BEFORE
// `resolve_auto_types#1`, and stashes the class's synthesised name
// (`__lambda_N`) on the LambdaExpr's `text` — the same datum the
// `LambdaExpr` arm of `infer_type` already resolves to give a
// lambda OBJECT its type. So the call's type is the return type of
// that class's `operator()`, read through the very block that types
// a pinned call (deduced-`auto` body return and generic-lambda
// template deduction included), rather than off the LambdaExpr's
// own trailing-return child — which would answer only half the
// shapes and would answer them from a COPY of the body that
// `resolve_auto` has no reason to keep in step with the closure's.
//
// Conservative by construction: null unless the callee really is a
// LambdaExpr carrying a stashed name whose class exposes exactly
// one `operator()` Function. A generic lambda whose `operator()` is
// overloaded (it never is — one closure, one call operator, plus
// its instances) or a name that does not resolve keeps the old
// "answer nothing" behaviour.
const Declaration* iife_call_operator_decl(const Node& callee,
                                           SymbolTable& st,
                                           const Scope* scope) {
    const Node* c = ast_helpers::peel_parens(&callee);
    if (!c || c->kind != NodeKind::LambdaExpr || c->text.empty()) {
        return nullptr;
    }
    Node nr;
    nr.kind = NodeKind::NameRef;
    nr.text = c->text;
    nr.start_loc = c->start_loc;
    nr.end_loc = c->end_loc;
    const Declaration* cls =
        lookup_name_decl(nr, st, scope ? scope : &st.root());
    const Scope* body = class_member_scope(cls);
    if (!body) return nullptr;
    const auto* hit = body->find_direct(std::string_view("operator()"));
    if (!hit) return nullptr;
    const Declaration* only = nullptr;
    for (Declaration* op : *hit) {
        if (!op || op->kind != DeclKind::Function) continue;
        if (only) return nullptr;  // overloaded: not our shape
        only = op;
    }
    if (!only || !only->ast_node) return nullptr;
    return only;
}

namespace {

// True when `t` holds an `auto` placeholder or a `decltype` operand
// anywhere: a lambda's return type the call cannot be typed from
// without the closure (deduction, or names of the lambda's own
// parameters).
bool type_needs_closure(const Node& t) {
    if (ast_helpers::is_auto_builtin(t) || t.kind == NodeKind::DecltypeExpr) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && type_needs_closure(*c)) return true;
    }
    return false;
}

}  // namespace

// #2983 — the WRITTEN return type of an immediately-invoked lambda that
// has no closure: one in an alias template's type-id that names the
// alias's parameters (`template<class T> using L = decltype([]() -> T
// { return T{}; }());`), whose shared closure `lower_lambdas` withdraws
// because each specialization has a closure type of its own. The
// substituted copy's trailing return type IS the call's type
// ([expr.prim.lambda.closure]/1: the call operator's return type is
// the trailing-return-type) as long as the lambda is not generic and
// the type needs no deduction (`auto`, `decltype(auto)`) nor the
// lambda's own parameters (`decltype(x)`). Anything else stays untyped.
const Node* closureless_iife_written_return(const Node& callee) {
    const Node* c = ast_helpers::peel_parens(&callee);
    if (!c || c->kind != NodeKind::LambdaExpr || !c->text.empty()
        || c->children.size() < 4 || !c->children[1]
        || c->children[1]->kind != NodeKind::ParamList) {
        return nullptr;
    }
    for (const auto& p : c->children[1]->children) {
        if (p && p->kind == NodeKind::ParamDecl && !p->children.empty()
            && p->children[0] && type_needs_closure(*p->children[0])) {
            return nullptr;
        }
    }
    const Node* ret = nullptr;
    for (std::size_t i = 2; i + 1 < c->children.size(); ++i) {
        const Node* k = c->children[i].get();
        if (!k || k->kind == NodeKind::RequiresClause
            || k->kind == NodeKind::NoexceptSpec) {
            continue;
        }
        if (ret) return nullptr;
        ret = k;
    }
    if (!ret || type_needs_closure(*ret)) return nullptr;
    return ret;
}

namespace {

// #1283 gap 4d — the bare leaf of a TemplateId's head (`TB` for
// `TB<int>` and for `ns::TB<int>`), which is what a class
// Declaration's `name` holds. Empty when the head is neither a
// NameRef nor a QualifiedName ending in one.
std::string_view template_id_leaf(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()
        || !tid.children[0]) {
        return {};
    }
    const Node& head = *tid.children[0];
    if (head.kind == NodeKind::NameRef) return head.text;
    if (head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()
        && head.children.back()->kind == NodeKind::NameRef) {
        return head.children.back()->text;
    }
    return {};
}

}  // namespace
}  // namespace deduce_internal

// #1283 gap 4d — walk a class type's BASE chain to the specialization
// of `owner_name` (the class template that OWNS the member whose return
// type is being substituted) and hand back the base's TemplateId: the
// node whose ARGS map onto `owner`'s params.
//
// `struct Derived<T> : Base<double>` inherits `U& operator[](int)`
// from `Base`; the args that answer `U` are `Base<double>`'s, never
// `Derived<int>`'s. The receiver instance's own ClassDecl is where a
// concrete base survives — instantiation substitutes the BaseSpec, so
// a dependent base (`Derived<T> : Base<T>`) reads `Base<int>` there —
// which is also why this walks the INSTANCE
// (`resolve_class_decl_for_type`) and not the primary. Null when no
// base of that name is reachable; the caller then declines rather
// than guessing.
const Node* owner_base_specialization(const Node* type_node,
                                      std::string_view owner_name,
                                      SymbolTable& st, const Scope* scope,
                                      const InstanceRegistry* registry,
                                      int depth,
                                      std::vector<NodePtr>& storage) {
    if (!type_node || depth > 4 || owner_name.empty()) return nullptr;
    const Declaration* cls =
        resolve_class_decl_for_type(type_node, st, scope, registry);
    if (!cls || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    // Names in a base-specifier are spelled relative to the class that
    // wrote them, so resolve them from that class's own scope.
    const Scope* inner =
        cls->introduced_scope ? cls->introduced_scope : scope;
    const Node* found = nullptr;
    auto visit = [&](const Node& bs) {
        if (found || bs.children.empty() || !bs.children[0]) return;
        const Node* bt = strip_wrappers_and_aliases(bs.children[0].get(),
                                                    st, inner, registry);
        if (!bt) return;
        // #1283 gap 4i — `strip_wrappers_and_aliases` chases NAME
        // aliases only; an ALIAS TEMPLATE (`template <class X> using
        // BaseOf = Base<X>; template <class T> struct V : BaseOf<T>`)
        // still reads as a TemplateId spelling `BaseOf`, so the owner
        // match below failed and the mapping declined: `auto& r = v[0]`
        // kept the primary's dependent `U&` and lowered to the
        // half-typed `(Reference ?)`. Bind the alias template's own
        // parameters to the arguments written HERE — the only place
        // they exist — with the same reducer the canonical speller and
        // the instantiator use; `storage` (owned by the caller, which
        // reads the result long after this returns) keeps the
        // substituted node alive. Nothing changes when the head is a
        // real class template: the reducer answers null for it.
        if (bt->kind == NodeKind::TemplateId
            && template_id_leaf(*bt) != owner_name) {
            if (NodePtr reduced = try_reduce_alias_template_id(*bt, st)) {
                storage.push_back(std::move(reduced));
                if (const Node* peeled = strip_wrappers_and_aliases(
                        storage.back().get(), st, inner, registry)) {
                    bt = peeled;
                }
            }
        }
        if (bt->kind == NodeKind::TemplateId
            && template_id_leaf(*bt) == owner_name) {
            found = bt;
            return;
        }
        found = owner_base_specialization(bt, owner_name, st, inner, registry,
                                          depth + 1, storage);
    };
    for (const auto& c : cls->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) {
            visit(*c);
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& bs : c->children) {
                if (bs && bs->kind == NodeKind::BaseSpec) visit(*bs);
            }
        }
        if (found) break;
    }
    return found;
}

namespace deduce_internal {

// CB-72: a method / member operator picked on a class TEMPLATE spells
// its return type in the PRIMARY's template params (`T&`), even when
// the receiver is a concrete instance. Substitute those params from the
// receiver expression's TemplateId args so callers (resolve_callee, the
// picker, the lowerer's operator dispatch) see a concrete type instead
// of a dependent name. Returns null when the shape doesn't apply — the
// caller then keeps the unsubstituted return type.
NodePtr substitute_member_ret(const Declaration& member,
                               const Node& receiver,
                               const Node& ret,
                               SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry) {
    if (!member.owning_scope
        || member.owning_scope->kind != ScopeKind::Class
        || !member.owning_scope->owning_decl
        || !member.owning_scope->owning_decl->template_decl_node) {
        return nullptr;
    }
    // #1283 gap 4d — the INSTANCE REGISTRY must travel with this
    // inference. Every other consumer in this function already takes
    // it (`strip_wrappers_and_aliases` below, and through it
    // `resolve_class_decl_for_type`), but the receiver's own type was
    // inferred WITHOUT it, and a class-template INSTANCE's scope is
    // reachable ONLY through the registry: the #729 deref leg answers
    // `*p` (`p` a `unique_ptr`) by looking up `operator*` in the
    // receiver instance's scope via `resolve_class_decl_for_type`,
    // which with no registry has neither its structural fallback nor
    // an instance to find and returns null. So `infer_type` of the
    // receiver `(*p)` came back NULL, this function bailed at the
    // `!base_t` guard, and the caller kept the PRIMARY's DEPENDENT
    // return slot (`reference` / `T&`), which `resolve_var_decl`
    // refuses via `mentions_dependent_name`. `auto& v = (*p)[0];` then
    // stayed `auto` forever and lowered to a half-typed
    // `(Reference ?)` whose every member call became a Placeholder.
    // #2260 — use the normalized operand type here too. A call such
    // as std::move(x) spells its return through remove_reference_t;
    // substituting the owner's parameters from that alias template's
    // arguments instead of the receiver class leaves the result dependent.
    NodePtr recv_t = infer_operand_type(receiver, st, scope, registry);
    const Node* base_t = recv_t.get();
    // Strip wrappers to find the TemplateId.
    while (base_t
           && (base_t->kind == NodeKind::ReferenceType
                || base_t->kind == NodeKind::PointerType
                || base_t->kind == NodeKind::QualifiedType)
           && !base_t->children.empty()) {
        base_t = base_t->children[0].get();
    }
    // #1235 — the receiver's declared type may be a type ALIAS
    // (`using NodePtr = std::unique_ptr<Node>;`), which hides the
    // TemplateId this substitution needs: without the peel the
    // member's `T&` return stayed DEPENDENT, `*ty` came back untyped
    // and `pick_best` then declined every overload set with more than
    // one candidate (`canonical::spell(*ty, out)` in cpplet's own
    // instantiate.cpp).
    if (base_t && base_t->kind != NodeKind::TemplateId) {
        if (const Node* peeled =
                strip_wrappers_and_aliases(base_t, st, scope, registry)) {
            base_t = peeled;
        }
    }
    if (!base_t || base_t->kind != NodeKind::TemplateId
        || base_t->children.size() < 2 || !base_t->children[1]) {
        return nullptr;
    }
    // #1283 gap 4d — the receiver's args answer the OWNER's params
    // only when the receiver's TemplateId denotes the owner's own
    // class template. For a member INHERITED from a base class
    // template it does not: `Derived<int> : Base<double>` mapped
    // `int` onto `Base`'s `U`, so `U& operator[](int)` came back
    // `int&` and `v = 1.5` truncated with no trap and no diagnostic.
    // Re-aim the mapping at the base chain's specialization of the
    // owner (`Base<double>`, `vector<double>`); when that cannot be
    // established, decline — a dependent return slot is loud
    // downstream, a wrongly-substituted one is not.
    const Declaration& owner_decl = *member.owning_scope->owning_decl;
    // #1283 gap 4i — owns any alias-template reduction the base walk
    // has to mint; `base_t` may point into it for the rest of this
    // function (the mapping, the injected-class-name rebind and the
    // `deep_copy(*base_t)` return all read it).
    std::vector<NodePtr> base_walk_storage;
    if (template_id_leaf(*base_t) != owner_decl.name) {
        const Node* via_base = owner_base_specialization(
            base_t, owner_decl.name, st, scope, registry, 0, base_walk_storage);
        if (!via_base || via_base->children.size() < 2
            || !via_base->children[1]) {
            return nullptr;
        }
        base_t = via_base;
    }
    const Node* tdecl =
        member.owning_scope->owning_decl->template_decl_node;
    if (tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.size() < 2
        || !tdecl->children[0]
        || tdecl->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node& params = *tdecl->children[0];
    const Node& targs = *base_t->children[1];
    SubstitutionMap mapping;
    SubstitutionPackMap pack_mapping;
    // #2736 — the owner is a PARTIAL specialisation (`template<class T>
    // struct P<T*>`): its parameters are not the receiver's arguments
    // in order but what matching its pattern against them deduces
    // ([temp.spec.partial.match]/2 — `P<int*>` binds `T = int`). Ask the
    // specialisation picker the instantiator asks; when it picks another
    // pattern for this receiver, the member is not the receiver's and
    // the substitution declines. `spec_match` owns the bindings.
    SpecMatch spec_match;
    if (owner_decl.specialization_of && owner_decl.specialization_args) {
        spec_match = select_specialization_for_template_id(
            st, *owner_decl.specialization_of, *base_t);
        if (spec_match.spec != &owner_decl) return nullptr;
        mapping = spec_match.spec_mapping;
        pack_mapping = spec_match.spec_pack_mapping;
    } else {
        for (std::size_t k = 0;
             k < params.children.size() && k < targs.children.size(); ++k) {
            const Node& p = *params.children[k];
            const Node* pname = p.kind == NodeKind::TemplateTypeParam
                    || p.kind == NodeKind::TemplateNonTypeParam
                ? ast_helpers::template_param_name_node(p) : nullptr;
            if (!pname) continue;
            if (p.is_pack) {   // the last one: it takes the rest
                auto& pack = pack_mapping[pname->text];
                for (std::size_t a = k; a < targs.children.size(); ++a)
                    pack.push_back(targs.children[a].get());
                break;
            }
            mapping[pname->text] = targs.children[k].get();
        }
    }
    if (mapping.empty() && pack_mapping.empty()) return nullptr;
    // A slot spelled through a class-scope alias (`reference`) carries
    // no `resolved_decl` on this copy, so peel it by name against the
    // primary's class scope first — otherwise `substitute` finds no
    // template param to replace and the caller keeps a dependent name.
    NodePtr peeled =
        peel_class_scope_aliases(ret, *member.owning_scope, mapping, 0);
    SubstitutionResult sr = substitute(peeled ? *peeled : ret, mapping,
                                       pack_mapping, st.target_info());
    if (!sr.ok || !sr.tree) return nullptr;
    const std::string_view cls_name =
        member.owning_scope->owning_decl->name;
    if (!cls_name.empty()) {
        if (sr.tree->kind == NodeKind::NameRef
            && sr.tree->text == cls_name) {
            return deep_copy(*base_t);
        }
        bind_injected_class_name(*sr.tree, cls_name, *base_t);
    }
    // Wave d10 F5 — the receiver's INSTANCE is only looked up here,
    // never requested, so a caller with no registry of its own (the
    // scope-less answer of a `decltype` template argument, and through
    // it the `decltype` slot answered below) reads the pipeline's
    // read-only view (`SymbolTable::instance_registry`, c6f4b). Without
    // it a nested defaulted `<=>` — `P1<P1<int>>`'s `decltype(std::
    // declval<const P1<int>&>() <=> …)` — found no `P1<int>` scope for
    // the inner operator, its own `decltype` stayed opaque, and
    // `decltype(a <=> b)` named no comparison category.
    const InstanceRegistry* lookup_registry =
        registry ? registry : st.instance_registry();
    // #987 — re-pin any nested-class name the substitution left alone
    // to the receiver instance's own nested class (see the comment on
    // `rebind_nested_class_names`).
    const Scope* inst_scope = class_member_scope(
        resolve_class_decl_for_type(base_t, st, scope, lookup_registry));
    if (inst_scope && inst_scope != member.owning_scope) {
        rebind_nested_class_names(*sr.tree, *member.owning_scope,
                                  *inst_scope);
    }
    // A declared return type `decltype(e)` ([dcl.type.decltype]/1)
    // denotes the type of `e`. The substitution above only re-spelled
    // `e` in the receiver's arguments, and a copy across the template
    // boundary keeps none of `e`'s function pins (C-2, substitute.cpp):
    // handed back as is, it is an opaque `decltype` node no caller can
    // read a class from — `(t <=> u) < 0` over `decltype(declval<const
    // B<T>&>() <=> …) operator<=>(…)` found no `operator<` for the
    // category, and the built-in `<` compared a struct. The receiver's
    // INSTANCE holds the same declaration re-resolved in its own scopes
    // (the instantiator's one re-resolution), so its written slot is
    // answered as `infer_type` answers a non-template callee's
    // `decltype` return. The instance's member is the one declared at
    // the same source position; with no single such member, or a
    // result that still has an open slot, the `decltype` spelling stays.
    if (sr.tree->kind == NodeKind::DecltypeExpr && inst_scope
        && inst_scope != member.owning_scope && member.ast_node) {
        const Node* slot = nullptr;
        int matches = 0;
        if (const auto* cands = inst_scope->find_direct(member.name)) {
            const SourceLocation& at = member.ast_node->start_loc;
            for (const Declaration* d : *cands) {
                const Node* fn = d ? d->ast_node : nullptr;
                if (!fn || d->is_template
                    || (fn->kind != NodeKind::FuncDef
                        && fn->kind != NodeKind::FuncDecl)
                    || fn->start_loc.offset != at.offset
                    || fn->start_loc.line != at.line
                    || fn->start_loc.column != at.column
                    || fn->children.empty() || !fn->children[0]) {
                    continue;
                }
                ++matches;
                slot = fn->children[0].get();
            }
        }
        if (matches == 1 && slot->kind == NodeKind::DecltypeExpr) {
            if (NodePtr denoted = infer_decltype_type(*slot, st, nullptr,
                                                      lookup_registry)) {
                std::function<bool(const Node&)> open_slot =
                    [&](const Node& t) -> bool {
                        if (t.is_dependent
                            || t.kind == NodeKind::DecltypeExpr) {
                            return true;
                        }
                        if (t.kind == NodeKind::BuiltinType
                            && t.keyword_id == KeywordId::Auto) {
                            return true;
                        }
                        for (const auto& c : t.children) {
                            if (c && open_slot(*c)) return true;
                        }
                        return false;
                    };
                if (!open_slot(*denoted)) return denoted;
            }
        }
    }
    // Wave d10 F5 — an `operator<=>` whose `decltype` return could not be
    // answered from the receiver's instance (not filed yet, or filed but
    // its slot not resolved yet) has NO answer yet, not the opaque
    // spelling: its result is a comparison category, read by the folds
    // that commit early — `std::is_same_v<…>` in an `if`, a class
    // template's default template argument `class C = decltype(std::
    // declval<const P1<T>&>() <=> …)` — and an opaque `decltype` there
    // was folded as "not `strong_ordering`" for good, while a
    // `static_assert` of the same expression, asked later, held. Left
    // unanswered, the question stays open until the instance can answer
    // it. A defaulted `<=>` of a class template returns such a
    // `decltype` (derive_comparison_ops.cpp); other members keep the
    // spelling, which a late `auto` still lowers.
    if (sr.tree->kind == NodeKind::DecltypeExpr
        && member.name == "operator<=>") {
        return nullptr;
    }
    return std::move(sr.tree);
}

// A Declaration that names a FUNCTION has no type slot
// (`type_slot_of` returns null), but its type is synthesisable:
// `FunctionType(ret_type, params)`. Shared by `infer_type`'s NameRef
// leg (`auto fp = freefunc;`) and its QualifiedName leg
// (`&S::get` — #828). Returns null when `d` is not a function.
NodePtr synth_function_type(const Declaration& d, const Node& expr, SymbolTable* st) {
    if (!d.ast_node
        || (d.ast_node->kind != NodeKind::FuncDef
            && d.ast_node->kind != NodeKind::FuncDecl)
        || d.ast_node->children.size() < 3) {
        return nullptr;
    }
    auto fnt = std::make_unique<Node>();
    fnt->kind = NodeKind::FunctionType;
    fnt->start_loc = expr.start_loc;
    fnt->end_loc = expr.end_loc;
    // Propagate the function's exception spec onto its FunctionType —
    // needed for [conv.fctptr] ranking in the overload picker.
    fnt->is_noexcept = d.ast_node->is_noexcept;
    // `noexcept(sizeof(T) == 1)` of an instance: no pass has put the value on the function yet.
    // (Within a condition the types of the functions that it names are not asked for theirs.)
    static thread_local bool in_a_condition = false;
    const Node* const spec = st && !in_a_condition ? semantics::exception_spec_of(*d.ast_node) : nullptr;
    if (spec && spec->keyword_id == KeywordId::Invalid && spec->children.size() == 1 && spec->children[0]) {
        const Scope* const scope = d.introduced_scope ? d.introduced_scope : d.owning_scope;
        const struct Within {
            Within() { in_a_condition = true; }
            ~Within() { in_a_condition = false; }
        } within;
        if (const auto value = semantics::evaluate_exception_condition(*spec->children[0], *st, scope))
            fnt->is_noexcept = *value;
    }
    fnt->children.push_back(deep_copy(*d.ast_node->children[0]));
    // Parameter names and default arguments are not part of a function
    // type. Preserve the type slot even when it is itself a NameRef
    // (an alias, class or enum name), rather than filtering by node kind.
    NodePtr pl = deep_copy(*d.ast_node->children[2]);
    for (auto& pd : pl->children) {
        if (pd && pd->kind == NodeKind::ParamDecl) {
            // ParamDecl shape: [Type, NameRef?, Init?]. #2168.
            while (pd->children.size() > 1) pd->children.pop_back();
        }
    }
    fnt->children.push_back(std::move(pl));
    return fnt;
}

// `infer_type` reads a template-id that nothing pinned as a type, `type`. An operand
// `e` of `&` or `decltype` is none.
bool is_the_operand_itself(const Node& type, const Node& e) {
    return e.kind == NodeKind::TemplateId && type.kind == NodeKind::TemplateId
        && type.start_loc.line == e.start_loc.line && type.start_loc.column == e.start_loc.column
        && !e.children.empty() && !type.children.empty() && e.children[0] && type.children[0]
        && e.children[0]->kind == type.children[0]->kind && e.children[0]->text == type.children[0]->text;
}

// The call `a.operator@(b)` that `a @ b`, `@a` or `a@` stands for ([over.match.oper]/3).
NodePtr member_operator_call(const Node& e, std::string_view name) {
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = e.start_loc;
        n->end_loc = e.end_loc;
        n->tu_index = e.tu_index;
        n->tu_order = e.tu_order;
        return n;
    };
    if (e.children.empty() || !e.children[0]) return nullptr;
    NodePtr member = node(NodeKind::NameRef);
    member->text = name;
    NodePtr access = node(NodeKind::MemberAccess);
    access->punct_id = PunctuatorId::Dot;
    access->children.push_back(deep_copy(*e.children[0]));
    access->children.push_back(std::move(member));
    NodePtr args = node(NodeKind::ArgList);
    for (std::size_t i = 1; i < e.children.size(); ++i) {
        if (!e.children[i]) return nullptr;
        args->children.push_back(deep_copy(*e.children[i]));
    }
    if (e.kind == NodeKind::PostfixUnaryOp) {
        NodePtr zero = node(NodeKind::IntegerLit);
        zero->text = "0";
        args->children.push_back(std::move(zero));
    }
    NodePtr call = node(NodeKind::CallExpr);
    call->children.push_back(std::move(access));
    call->children.push_back(std::move(args));
    return call;
}

}  // namespace deduce_internal

// See deduce.h. Unary + and * need that type before auto deduction.
NodePtr closure_pointer_type(const Node& type, const Node& src,
                             SymbolTable& st, const Scope* scope,
                             const InstanceRegistry* registry) {
    const Declaration* cls = resolve_class_decl_for_type(&type, st, scope, registry);
    if (!cls || !cls->ast_node
        || cls->ast_node->lambda_pointer_conversion != LambdaPointerConversion::Available) {
        return nullptr;
    }
    const Scope* body = class_member_scope(cls);
    const auto* hit = body ? body->find_direct(std::string_view("operator()")) : nullptr;
    if (!hit || hit->size() != 1 || !(*hit)[0] || (*hit)[0]->is_template) return nullptr;
    NodePtr ft = synth_function_type(*(*hit)[0], src, &st);
    if (!ft) return nullptr;
    if (type_contains_auto_anchor(*ft->children[0])) {
        NodePtr ret = infer_auto_return_type(*(*hit)[0]->ast_node, st,
                                             body, registry);
        if (!ret || type_contains_auto_anchor(*ret)) return nullptr;
        ft->children[0] = std::move(ret);
    }
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = src.start_loc;
    ptr->end_loc = src.end_loc;
    ptr->children.push_back(std::move(ft));
    return ptr;
}

namespace deduce_internal {

// #1983 r2 — copy a non-static member function's own cv / ref
// qualifiers (FuncDef / FuncDecl: `keyword_id` = Const,
// `is_volatile_method`, `punct_id` = Amp / LogicalAnd) onto the
// FunctionType synthesised for it — the SAME carriers
// func_pointer.cpp's `stamp_member_fn_suffix` writes on a declared
// member-pointer type, so `types_equal`, the canonical speller and
// `lower_type` read one fact on both sides. A no-op for anything
// that is not a FunctionType of a member function.
void stamp_member_fn_quals_from_decl(Node& fnt, const Declaration& d) {
    if (fnt.kind != NodeKind::FunctionType) return;
    if (d.kind != DeclKind::Function || d.is_static_member) return;
    const Node* fd = d.ast_node;
    if (!fd || (fd->kind != NodeKind::FuncDef
                && fd->kind != NodeKind::FuncDecl)) return;
    if (fd->keyword_id == KeywordId::Const) fnt.keyword_id = KeywordId::Const;
    if (fd->is_volatile_method) fnt.is_volatile_method = true;
    if (fd->punct_id == PunctuatorId::Amp
        || fd->punct_id == PunctuatorId::LogicalAnd) {
        fnt.punct_id = fd->punct_id;
    }
}

// #828 — [expr.unary.op]/4: `&C::m` on a NON-STATIC member yields a
// POINTER TO MEMBER (`int (C::*)()` / `int C::*`), not the ordinary
// pointer `&expr` produces everywhere else. Returns the owning class
// Declaration when `operand` names such a member, null otherwise —
// null keeps the caller on its historical PointerType leg, which is
// the right answer for `&C::static_fn`, `&C::static_data` and every
// namespace-qualified name.
//
// Gated on the QUALIFIED spelling because that is the only one the
// grammar allows for a pointer-to-member ([expr.unary.op]/4: the
// operand must be a qualified-id); a bare `&m` inside the class is
// not one.
const Declaration* addressed_member_decl(const Node& operand) {
    const Declaration* d = nullptr;
    if (operand.kind == NodeKind::TemplateId) {
        // #2005 — `&C::tg<int>` / `&Tm<int>::tg<int>`: a QUALIFIED
        // template-id naming a member function template specialisation.
        // `pin_single_specialization` pins the TemplateId to the
        // specialisation; the primary (still a template) has no type.
        if (operand.children.empty() || !operand.children[0]
            || operand.children[0]->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        d = operand.resolved_decl;
        if (!d || d->template_decl_node) return nullptr;
        // `static` is recorded on the PRIMARY template's Declaration
        // only (scope_builder); the instance's never carries it. Read
        // it there — the instance's back-pointer, else the head's pin
        // to the member template — and answer the ordinary pointer
        // when the primary is unknown: `&S::stg<int>` of a STATIC
        // member template is `int (*)(int)` ([expr.unary.op]/3), and a
        // member pointer for it made `f(14)` a "pointer to member
        // called as a function".
        const Declaration* primary = d->specialization_of;
        if (!primary) {
            const Node& head = *operand.children[0];
            primary = head.resolved_decl;
            if (!primary && !head.children.empty() && head.children.back())
                primary = head.children.back()->resolved_decl;
            if (primary && !primary->template_decl_node) primary = nullptr;
        }
        if (!primary || primary->is_static_member) return nullptr;
    } else if (operand.kind == NodeKind::QualifiedName) {
        // The pin lands on the QualifiedName itself or on its trailing
        // segment, depending on which resolve pass got there first.
        d = operand.resolved_decl;
        if (!d && !operand.children.empty() && operand.children.back()) {
            d = operand.children.back()->resolved_decl;
        }
    } else {
        return nullptr;
    }
    if (!d || d->is_static_member) return nullptr;
    if (d->kind != DeclKind::Function && d->kind != DeclKind::Variable) {
        return nullptr;
    }
    // A member of a NAMESPACE (`&N::f`) is an ordinary pointer; only
    // a class member becomes a pointer to member.
    const Scope* owner = d->owning_scope;
    if (!owner || owner->kind != ScopeKind::Class || !owner->owning_decl) {
        return nullptr;
    }
    return d;
}

}  // namespace deduce_internal

NodePtr function_type_of(const Declaration& function, const Node& at) {
    return synth_function_type(function, at, nullptr);
}

// #2076 — the #935 / #731 alias-chain splice of a member function's
// return slot, factored out of `infer_type`'s by-name method pick so the
// PINNED call (`resolve_member_call` now pins `n.children.back()` once
// the receiver's cv is known) answers the same type: `const_reference`
// read verbatim made `*n.children.back()` find no class `operator*` and
// lower to a builtin dereference of a `unique_ptr`.
NodePtr splice_member_alias_return(NodePtr ret,
                                   const Scope* class_scope) {
    if (!class_scope) return ret;
    if (ret && ret->kind == NodeKind::NameRef) {
        const Node* final_tgt = nullptr;
        std::string_view alias_name = ret->text;
        for (int hop = 0; hop < 8; ++hop) {
            const auto* ahit =
                class_scope->find_direct(alias_name);
            if (!ahit) break;
            const Node* tgt = nullptr;
            for (const Declaration* ad : *ahit) {
                if (!ad || !ad->ast_node) continue;
                if (ad->ast_node->kind
                        == NodeKind::UsingAliasDecl
                    && ad->ast_node->children.size() >= 2) {
                    tgt = ad->ast_node->children[1].get();
                } else if (ad->ast_node->kind
                               == NodeKind::TypedefDecl
                           && !ad->ast_node->children.empty()) {
                    tgt = ad->ast_node->children[0].get();
                }
                break;
            }
            if (!tgt) break;
            // #731 — also splice wrapper chains whose
            // CORE is a TemplateId (`using reference =
            // T&;` in a `vector<unique_ptr<...>>`
            // instance substitutes to
            // `unique_ptr<...>&`). The opaque
            // `reference` name blocked every
            // downstream hop the same way the bare-
            // TemplateId case did. Scalar aliases
            // (`size_type`) still keep their stable
            // spelling.
            const Node* core = tgt;
            while (core
                   && (core->kind == NodeKind::ReferenceType
                       || core->kind
                              == NodeKind::QualifiedType
                       || core->kind
                              == NodeKind::PointerType)) {
                core = core->children.empty()
                           ? nullptr
                           : core->children[0].get();
            }
            // A WRAPPED NameRef core (`using reference
            // = T&;` substituted to `NodePtr&`) is
            // spliced too — the wrapper is what the
            // downstream peel needs, and the inner
            // name, if itself an alias, is a lexically
            // visible one the caller-side peel can
            // chase. A BARE NameRef target (`using
            // value_type = T;`) keeps its alias name —
            // spelling-stable like the scalar case.
            if (tgt->kind == NodeKind::TemplateId
                || (core
                    && core != tgt
                    && (core->kind == NodeKind::TemplateId
                        || core->kind == NodeKind::NameRef
                        || core->kind
                               == NodeKind::QualifiedName))) {
                final_tgt = tgt;
                break;
            }
            // …unless that bare name is itself another
            // alias in THIS class scope, in which case
            // it is a hop, not the endpoint.
            if (tgt->kind == NodeKind::NameRef
                && tgt->text != alias_name) {
                alias_name = tgt->text;
                continue;
            }
            break;
        }
        if (final_tgt) ret = deep_copy(*final_tgt);
    }
    return ret;
}

// #2076 — see `t_member_field_out` and deduce.h.
const Declaration* member_access_field_decl(const Node& member_access,
                                            SymbolTable& st,
                                            const Scope* scope,
                                            const InstanceRegistry* registry) {
    if (member_access.kind != NodeKind::MemberAccess
        || member_access.children.size() != 2
        || !member_access.children[1]) {
        return nullptr;
    }
    const Node& m = *member_access.children[1];
    if (m.resolved_decl) {
        return m.resolved_decl->kind == DeclKind::Variable ? m.resolved_decl
                                                           : nullptr;
    }
    if ((m.kind != NodeKind::NameRef && m.kind != NodeKind::QualifiedName) || m.is_dependent) return nullptr;
    const Declaration* found = nullptr;
    const Declaration** saved_out = t_member_field_out;
    const Node* saved_args = t_member_call_args;
    t_member_field_out = &found;
    t_member_call_args = nullptr;
    (void)infer_type(member_access, st, scope, registry);
    t_member_field_out = saved_out;
    t_member_call_args = saved_args;
    return found;
}

NodePtr named_class(const Declaration& cls, const Node& at) {
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = at.start_loc;
        n->end_loc = at.end_loc;
        return n;
    };
    NodePtr name = node(NodeKind::NameRef);
    name->text = cls.name;
    name->resolved_decl = const_cast<Declaration*>(&cls);
    // The class's own translation unit is asking: another one may hold a
    // class of the same name in its unnamed namespace.
    if (cls.ast_node) name->tu_index = cls.ast_node->tu_index;
    if (!cls.specialization_of || !cls.specialization_args) return name;
    name->text = cls.specialization_of->name;
    name->resolved_decl = cls.specialization_of;
    NodePtr id = node(NodeKind::TemplateId);
    id->resolved_decl = const_cast<Declaration*>(&cls);
    id->children.push_back(std::move(name));
    id->children.push_back(deep_copy(*cls.specialization_args));
    return id;
}

NodePtr infer_this_type(const Node& source, const Scope* scope) {
    // #1703 — a `this` the USER wrote inside a hoisted closure class is
    // the enclosing object's: [expr.prim.lambda.closure]/12 types `this`
    // "in the context of the lambda-expression", and an init-capture's
    // initializer is evaluated there too. The copy `build_capture_field`
    // puts into the closure field (`[self = *this]` → `auto self =
    // *this;`) is deduced from the closure's own class scope, where the
    // walk below met the CLOSURE first: the field became `__lambda_N` —
    // a class containing itself, with no layout. Such a `this` crosses
    // to the block the lambda was written in (`Scope::lambda_enclosing`,
    // #1397), as unqualified lookup does. The closure's OWN object
    // (`int_value` 2, `BodyRewriter::make_outer_obj`) stays the closure.
    const bool user_this =
        source.kind == NodeKind::ThisExpr && source.int_value != 2;
    const Node* member = nullptr;
    for (const Scope* s = scope; s;
         s = user_this && s->kind == ScopeKind::Class && s->lambda_enclosing
                 ? s->lambda_enclosing : s->parent) {
        if (user_this && s->kind == ScopeKind::Class && s->lambda_enclosing) {
            // The closure's call operator is not the member whose cv
            // `this` carries: the enclosing member function is.
            member = nullptr;
            continue;
        }
        // Original lambda bodies have lexical function scopes too; their
        // qualifiers belong to operator(), not to the captured object.
        // So has a requires-expression, for its parameters.
        if (!member && s->kind == ScopeKind::Function && s->ast_node
            && s->ast_node->kind != NodeKind::LambdaExpr && s->ast_node->kind != NodeKind::RequiresExpr) {
            member = s->ast_node;
        }
        if (s->kind != ScopeKind::Class || !s->owning_decl
            || s->owning_decl->name.empty()) continue;
        NodePtr object = named_class(*s->owning_decl, source);
        auto qualify = [&](KeywordId cv) {
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = cv;
            q->start_loc = source.start_loc;
            q->end_loc = source.end_loc;
            q->children.push_back(std::move(object));
            object = std::move(q);
        };
        if (member && (member->kind == NodeKind::FuncDef
                       || member->kind == NodeKind::FuncDecl)) {
            if (member->keyword_id == KeywordId::Const) qualify(KeywordId::Const);
            if (member->is_volatile_method) qualify(KeywordId::Volatile);
        }
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = source.start_loc;
        ptr->end_loc = source.end_loc;
        ptr->children.push_back(std::move(object));
        return ptr;
    }
    return nullptr;
}

NodePtr star_this_capture_type(NodePtr object, const Node& source, const Scope* scope) {
    if (!object) return object;
    NodePtr ptr = infer_this_type(source, scope);
    bool is_const = false;
    for (const Node* q = ptr && !ptr->children.empty() ? ptr->children[0].get() : nullptr;
         q && q->kind == NodeKind::QualifiedType;
         q = q->children.empty() ? nullptr : q->children[0].get()) {
        if (q->keyword_id == KeywordId::Const) is_const = true;
    }
    if (!is_const) return object;
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = object->start_loc;
    q->end_loc = object->end_loc;
    q->children.push_back(std::move(object));
    return q;
}

// c6f4b / #2661 — the type of an object call `callee_n(args)` (the
// CallExpr `expr`) once `op`, the `operator()` it calls, is picked: the
// call read as if the resolver had pinned it to `op`, through the
// pinned-function arm of `infer_type`. `callee_n` is also the receiver a
// class-template functor's still-dependent return is substituted from.
// Null when `op` is not a function or the answer is still open.
NodePtr object_call_operator_type(const Declaration& op_decl,
                                  const Node& expr,
                                  const Node& callee_n,
                                  SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry) {
    const Declaration* op = &op_decl;
    if (!op->ast_node
        || (op->ast_node->kind != NodeKind::FuncDef
            && op->ast_node->kind != NodeKind::FuncDecl)
        || op->ast_node->children.empty()
        || expr.children.size() < 2 || !expr.children[1]) {
        return nullptr;
    }
    Node repinned;
    repinned.kind = NodeKind::CallExpr;
    repinned.start_loc = expr.start_loc;
    repinned.end_loc = expr.end_loc;
    repinned.resolved_decl = op;
    repinned.children.push_back(deep_copy(callee_n));
    repinned.children.push_back(deep_copy(*expr.children[1]));
    // An instance whose `auto` return was never deduced still spells
    // `auto`: that is no answer, and a wrong answer written into an
    // `auto` slot is permanent.
    std::function<bool(const Node&)> open_slot =
        [&](const Node& t) -> bool {
            if (t.is_dependent) return true;
            if (t.kind == NodeKind::BuiltinType
                && t.keyword_id == KeywordId::Auto) {
                return true;
            }
            if (t.kind == NodeKind::DecltypeExpr) return true;
            for (const auto& c : t.children) {
                if (c && open_slot(*c)) return true;
            }
            return false;
        };
    NodePtr ret = infer_type(repinned, st, scope, registry);
    // c6f7 — a NON-template `operator()` of a class TEMPLATE
    // (`template<class T> struct E { T operator()(); }`, `e()` with `e`
    // an `E<unsigned>`) is picked from the PRIMARY's class scope (the
    // collector's own note: the primary defines the methods), so its
    // declared return still spells the primary's `T`. The member-call
    // spelling `e.operator()()` is answered through CB-72's
    // `substitute_member_ret` from the receiver's TemplateId; the
    // object-call spelling has the SAME receiver — the object itself,
    // `callee_n` (a Variable, or a data-member access) — and goes
    // through the same substitution, instead of reaching
    // `auto v = e();` as a dependent non-answer. A member template
    // winner never gets here dependent: it is answered by its filed
    // instance.
    if (ret && open_slot(*ret)) {
        if (NodePtr subst = substitute_member_ret(*op, callee_n, *ret, st,
                                                  scope, registry)) {
            ret = std::move(subst);
        }
    }
    if (ret && !open_slot(*ret)) return ret;
    return nullptr;
}

// #1529 (round 2) — [dcl.ref]/1 over EVERY answer, not only the three
// arms that copy a declaration's slot: a function declared `const GR
// fr()` (a call, `S{}.m()`), a conversion, a cast — wherever a spelled
// type is handed back, a cv-qualifier over a reference alias is not
// part of the type. The arms keep their own call (it peels in the
// declaration's scope); this is the backstop in the asker's.
// `f<A, B>()` before overload resolution pins it: `f` is one function
// template without parameters and the list gives every template argument,
// so nothing is deduced or chosen — the return type under the arguments.
NodePtr explicit_nullary_call_type(const Node& call, SymbolTable& st) {
    if (call.children.size() != 2 || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList || !call.children[1]->children.empty()) return nullptr;
    const Node& callee = *call.children[0];
    if (callee.kind != NodeKind::TemplateId || callee.resolved_decl || callee.children.size() != 2
        || !callee.children[0] || !callee.children[1]) return nullptr;
    const Node* head = callee.children[0].get();
    if (!head->resolved_decl && head->kind == NodeKind::QualifiedName && !head->children.empty()
        && head->children.back()) head = head->children.back().get();
    const Declaration* f = head->resolved_decl;
    // The name may stand for the instance already (`dv<decltype(e)&>` in a copied `decltype`).
    if (f && f->kind == DeclKind::Function && !f->is_template && f->ast_node
        && (f->ast_node->kind == NodeKind::FuncDecl || f->ast_node->kind == NodeKind::FuncDef)
        && f->ast_node->children.size() >= 3 && f->ast_node->children[0] && f->ast_node->children[1]
        && f->ast_node->children[1]->kind == NodeKind::NameRef
        && f->ast_node->children[1]->text.size() > head->text.size()
        && f->ast_node->children[1]->text.substr(0, head->text.size()) == head->text
        && f->ast_node->children[1]->text[head->text.size()] == '<'
        && f->ast_node->children[0]->kind == NodeKind::ReferenceType
        && !type_contains_auto_anchor(*f->ast_node->children[0])
        && !tree_has_dependent_name_ref(*f->ast_node->children[0]))
        return deep_copy(*f->ast_node->children[0]);
    if (!f || f->kind != DeclKind::Function || !f->is_template || !f->template_decl_node
        || f->associated_constraints() || f->template_decl_node->children.empty()
        || !f->template_decl_node->children[0]) return nullptr;
    const Node& params = *f->template_decl_node->children[0];
    const auto& args = callee.children[1]->children;
    const Node* fn = f->ast_node;
    if (params.kind != NodeKind::TemplateParamList || params.children.size() != args.size() || !fn
        || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)
        || fn->children.size() < 3 || !fn->children[0] || !fn->children[2]
        || fn->children[2]->kind != NodeKind::ParamList || !fn->children[2]->children.empty()
        || type_contains_auto_anchor(*fn->children[0])
        // Written `auto`: what the pattern's body gave is not what each
        // instance's gives (a lambda has a closure type per instance).
        || st.deduced_returns.count(fn)) return nullptr;
    SubstitutionMap mapping;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* p = params.children[i].get();
        if (!p || !args[i] || p->kind != NodeKind::TemplateTypeParam || p->is_pack || p->children.empty()
            || !p->children[0] || p->children[0]->kind != NodeKind::NameRef
            || args[i]->kind == NodeKind::PackExpansion || tree_has_dependent_name_ref(*args[i])) return nullptr;
        mapping[p->children[0]->text] = args[i].get();
    }
    SubstitutionResult sub = substitute(*fn->children[0], mapping, st.target_info());
    if (!sub.ok || !sub.tree || tree_has_dependent_name_ref(*sub.tree)
        || type_contains_auto_anchor(*sub.tree)) return nullptr;
    // An alias template or a member type that is not known yet is read once the call is pinned.
    const auto is_read = [&] {
        const Node* named = ast_helpers::peel_cv(sub.tree.get());
        return named && (named->kind == NodeKind::ReferenceType || named->kind == NodeKind::PointerType
                         || named->kind == NodeKind::BuiltinType || named->kind == NodeKind::NameRef);
    };
    if (!is_read()) reduce_inferred_alias_ids(sub.tree, st);
    return sub.tree && is_read() ? std::move(sub.tree) : nullptr;
}
